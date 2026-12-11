/*
 * SPDX-FileCopyrightText: Copyright (c) 2022 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 * Modifications Copyright (c) 2025-2026 T-Head (Shanghai) Semiconductor Co., Ltd. All rights reserved.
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
#include <array>
#include <memory>
#include <mpi.h>
#include <set>

#include "multinode_memcpy.h"
#include "pair_schedule.h"
#include "pair_sample.h"
#include "output.h"
#include "testcase.h"

namespace {

// A descriptor exists on every rank. Only its owner and its copy executor map data.
class PairBuffer final : public MultinodeDeviceBuffer {
    std::optional<FabricAllocation> allocation;
 public:
    PairBuffer(size_t size, int owner, int executor, FabricAllocation::Export &slot);
    void mapExport(const FabricAllocation::Export &slot);
    HGdeviceptr getBuffer() const override;
};

PairBuffer::PairBuffer(size_t size, int owner, int executor, FabricAllocation::Export &slot)
    : MultinodeDeviceBuffer(size, owner) {
    if (worldRank != owner && worldRank != executor) return;
    HGGC_ASSERT(hggcSetDevice(localDevice));
    allocation.emplace();
    if (worldRank == owner) allocation->createExport(size, slot);
}

void PairBuffer::mapExport(const FabricAllocation::Export &slot) {
    if (!allocation) return;
    ASSERT(slot.bytes >= getBufferSize());
    allocation->mapExport(slot);
    buffer = allocation->getBuffer();
}

HGdeviceptr PairBuffer::getBuffer() const {
    ASSERT(buffer != nullptr);
    return MemcpyBuffer::getBuffer();
}

// Each owner exports at most two allocations. The same direction identifies the
// owner slot on every rank. All ranks exchange the slots once per batch.
class PairBuffers {
    using Export = FabricAllocation::Export;
    PairNodeHelper &helper;
    std::vector<std::unique_ptr<PairBuffer>> buffers;
 public:
    std::vector<const MemcpyBuffer*> sources, destinations;
    PairBuffers(PairNodeHelper &helper, size_t size, const std::vector<std::pair<int, int>> &pairs, bool read, bool bidirectional)
        : helper(helper) {
        const int directions = bidirectional ? 2 : 1;
        std::array<Export, 2> local{};
        std::vector<Export> all(static_cast<size_t>(worldSize) * directions);
        for (const auto &pair : pairs) {
            for (int slot = 0; slot < directions; ++slot) {
                const int row = slot == 0 ? pair.first : pair.second;
                const int col = slot == 0 ? pair.second : pair.first;
                const int source = read ? col : row;
                const int destination = read ? row : col;
                const int executor = pairExecutor(source, destination, read ? PREFER_DST_CONTEXT : PREFER_SRC_CONTEXT);
                auto add = [&](int owner) {
                    buffers.emplace_back(std::make_unique<PairBuffer>(size, owner, executor, local[slot]));
                    return buffers.back().get();
                };
                sources.push_back(add(source));
                destinations.push_back(add(destination));
            }
        }
        const int bytes = directions * sizeof(Export);
        ASSERT(MPI_Allgather(local.data(), bytes, MPI_BYTE, all.data(), bytes, MPI_BYTE, MPI_COMM_WORLD) == MPI_SUCCESS);
        for (size_t i = 0; i < buffers.size(); ++i) {
            const size_t slot = (i / 2) % directions;
            buffers[i]->mapExport(all[static_cast<size_t>(buffers[i]->getMPIRank()) * directions + slot]);
        }
        ASSERT(MPI_Barrier(MPI_COMM_WORLD) == MPI_SUCCESS);
    }

    ~PairBuffers() {
        helper.abortOnLocalUnwind();
        ASSERT(MPI_Barrier(MPI_COMM_WORLD) == MPI_SUCCESS);
    }
};

// Only executors own timing samples. Report the worst CV across all ranks.
void recordConcurrentPairStability(PeerValueMatrix<double> &matrix, const MemcpyOperation &op) {
    double worst = op.worstCoefficientOfVariation();
    ASSERT(MPI_Allreduce(MPI_IN_PLACE, &worst, 1, MPI_DOUBLE, MPI_MAX, MPI_COMM_WORLD) == MPI_SUCCESS);
    if (worst >= 0.0) matrix.coefficientOfVariation = worst;
}

// All ranks must agree on phase membership and transport order.
PairPhases planConcurrentPairPhases(const std::vector<std::pair<int, int>> &pairs, bool unorderedPairs) {
    PairPhases phases = planPairPhases(pairs, worldSize, unorderedPairs,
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
        size_t largestPhase = 0;
        for (const auto &phase : phases) {
            pairCount += phase.size();
            largestPhase = std::max(largestPhase, phase.size());
        }
        std::ostringstream summary;
        summary << "Concurrent pair schedule: " << pairCount << (unorderedPairs ? " unordered" : " ordered")
                << " rank pairs in " << phases.size() << " phases, up to " << largestPhase << " pairs per phase\n";
        output->recordPhaseDiagnostics(summary.str());
    }
    return phases;
}

}  // namespace

// Each result belongs to the corresponding ordered pair in the phase.
void MultinodeDeviceToDeviceTransfer::runConcurrentPairs(unsigned long long size, unsigned long long loopCount, bool read,
                                                         PeerValueMatrix<double> &bandwidthValues) {
    std::unique_ptr<MemcpyInitiator> initiator(createMemcpyInitiator());
    const auto phases = planConcurrentPairPhases(generateTestPairs(worldSize, gSettings.targetNumPairs), false);
    if (phases.empty()) return;

    auto *phaseHelper = new PairNodeHelper(PairScheduleMode::Concurrent);
    MemcpyOperation memcpyInstance(loopCount, initiator.release(), phaseHelper, read ? PREFER_DST_CONTEXT : PREFER_SRC_CONTEXT,
                                   MemcpyOperation::VECTOR_BW);

    for (size_t phaseIndex = 0; phaseIndex < phases.size(); phaseIndex++) {
        const auto &phase = phases[phaseIndex];
        phaseHelper->beginPhase(phaseIndex + 1, phases.size());
        PairBuffers buffers(*phaseHelper, size, phase, read, false);
        auto results = memcpyInstance.doMemcpyVector(buffers.sources, buffers.destinations);
        for (size_t i = 0; i < phase.size(); i++) {
            bandwidthValues.value(phase[i].first, phase[i].second) = results[i];
        }
    }

    recordConcurrentPairStability(bandwidthValues, memcpyInstance);
}

// Pair-major results place the row executor first. Mirror cells reverse the two values.
void MultinodeDeviceToDeviceBidirTransfer::runConcurrentPairs(unsigned long long size, unsigned long long loopCount, bool read,
                                                              PeerValueMatrix<double> &bandwidthValues1, PeerValueMatrix<double> &bandwidthValues2,
                                                              PeerValueMatrix<double> &bandwidthValuesTotal) {
    std::unique_ptr<MemcpyInitiator> initiator(createMemcpyInitiator());
    const auto selectedPairs = generateTestPairs(worldSize, gSettings.targetNumPairs);
    const bool reuseReversePairs = gSettings.performanceCacheEnabled();
    const auto phases = planConcurrentPairPhases(selectedPairs, reuseReversePairs);
    if (phases.empty()) return;

    const std::set<std::pair<int, int>> selected(selectedPairs.begin(), selectedPairs.end());
    auto *phaseHelper = new PairNodeHelper(PairScheduleMode::Concurrent);
    MemcpyOperation memcpyInstance(loopCount, initiator.release(), phaseHelper, read ? PREFER_DST_CONTEXT : PREFER_SRC_CONTEXT,
                                   MemcpyOperation::VECTOR_BW);

    for (size_t phaseIndex = 0; phaseIndex < phases.size(); phaseIndex++) {
        const auto &phase = phases[phaseIndex];
        phaseHelper->beginPhase(phaseIndex + 1, phases.size());
        PairBuffers buffers(*phaseHelper, size, phase, read, true);
        auto results = memcpyInstance.doMemcpyVector(buffers.sources, buffers.destinations);
        for (size_t i = 0; i < phase.size(); i++) {
            const int srcDeviceId = phase[i].first;
            const int peerDeviceId = phase[i].second;
            const double srcExecuted = results[2 * i];
            const double peerExecuted = results[2 * i + 1];
            if (selected.count({srcDeviceId, peerDeviceId}) != 0) {
                bandwidthValues1.value(srcDeviceId, peerDeviceId) = srcExecuted;
                bandwidthValues2.value(srcDeviceId, peerDeviceId) = peerExecuted;
                bandwidthValuesTotal.value(srcDeviceId, peerDeviceId) = srcExecuted + peerExecuted;
            }
            if (reuseReversePairs && selected.count({peerDeviceId, srcDeviceId}) != 0) {
                bandwidthValues1.value(peerDeviceId, srcDeviceId) = peerExecuted;
                bandwidthValues2.value(peerDeviceId, srcDeviceId) = srcExecuted;
                bandwidthValuesTotal.value(peerDeviceId, srcDeviceId) = srcExecuted + peerExecuted;
            }
        }
    }

    recordConcurrentPairStability(bandwidthValuesTotal, memcpyInstance);
}

void MultinodeDeviceToDeviceTransfer::runSequentialPairs(unsigned long long size, unsigned long long loopCount, bool read,
                                                         PeerValueMatrix<double> &bandwidthValues) {
    auto *pairHelper = new PairNodeHelper(PairScheduleMode::Sequential);
    MemcpyOperation op(loopCount, createMemcpyInitiator(), pairHelper, getContextPreference());
    for (const auto &pair : generateTestPairs(worldSize, gSettings.targetNumPairs)) {
        PairBuffers buffers(*pairHelper, size, {pair}, read, false);
        bandwidthValues.value(pair.first, pair.second) = op.doMemcpy(buffers.sources, buffers.destinations);
    }
    recordStability(bandwidthValues, op);
}

void MultinodeDeviceToDeviceBidirTransfer::runSequentialPairs(unsigned long long size, unsigned long long loopCount, bool read,
                                                              PeerValueMatrix<double> &bandwidthValues1, PeerValueMatrix<double> &bandwidthValues2,
                                                              PeerValueMatrix<double> &bandwidthValuesTotal) {
    auto *pairHelper = new PairNodeHelper(PairScheduleMode::Sequential);
    MemcpyOperation op(loopCount, createMemcpyInitiator(), pairHelper,
                       getContextPreference(), MemcpyOperation::VECTOR_BW);
    auto pairs = generateTestPairs(worldSize, gSettings.targetNumPairs);
    cachedPairLoop(pairs, bandwidthValues1, bandwidthValues2, bandwidthValuesTotal,
        [&](int row, int col) {
            PairBuffers buffers(*pairHelper, size, {{row, col}}, read, true);
            return op.doMemcpyVector(buffers.sources, buffers.destinations);
        });
    recordStability(bandwidthValuesTotal, op);
}

#endif  // MULTINODE
