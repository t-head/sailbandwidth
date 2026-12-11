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

#ifndef PAIR_SAMPLE_H_
#define PAIR_SAMPLE_H_
#ifdef MULTINODE

#include <stdexcept>

#include "multinode_memcpy.h"

inline int pairExecutor(int source, int destination, ContextPreference preference) {
    return preference == PREFER_DST_CONTEXT ? destination : source;
}

class CoordinatedPairError : public std::runtime_error {
 public:
    using std::runtime_error::runtime_error;
};

class PairNodeHelper : public NodeHelperMulti, public PairSample {
    struct PhaseVerificationFailures {
        bool failed = false;
        std::string reports;
    };

    PairScheduleMode mode;
    bool coordinatedExit = false;
    HGdeviceptr blockingVarHostDevice = 0;
    int *spinTimeoutHost = nullptr;
    HGdeviceptr spinTimeoutDevice = 0;
    DeferredVerification deferred;
    size_t phaseNumber = 0;
    size_t phaseCount = 0;
    unsigned int sampleNumber = 0;

    void recordSpinTimeout(const MemcpyDispatchInfo &info);
    PhaseVerificationFailures gatherPhaseVerificationFailures(const DeferredVerification &stage);
    void reportPhaseSample(MemcpyDispatchInfo &info, const std::vector<double> &bandwidths);

 public:
    explicit PairNodeHelper(PairScheduleMode mode);
    ~PairNodeHelper() override;
    PairSample *pairSample() override { return this; }
    PairScheduleMode scheduleMode() const override { return mode; }
    DeferredVerification *failureSink() override;
    MemcpyDispatchInfo dispatchMemcpy(const std::vector<const MemcpyBuffer*> &srcBuffers,
                                      const std::vector<const MemcpyBuffer*> &dstBuffers,
                                      P2PType p2pType, ContextPreference ctxPreference) override;
    void streamBlockerReset() override;
    void streamBlockerRelease() override;
    void streamBlockerBlock(HGstream mainstream, HGstream die0stream, HGstream die1stream) override;

    void abortOnLocalUnwind() const;
    void beginPhase(size_t number, size_t count);
    std::string prepareOwnerBuffers(MemcpyDispatchInfo &info, unsigned int sample) override;
    void verifyOwnerBuffers(MemcpyDispatchInfo &info) override;
    std::string finishPhaseSample(MemcpyDispatchInfo &info, const std::vector<double> &bandwidths) override;
    [[noreturn]] void throwCoordinatedError(const std::string &message) override;
};

#endif  // MULTINODE
#endif  // PAIR_SAMPLE_H_
