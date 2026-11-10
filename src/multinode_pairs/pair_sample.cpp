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
#include <exception>
#include <mpi.h>
#include <unistd.h>

#include "pair_sample.h"
#include "kernels.cuh"
#include "output.h"
#include "pair_pattern.h"

PairNodeHelper::PairNodeHelper(PairScheduleMode scheduleMode)
    : NodeHelperMulti(scheduleMode != PairScheduleMode::Concurrent), scheduleMode(scheduleMode) {
    ASSERT(scheduleMode == PairScheduleMode::Sequential || scheduleMode == PairScheduleMode::Concurrent);
    HGGC_ASSERT(hggcSetDevice(localDevice));
    preloadPairKernels();
    HG_ASSERT(hgMemAlloc(&deviceTimeoutFlags, 2 * sizeof(int)));
    if (!gSettings.skipVerification) HG_ASSERT(hgMemAlloc(&deviceMismatchFlag, sizeof(int)));
    if (isConcurrent()) {
        HG_ASSERT(hgMemHostAlloc((void **)&blockingVarHost, sizeof(*blockingVarHost), HG_MEMHOSTALLOC_DEVICEMAP));
        HG_ASSERT(hgMemHostGetDevicePointer(&mappedHostStartFlag, (void*)blockingVarHost, 0));
    }
}

void PairNodeHelper::throwCoordinatedPairError(const std::string &message) {
    CoordinatedPairError error(message);
    coordinatedExitPending = true;
    throw error;
}

void PairNodeHelper::abortOnUncoordinatedException() const {
    // Only a failure agreed by all ranks may unwind through collective teardown.
    if (std::uncaught_exceptions() && !coordinatedExitPending) {
        std::fprintf(stderr, "Rank %d failed during %s%s\n", worldRank, currentTestcaseName.c_str(), errorContext.c_str());
        MPI_Abort(MPI_COMM_WORLD, 1);
        std::exit(1);
    }
}

PairNodeHelper::~PairNodeHelper() {
    abortOnUncoordinatedException();
    if (deviceMismatchFlag) HG_ASSERT(hgMemFree(deviceMismatchFlag));
    HG_ASSERT(hgMemFree(deviceTimeoutFlags));
    errorContext.clear();
}

MemcpyDispatchInfo PairNodeHelper::dispatchMemcpy(const std::vector<const MemcpyBuffer*> &allSrcBuffers,
                                                  const std::vector<const MemcpyBuffer*> &allDstBuffers,
                                                  P2PType p2pType, ContextPreference ctxPreference) {
    std::vector<int> executorRanks;
    std::vector<const MemcpyBuffer*> localSrcBuffers, localDstBuffers;
    std::vector<HGcontext> localContexts;
    for (size_t i = 0; i < allSrcBuffers.size(); ++i) {
        const int executorRank = pairExecutor(
            allSrcBuffers[i]->getMPIRank(), allDstBuffers[i]->getMPIRank(), ctxPreference);
        executorRanks.push_back(executorRank);
        if (worldRank != executorRank) continue;
        ASSERT(allSrcBuffers[i]->getBuffer() && allDstBuffers[i]->getBuffer());
        localSrcBuffers.push_back(allSrcBuffers[i]);
        localDstBuffers.push_back(allDstBuffers[i]);
        localContexts.push_back(ctxPreference == PREFER_DST_CONTEXT ? allDstBuffers[i]->getPrimaryCtx()
                                                                   : allSrcBuffers[i]->getPrimaryCtx());
    }
    if (!executorRanks.empty()) rankOfFirstMemcpy = executorRanks.front();

    MemcpyDispatchInfo info(p2pType, gSettings.isSingleDie, localContexts, localSrcBuffers, localDstBuffers, executorRanks);
    info.isPeerRead = ctxPreference == PREFER_DST_CONTEXT;
    info.allSrcBuffers = allSrcBuffers;
    info.allDstBuffers = allDstBuffers;
    if (scheduleMode == PairScheduleMode::Concurrent && gSettings.verbose && worldRank == 0) {
        std::ostringstream description;
        description << "Phase " << phaseNumber << "/" << phaseCount << " " << currentTestcaseName
                    << ": " << allSrcBuffers.size() << " transports\n";
        for (size_t i = 0; i < allSrcBuffers.size(); i++) {
            const int srcRank = allSrcBuffers[i]->getMPIRank();
            const int dstRank = allDstBuffers[i]->getMPIRank();
            description << "  Transport " << i << ": " << srcRank << " -> " << dstRank
                        << ", executor=" << executorRanks[i] << ", src=" << ppuHostByRank[srcRank] << "/"
                        << ppuBDFByRank[srcRank] << ", dst=" << ppuHostByRank[dstRank] << "/" << ppuBDFByRank[dstRank] << '\n';
        }
        output->recordPhaseDiagnostics(description.str());
    }
    return info;
}

void PairNodeHelper::streamBlockerReset() {
    if (isConcurrent()) *blockingVarHost = 0;
    else NodeHelperMulti::streamBlockerReset();
    // The owner preparation stream is synchronized before either spin can run.
    HG_ASSERT(hgMemsetD32Async(deviceTimeoutFlags, 0, 2, HG_STREAM_PER_THREAD));
}

void PairNodeHelper::streamBlockerRelease() {
    synchronizeProcess();
    NodeHelperMulti::streamBlockerRelease();
}

void PairNodeHelper::streamBlockerBlock(HGstream mainstream, HGstream die0stream, HGstream die1stream) {
    auto *timedOut = reinterpret_cast<volatile int *>(deviceTimeoutFlags);
    if (!isConcurrent()) {
        enqueueSharedLatchWait(mainstream, die0stream, die1stream, timedOut);
        return;
    }
    auto *latch = reinterpret_cast<volatile int *>(mappedHostStartFlag);
    HG_ASSERT(spinKernelReportTimeout(latch, timedOut, mainstream, die0stream, gSettings.isSingleDie ? nullptr : die1stream));
}

void PairNodeHelper::recordStartTimeout(const MemcpyDispatchInfo &info) {
    if (info.srcBuffers.empty()) return;
    int timedOut[2]{};
    HG_ASSERT(hgMemcpyDtoH(timedOut, deviceTimeoutFlags, sizeof(timedOut)));
    if (timedOut[0] || timedOut[1]) {
        ASSERT(info.srcBuffers.size() == info.dstBuffers.size());
        for (size_t i = 0; i < info.srcBuffers.size(); ++i) {
            localFailures += "Spin release timeout: testcase=" + currentTestcaseName + ", " + sampleContext +
                       ", " + info.srcBuffers[i]->getBufferString() + " -> " +
                       info.dstBuffers[i]->getBufferString() + ", executor=" + std::to_string(worldRank) +
                       ", host=" + ppuHostByRank[worldRank] + ", BDF=" + ppuBDFByRank[worldRank] + "\n";
        }
    }
}

void PairNodeHelper::recordInvalidEventTiming(const std::string &message) {
    localFailures += "Timing FAILED: " + sampleContext + ", " + message + "\n";
}

void PairNodeHelper::beginPairPhase(size_t currentPhaseNumber, size_t totalPhases) {
    phaseNumber = currentPhaseNumber;
    phaseCount = totalPhases;
    sampleNumber = 0;
    errorContext = ", testcase=" + currentTestcaseName + ", phase=" +
                   std::to_string(currentPhaseNumber) + "/" + std::to_string(totalPhases);
}

// Only executors have adjusted byte counts. Share them before owner-local work
// so independent pairs can initialize and verify without serial per-copy broadcasts.
static std::vector<unsigned long long> shareTransferByteCounts(const MemcpyDispatchInfo &info) {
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

// Distinct transports, samples and direction-local splits use distinct source
// seeds within the 32-bit pattern space. Reserve zero and the prefill seed.
static uint32_t sourcePatternSeed(int srcRank, int dstRank, unsigned int sample,
                                  size_t splitIndex, size_t splitCount) {
    const uint64_t pairIndex = (static_cast<uint64_t>(sample - 1) * worldSize + srcRank) * worldSize + dstRank;
    const uint64_t index = pairIndex * splitCount + splitIndex;
    const uint32_t seed = static_cast<uint32_t>(index % (UINT32_MAX - 1ULL)) + 1;
    return seed >= VERIFY_DST_SEED ? seed + 1 : seed;
}

void PairNodeHelper::processOwnedBuffers(const MemcpyDispatchInfo &info, ReportStage stage) {
    for (size_t i = 0; i < bytesPerTransfer.size(); ++i) {
        const auto *src = info.allSrcBuffers[i];
        const auto *dst = info.allDstBuffers[i];
        const int srcRank = src->getMPIRank();
        const int dstRank = dst->getMPIRank();
        const bool ownsSource = worldRank == srcRank;
        if (!ownsSource && worldRank != dstRank) continue;
        if (ownsSource && stage == ReportStage::DestinationReset) continue;

        const size_t bytes = bytesPerTransfer[i];
        const size_t splitIndex = i % info.copiesPerResult;
        ASSERT(bytes > 0 && bytes <= src->getBufferSize() && bytes <= dst->getBufferSize() && bytes % sizeof(uint32_t) == 0);
        const auto *ownedBuffer = ownsSource ? src : dst;
        HG_ASSERT(hgCtxSetCurrent(ownedBuffer->getPrimaryCtx()));
        const auto buffer = ownedBuffer->getBuffer();
        const bool needsFill = stage == ReportStage::Preparation || stage == ReportStage::DestinationReset;
        const uint32_t expectedSeed = needsFill && !ownsSource ? VERIFY_DST_SEED :
            sourcePatternSeed(srcRank, dstRank, sampleNumber, splitIndex, info.copiesPerResult);
        if (needsFill) fillPairBuffer(buffer, bytes, expectedSeed);
        if (gSettings.skipVerification) continue;
        if (!ownsSource && stage == ReportStage::PostCopy) {
            verifyInjectFaultIfRequested(buffer, bytes, srcRank, dstRank, info.nodeHelper);
        }
        HG_ASSERT(hgMemsetD32Async(deviceMismatchFlag, 0, 1, HG_STREAM_PER_THREAD));
        checkPairBuffer(buffer, bytes, expectedSeed, deviceMismatchFlag);
        int mismatch = 0;
        HG_ASSERT(streamSynchronizeWrapper(HG_STREAM_PER_THREAD));
        HG_ASSERT(hgMemcpyDtoH(&mismatch, deviceMismatchFlag, sizeof(mismatch)));

        if (isConcurrent() && gSettings.verbose && !gSettings.isPerfOutput()) {
            const char *label = stage == ReportStage::Preparation ? "Preparation" :
                                stage == ReportStage::Warmup ? "Warmup" :
                                stage == ReportStage::DestinationReset ? "Destination reinitialization" : "Post-copy";
            std::ostringstream line;
            line << label << " verification " << sampleContext << ": " << src->getBufferString() << " -> "
                 << dst->getBufferString() << ", " << (ownsSource ? "source" : "destination")
                 << " owner rank " << worldRank << ", bytes=" << bytes << ": " << (mismatch ? "FAIL" : "PASS") << '\n';
            localDiagnostics += line.str();
        }
        if (mismatch) {
            unsigned long long logicalWordBase = 0;
            for (size_t j = i - splitIndex; j < i; ++j) logicalWordBase += bytesPerTransfer[j] / sizeof(uint32_t);
            const auto endpointDumpTag = dumpTag + "_src" + std::to_string(srcRank) + "_dst" +
                                         std::to_string(dstRank) + (ownsSource ? "_source" : "_destination") +
                                         "_split" + std::to_string(splitIndex);
            const auto splitContext = sampleContext + ", split " + std::to_string(splitIndex) + "/" +
                                      std::to_string(info.copiesPerResult);
            localFailures += dumpAndFormatPairMismatch(src, dst, ownedBuffer, expectedSeed, bytes,
                                                       splitContext, endpointDumpTag, logicalWordBase, stage) + "\n";
        }
    }
}

std::string PairNodeHelper::preparePairSample(MemcpyDispatchInfo &info, unsigned int sample) {
    sampleNumber = sample;
    // Keep the seed one-based and match the sample IDs printed by each schedule.
    const auto displaySample = std::to_string(isConcurrent() ? sample : sample - 1);
    sampleContext = isConcurrent() ? std::to_string(phaseNumber) + "/" + std::to_string(phaseCount) : "sequential";
    sampleContext += ", sample " + displaySample;
    errorContext = ", testcase=" + currentTestcaseName + ", " + sampleContext;
    streamBlockerReset();
    dumpTag = "_pid" + std::to_string(getpid());
    if (isConcurrent()) dumpTag += "_phase" + std::to_string(phaseNumber);
    dumpTag += "_sample" + displaySample;
    localFailures.clear();
    bytesPerTransfer = shareTransferByteCounts(info);
    processOwnedBuffers(info, ReportStage::Preparation);
    // Idle ranks also clear the timeout flags. With -s the fills are asynchronous.
    HG_ASSERT(streamSynchronizeWrapper(HG_STREAM_PER_THREAD));
    if (gSettings.skipVerification) {
        synchronizeProcess();
        return {};
    }
    return collectStageFailures("Preparation failed (" + sampleContext + "); no copy was submitted for this sample.");
}

std::string PairNodeHelper::verifyWarmupAndResetDestinations(MemcpyDispatchInfo &info) {
    for (size_t i = 0; i < info.srcBuffers.size(); ++i) info.sync(i);
    synchronizeProcess();
    processOwnedBuffers(info, ReportStage::Warmup);
    auto error = collectStageFailures("Warmup failed (" + sampleContext + "); timed copy not started.");
    if (!error.empty()) return error;
    processOwnedBuffers(info, ReportStage::DestinationReset);
    return collectStageFailures("Destination reinitialization failed (" + sampleContext + "); timed copy not started.");
}

static std::string gatherRankMessages(const std::string &local) {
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

std::string PairNodeHelper::collectStageFailures(const std::string &failureSummary) {
    int failed = !localFailures.empty();
    ASSERT(MPI_Allreduce(MPI_IN_PLACE, &failed, 1, MPI_INT, MPI_MAX, MPI_COMM_WORLD) == MPI_SUCCESS);
    if (isConcurrent() && gSettings.verbose && !gSettings.isPerfOutput()) {
        const std::string verbose = gatherRankMessages(localDiagnostics);
        if (worldRank == 0) output->recordPhaseDiagnostics(verbose);
        localDiagnostics.clear();
    }
    if (!failed) return {};
    return failureSummary + "\n" + gatherRankMessages(localFailures);
}

void PairNodeHelper::reportPhaseBandwidths(MemcpyDispatchInfo &info, const std::vector<double> &localSampleBandwidths) {
    size_t localIndex = 0;
    std::ostringstream text;
    ASSERT(info.copiesPerResult > 0 && info.originalRanks.size() % info.copiesPerResult == 0);
    for (size_t resultIndex = 0; resultIndex < info.originalRanks.size() / info.copiesPerResult; ++resultIndex) {
        const size_t transportIndex = resultIndex * info.copiesPerResult;
        const int executorRank = info.originalRanks[transportIndex];
        double bytesPerSecond = 0;
        if (worldRank == executorRank) bytesPerSecond = localSampleBandwidths[localIndex++];
        ASSERT(MPI_Bcast(&bytesPerSecond, 1, MPI_DOUBLE, executorRank, MPI_COMM_WORLD) == MPI_SUCCESS);
        text << "  Sample " << sampleNumber << ": " << info.allSrcBuffers[transportIndex]->getBufferString() << " -> "
             << info.allDstBuffers[transportIndex]->getBufferString() << ": " << std::fixed << std::setprecision(2)
             << bytesPerSecond * 1e-9 << " GB/s (phase " << phaseNumber << ", executor " << executorRank << ")\n";
    }
    if (worldRank == 0) output->recordPhaseDiagnostics(text.str());
}

std::string PairNodeHelper::finishPairSample(MemcpyDispatchInfo &info, const std::vector<double> &localSampleBandwidths) {
    recordStartTimeout(info);
    // A future initiator must agree with the count checked before warmup.
    size_t localIndex = 0;
    for (size_t i = 0; i < bytesPerTransfer.size(); ++i) {
        if (info.originalRanks[i] == worldRank && info.adjustedCopySizes.at(localIndex++) != bytesPerTransfer[i]) {
            localFailures += "Transfer length changed: " + info.allSrcBuffers[i]->getBufferString() +
                             " -> " + info.allDstBuffers[i]->getBufferString() + "\n";
        }
    }
    if (!gSettings.skipVerification) processOwnedBuffers(info, ReportStage::PostCopy);
    const std::string label = isConcurrent() ? "Concurrent phase " : "Sequential pair ";
    auto error = collectStageFailures(label + sampleContext +
        " failed; all transfers in this sample have completed. Verification was " +
        (gSettings.skipVerification ? "SKIPPED. " : "completed for every transport. ") +
        "No further samples, phases or testcases will run.");
    if (error.empty() && gSettings.verbose && !gSettings.isPerfOutput()) {
        if (isConcurrent()) {
            reportPhaseBandwidths(info, localSampleBandwidths);
        } else if (!localSampleBandwidths.empty()) {
            VERBOSE << "\tSample " << sampleNumber - 1 << ": " << info.srcBuffers.front()->getBufferString()
                    << " -> " << info.dstBuffers.front()->getBufferString() << ": " << std::fixed
                    << std::setprecision(2) << localSampleBandwidths.front() * 1e-9 << " GB/s\n";
        }
    }
    return error;
}

#endif  // MULTINODE
