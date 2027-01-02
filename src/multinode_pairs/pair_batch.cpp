/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 T-Head (Shanghai) Semiconductor Co., Ltd. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifdef MULTINODE
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <iomanip>
#include <memory>
#include <mpi.h>
#include <set>
#include <sstream>

#include "kernels.cuh"
#include "multinode_memcpy.h"
#include "pair_schedule.h"
#include "pair_sample.h"
#include "output.h"
#include "testcase.h"

namespace {

using Export = FabricAllocation::Export;

// A descriptor exists on every rank. Only its owner and its copy executor map data.
class PairBuffer final : public MultinodeDeviceBuffer {
    const size_t ownerExportIndex;
    std::optional<FabricAllocation> allocation;
 public:
    PairBuffer(size_t size, int ownerRank, int executorRank, Export &ownerExport, size_t ownerExportIndex);
    void mapForOwnerOrExecutor(const std::vector<Export> &exports);
    HGdeviceptr getBuffer() const override;
};

PairBuffer::PairBuffer(size_t size, int ownerRank, int executorRank, Export &ownerExport, size_t ownerExportIndex)
    : MultinodeDeviceBuffer(size, ownerRank), ownerExportIndex(ownerExportIndex) {
    if (worldRank != ownerRank && worldRank != executorRank) return;
    HGGC_ASSERT(hggcSetDevice(localDevice));
    allocation.emplace();
    if (worldRank == ownerRank) allocation->allocateAndExport(size, ownerExport);
}

void PairBuffer::mapForOwnerOrExecutor(const std::vector<Export> &exports) {
    if (!allocation) return;
    const auto &ownerExport = exports[ownerExportIndex];
    ASSERT(ownerExport.bytes >= getBufferSize());
    allocation->mapExport(ownerExport);
    buffer = allocation->getBuffer();
}

HGdeviceptr PairBuffer::getBuffer() const {
    ASSERT(buffer != nullptr);
    return MemcpyBuffer::getBuffer();
}

// Each owner exports one buffer per direction and read split. The row rank executes
// slot 0. For bidirectional pairs, the column rank executes slot 1.
class PairBuffers {
    PairNodeHelper &pairHelper;
    std::vector<std::unique_ptr<PairBuffer>> endpointBuffers;
 public:
    std::vector<const MemcpyBuffer*> srcBuffers, dstBuffers;
    PairBuffers(PairNodeHelper &pairHelper, const std::vector<unsigned long long> &splitSizes,
                const std::vector<std::pair<int, int>> &pairs, bool isRead, bool isBidirectional)
        : pairHelper(pairHelper) {
        const int directionCount = isBidirectional ? 2 : 1;
        const size_t splitCount = splitSizes.size();
        const size_t exportsPerRank = directionCount * splitCount;
        const auto contextPreference = isRead ? PREFER_DST_CONTEXT : PREFER_SRC_CONTEXT;
        std::vector<Export> localExports(exportsPerRank);
        std::vector<Export> allExports(static_cast<size_t>(worldSize) * exportsPerRank);
        auto addEndpointBuffer = [&](int ownerRank, int executorRank, int directionSlot, size_t splitIndex) {
            const size_t localExportIndex = directionSlot * splitCount + splitIndex;
            const size_t ownerExportIndex = static_cast<size_t>(ownerRank) * exportsPerRank + localExportIndex;
            endpointBuffers.emplace_back(std::make_unique<PairBuffer>(
                splitSizes[splitIndex], ownerRank, executorRank, localExports[localExportIndex], ownerExportIndex));
            return endpointBuffers.back().get();
        };
        auto addTransfer = [&](int srcRank, int dstRank, int directionSlot) {
            const int executorRank = pairExecutor(srcRank, dstRank, contextPreference);
            for (size_t splitIndex = 0; splitIndex < splitCount; ++splitIndex) {
                srcBuffers.push_back(addEndpointBuffer(srcRank, executorRank, directionSlot, splitIndex));
                dstBuffers.push_back(addEndpointBuffer(dstRank, executorRank, directionSlot, splitIndex));
            }
        };
        for (const auto &[rowRank, columnRank] : pairs) {
            const int srcRank = isRead ? columnRank : rowRank;
            const int dstRank = isRead ? rowRank : columnRank;
            addTransfer(srcRank, dstRank, 0);
            if (isBidirectional) addTransfer(dstRank, srcRank, 1);
        }
        const int exportBytesPerRank = exportsPerRank * sizeof(Export);
        ASSERT(MPI_Allgather(localExports.data(), exportBytesPerRank, MPI_BYTE,
                             allExports.data(), exportBytesPerRank, MPI_BYTE, MPI_COMM_WORLD) == MPI_SUCCESS);
        for (const auto &buffer : endpointBuffers) buffer->mapForOwnerOrExecutor(allExports);
        ASSERT(MPI_Barrier(MPI_COMM_WORLD) == MPI_SUCCESS);
    }

    ~PairBuffers() {
        pairHelper.abortOnUncoordinatedException();
        ASSERT(MPI_Barrier(MPI_COMM_WORLD) == MPI_SUCCESS);
    }
};

// Only executors own timing samples. Report the worst CV across all ranks.
void recordWorstPairCvAcrossRanks(PeerValueMatrix<double> &matrix, const MemcpyOperation &copyOperation) {
    double worst = copyOperation.worstCoefficientOfVariation();
    ASSERT(MPI_Allreduce(MPI_IN_PLACE, &worst, 1, MPI_DOUBLE, MPI_MAX, MPI_COMM_WORLD) == MPI_SUCCESS);
    if (worst >= 0.0) matrix.coefficientOfVariation = worst;
}

// All ranks must agree on phase membership and transport order.
PairPhases planAndValidatePairPhases(const std::vector<std::pair<int, int>> &pairs, bool reuseReversePairs) {
    PairPhases phases = planPairPhases(pairs, worldSize, reuseReversePairs,
                                       static_cast<size_t>(gSettings.maxConcurrentPairs));
    unsigned long long digest = pairPhasesDigest(phases);
    unsigned long long minDigest = 0;
    unsigned long long maxDigest = 0;
    ASSERT(MPI_Allreduce(&digest, &minDigest, 1, MPI_UNSIGNED_LONG_LONG, MPI_MIN, MPI_COMM_WORLD) == MPI_SUCCESS);
    ASSERT(MPI_Allreduce(&digest, &maxDigest, 1, MPI_UNSIGNED_LONG_LONG, MPI_MAX, MPI_COMM_WORLD) == MPI_SUCCESS);
    if (minDigest != maxDigest) {
        throw CoordinatedPairError("Concurrent pair schedule mismatch: digest range " + std::to_string(minDigest) + ".." + std::to_string(maxDigest));
    }

    if (gSettings.verbose && worldRank == 0) {
        size_t pairCount = 0;
        size_t maxPhaseWidth = 0;
        for (const auto &phase : phases) {
            pairCount += phase.size();
            maxPhaseWidth = std::max(maxPhaseWidth, phase.size());
        }
        std::ostringstream summary;
        summary << "Concurrent pair schedule: " << pairCount << (reuseReversePairs ? " unordered" : " ordered")
                << " rank pairs in " << phases.size() << " phases, up to " << maxPhaseWidth << " pairs per phase\n";
        output->recordPhaseDiagnostics(summary.str());
    }
    return phases;
}

}  // namespace

// Each result belongs to the corresponding ordered pair in the phase.
void MultinodeDeviceToDeviceTransfer::runConcurrentPairs(const std::vector<unsigned long long> &splitSizes,
                                                         unsigned long long loopCount, bool isRead,
                                                         PeerValueMatrix<double> &bandwidthValues) {
    std::unique_ptr<MemcpyInitiator> initiator(createMemcpyInitiator());
    const auto phases = planAndValidatePairPhases(generateTestPairs(worldSize, gSettings.targetNumPairs), false);
    if (phases.empty()) return;

    auto *pairHelper = new PairNodeHelper(PairScheduleMode::Concurrent);
    MemcpyOperation copyOperation(loopCount, initiator.release(), pairHelper,
                                  isRead ? PREFER_DST_CONTEXT : PREFER_SRC_CONTEXT,
                                  splitSizes.size() > 1 ? MemcpyOperation::PAIR_TOTAL_BW : MemcpyOperation::VECTOR_BW);
    if (initiator_ == CopyInitiator::CE && isRead) {
        copyOperation.icnReadConfig.enableSplitSizeReadOptimize = gSettings.enableSplitSizeReadOptimize;
    }

    for (size_t phaseIndex = 0; phaseIndex < phases.size(); phaseIndex++) {
        const auto &phase = phases[phaseIndex];
        pairHelper->beginPairPhase(phaseIndex + 1, phases.size());
        PairBuffers batchBuffers(*pairHelper, splitSizes, phase, isRead, false);
        auto bandwidths = copyOperation.doMemcpyVector(batchBuffers.srcBuffers, batchBuffers.dstBuffers, splitSizes.size());
        for (size_t pairIndex = 0; pairIndex < phase.size(); pairIndex++) {
            bandwidthValues.value(phase[pairIndex].first, phase[pairIndex].second) = bandwidths[pairIndex];
        }
    }

    recordWorstPairCvAcrossRanks(bandwidthValues, copyOperation);
}

// Pair-major results place the row executor first. Mirror cells reverse the two values.
void MultinodeDeviceToDeviceBidirTransfer::runConcurrentPairs(const std::vector<unsigned long long> &splitSizes,
                                                              unsigned long long loopCount, bool isRead,
                                                              PeerValueMatrix<double> &rowExecutorMatrix, PeerValueMatrix<double> &columnExecutorMatrix,
                                                              PeerValueMatrix<double> &totalBandwidthMatrix) {
    std::unique_ptr<MemcpyInitiator> initiator(createMemcpyInitiator());
    const auto selectedPairs = generateTestPairs(worldSize, gSettings.targetNumPairs);
    const bool reuseReversePairs = gSettings.performanceCacheEnabled();
    const auto phases = planAndValidatePairPhases(selectedPairs, reuseReversePairs);
    if (phases.empty()) return;

    const std::set<std::pair<int, int>> selectedCells(selectedPairs.begin(), selectedPairs.end());
    auto *pairHelper = new PairNodeHelper(PairScheduleMode::Concurrent);
    MemcpyOperation copyOperation(loopCount, initiator.release(), pairHelper,
                                  isRead ? PREFER_DST_CONTEXT : PREFER_SRC_CONTEXT, MemcpyOperation::VECTOR_BW);
    if (initiator_ == CopyInitiator::CE && isRead) {
        copyOperation.icnReadConfig.enableSplitSizeReadOptimize = gSettings.enableSplitSizeReadOptimize;
    }

    for (size_t phaseIndex = 0; phaseIndex < phases.size(); phaseIndex++) {
        const auto &phase = phases[phaseIndex];
        pairHelper->beginPairPhase(phaseIndex + 1, phases.size());
        PairBuffers batchBuffers(*pairHelper, splitSizes, phase, isRead, true);
        auto bandwidths = copyOperation.doMemcpyVector(batchBuffers.srcBuffers, batchBuffers.dstBuffers, splitSizes.size());
        for (size_t pairIndex = 0; pairIndex < phase.size(); pairIndex++) {
            const int rowRank = phase[pairIndex].first;
            const int columnRank = phase[pairIndex].second;
            const double rowExecutorBandwidth = bandwidths[2 * pairIndex];
            const double columnExecutorBandwidth = bandwidths[2 * pairIndex + 1];
            if (selectedCells.count({rowRank, columnRank}) != 0) {
                rowExecutorMatrix.value(rowRank, columnRank) = rowExecutorBandwidth;
                columnExecutorMatrix.value(rowRank, columnRank) = columnExecutorBandwidth;
                totalBandwidthMatrix.value(rowRank, columnRank) = rowExecutorBandwidth + columnExecutorBandwidth;
            }
            if (reuseReversePairs && selectedCells.count({columnRank, rowRank}) != 0) {
                rowExecutorMatrix.value(columnRank, rowRank) = columnExecutorBandwidth;
                columnExecutorMatrix.value(columnRank, rowRank) = rowExecutorBandwidth;
                totalBandwidthMatrix.value(columnRank, rowRank) = rowExecutorBandwidth + columnExecutorBandwidth;
            }
        }
    }

    recordWorstPairCvAcrossRanks(totalBandwidthMatrix, copyOperation);
}

void MultinodeDeviceToDeviceTransfer::runSequentialPairs(const std::vector<unsigned long long> &splitSizes,
                                                         unsigned long long loopCount, bool isRead,
                                                         PeerValueMatrix<double> &bandwidthValues) {
    auto *pairHelper = new PairNodeHelper(PairScheduleMode::Sequential);
    MemcpyOperation copyOperation(loopCount, createMemcpyInitiator(), pairHelper, getContextPreference(),
                                  splitSizes.size() > 1 ? MemcpyOperation::PAIR_TOTAL_BW : MemcpyOperation::VECTOR_BW);
    if (initiator_ == CopyInitiator::CE && isRead) {
        copyOperation.icnReadConfig.enableSplitSizeReadOptimize = gSettings.enableSplitSizeReadOptimize;
    }
    for (const auto &pair : generateTestPairs(worldSize, gSettings.targetNumPairs)) {
        PairBuffers batchBuffers(*pairHelper, splitSizes, {pair}, isRead, false);
        const auto bandwidths = copyOperation.doMemcpyVector(batchBuffers.srcBuffers, batchBuffers.dstBuffers, splitSizes.size());
        bandwidthValues.value(pair.first, pair.second) = bandwidths[0];
    }
    if (splitSizes.size() > 1) {
        recordWorstPairCvAcrossRanks(bandwidthValues, copyOperation);
    } else {
        recordStability(bandwidthValues, copyOperation);
    }
}

void MultinodeDeviceToDeviceBidirTransfer::runSequentialPairs(const std::vector<unsigned long long> &splitSizes,
                                                              unsigned long long loopCount, bool isRead,
                                                              PeerValueMatrix<double> &rowExecutorMatrix, PeerValueMatrix<double> &columnExecutorMatrix,
                                                              PeerValueMatrix<double> &totalBandwidthMatrix) {
    auto *pairHelper = new PairNodeHelper(PairScheduleMode::Sequential);
    MemcpyOperation copyOperation(loopCount, createMemcpyInitiator(), pairHelper,
                                  getContextPreference(), MemcpyOperation::VECTOR_BW);
    if (initiator_ == CopyInitiator::CE && isRead) {
        copyOperation.icnReadConfig.enableSplitSizeReadOptimize = gSettings.enableSplitSizeReadOptimize;
    }
    auto pairs = generateTestPairs(worldSize, gSettings.targetNumPairs);
    cachedPairLoop(pairs, rowExecutorMatrix, columnExecutorMatrix, totalBandwidthMatrix,
        [&](int rowRank, int columnRank) {
            PairBuffers batchBuffers(*pairHelper, splitSizes, {{rowRank, columnRank}}, isRead, true);
            return copyOperation.doMemcpyVector(batchBuffers.srcBuffers, batchBuffers.dstBuffers, splitSizes.size());
        });
    recordStability(totalBandwidthMatrix, copyOperation);
}

namespace {

// Per-phase unicast fabric buffer for endpoint-disjoint latency pairs. Only the
// owner and executor of a pair allocate and map the underlying allocation.
class LatencyPhaseBuffer {
    std::optional<PairBuffer> pairBuffer;
 public:
    LatencyPhaseBuffer(size_t size, int ownerRank, int executorRank, std::vector<Export> &allExports) {
        Export localExport{};
        if (ownerRank >= 0) {
            pairBuffer.emplace(size, ownerRank, executorRank, localExport, static_cast<size_t>(ownerRank));
        }
        ASSERT(MPI_Allgather(&localExport, sizeof(Export), MPI_BYTE,
                             allExports.data(), sizeof(Export), MPI_BYTE, MPI_COMM_WORLD) == MPI_SUCCESS);
        if (pairBuffer) pairBuffer->mapForOwnerOrExecutor(allExports);
        ASSERT(MPI_Barrier(MPI_COMM_WORLD) == MPI_SUCCESS);
    }

    ~LatencyPhaseBuffer() {
        // Abort immediately on uncoordinated exceptions so teardown cannot deadlock
        // in MPI_Barrier while other ranks wait in subsequent collectives.
        if (std::uncaught_exceptions()) {
            std::fprintf(stderr, "Unrecoverable MPI latency exception on rank %d, testcase=%s\n",
                         worldRank, currentTestcaseName.c_str());
            MPI_Abort(MPI_COMM_WORLD, 1);
            std::exit(1);
        }
        ASSERT(MPI_Barrier(MPI_COMM_WORLD) == MPI_SUCCESS);
    }

    LatencyPhaseBuffer(const LatencyPhaseBuffer &) = delete;
    LatencyPhaseBuffer &operator=(const LatencyPhaseBuffer &) = delete;

    const PairBuffer &buffer() const {
        ASSERT(pairBuffer.has_value());
        return *pairBuffer;
    }
};

}  // namespace

void MultinodeDeviceToDeviceLatencySM::runConcurrentPairs(unsigned long long size, PeerValueMatrix<double> &latencyValues) {
    const auto phases = planAndValidatePairPhases(generateTestPairs(worldSize, gSettings.targetNumPairs), false);
    if (phases.empty()) return;

    // Pre-allocate before constructing collective phase buffers so a rank-local
    // allocation failure cannot trigger a destructor barrier out of order.
    std::vector<Export> allExports(static_cast<size_t>(worldSize));
    std::vector<unsigned long long> allExecutorAddrs(static_cast<size_t>(worldSize), 0);
    std::vector<double> allLatencies(static_cast<size_t>(worldSize), 0.0);
    MemPtrChaseOperation ptrChaseOp(latencyMemAccessCnt, localDevice);

    for (size_t phaseIndex = 0; phaseIndex < phases.size(); ++phaseIndex) {
        const auto &phase = phases[phaseIndex];
        int myOwnedPairIdx = -1;
        int myExecutedPairIdx = -1;
        std::set<int> usedRanks;
        for (size_t i = 0; i < phase.size(); ++i) {
            const int srcRank = phase[i].first;
            const int peerRank = phase[i].second;
            ASSERT(srcRank != peerRank);
            ASSERT(usedRanks.insert(srcRank).second);
            ASSERT(usedRanks.insert(peerRank).second);
            if (peerRank == worldRank) myOwnedPairIdx = static_cast<int>(i);
            if (srcRank == worldRank) myExecutedPairIdx = static_cast<int>(i);
        }
        ASSERT(myOwnedPairIdx < 0 || myExecutedPairIdx < 0);

        const int myOwnerRank = myOwnedPairIdx >= 0 ? phase[myOwnedPairIdx].second
                                                    : (myExecutedPairIdx >= 0 ? phase[myExecutedPairIdx].second : -1);
        const int myExecutorRank = myOwnedPairIdx >= 0 ? phase[myOwnedPairIdx].first
                                                       : (myExecutedPairIdx >= 0 ? phase[myExecutedPairIdx].first : -1);

        LatencyPhaseBuffer phaseBuffer(size, myOwnerRank, myExecutorRank, allExports);

        // Fabric allocations are mapped independently per process, so gather each
        // executor's mapped virtual address before owners initialize next pointers.
        const unsigned long long localExecutorAddr =
            myExecutedPairIdx >= 0 ? static_cast<unsigned long long>(phaseBuffer.buffer().getBuffer()) : 0;
        ASSERT(MPI_Allgather(&localExecutorAddr, 1, MPI_UNSIGNED_LONG_LONG,
                             allExecutorAddrs.data(), 1, MPI_UNSIGNED_LONG_LONG, MPI_COMM_WORLD) == MPI_SUCCESS);

        if (myOwnedPairIdx >= 0) {
            const int srcRank = phase[myOwnedPairIdx].first;
            const unsigned long long executorBaseAddr = allExecutorAddrs[srcRank];
            ASSERT(executorBaseAddr != 0);
            HG_ASSERT(hgCtxSetCurrent(phaseBuffer.buffer().getPrimaryCtx()));
            HG_ASSERT(initPtrChasingBuffer(HG_STREAM_PER_THREAD,
                                           phaseBuffer.buffer().getBuffer(),
                                           static_cast<HGdeviceptr>(executorBaseAddr),
                                           size,
                                           strideLen));
            HG_ASSERT(multinodeStreamSync(HG_STREAM_PER_THREAD));
        }
        if (gSettings.verbose && worldRank == 0) {
            std::ostringstream description;
            description << "Phase " << (phaseIndex + 1) << "/" << phases.size() << " " << key
                        << ": " << phase.size() << " pairs\n";
            for (size_t i = 0; i < phase.size(); ++i) {
                const int srcRank = phase[i].first;
                const int peerRank = phase[i].second;
                description << "  Pair " << i << ": " << peerRank << " -> " << srcRank
                            << ", executor=" << srcRank << ", owner=" << ppuHostByRank[peerRank] << "/"
                            << ppuBDFByRank[peerRank] << ", reader=" << ppuHostByRank[srcRank] << "/"
                            << ppuBDFByRank[srcRank] << '\n';
            }
            output->recordPhaseDiagnostics(description.str());
        }

        // Align all ranks after owner initialization and verbose header logging
        // immediately before concurrent pointer-chase launches.
        ASSERT(MPI_Barrier(MPI_COMM_WORLD) == MPI_SUCCESS);

        double localLatencyNs = 0.0;
        if (myExecutedPairIdx >= 0) {
            localLatencyNs = ptrChaseOp.doPtrChase(localDevice, phaseBuffer.buffer(),
                                                   launchPtrChasingKernelSM, multinodeStreamSync);
        }
        ASSERT(MPI_Allgather(&localLatencyNs, 1, MPI_DOUBLE,
                             allLatencies.data(), 1, MPI_DOUBLE, MPI_COMM_WORLD) == MPI_SUCCESS);
        for (const auto &[srcRank, peerRank] : phase) {
            latencyValues.value(srcRank, peerRank) = allLatencies[srcRank];
        }

        if (gSettings.verbose && worldRank == 0) {
            std::ostringstream results;
            for (const auto &[srcRank, peerRank] : phase) {
                results << "  Pair " << peerRank << " -> " << srcRank << ": "
                        << std::fixed << std::setprecision(2) << allLatencies[srcRank]
                        << " ns (phase " << (phaseIndex + 1) << ", executor " << srcRank << ")\n";
            }
            output->recordPhaseDiagnostics(results.str());
        }
    }
}

namespace {
std::string gatherLatencyRankMessages(const std::string &local) {
    std::string result;
    std::array<char, 65536> chunk;
    for (int rank = 0; rank < worldSize; ++rank) {
        unsigned long long length = worldRank == rank ? local.size() : 0;
        ASSERT(MPI_Bcast(&length, 1, MPI_UNSIGNED_LONG_LONG, rank, MPI_COMM_WORLD) == MPI_SUCCESS);
        for (unsigned long long offset = 0; offset < length; offset += chunk.size()) {
            const int count = static_cast<int>(std::min<unsigned long long>(chunk.size(), length - offset));
            if (worldRank == rank) std::copy_n(local.data() + offset, count, chunk.data());
            ASSERT(MPI_Bcast(chunk.data(), count, MPI_CHAR, rank, MPI_COMM_WORLD) == MPI_SUCCESS);
            if (worldRank == 0) result.append(chunk.data(), count);
        }
    }
    return result;
}
}  // namespace

void MultinodeDeviceToDeviceLatencyCE::runConcurrentPairs(unsigned long long size, unsigned long long loopCount,
                                                          PeerValueMatrix<double> &latencyValues) {
    const auto phases = planAndValidatePairPhases(generateTestPairs(worldSize, gSettings.targetNumPairs), false);
    if (phases.empty()) return;

    // Pre-allocate before constructing collective phase buffers so a rank-local
    // allocation failure cannot trigger a destructor barrier out of order.
    std::vector<Export> allExports(static_cast<size_t>(worldSize));
    std::vector<double> allLatencies(static_cast<size_t>(worldSize), 0.0);
    HGGC_ASSERT(hggcSetDevice(localDevice));
    MemLatencyCEOperation latencyOp(loopCount, multinodeStreamSync);

    for (size_t phaseIndex = 0; phaseIndex < phases.size(); ++phaseIndex) {
        const auto &phase = phases[phaseIndex];
        int myOwnedPairIdx = -1;
        int myExecutedPairIdx = -1;
        std::set<int> usedRanks;
        for (size_t i = 0; i < phase.size(); ++i) {
            const int srcRank = phase[i].first;
            const int peerRank = phase[i].second;
            ASSERT(srcRank != peerRank);
            ASSERT(usedRanks.insert(srcRank).second);
            ASSERT(usedRanks.insert(peerRank).second);
            if (peerRank == worldRank) myOwnedPairIdx = static_cast<int>(i);
            if (srcRank == worldRank) myExecutedPairIdx = static_cast<int>(i);
        }
        ASSERT(myOwnedPairIdx < 0 || myExecutedPairIdx < 0);

        const int myOwnerRank = myOwnedPairIdx >= 0 ? phase[myOwnedPairIdx].second
                                                    : (myExecutedPairIdx >= 0 ? phase[myExecutedPairIdx].second : -1);
        const int myExecutorRank = myOwnedPairIdx >= 0 ? phase[myOwnedPairIdx].first
                                                       : (myExecutedPairIdx >= 0 ? phase[myExecutedPairIdx].first : -1);

        std::string phaseError;
        {
            LatencyPhaseBuffer dstPhaseBuffer(size, myOwnerRank, myExecutorRank, allExports);

            if (gSettings.verbose && worldRank == 0) {
                std::ostringstream description;
                description << "Phase " << (phaseIndex + 1) << "/" << phases.size() << " " << key
                            << ": " << phase.size() << " pairs (payload=" << size << " B, repeat=" << loopCount
                            << ", samples=" << gSettings.averageLoopCount << ")\n";
                for (size_t i = 0; i < phase.size(); ++i) {
                    const int srcRank = phase[i].first;
                    const int peerRank = phase[i].second;
                    description << "  Pair " << i << ": " << srcRank << " -> " << peerRank
                                << ", executor=" << srcRank << ", src=" << ppuHostByRank[srcRank] << "/"
                                << ppuBDFByRank[srcRank] << ", dst=" << ppuHostByRank[peerRank] << "/"
                                << ppuBDFByRank[peerRank] << '\n';
                }
                output->recordPhaseDiagnostics(description.str());
            }

            // Align all ranks immediately before concurrent CE latency launches.
            ASSERT(MPI_Barrier(MPI_COMM_WORLD) == MPI_SUCCESS);

            double localLatencyNs = 0.0;
            std::string localError;
            if (myExecutedPairIdx >= 0) {
                MultinodeDeviceBufferLocal srcBuffer(size, worldRank);
                CeLatencyResult result = latencyOp.doLatencyCE(srcBuffer, dstPhaseBuffer.buffer());
                localLatencyNs = result.latencyNs;
                localError = std::move(result.error);
            }
            int failed = localError.empty() ? 0 : 1;
            ASSERT(MPI_Allreduce(MPI_IN_PLACE, &failed, 1, MPI_INT, MPI_MAX, MPI_COMM_WORLD) == MPI_SUCCESS);
            if (failed) {
                phaseError = gatherLatencyRankMessages(localError);
                if (phaseError.empty()) {
                    phaseError = "Multinode CE latency verification failed";
                }
            } else {
                ASSERT(MPI_Allgather(&localLatencyNs, 1, MPI_DOUBLE,
                                     allLatencies.data(), 1, MPI_DOUBLE, MPI_COMM_WORLD) == MPI_SUCCESS);
                for (const auto &[srcRank, peerRank] : phase) {
                    latencyValues.value(srcRank, peerRank) = allLatencies[srcRank];
                }
            }
        }
        // Throw only after LatencyPhaseBuffer completes its collective teardown barrier cleanly.
        if (!phaseError.empty()) {
            throw CoordinatedPairError(phaseError);
        }

        if (gSettings.verbose && worldRank == 0) {
            std::ostringstream results;
            for (const auto &[srcRank, peerRank] : phase) {
                results << "  Pair " << srcRank << " -> " << peerRank << ": "
                        << std::fixed << std::setprecision(2) << allLatencies[srcRank]
                        << " ns (phase " << (phaseIndex + 1) << ", executor " << srcRank << ")\n";
            }
            output->recordPhaseDiagnostics(results.str());
        }
    }
}

#endif  // MULTINODE
