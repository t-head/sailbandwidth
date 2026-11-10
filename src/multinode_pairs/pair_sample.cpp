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
#include <algorithm>
#include <array>
#include <cstdio>
#include <exception>
#include <mpi.h>
#include <unistd.h>

#include "pair_sample.h"
#include "kernels.cuh"
#include "output.h"
#include "verify_utils.h"

PairNodeHelper::PairNodeHelper(PairScheduleMode mode)
    : NodeHelperMulti(mode != PairScheduleMode::Concurrent), mode(mode) {
    ASSERT(mode == PairScheduleMode::Sequential || mode == PairScheduleMode::Concurrent);
    if (mode == PairScheduleMode::Concurrent) {
        HGGC_ASSERT(hggcSetDevice(localDevice));
        preloadSpinKernelReportTimeout();
        HG_ASSERT(hgMemHostAlloc((void **)&spinTimeoutHost, 2 * sizeof(*spinTimeoutHost), HG_MEMHOSTALLOC_DEVICEMAP));
        HG_ASSERT(hgMemHostGetDevicePointer(&spinTimeoutDevice, spinTimeoutHost, 0));
        HG_ASSERT(hgMemHostAlloc((void **)&blockingVarHost, sizeof(*blockingVarHost), HG_MEMHOSTALLOC_DEVICEMAP));
        HG_ASSERT(hgMemHostGetDevicePointer(&blockingVarHostDevice, (void*)blockingVarHost, 0));
    }
}

void PairNodeHelper::throwCoordinatedError(const std::string &message) {
    CoordinatedPairError error(message);
    coordinatedExit = true;
    throw error;
}

void PairNodeHelper::abortOnLocalUnwind() const {
    // Only a failure agreed by all ranks may unwind through collective teardown.
    if (std::uncaught_exceptions() && !coordinatedExit) {
        std::fprintf(stderr, "Rank %d failed during %s%s\n", worldRank, currentTestcaseName.c_str(), errorContext.c_str());
        MPI_Abort(MPI_COMM_WORLD, 1);
        std::exit(1);
    }
}

PairNodeHelper::~PairNodeHelper() {
    abortOnLocalUnwind();
    if (mode == PairScheduleMode::Concurrent) errorContext.clear();
    if (spinTimeoutHost != nullptr) {
        HG_ASSERT(hgMemFreeHost((void*)spinTimeoutHost));
    }
}

MemcpyDispatchInfo PairNodeHelper::dispatchMemcpy(const std::vector<const MemcpyBuffer*> &sources,
                                                  const std::vector<const MemcpyBuffer*> &destinations,
                                                  P2PType p2pType, ContextPreference ctxPreference) {
    std::vector<int> ranks;
    std::vector<const MemcpyBuffer*> localSources, localDestinations;
    std::vector<HGcontext> contexts;
    for (size_t i = 0; i < sources.size(); ++i) {
        const int executor = pairExecutor(sources[i]->getMPIRank(), destinations[i]->getMPIRank(), ctxPreference);
        ranks.push_back(executor);
        if (worldRank != executor) continue;
        ASSERT(sources[i]->getBuffer() && destinations[i]->getBuffer());
        localSources.push_back(sources[i]);
        localDestinations.push_back(destinations[i]);
        contexts.push_back(ctxPreference == PREFER_DST_CONTEXT ? destinations[i]->getPrimaryCtx() : sources[i]->getPrimaryCtx());
    }
    if (!ranks.empty()) rankOfFirstMemcpy = ranks.front();

    MemcpyDispatchInfo info(p2pType, gSettings.isSingleDie, contexts, localSources, localDestinations, ranks);
    info.readsFromPeer = ctxPreference == PREFER_DST_CONTEXT;
    info.ownerSources = sources;
    info.ownerDestinations = destinations;
    if (mode == PairScheduleMode::Concurrent && gSettings.verbose && worldRank == 0) {
        std::ostringstream description;
        description << "Phase " << phaseNumber << "/" << phaseCount << " " << currentTestcaseName
                    << ": " << sources.size() << " transports\n";
        for (size_t i = 0; i < sources.size(); i++) {
            const int src = sources[i]->getMPIRank();
            const int dst = destinations[i]->getMPIRank();
            description << "  Transport " << i << ": " << src << " -> " << dst
                        << ", executor=" << ranks[i] << ", src=" << ppuHostByRank[src] << "/"
                        << ppuBDFByRank[src] << ", dst=" << ppuHostByRank[dst] << "/" << ppuBDFByRank[dst] << '\n';
        }
        output->recordPhaseDiagnostics(description.str());
    }
    return info;
}

void PairNodeHelper::streamBlockerReset() {
    if (mode != PairScheduleMode::Concurrent) {
        NodeHelperMulti::streamBlockerReset();
        return;
    }
    *blockingVarHost = 0;
    spinTimeoutHost[0] = 0;
    spinTimeoutHost[1] = 0;
    deferred.reports.clear();
    deferred.verboseReport.clear();
    deferred.context = std::to_string(phaseNumber) + "/" + std::to_string(phaseCount) +
                       ", sample " + std::to_string(++sampleNumber);
    errorContext = ", testcase=" + currentTestcaseName + ", phase=" + deferred.context;
    deferred.dumpTag = "_pid" + std::to_string(getpid()) + "_phase" + std::to_string(phaseNumber) +
                       "_sample" + std::to_string(sampleNumber);
}

void PairNodeHelper::streamBlockerRelease() {
    synchronizeProcess();
    NodeHelperMulti::streamBlockerRelease();
}

void PairNodeHelper::streamBlockerBlock(HGstream mainstream, HGstream die0stream, HGstream die1stream) {
    if (mode != PairScheduleMode::Concurrent) {
        NodeHelperMulti::streamBlockerBlock(mainstream, die0stream, die1stream);
        return;
    }
    HGstream die1BlockedStream = gSettings.isSingleDie ? nullptr : die1stream;
    auto *latch = reinterpret_cast<volatile int *>(blockingVarHostDevice);
    auto *timedOut = reinterpret_cast<volatile int *>(spinTimeoutDevice);
    HG_ASSERT(spinKernelReportTimeout(latch, timedOut, mainstream, die0stream, die1BlockedStream));
}

void PairNodeHelper::recordSpinTimeout(const MemcpyDispatchInfo &info) {
    if (spinTimeoutHost[0] != 0 || spinTimeoutHost[1] != 0) {
        ASSERT(info.srcBuffers.size() == 1 && info.dstBuffers.size() == 1);
        deferred.reports.push_back("Spin release timeout: testcase=" + currentTestcaseName + ", phase=" +
                                   deferred.context + ", " + info.srcBuffers.front()->getBufferString() + " -> " +
                                   info.dstBuffers.front()->getBufferString() + ", executor=" + std::to_string(worldRank) +
                                   ", host=" + ppuHostByRank[worldRank] + ", BDF=" + ppuBDFByRank[worldRank] + "\n");
    }
}

DeferredVerification *PairNodeHelper::failureSink() {
    return mode == PairScheduleMode::Concurrent ? &deferred : nullptr;
}

void PairNodeHelper::beginPhase(size_t number, size_t count) {
    phaseNumber = number;
    phaseCount = count;
    sampleNumber = 0;
    errorContext = ", testcase=" + currentTestcaseName + ", phase=" + std::to_string(number) + "/" + std::to_string(count);
}

// Only executors have adjusted byte counts. Share them before owner-local work
// so independent pairs can initialize and verify without serial per-copy broadcasts.
static std::vector<unsigned long long> ownerByteCounts(const MemcpyDispatchInfo &info) {
    size_t localIndex = 0;
    std::vector<unsigned long long> bytes(info.originalRanks.size());
    for (size_t i = 0; i < bytes.size(); ++i) {
        if (worldRank == info.originalRanks[i]) bytes[i] = info.adjustedCopySizes.at(localIndex++);
    }
    ASSERT(localIndex == info.adjustedCopySizes.size());
    ASSERT(MPI_Allreduce(MPI_IN_PLACE, bytes.data(), static_cast<int>(bytes.size()), MPI_UNSIGNED_LONG_LONG,
                         MPI_MAX, MPI_COMM_WORLD) == MPI_SUCCESS);
    return bytes;
}

template <typename Fn>
static void forEachOwnedEndpoint(const MemcpyDispatchInfo &info, const std::vector<unsigned long long> &bytes, Fn process) {
    for (size_t i = 0; i < bytes.size(); ++i) {
        const auto *src = info.ownerSources[i];
        const auto *dst = info.ownerDestinations[i];
        if (src->getMPIRank() == worldRank) process(src, dst, true, bytes[i], info.nodeHelper);
        if (dst->getMPIRank() == worldRank) process(src, dst, false, bytes[i], info.nodeHelper);
    }
}

std::string PairNodeHelper::prepareOwnerBuffers(MemcpyDispatchInfo &info, unsigned int sample) {
    const auto bytes = ownerByteCounts(info);
    forEachOwnedEndpoint(info, bytes, initializeMemcpyBuffer);
    synchronizeProcess();
    if (gSettings.skipVerification) return {};

    DeferredVerification preparation;
    preparation.context = mode == PairScheduleMode::Concurrent ? deferred.context : "sequential, sample " + std::to_string(sample);
    preparation.dumpTag = "_prepare_pid" + std::to_string(getpid());
    if (mode == PairScheduleMode::Concurrent) preparation.dumpTag += "_phase" + std::to_string(phaseNumber);
    preparation.dumpTag += "_sample" + std::to_string(sample);
    forEachOwnedEndpoint(info, bytes, [&](auto src, auto dst, bool source, size_t size, const auto &helper) {
        verifyMemcpyBuffer(src, dst, source, size, helper, &preparation);
    });

    // Every rank votes, including idle ranks. A failed gate must unwind on all ranks before warmup.
    const auto failures = gatherPhaseVerificationFailures(preparation);
    if (failures.failed) {
        return "Preparation failed (" + preparation.context + "); no copy was submitted for this sample.\n" + failures.reports;
    }
    return {};
}

void PairNodeHelper::verifyOwnerBuffers(MemcpyDispatchInfo &info) {
    forEachOwnedEndpoint(info, ownerByteCounts(info), [](auto src, auto dst, bool source, size_t size, const auto &helper) {
        verifyMemcpyBuffer(src, dst, source, size, helper, nullptr);
    });
}

static std::string gatherPhaseText(const std::string &local) {
    std::string result;
    std::array<char, 65536> chunk;
    for (int rank = 0; rank < worldSize; rank++) {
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

PairNodeHelper::PhaseVerificationFailures PairNodeHelper::gatherPhaseVerificationFailures(const DeferredVerification &stage) {
    PhaseVerificationFailures failures;
    int failed = !stage.reports.empty();
    ASSERT(MPI_Allreduce(MPI_IN_PLACE, &failed, 1, MPI_INT, MPI_MAX, MPI_COMM_WORLD) == MPI_SUCCESS);
    failures.failed = failed != 0;
    if (mode == PairScheduleMode::Concurrent && gSettings.verbose) {
        const std::string verbose = gatherPhaseText(stage.verboseReport);
        if (worldRank == 0) output->recordPhaseDiagnostics(verbose);
    }
    if (failures.failed) {
        std::string localReports;
        for (const auto &report : stage.reports) localReports += report + "\n";
        failures.reports = gatherPhaseText(localReports);
    }
    return failures;
}

void PairNodeHelper::reportPhaseSample(MemcpyDispatchInfo &info, const std::vector<double> &bandwidths) {
    size_t localIndex = 0;
    std::ostringstream text;
    for (size_t i = 0; i < info.originalRanks.size(); i++) {
        double value = 0;
        if (worldRank == info.originalRanks[i]) value = bandwidths[localIndex++];
        ASSERT(MPI_Bcast(&value, 1, MPI_DOUBLE, info.originalRanks[i], MPI_COMM_WORLD) == MPI_SUCCESS);
        text << "  Sample " << sampleNumber << ": " << info.ownerSources[i]->getBufferString() << " -> "
             << info.ownerDestinations[i]->getBufferString() << ": " << std::fixed << std::setprecision(2)
             << value * 1e-9 << " GB/s (phase " << phaseNumber << ", executor " << info.originalRanks[i] << ")\n";
    }
    if (worldRank == 0) output->recordPhaseDiagnostics(text.str());
}

std::string PairNodeHelper::finishPhaseSample(MemcpyDispatchInfo &info, const std::vector<double> &bandwidths) {
    if (mode != PairScheduleMode::Concurrent) return {};

    recordSpinTimeout(info);
    const auto failures = gatherPhaseVerificationFailures(deferred);
    if (failures.failed) {
        return "Concurrent phase " + deferred.context +
               " failed; all transfers in this sample have completed. Verification was " +
               (gSettings.skipVerification ? "SKIPPED. " : "completed for every transport. ") +
               "No further samples, phases or testcases will run.\n" + failures.reports;
    }
    if (gSettings.verbose) reportPhaseSample(info, bandwidths);
    return {};
}

#endif  // MULTINODE
