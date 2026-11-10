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
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <mpi.h>
#include <memory>
#include <set>
#include "multinode_memcpy.h"

struct ConcurrentPhaseGuard {
    ~ConcurrentPhaseGuard() {
        if (std::uncaught_exceptions() > 0 && !stopRemainingTestcases) {
            std::fprintf(stderr, "Unrecoverable concurrent phase exception on rank %d, testcase=%s\n",
                         worldRank, currentTestcaseName.c_str());
            MPI_Abort(MPI_COMM_WORLD, 1);
            std::exit(1);
        }
    }
};

static FilterResult filterConcurrentPairFabric() {
    if (!gSettings.isConcurrentPairSchedule() || gSettings.targetNumPairs == 0) {
        return FilterResult::pass();
    }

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
    if (!supported) return FilterResult::waive("requires fabric memory support on every MPI rank");

    HGdevice device;
    int canMapHost = 0;
    HG_ASSERT(hgDeviceGet(&device, localDevice));
    HG_ASSERT(hgDeviceGetAttribute(&canMapHost, HG_DEVICE_ATTRIBUTE_CAN_MAP_HOST_MEMORY, device));
    ASSERT(MPI_Allreduce(MPI_IN_PLACE, &canMapHost, 1, MPI_INT, MPI_MIN, MPI_COMM_WORLD) == MPI_SUCCESS);
    return canMapHost ? FilterResult::pass() : FilterResult::waive("requires mapped host memory on every MPI rank");
}

void Testcase::multinodeConcurrentPairHelper(unsigned long long size, unsigned long long loopCount, MemcpyInitiator *memcpyInitiator,
                                              bool isRead, PeerValueMatrix<double> &bandwidthValues) {
    std::unique_ptr<MemcpyInitiator> initiator(memcpyInitiator);
    const auto phases = planConcurrentPairPhases(generateTestPairs(worldSize, gSettings.targetNumPairs), false);
    if (phases.empty()) return;

    auto *phaseHelper = new NodeHelperMulti(true);
    MemcpyOperation memcpyInstance(loopCount, initiator.release(), phaseHelper, isRead ? PREFER_DST_CONTEXT : PREFER_SRC_CONTEXT,
                                   MemcpyOperation::VECTOR_BW);
    const bool copyFromPeer = isRead;

    for (size_t phaseIndex = 0; phaseIndex < phases.size(); phaseIndex++) {
        const auto &phase = phases[phaseIndex];
        std::vector<std::unique_ptr<MultinodeDeviceBufferUnicast>> buffers;
        std::vector<const MemcpyBuffer*> srcNodes;
        std::vector<const MemcpyBuffer*> dstNodes;
        // Abort before collective buffer destructors if a rank cannot finish the phase.
        ConcurrentPhaseGuard phaseGuard;
        phaseHelper->beginPhase(phaseIndex + 1, phases.size());
        buffers.reserve(2 * phase.size());
        srcNodes.reserve(phase.size());
        dstNodes.reserve(phase.size());
        for (const auto& pair : phase) {
            buffers.emplace_back(new MultinodeDeviceBufferUnicast(size, pair.first));
            const MemcpyBuffer *srcNode = buffers.back().get();
            buffers.emplace_back(new MultinodeDeviceBufferUnicast(size, pair.second));
            const MemcpyBuffer *peerNode = buffers.back().get();

            srcNodes.push_back(copyFromPeer ? peerNode : srcNode);
            dstNodes.push_back(copyFromPeer ? srcNode : peerNode);
        }

        auto results = memcpyInstance.doMemcpyVector(srcNodes, dstNodes);
        for (size_t i = 0; i < phase.size(); i++) {
            bandwidthValues.value(phase[i].first, phase[i].second) = results[i];
        }
    }

    recordStability(bandwidthValues, memcpyInstance);
}

void Testcase::multinodeConcurrentBidirPairHelper(unsigned long long size, unsigned long long loopCount, MemcpyInitiator *memcpyInitiator,
                                                   bool isRead, PeerValueMatrix<double> &bandwidthValues1,
                                                   PeerValueMatrix<double> &bandwidthValues2, PeerValueMatrix<double> &bandwidthValuesTotal) {
    std::unique_ptr<MemcpyInitiator> initiator(memcpyInitiator);
    const auto selectedPairs = generateTestPairs(worldSize, gSettings.targetNumPairs);
    const bool reuseReversePairs = gSettings.performanceCacheEnabled();
    const auto phases = planConcurrentPairPhases(selectedPairs, reuseReversePairs);
    if (phases.empty()) return;

    const std::set<std::pair<int, int>> selected(selectedPairs.begin(), selectedPairs.end());
    auto *phaseHelper = new NodeHelperMulti(true);
    MemcpyOperation memcpyInstance(loopCount, initiator.release(), phaseHelper, isRead ? PREFER_DST_CONTEXT : PREFER_SRC_CONTEXT,
                                   MemcpyOperation::VECTOR_BW);
    const bool copyFromPeer = isRead;

    for (size_t phaseIndex = 0; phaseIndex < phases.size(); phaseIndex++) {
        const auto &phase = phases[phaseIndex];
        std::vector<std::unique_ptr<MultinodeDeviceBufferUnicast>> buffers;
        std::vector<const MemcpyBuffer*> srcNodes;
        std::vector<const MemcpyBuffer*> dstNodes;
        // Abort before collective buffer destructors if a rank cannot finish the phase.
        ConcurrentPhaseGuard phaseGuard;
        phaseHelper->beginPhase(phaseIndex + 1, phases.size());
        buffers.reserve(4 * phase.size());
        srcNodes.reserve(2 * phase.size());
        dstNodes.reserve(2 * phase.size());
        for (const auto& pair : phase) {
            buffers.emplace_back(new MultinodeDeviceBufferUnicast(size, pair.first));
            const MemcpyBuffer *src1 = buffers.back().get();
            buffers.emplace_back(new MultinodeDeviceBufferUnicast(size, pair.first));
            const MemcpyBuffer *src2 = buffers.back().get();
            buffers.emplace_back(new MultinodeDeviceBufferUnicast(size, pair.second));
            const MemcpyBuffer *peer1 = buffers.back().get();
            buffers.emplace_back(new MultinodeDeviceBufferUnicast(size, pair.second));
            const MemcpyBuffer *peer2 = buffers.back().get();

            srcNodes.push_back(copyFromPeer ? peer1 : src1);
            dstNodes.push_back(copyFromPeer ? src1 : peer1);
            srcNodes.push_back(copyFromPeer ? src2 : peer2);
            dstNodes.push_back(copyFromPeer ? peer2 : src2);
        }

        auto results = memcpyInstance.doMemcpyVector(srcNodes, dstNodes);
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

    recordStability(bandwidthValuesTotal, memcpyInstance);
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
    if (initiator_ == CopyInitiator::TMA) {
        return Testcase::filterSupportsTMA();
    }
    return filterConcurrentPairFabric();
}

ContextPreference MultinodeDeviceToDeviceTransfer::getContextPreference() const {
    return (accessType_ == AccessType::Read) ? PREFER_DST_CONTEXT : PREFER_SRC_CONTEXT;
}

void MultinodeDeviceToDeviceTransfer::run(unsigned long long size, unsigned long long loopCount) {
    if (gSettings.isConcurrentPairSchedule()) {
        PeerValueMatrix<double> bandwidthValues(worldSize, worldSize, key);
        multinodeConcurrentPairHelper(size, loopCount, createMemcpyInitiator(), accessType_ == AccessType::Read, bandwidthValues);
        std::string label = buildOutputLabel();
        output->addTestcaseResults(bandwidthValues, label);
        output->displayUtilizationRatioMatrix(bandwidthValues, true, label.substr(0, label.find(" bandwidth (GB/s)")));
        return;
    }

    PeerValueMatrix<double> bandwidthValues(worldSize, worldSize, key);
    MemcpyOperation memcpyInstance(loopCount, createMemcpyInitiator(),
                                   new NodeHelperMulti(), getContextPreference());

    auto pairs = generateTestPairs(worldSize, gSettings.targetNumPairs);

    for (const auto& pair : pairs) {
        int srcDeviceId = pair.first;
        int peerDeviceId = pair.second;

        MultinodeDeviceBufferUnicast srcNode(size, srcDeviceId);
        MultinodeDeviceBufferUnicast peerNode(size, peerDeviceId);

        if (accessType_ == AccessType::Read) {
            // swap src and peer nodes, but use srcNodes (the copy's destination) context
            bandwidthValues.value(srcDeviceId, peerDeviceId) = memcpyInstance.doMemcpy(peerNode, srcNode);
        } else {
            bandwidthValues.value(srcDeviceId, peerDeviceId) = memcpyInstance.doMemcpy(srcNode, peerNode);
        }
    }

    recordStability(bandwidthValues, memcpyInstance);
    std::string label = buildOutputLabel();
    output->addTestcaseResults(bandwidthValues, label);
    output->displayUtilizationRatioMatrix(bandwidthValues, true, label.substr(0, label.find(" bandwidth (GB/s)")));
}

MemcpyInitiator* MultinodeDeviceToDeviceTransfer::createMemcpyInitiator() const {
    switch (initiator_) {
        case CopyInitiator::CE:  return new MemcpyInitiatorCE();
        case CopyInitiator::SM:  return new MemcpyInitiatorSM();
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
    if (initiator_ == CopyInitiator::TMA) {
        return Testcase::filterSupportsTMA();
    }
    return filterConcurrentPairFabric();
}

ContextPreference MultinodeDeviceToDeviceBidirTransfer::getContextPreference() const {
    return (accessType_ == AccessType::Read) ? PREFER_DST_CONTEXT : PREFER_SRC_CONTEXT;
}

void MultinodeDeviceToDeviceBidirTransfer::run(unsigned long long size, unsigned long long loopCount) {
    if (gSettings.isConcurrentPairSchedule()) {
        std::string suffix = (accessType_ == AccessType::Read) ? "read" : "write";
        PeerValueMatrix<double> bandwidthValues1(worldSize, worldSize, key + "_" + suffix + "1");
        PeerValueMatrix<double> bandwidthValues2(worldSize, worldSize, key + "_" + suffix + "2");
        PeerValueMatrix<double> bandwidthValuesTotal(worldSize, worldSize, key + "_total");
        multinodeConcurrentBidirPairHelper(size, loopCount, createMemcpyInitiator(), accessType_ == AccessType::Read,
                                           bandwidthValues1, bandwidthValues2, bandwidthValuesTotal);
        std::string suffix1 = (accessType_ == AccessType::Read) ? "Read1" : "Write1";
        std::string suffix2 = (accessType_ == AccessType::Read) ? "Read2" : "Write2";
        output->addTestcaseResults(bandwidthValues1, buildOutputLabel(suffix1));
        output->addTestcaseResults(bandwidthValues2, buildOutputLabel(suffix2));
        std::string totalLabel = buildOutputLabel("Total");
        output->addTestcaseResults(bandwidthValuesTotal, totalLabel);
        output->displayUtilizationRatioMatrix(bandwidthValuesTotal, true, totalLabel.substr(0, totalLabel.find(" bandwidth (GB/s)")));
        return;
    }

    std::string suffix = (accessType_ == AccessType::Read) ? "read" : "write";
    PeerValueMatrix<double> bandwidthValues1(worldSize, worldSize, key + "_" + suffix + "1");
    PeerValueMatrix<double> bandwidthValues2(worldSize, worldSize, key + "_" + suffix + "2");
    PeerValueMatrix<double> bandwidthValuesTotal(worldSize, worldSize, key + "_total");

    MemcpyOperation memcpyInstance(loopCount, createMemcpyInitiator(),
                                   new NodeHelperMulti(), getContextPreference(),
                                   MemcpyOperation::VECTOR_BW);

    auto pairs = generateTestPairs(worldSize, gSettings.targetNumPairs);

    cachedPairLoop(pairs, bandwidthValues1, bandwidthValues2, bandwidthValuesTotal,
        [&](int srcDeviceId, int peerDeviceId) -> std::vector<double> {
            MultinodeDeviceBufferUnicast src1(size, srcDeviceId), src2(size, srcDeviceId);
            MultinodeDeviceBufferUnicast peer1(size, peerDeviceId), peer2(size, peerDeviceId);

            std::vector<const MemcpyBuffer*> srcNodes;
            std::vector<const MemcpyBuffer*> peerNodes;
            if (accessType_ == AccessType::Read) {
                // swap src and peer nodes, but use srcNodes (the copy's destination) context
                srcNodes = {&peer1, &src2};
                peerNodes = {&src1, &peer2};
            } else {
                srcNodes = {&src1, &peer2};
                peerNodes = {&peer1, &src2};
            }

            return memcpyInstance.doMemcpyVector(srcNodes, peerNodes);
        });

    std::string suffix1 = (accessType_ == AccessType::Read) ? "Read1" : "Write1";
    std::string suffix2 = (accessType_ == AccessType::Read) ? "Read2" : "Write2";
    recordStability(bandwidthValuesTotal, memcpyInstance);
    output->addTestcaseResults(bandwidthValues1, buildOutputLabel(suffix1));
    output->addTestcaseResults(bandwidthValues2, buildOutputLabel(suffix2));
    std::string totalLabel = buildOutputLabel("Total");
    output->addTestcaseResults(bandwidthValuesTotal, totalLabel);
    output->displayUtilizationRatioMatrix(bandwidthValuesTotal, true, totalLabel.substr(0, totalLabel.find(" bandwidth (GB/s)")));
}

MemcpyInitiator* MultinodeDeviceToDeviceBidirTransfer::createMemcpyInitiator() const {
    switch (initiator_) {
        case CopyInitiator::CE:  return new MemcpyInitiatorCE();
        case CopyInitiator::SM:  return new MemcpyInitiatorSM();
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
