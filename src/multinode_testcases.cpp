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

#include "testcase.h"
#include "memcpy.h"
#include "output.h"
#ifdef MULTINODE
#include <cstdlib>
#include <mpi.h>
#include "multinode_memcpy.h"
#include "multinode_pairs/pair_sample.h"

namespace {
int getMultinodeReadCeSplitCount() {
    if (!isReadCeSplitEnabled(true)) return 1;

    const int remoteType = static_cast<int>(detectIcnRemoteType(localDevice));
    std::vector<int> remoteTypes(worldRank == 0 ? worldSize : 0);
    ASSERT(MPI_Gather(&remoteType, 1, MPI_INT, remoteTypes.data(), 1, MPI_INT, 0, MPI_COMM_WORLD) == MPI_SUCCESS);

    int splitCount = 1;
    if (worldRank == 0) {
        std::vector<int> ranks(worldSize);
        for (int rank = 0; rank < worldSize; ++rank) ranks[rank] = rank;
        splitCount = getReadCeSplitCount(true, remoteTypes, ranks, "ranks");
    }
    ASSERT(MPI_Bcast(&splitCount, 1, MPI_INT, 0, MPI_COMM_WORLD) == MPI_SUCCESS);
    return splitCount;
}
}  // namespace

FilterResult Testcase::filterFabricHandle() {
    HGmemAllocationProp prop = {};
    prop.type = HG_MEM_ALLOCATION_TYPE_PINNED;
    prop.location.type = HG_MEM_LOCATION_TYPE_DEVICE;
    prop.location.id = localDevice;
    prop.requestedHandleTypes = HG_MEM_HANDLE_TYPE_FABRIC;
    size_t granularity = 0;
    const HGresult status = hgMemGetAllocationGranularity(&granularity, &prop, HG_MEM_ALLOC_GRANULARITY_RECOMMENDED);
    if (status != HGGC_ERROR_INVALID_VALUE && status != HGGC_ERROR_NOT_SUPPORTED) HG_ASSERT(status);
    int supported = status == HGGC_SUCCESS;
    ASSERT(MPI_Allreduce(MPI_IN_PLACE, &supported, 1, MPI_INT, MPI_MIN, MPI_COMM_WORLD) == MPI_SUCCESS);
    return supported ? FilterResult::pass() : FilterResult::waive("requires fabric memory handle support on every MPI rank");
}

FilterResult Testcase::filterDevicePairFabric() {
    if (gSettings.targetNumPairs == 0) return FilterResult::pass();
    auto fabric = filterFabricHandle();
    if (!fabric || !gSettings.isConcurrentPairSchedule()) return fabric;

    HGdevice device;
    int canMapHost = 0;
    HG_ASSERT(hgDeviceGet(&device, localDevice));
    HG_ASSERT(hgDeviceGetAttribute(&canMapHost, HG_DEVICE_ATTRIBUTE_CAN_MAP_HOST_MEMORY, device));
    ASSERT(MPI_Allreduce(MPI_IN_PLACE, &canMapHost, 1, MPI_INT, MPI_MIN, MPI_COMM_WORLD) == MPI_SUCCESS);
    return canMapHost ? FilterResult::pass() : FilterResult::waive("requires mapped host memory on every MPI rank");
}

// ============================================================================
// MultinodeDeviceToDeviceTransfer
// ============================================================================
MultinodeDeviceToDeviceTransfer::MultinodeDeviceToDeviceTransfer(CopyInitiator initiator, AccessType accessType)
    : Testcase(generateKey(initiator, accessType), generateDesc(initiator, accessType))
    , initiator_(initiator)
    , accessType_(accessType) {}

FilterResult MultinodeDeviceToDeviceTransfer::filter() {
    auto r = Testcase::filterHasMultiplePPUsMultinode();
    if (!r) return r;
    if (supportedPairSchedule() == PairScheduleMode::Sequential) {
        return Testcase::filterSupportsTMA();
    }
    return filterDevicePairFabric();
}

ContextPreference MultinodeDeviceToDeviceTransfer::getContextPreference() const {
    return (accessType_ == AccessType::Read) ? PREFER_DST_CONTEXT : PREFER_SRC_CONTEXT;
}

void MultinodeDeviceToDeviceTransfer::run(unsigned long long size, unsigned long long loopCount) {
    const int readCeSplitCount = (initiator_ == CopyInitiator::CE && accessType_ == AccessType::Read)
        ? getMultinodeReadCeSplitCount() : 1;
    const auto splitSizes = (initiator_ == CopyInitiator::CE && accessType_ == AccessType::Read)
        ? splitReadSize(size, readCeSplitCount)
        : std::vector<unsigned long long>{size};
    if (splitSizes.empty()) return;

    PeerValueMatrix<double> bandwidthValues(worldSize, worldSize, key);
    const bool isRead = accessType_ == AccessType::Read;
    if (supportedPairSchedule() == PairScheduleMode::Sequential) {
        MemcpyOperation op(loopCount, createMemcpyInitiator(), new NodeHelperMulti(), getContextPreference());
        for (const auto &pair : generateTestPairs(worldSize, gSettings.targetNumPairs)) {
            MultinodeDeviceBufferUnicast row(size, pair.first), col(size, pair.second);
            bandwidthValues.value(pair.first, pair.second) = isRead ? op.doMemcpy(col, row) : op.doMemcpy(row, col);
        }
        recordStability(bandwidthValues, op);
    } else if (gSettings.isConcurrentPairSchedule()) {
        runConcurrentPairs(splitSizes, loopCount, isRead, bandwidthValues);
    } else if (gSettings.targetNumPairs != 0) {
        runSequentialPairs(splitSizes, loopCount, isRead, bandwidthValues);
    }
    bandwidthValues.dataFlow = isRead ? "column -> row" : "row -> column";
    std::string label = buildOutputLabel();
    output->addTestcaseResults(bandwidthValues, label);
    output->displayUtilizationRatioMatrix(bandwidthValues, true, label.substr(0, label.find(" bandwidth (GB/s)")),
                                          ReadCeUtilizationPlan{static_cast<int>(splitSizes.size()), false});
}

MemcpyInitiator* MultinodeDeviceToDeviceTransfer::createMemcpyInitiator() const {
    switch (initiator_) {
        case CopyInitiator::CE:  return new MemcpyInitiatorCE();
        case CopyInitiator::SM:  return new MemcpyInitiatorSM(selectSmPeerCopyUnroll(ppuType));
        case CopyInitiator::TMA: return new MemcpyInitiatorTMA();
    }
    return nullptr;
}

std::string MultinodeDeviceToDeviceTransfer::generateKey(CopyInitiator initiator, AccessType accessType) {
    std::string result = "multinode_device_to_device_memcpy_";
    result += (accessType == AccessType::Read) ? "read_" : "write_";
    switch (initiator) {
        case CopyInitiator::CE:  result += "ce"; break;
        case CopyInitiator::SM:  result += "sm"; break;
        case CopyInitiator::TMA: result += "tma"; break;
    }
    return result;
}

std::string MultinodeDeviceToDeviceTransfer::generateDesc(CopyInitiator initiator, AccessType accessType) {
    std::string result = "\tMeasures bandwidth of ";
    switch (initiator) {
        case CopyInitiator::CE:  result += "hgMemcpyAsync"; break;
        case CopyInitiator::SM:  result += "a copy kernel"; break;
        case CopyInitiator::TMA: result += "Tensor Memory Accelerator"; break;
    }
    result += " between each pair of accessible peers.\n\t";
    if (accessType == AccessType::Read) {
        result += "Read tests launch a copy from the peer device to the target using the target's context.";
    } else {
        result += "Write tests launch a copy from the target device to the peer using the target's context.";
    }
    return result;
}

std::string MultinodeDeviceToDeviceTransfer::buildOutputLabel() const {
    std::string initiatorName;
    switch (initiator_) {
        case CopyInitiator::CE:  initiatorName = "CE"; break;
        case CopyInitiator::SM:  initiatorName = "SM"; break;
        case CopyInitiator::TMA: initiatorName = "TMA"; break;
    }
    std::string arrow = (accessType_ == AccessType::Read) ? "->" : "<-";
    return "memcpy " + initiatorName + " PPU(row) " + arrow + " PPU(column) bandwidth (GB/s)";
}

// ============================================================================
// MultinodeDeviceToDeviceBidirTransfer
// ============================================================================

MultinodeDeviceToDeviceBidirTransfer::MultinodeDeviceToDeviceBidirTransfer(CopyInitiator initiator, AccessType accessType)
    : Testcase(generateKey(initiator, accessType), generateDesc(initiator, accessType))
    , initiator_(initiator)
    , accessType_(accessType) {}

FilterResult MultinodeDeviceToDeviceBidirTransfer::filter() {
    auto r = Testcase::filterHasMultiplePPUsMultinode();
    if (!r) return r;
    if (supportedPairSchedule() == PairScheduleMode::Sequential) {
        return Testcase::filterSupportsTMA();
    }
    return filterDevicePairFabric();
}

ContextPreference MultinodeDeviceToDeviceBidirTransfer::getContextPreference() const {
    return (accessType_ == AccessType::Read) ? PREFER_DST_CONTEXT : PREFER_SRC_CONTEXT;
}

void MultinodeDeviceToDeviceBidirTransfer::run(unsigned long long size, unsigned long long loopCount) {
    const int readCeSplitCount = (initiator_ == CopyInitiator::CE && accessType_ == AccessType::Read)
        ? getMultinodeReadCeSplitCount() : 1;
    const auto splitSizes = (initiator_ == CopyInitiator::CE && accessType_ == AccessType::Read)
        ? splitReadSize(size, readCeSplitCount)
        : std::vector<unsigned long long>{size};
    if (splitSizes.empty()) return;

    const bool isRead = accessType_ == AccessType::Read;
    std::string suffix = isRead ? "read" : "write";
    PeerValueMatrix<double> rowExecutorMatrix(worldSize, worldSize, key + "_" + suffix + "1");
    PeerValueMatrix<double> columnExecutorMatrix(worldSize, worldSize, key + "_" + suffix + "2");
    PeerValueMatrix<double> totalBandwidthMatrix(worldSize, worldSize, key + "_total");
    if (supportedPairSchedule() == PairScheduleMode::Sequential) {
        MemcpyOperation op(loopCount, createMemcpyInitiator(), new NodeHelperMulti(),
                           getContextPreference(), MemcpyOperation::VECTOR_BW);
        auto pairs = generateTestPairs(worldSize, gSettings.targetNumPairs);
        cachedPairLoop(pairs, rowExecutorMatrix, columnExecutorMatrix, totalBandwidthMatrix,
            [&](int row, int col) {
                MultinodeDeviceBufferUnicast row1(size, row), row2(size, row);
                MultinodeDeviceBufferUnicast col1(size, col), col2(size, col);
                if (isRead) return op.doMemcpyVector({&col1, &row2}, {&row1, &col2});
                return op.doMemcpyVector({&row1, &col2}, {&col1, &row2});
            });
        recordStability(totalBandwidthMatrix, op);
    } else if (gSettings.isConcurrentPairSchedule()) {
        runConcurrentPairs(splitSizes, loopCount, isRead, rowExecutorMatrix, columnExecutorMatrix, totalBandwidthMatrix);
    } else if (gSettings.targetNumPairs != 0) {
        runSequentialPairs(splitSizes, loopCount, isRead, rowExecutorMatrix, columnExecutorMatrix, totalBandwidthMatrix);
    }

    rowExecutorMatrix.dataFlow = isRead ? "column -> row" : "row -> column";
    columnExecutorMatrix.dataFlow = isRead ? "row -> column" : "column -> row";
    totalBandwidthMatrix.dataFlow = "row -> column + column -> row";
    std::string suffix1 = (accessType_ == AccessType::Read) ? "Read1" : "Write1";
    std::string suffix2 = (accessType_ == AccessType::Read) ? "Read2" : "Write2";
    output->addTestcaseResults(rowExecutorMatrix, buildOutputLabel(suffix1));
    output->addTestcaseResults(columnExecutorMatrix, buildOutputLabel(suffix2));
    std::string totalLabel = buildOutputLabel("Total");
    output->addTestcaseResults(totalBandwidthMatrix, totalLabel);
    output->displayUtilizationRatioMatrix(totalBandwidthMatrix, true, totalLabel.substr(0, totalLabel.find(" bandwidth (GB/s)")),
                                          ReadCeUtilizationPlan{static_cast<int>(splitSizes.size()), false});
}

MemcpyInitiator* MultinodeDeviceToDeviceBidirTransfer::createMemcpyInitiator() const {
    switch (initiator_) {
        case CopyInitiator::CE:  return new MemcpyInitiatorCE();
        case CopyInitiator::SM:  return new MemcpyInitiatorSM(selectSmPeerCopyUnroll(ppuType));
        case CopyInitiator::TMA: return new MemcpyInitiatorTMA();
    }
    return nullptr;
}

std::string MultinodeDeviceToDeviceBidirTransfer::generateKey(CopyInitiator initiator, AccessType accessType) {
    std::string result = "multinode_device_to_device_bidirectional_memcpy_";
    result += (accessType == AccessType::Read) ? "read_" : "write_";
    switch (initiator) {
        case CopyInitiator::CE:  result += "ce"; break;
        case CopyInitiator::SM:  result += "sm"; break;
        case CopyInitiator::TMA: result += "tma"; break;
    }
    return result;
}

std::string MultinodeDeviceToDeviceBidirTransfer::generateDesc(CopyInitiator initiator, AccessType accessType) {
    std::string result;
    if (initiator == CopyInitiator::CE) {
        result = "\tMeasures bandwidth of hgMemcpyAsync between each pair of accessible peers.\n"
                 "\tCopies run in both directions concurrently; each direction's bandwidth and their sum are reported.\n\t";
    } else if (initiator == CopyInitiator::SM) {
        result = "\tMeasures bandwidth of a copy kernel between each pair of accessible peers. Copies are run\n"
                 "\tin both directions between each pair, and the sum is reported.\n\t";
    } else if (initiator == CopyInitiator::TMA) {
        result = "\tMeasures bandwidth of TMA bidirectional copies between each pair of accessible peers.\n\t";
    }
    result += (accessType == AccessType::Read)
        ? "Read tests launch a copy from the peer device to the target using the target's context."
        : "Write tests launch a copy from the target device to the peer using the target's context.";
    return result;
}

std::string MultinodeDeviceToDeviceBidirTransfer::buildOutputLabel(const std::string& suffix) const {
    std::string initiatorName;
    switch (initiator_) {
        case CopyInitiator::CE:  initiatorName = "CE"; break;
        case CopyInitiator::SM:  initiatorName = "SM"; break;
        case CopyInitiator::TMA: initiatorName = "TMA"; break;
    }
    return "memcpy " + initiatorName + " PPU(row) <-> PPU(column) " + suffix + " bandwidth (GB/s)";
}

void MultinodeAllToOneWriteSM::run(unsigned long long size, unsigned long long loopCount) {
    PeerValueMatrix<double> bandwidthValues(1, worldSize, key);
    MemcpyOperation memcpyInstance(loopCount, new MemcpyInitiatorSM(), new NodeHelperMulti(), PREFER_SRC_CONTEXT, MemcpyOperation::SUM_BW);

    for (int dstDeviceId = 0; dstDeviceId < worldSize; dstDeviceId++) {
        std::vector<const MemcpyBuffer*> srcNodes;
        std::vector<const MemcpyBuffer*> dstNodes;

        for (int srcDeviceId = 0; srcDeviceId < worldSize; srcDeviceId++) {
            if (dstDeviceId == srcDeviceId) {
                continue;
            }

            srcNodes.push_back(new MultinodeDeviceBufferLocal(size, srcDeviceId));
            dstNodes.push_back(new MultinodeDeviceBufferUnicast(size, dstDeviceId));
        }

        bandwidthValues.value(0, dstDeviceId) = memcpyInstance.doMemcpy(srcNodes, dstNodes);

        for (auto node : dstNodes) {
            delete node;
        }
        for (auto node : srcNodes) {
            delete node;
        }
    }

    recordStability(bandwidthValues, memcpyInstance);
    output->addTestcaseResults(bandwidthValues, "memcpy SM All PPUs -> PPU(column) total bandwidth (GB/s)");
}

void MultinodeAllFromOneReadSM::run(unsigned long long size, unsigned long long loopCount) {
    PeerValueMatrix<double> bandwidthValues(1, worldSize, key);
    MemcpyOperation memcpyInstance(loopCount, new MemcpyInitiatorSM(), new NodeHelperMulti(), PREFER_DST_CONTEXT, MemcpyOperation::SUM_BW);

    for (int srcDeviceId = 0; srcDeviceId < worldSize; srcDeviceId++) {
        std::vector<const MemcpyBuffer*> srcNodes;
        std::vector<const MemcpyBuffer*> dstNodes;

        for (int dstDeviceId = 0; dstDeviceId < worldSize; dstDeviceId++) {
            if (dstDeviceId == srcDeviceId) {
                continue;
            }

            srcNodes.push_back(new MultinodeDeviceBufferUnicast(size, srcDeviceId));
            dstNodes.push_back(new MultinodeDeviceBufferLocal(size, dstDeviceId));
        }

        bandwidthValues.value(0, srcDeviceId) = memcpyInstance.doMemcpy(srcNodes, dstNodes);

        for (auto node : dstNodes) {
            delete node;
        }
        for (auto node : srcNodes) {
            delete node;
        }
    }

    recordStability(bandwidthValues, memcpyInstance);
    output->addTestcaseResults(bandwidthValues, "memcpy SM All PPUs <- PPU(column) total bandwidth (GB/s)");
}

// ============================================================================
// MultinodeDeviceToDeviceLatencySM
// ============================================================================

FilterResult MultinodeDeviceToDeviceLatencySM::filter() {
    auto r = Testcase::filterHasMultiplePPUsMultinode();
    if (!r) return r;
    if (gSettings.targetNumPairs == 0) return FilterResult::pass();
    return Testcase::filterFabricHandle();
}

void MultinodeDeviceToDeviceLatencySM::run(unsigned long long size, unsigned long long loopCount) {
    PeerValueMatrix<double> latencyValues(worldSize, worldSize, key, gSettings.perfFormatter, LATENCY);
    if (gSettings.isConcurrentPairSchedule()) {
        runConcurrentPairs(size, latencyValues);
        latencyValues.dataFlow = "column -> row";
        output->addTestcaseResults(latencyValues, "Device to Device Latency SM PPU(row) <-> PPU(column) (ns)");
        return;
    }

    const auto pairs = generateTestPairs(worldSize, gSettings.targetNumPairs);

    if (!pairs.empty()) {
        // Allocate before constructing collective peer buffers so a rank-local
        // allocation failure cannot trigger peerBuffer's destructor barrier out of order.
        std::vector<unsigned long long> mappedAddrs(static_cast<size_t>(worldSize), 0);
        MemPtrChaseOperation ptrChaseOp(latencyMemAccessCnt, localDevice);
        for (const auto &pair : pairs) {
            const int srcRank = pair.first;
            const int peerRank = pair.second;
            MultinodeDeviceBufferUnicast peerBuffer(size, peerRank);

            // Fabric allocations are mapped independently per process, so gather every
            // rank's mapped virtual address for this peer buffer.
            unsigned long long localBufferAddr = static_cast<unsigned long long>(peerBuffer.getBuffer());
            ASSERT(MPI_Allgather(&localBufferAddr, 1, MPI_UNSIGNED_LONG_LONG,
                                 mappedAddrs.data(), 1, MPI_UNSIGNED_LONG_LONG, MPI_COMM_WORLD) == MPI_SUCCESS);
            const unsigned long long executorBaseAddr = mappedAddrs[srcRank];
            ASSERT(executorBaseAddr != 0);

            if (worldRank == peerRank) {
                HG_ASSERT(hgCtxSetCurrent(peerBuffer.getPrimaryCtx()));
                HG_ASSERT(initPtrChasingBuffer(HG_STREAM_PER_THREAD,
                                               peerBuffer.getBuffer(),
                                               static_cast<HGdeviceptr>(executorBaseAddr),
                                               size,
                                               strideLen));
                HG_ASSERT(multinodeStreamSync(HG_STREAM_PER_THREAD));
            }
            ASSERT(MPI_Barrier(MPI_COMM_WORLD) == MPI_SUCCESS);

            double latencyNs = 0.0;
            if (worldRank == srcRank) {
                latencyNs = ptrChaseOp.doPtrChase(localDevice, peerBuffer, launchPtrChasingKernelSM, multinodeStreamSync);
            }
            ASSERT(MPI_Bcast(&latencyNs, 1, MPI_DOUBLE, srcRank, MPI_COMM_WORLD) == MPI_SUCCESS);
            latencyValues.value(srcRank, peerRank) = latencyNs;
        }
    }

    latencyValues.dataFlow = "column -> row";
    output->addTestcaseResults(latencyValues, "Device to Device Latency SM PPU(row) <-> PPU(column) (ns)");
}

// ============================================================================
// MultinodeDeviceToDeviceLatencyCE
// ============================================================================

FilterResult MultinodeDeviceToDeviceLatencyCE::filter() {
    auto r = Testcase::filterHasMultiplePPUsMultinode();
    if (!r) return r;
    if (gSettings.targetNumPairs == 0) return FilterResult::pass();
    return Testcase::filterFabricHandle();
}

void MultinodeDeviceToDeviceLatencyCE::run(unsigned long long size, unsigned long long loopCount) {
    PeerValueMatrix<double> latencyValues(worldSize, worldSize, key, gSettings.perfFormatter, LATENCY);
    if (gSettings.isConcurrentPairSchedule()) {
        runConcurrentPairs(size, loopCount, latencyValues);
        latencyValues.dataFlow = "row -> column";
        output->addTestcaseResults(latencyValues, "Device to Device Latency CE PPU(row) -> PPU(column) (ns)");
        return;
    }

    const auto pairs = generateTestPairs(worldSize, gSettings.targetNumPairs);
    if (worldRank == 0) {
        VERBOSE << "\tConfig: payload=" << size << " B, repeat=" << loopCount
                << ", samples=" << gSettings.averageLoopCount << "\n";
    }

    if (!pairs.empty()) {
        HGGC_ASSERT(hggcSetDevice(localDevice));
        MemLatencyCEOperation latencyOp(loopCount, multinodeStreamSync);
        for (const auto &pair : pairs) {
            const int srcRank = pair.first;
            const int peerRank = pair.second;
            std::string pairError;
            double latencyNs = 0.0;
            {
                MultinodeDeviceBufferUnicast dstBuffer(size, peerRank);
                CeLatencyResult result;
                if (worldRank == srcRank) {
                    MultinodeDeviceBufferLocal srcBuffer(size, srcRank);
                    result = latencyOp.doLatencyCE(srcBuffer, dstBuffer);
                    latencyNs = result.latencyNs;
                }
                int failed = (worldRank == srcRank && !result.ok()) ? 1 : 0;
                ASSERT(MPI_Bcast(&failed, 1, MPI_INT, srcRank, MPI_COMM_WORLD) == MPI_SUCCESS);
                if (failed) {
                    unsigned long long len = (worldRank == srcRank) ? result.error.size() : 0;
                    ASSERT(MPI_Bcast(&len, 1, MPI_UNSIGNED_LONG_LONG, srcRank, MPI_COMM_WORLD) == MPI_SUCCESS);
                    pairError.resize(static_cast<size_t>(len));
                    if (len > 0) {
                        if (worldRank == srcRank) {
                            pairError = result.error;
                        }
                        ASSERT(MPI_Bcast(pairError.data(), static_cast<int>(len), MPI_CHAR, srcRank, MPI_COMM_WORLD) == MPI_SUCCESS);
                    }
                } else {
                    ASSERT(MPI_Bcast(&latencyNs, 1, MPI_DOUBLE, srcRank, MPI_COMM_WORLD) == MPI_SUCCESS);
                }
            }
            // Throw only after dstBuffer finishes collective teardown cleanly on every rank.
            if (!pairError.empty()) {
                throw CoordinatedPairError(pairError);
            }
            latencyValues.value(srcRank, peerRank) = latencyNs;
            if (worldRank == 0) {
                VERBOSE << "\tPair " << srcRank << " -> " << peerRank << ": "
                        << std::fixed << std::setprecision(2) << latencyNs << " ns\n";
            }
        }
    }

    latencyValues.dataFlow = "row -> column";
    output->addTestcaseResults(latencyValues, "Device to Device Latency CE PPU(row) -> PPU(column) (ns)");
}

void MultinodeBroadcastOneToAllSM::run(unsigned long long size, unsigned long long loopCount) {
    PeerValueMatrix<double> bandwidthValues(1, worldSize, key);
    MemcpyOperation memcpyInstance(loopCount, new MemcpyInitiatorMulticastWrite(), new NodeHelperMulti(), PREFER_DST_CONTEXT, MemcpyOperation::SUM_BW);

    for (int dstDeviceId = 0; dstDeviceId < worldSize; dstDeviceId++) {
        std::vector<const MemcpyBuffer*> srcNodes;
        std::vector<const MemcpyBuffer*> dstNodes;

        srcNodes.push_back(new MultinodeDeviceBufferLocal(size, dstDeviceId));
        dstNodes.push_back(new MultinodeDeviceBufferMulticast(size, dstDeviceId));

        bandwidthValues.value(0, dstDeviceId) = memcpyInstance.doMemcpy(srcNodes, dstNodes);

        for (auto node : dstNodes) {
            delete node;
        }
        for (auto node : srcNodes) {
            delete node;
        }
    }

    recordStability(bandwidthValues, memcpyInstance);
    output->addTestcaseResults(bandwidthValues, "multicast SM PPU(column) -> All PPUs total bandwidth (GB/s)");
}

void MultinodeBroadcastAllToAllSM::run(unsigned long long size, unsigned long long loopCount) {
    PeerValueMatrix<double> bandwidthValues(1, 1, key);
    MemcpyOperation memcpyInstance(loopCount, new MemcpyInitiatorMulticastWrite(), new NodeHelperMulti(), PREFER_DST_CONTEXT, MemcpyOperation::SUM_BW);
    std::vector<const MemcpyBuffer*> srcNodes;
    std::vector<const MemcpyBuffer*> dstNodes;

    for (int dstDeviceId = 0; dstDeviceId < worldSize; dstDeviceId++) {
        srcNodes.push_back(new MultinodeDeviceBufferLocal(size, dstDeviceId));
        dstNodes.push_back(new MultinodeDeviceBufferMulticast(size, dstDeviceId));
    }

    bandwidthValues.value(0, 0) = memcpyInstance.doMemcpy(srcNodes, dstNodes);

    for (auto node : dstNodes) {
        delete node;
    }
    for (auto node : srcNodes) {
        delete node;
    }

    recordStability(bandwidthValues, memcpyInstance);
    output->addTestcaseResults(bandwidthValues, "multicast SM All -> All PPUs total bandwidth (GB/s)");
}

void MultinodeBisectWriteCE::run(unsigned long long size, unsigned long long loopCount) {
    PeerValueMatrix<double> bandwidthValues(worldSize, 1, key);
    MemcpyOperation memcpyInstance(loopCount, new MemcpyInitiatorCE(), new NodeHelperMulti(), PREFER_SRC_CONTEXT, MemcpyOperation::VECTOR_BW);
    std::vector<std::string> rowLabels;
    std::vector<const MemcpyBuffer*> srcNodes, dstNodes;

    for (int i = 0; i < worldSize; i++) {
        int peer = (i + worldSize / 2) % worldSize;
        srcNodes.push_back(new MultinodeDeviceBufferUnicast(size, i));
        dstNodes.push_back(new MultinodeDeviceBufferUnicast(size, peer));

        std::stringstream s;
        s << getPaddedProcessId(i) << "->" << getPaddedProcessId(peer);
        rowLabels.push_back(s.str());
    }

    auto results = memcpyInstance.doMemcpyVector(dstNodes, srcNodes);

    for (int i = 0; i < results.size(); i++) {
        bandwidthValues.value(i, 0) = results[i];
    }
    bandwidthValues.setRowLabels(rowLabels);

    for (auto node : dstNodes) {
        delete node;
    }
    for (auto node : srcNodes) {
        delete node;
    }

    recordStability(bandwidthValues, memcpyInstance);
    output->addTestcaseResults(bandwidthValues, "Bisect benchmarking, simultaneous write CE BW");
}

// ============================================================================
// MultinodeMulticastFabricPut
// ============================================================================

MultinodeMulticastFabricPut::MultinodeMulticastFabricPut(CopyInitiator initiator)
    : Testcase(
        std::string("multinode_multicast_fabric_put_") + (initiator == CopyInitiator::TMA ? "tma" : "sm"),
        initiator == CopyInitiator::TMA
            ? "\tMeasures bandwidth of TMA multicast fabric write from each rank."
            : "\tMeasures bandwidth of SM multicast fabric write from each rank.")
    , initiator_(initiator) {}

FilterResult MultinodeMulticastFabricPut::filter() {
    auto r = Testcase::filterHasMultiplePPUsMultinode();
    if (!r) return r;
    if (initiator_ == CopyInitiator::TMA) {
        auto tma = filterSupportsTMA();
        if (!tma) return tma;
    }
    return Testcase::filterSupportsMulticast();
}

std::string MultinodeMulticastFabricPut::buildOutputLabel() const {
    return (initiator_ == CopyInitiator::TMA)
        ? "multicast fabric put TMA (GB/s)"
        : "multicast fabric put SM (GB/s)";
}

void MultinodeMulticastFabricPut::run(unsigned long long size, unsigned long long loopCount) {
    ASSERT(initiator_ != CopyInitiator::TMA && "TMA multicast fabric put is not implemented on PPU");
    PeerValueMatrix<double> bandwidthValues(1, 1, key);

    MemcpyOperation memcpyInstance(loopCount, new MemcpyInitiatorMulticastWrite(),
                                   new NodeHelperMulti(), PREFER_DST_CONTEXT, MemcpyOperation::SUM_BW);

    double sumBw = 0.0;
    for (int dstDeviceId = 0; dstDeviceId < worldSize; dstDeviceId++) {
        std::vector<const MemcpyBuffer*> srcNodes;
        std::vector<const MemcpyBuffer*> dstNodes;

        srcNodes.push_back(new MultinodeDeviceBufferLocal(size, dstDeviceId));
        dstNodes.push_back(new MultinodeDeviceBufferMulticast(size, dstDeviceId));

        sumBw += memcpyInstance.doMemcpy(srcNodes, dstNodes);

        for (auto node : dstNodes) delete node;
        for (auto node : srcNodes) delete node;
    }

    bandwidthValues.value(0, 0) = (worldSize > 0) ? (sumBw / worldSize) : 0.0;
    recordStability(bandwidthValues, memcpyInstance);
    output->addTestcaseResults(bandwidthValues, buildOutputLabel());
}

#endif
