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

#ifndef PAIR_SAMPLE_H_
#define PAIR_SAMPLE_H_
#ifdef MULTINODE

#include <stdexcept>

#include "multinode_memcpy.h"
#include "verify_utils.h"

inline int pairExecutor(int srcRank, int dstRank, ContextPreference preference) {
    return preference == PREFER_DST_CONTEXT ? dstRank : srcRank;
}

class CoordinatedPairError : public std::runtime_error {
 public:
    using std::runtime_error::runtime_error;
};

class PairNodeHelper : public NodeHelperMulti, public PairSampleHandler {
    const PairScheduleMode scheduleMode;
    bool coordinatedExitPending = false;
    HGdeviceptr mappedHostStartFlag = 0;
    HGdeviceptr deviceTimeoutFlags = 0;
    HGdeviceptr deviceMismatchFlag = 0;
    std::vector<unsigned long long> bytesPerTransfer;
    std::string sampleContext;
    std::string dumpTag;
    std::string localFailures;
    std::string localDiagnostics;
    size_t phaseNumber = 0;
    size_t phaseCount = 0;
    unsigned int sampleNumber = 0;

    void recordStartTimeout(const MemcpyDispatchInfo &info);
    void processOwnedBuffers(const MemcpyDispatchInfo &info, ReportStage stage);
    std::string collectStageFailures(const std::string &failureSummary);
    void reportPhaseBandwidths(MemcpyDispatchInfo &info, const std::vector<double> &localSampleBandwidths);

 public:
    explicit PairNodeHelper(PairScheduleMode scheduleMode);
    ~PairNodeHelper() override;
    PairSampleHandler *getPairSampleHandler() override { return this; }
    bool isConcurrent() const override { return scheduleMode == PairScheduleMode::Concurrent; }
    MemcpyDispatchInfo dispatchMemcpy(const std::vector<const MemcpyBuffer*> &allSrcBuffers,
                                      const std::vector<const MemcpyBuffer*> &allDstBuffers,
                                      P2PType p2pType, ContextPreference ctxPreference) override;
    void streamBlockerReset() override;
    void streamBlockerRelease() override;
    void streamBlockerBlock(HGstream mainstream, HGstream die0stream, HGstream die1stream) override;

    void abortOnUncoordinatedException() const;
    void beginPairPhase(size_t currentPhaseNumber, size_t totalPhases);
    std::string preparePairSample(MemcpyDispatchInfo &info, unsigned int sample) override;
    std::string verifyWarmupAndResetDestinations(MemcpyDispatchInfo &info) override;
    void recordInvalidEventTiming(const std::string &message) override;
    std::string finishPairSample(MemcpyDispatchInfo &info, const std::vector<double> &localSampleBandwidths) override;
    [[noreturn]] void throwCoordinatedPairError(const std::string &message) override;
};

#endif  // MULTINODE
#endif  // PAIR_SAMPLE_H_
