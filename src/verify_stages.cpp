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

#include "verify_utils.h"
#include "output.h"

namespace {

// Aggregate transfers are distributed across executors. The rank that owns
// the remote endpoint may have no streams, so it needs the global byte counts.
std::vector<unsigned long long> checkpointSizes(const MemcpyDispatchInfo& info) {
#ifdef MULTINODE
    if (!info.allSrcBuffers.empty()) {
        const size_t count = info.allSrcBuffers.size();
        ASSERT(count == info.allDstBuffers.size() && count == info.originalRanks.size() && count <= INT_MAX);
        std::vector<unsigned long long> sizes(count);
        for (size_t i = 0; i < info.adjustedCopySizes.size(); ++i) {
            const auto index = info.verifyChunkIndices.at(i);
            ASSERT(index < count && info.originalRanks[index] == worldRank);
            sizes[index] = info.adjustedCopySizes[i];
        }
        ASSERT(MPI_Allreduce(MPI_IN_PLACE, sizes.data(), static_cast<int>(count),
                             MPI_UNSIGNED_LONG_LONG, MPI_MAX, MPI_COMM_WORLD) == MPI_SUCCESS);
        return sizes;
    }
#endif
    return std::vector<unsigned long long>(info.adjustedCopySizes.begin(), info.adjustedCopySizes.end());
}

// All ranks, including the central aggregate owner, reach this point before
// any rank resets a buffer or submits work for the next stage.
void finishCheckpoint(std::string failures, bool distributed) {
    if (!distributed && failures.empty()) return;
#ifdef MULTINODE
    if (distributed) {
        ASSERT(failures.size() <= INT_MAX);
        const int length = static_cast<int>(failures.size());
        std::vector<int> sizes(worldSize);
        ASSERT(MPI_Allgather(&length, 1, MPI_INT, sizes.data(), 1, MPI_INT, MPI_COMM_WORLD) == MPI_SUCCESS);
        std::vector<int> offsets(worldSize);
        int total = 0;
        for (int rank = 0; rank < worldSize; ++rank) {
            offsets[rank] = total;
            ASSERT(sizes[rank] <= INT_MAX - total);
            total += sizes[rank];
        }
        if (!total) return;
        std::string messages(worldRank == 0 ? total : 0, '\0');
        ASSERT(MPI_Gatherv(failures.data(), length, MPI_CHAR, messages.data(), sizes.data(), offsets.data(),
                           MPI_CHAR, 0, MPI_COMM_WORLD) == MPI_SUCCESS);
        failures = std::move(messages);
    }
#endif

    // Keep the existing fail-fast behavior. In an MPI build a single-node
    // testcase runs on rank 0 alone and must never wait for the other ranks.
    if (worldRank == 0) {
        output->setTestcaseStatusAndAddIfNeeded(currentTestcaseName, SBW_ERROR_STATUS, failures);
        output->print();
        std::cout.flush();
        std::cerr.flush();
    }
#ifdef MULTINODE
    if (distributed) ASSERT(MPI_Barrier(MPI_COMM_WORLD) == MPI_SUCCESS);
    MPI_ABORT;
#endif
    std::exit(1);
}

// The data plane may use a peer mapping. Preparation, reset and checking
// always run on the allocation owner. Host buffers are checked by the CPU.
template <typename Action>
bool forOwnedEndpoints(const MemcpyDispatchInfo& info, VerificationLayout layout, Action action) {
    const auto sizes = checkpointSizes(info);
#ifdef MULTINODE
    const bool distributed = !info.allSrcBuffers.empty();
    const auto& sources = distributed ? info.allSrcBuffers : info.srcBuffers;
    const auto& destinations = distributed ? info.allDstBuffers : info.dstBuffers;
#else
    const bool distributed = false;
    const auto& sources = info.srcBuffers;
    const auto& destinations = info.dstBuffers;
#endif
    HGcontext previous = nullptr;
    HG_ASSERT(hgCtxGetCurrent(&previous));
    for (size_t i = 0; i < sizes.size(); ++i) {
        const auto* src = sources.at(i);
        const auto* dst = destinations.at(i);
        ASSERT(sizes[i] > 0 && sizes[i] % sizeof(unsigned int) == 0);
        for (const bool source : {true, false}) {
            if ((source && layout == VerificationLayout::WriteOnly) ||
                (!source && layout == VerificationLayout::ReadOnly)) continue;
            const auto* endpoint = source ? src : dst;
            if (distributed && endpoint->getMPIRank() != worldRank) continue;
            ASSERT(sizes[i] <= endpoint->getBufferSize());
            const auto context = endpoint->isDeviceBuffer() ? endpoint->getPrimaryCtx() : info.contexts.at(i);
            HG_ASSERT(hgCtxSetCurrent(context));
            if (endpoint->isDeviceBuffer()) {
                HGdevice current;
                HG_ASSERT(hgCtxGetDevice(&current));
                ASSERT(current == (distributed ? localDevice : endpoint->getBufferIdx()));
            }
            action(src, dst, endpoint, static_cast<size_t>(sizes[i]), distributed ? i : info.verifyChunkIndices.at(i));
        }
    }
    HG_ASSERT(hgCtxSetCurrent(previous));
    return distributed;
}

// Split-warp copies clear opposite halves of the two buffers before copying.
// Each warp indexes uint4 values, while the comparison kernel indexes words.
void prepareExpected(std::vector<unsigned int>& pattern, VerificationLayout layout, P2PType type,
                     size_t chunk, bool source, ReportStage stage) {
    if (layout == VerificationLayout::WriteOnly) {
        pattern.assign(1, 0xffffffffu);
        return;
    }
    const bool marker = stage == ReportStage::Preparation || stage == ReportStage::DestinationReset;
    const bool split = type == SM_SPLIT;
    pattern.resize(_2MiB / sizeof(unsigned int));
    const auto seed = marker && !source && !split ? VERIFY_DST_SEED : getChunkVerifySrcSeed(chunk);
    xorshift2MBPattern(pattern.data(), seed);
    if (marker && split) {
        constexpr size_t warpWords = WARP_SIZE * sizeof(uint4) / sizeof(unsigned int);
        static_assert((_2MiB / sizeof(unsigned int)) % (2 * warpWords) == 0);
        for (size_t i = source ? 0 : warpWords; i < pattern.size(); i += 2 * warpWords) {
            std::fill_n(pattern.begin() + i, warpWords, 0u);
        }
    }
}

}  // namespace

bool verifyEndpointMismatch(const MemcpyBuffer* endpoint, size_t words, const unsigned int* pattern,
                            unsigned int periodWords, const std::shared_ptr<NodeHelper>& helper,
                            decltype(&memcmpKernel) compare) {
    ASSERT(periodWords && words <= endpoint->getBufferSize() / sizeof(unsigned int));
    ASSERT(endpoint->getMPIRank() < 0 || endpoint->getMPIRank() == worldRank);
    const auto buffer = endpoint->getBuffer();
    if (!endpoint->isDeviceBuffer()) {
        const auto* data = reinterpret_cast<const unsigned int*>(buffer);
        for (size_t i = 0; i < words; i += periodWords) {
            if (std::memcmp(data + i, pattern, std::min<size_t>(words - i, periodWords) * sizeof(*pattern))) return true;
        }
        return false;
    }
    HGcontext current;
    HG_ASSERT(hgCtxGetCurrent(&current));
    ASSERT(current == endpoint->getPrimaryCtx());
    HGdeviceptr expected, mismatch;
    const size_t bytes = periodWords * sizeof(*pattern);
    HG_ASSERT(hgMemAlloc(&expected, bytes));
    HG_ASSERT(hgMemcpyHtoD(expected, pattern, bytes));
    HG_ASSERT(hgMemAlloc(&mismatch, sizeof(int)));
    HG_ASSERT(hgMemsetD32Async(mismatch, 0, 1, HG_STREAM_PER_THREAD));
    HG_ASSERT(compare(HG_STREAM_PER_THREAD, buffer, expected, words, periodWords, mismatch));
    HG_ASSERT(helper->streamSynchronizeWrapper(HG_STREAM_PER_THREAD));
    int failed = 0;
    HG_ASSERT(hgMemcpyDtoH(&failed, mismatch, sizeof(failed)));
    HG_ASSERT(hgMemFree(mismatch));
    HG_ASSERT(hgMemFree(expected));
    return failed != 0;
}

void initializeCopyEndpoints(const MemcpyDispatchInfo& info, ReportStage stage) {
    const bool distributed = forOwnedEndpoints(info, VerificationLayout::Copy,
        [&](const MemcpyBuffer* src, const MemcpyBuffer*, const MemcpyBuffer* buffer, size_t bytes, size_t chunk) {
            const bool split = info.p2pType == SM_SPLIT;
            if (!split && stage == ReportStage::DestinationReset && src == buffer) return;
            const auto seed = src == buffer || split ? getChunkVerifySrcSeed(chunk) : VERIFY_DST_SEED;
            if (!buffer->isDeviceBuffer()) {
                std::vector<unsigned int> pattern;
                prepareExpected(pattern, VerificationLayout::Copy, info.p2pType, chunk, src == buffer, stage);
                auto* data = reinterpret_cast<char*>(buffer->getBuffer());
                for (size_t offset = 0; offset < bytes; offset += _2MiB) {
                    std::memcpy(data + offset, pattern.data(), std::min<size_t>(bytes - offset, _2MiB));
                }
                return;
            }
            memsetPatternHelper(buffer->getBuffer(), bytes, seed, info.nodeHelper);
            if (split) {
                HG_ASSERT(memclearKernelByWarpParity(HG_STREAM_PER_THREAD, buffer->getBuffer(), bytes, src != buffer));
                HG_ASSERT(info.nodeHelper->streamSynchronizeWrapper(HG_STREAM_PER_THREAD));
            }
        });
    // Remote reads must not start before the owner has finished writing its
    // source. The existing reset path already has a barrier after the fill.
    if (distributed && stage == ReportStage::Preparation) info.nodeHelper->synchronizeProcess();
}

void verifyCopyCheckpoint(const MemcpyDispatchInfo& info, VerificationLayout layout,
                          ReportStage stage, unsigned int sample) {
    std::string failures;
    std::vector<unsigned int> pattern;
    const bool distributed = forOwnedEndpoints(info, layout,
        [&](const MemcpyBuffer* src, const MemcpyBuffer* dst, const MemcpyBuffer* checked, size_t bytes, size_t chunk) {
            const bool source = checked == src;
            if (source && stage == ReportStage::Data) return;
            const size_t words = bytes / sizeof(unsigned int);
            if (layout == VerificationLayout::ReadOnly) {
                failures += checkLocalReadInput(src, dst, words, stage, sample, chunk);
                return;
            }
            prepareExpected(pattern, layout, info.p2pType, chunk, source, stage);
            if (!source && (stage == ReportStage::PostCopy || stage == ReportStage::Data)) {
                verifyInjectFaultIfRequested(checked->getBuffer(), bytes, verifyLinkId(src),
                                             verifyLinkId(dst), info.nodeHelper, !checked->isDeviceBuffer());
            }
            const bool failed = verifyEndpointMismatch(checked, words, pattern.data(),
                                                        static_cast<unsigned int>(pattern.size()), info.nodeHelper);
            if (failed) {
                failures += verifyStageMismatch(src, dst, checked, pattern.data(), words,
                                                static_cast<unsigned int>(pattern.size()), stage, sample, chunk);
            }
        });
    finishCheckpoint(std::move(failures), distributed);
    if (stage != ReportStage::Data && worldRank == 0 && gSettings.verbose && !gSettings.isPerfOutput()) {
        const auto transports = distributed ? info.originalRanks.size() : info.srcBuffers.size();
        if (stage == ReportStage::PostCopy && !distributed) {
            unsigned long long bytes = 0;
            for (size_t n : info.adjustedCopySizes) {
                ASSERT(n <= ULLONG_MAX - bytes);
                bytes += n;
            }
            output->recordPhaseDiagnostics("Payload per iteration=" + std::to_string(bytes) +
                                           " bytes, loops=" + std::to_string(info.loopCount) + "\n");
        }
        output->recordPhaseDiagnostics("Sample " + std::to_string(sample) + " checkpoint " +
                                       verificationStageName(stage) + " passed, transports=" +
                                       std::to_string(transports) + "\n");
    }
}
