/*
 * SPDX-FileCopyrightText: Copyright (c) 2021-2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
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

#include "memcpy.h"
#include "output.h"
#include "verify_utils.h"
#include "kernels.cuh"
// #include "vector_types.h"
#define WARMUP_COUNT 4
#include <cassert>
#include <sys/mman.h>

MemcpyBuffer::MemcpyBuffer(size_t bufferSize): buffer(nullptr), bufferSize(bufferSize) {}

HGdeviceptr MemcpyBuffer::getBuffer() const {
    return (HGdeviceptr)buffer;
}

size_t MemcpyBuffer::getBufferSize() const {
    return bufferSize;
}

// Derive a distinct non-zero source seed per buffer chunk to detect swapped/misrouted chunks.
static unsigned int getChunkVerifySrcSeed(size_t chunkIndex) {
    unsigned int seed = VERIFY_SRC_SEED ^ static_cast<unsigned int>(chunkIndex * 0x9E3779B9u);
    if (seed == 0 || seed == VERIFY_DST_SEED) {
        seed ^= 0xA5A55A5Au;
    }
    return seed;
}

void xorshift2MBPattern(unsigned int* buffer, unsigned int seed) {
    unsigned int oldValue = seed;
    unsigned int n = 0;
    for (n = 0; n < _2MiB / sizeof(unsigned int); n++) {
        unsigned int value = oldValue;
        value = value ^ (value << 13);
        value = value ^ (value >> 17);
        value = value ^ (value << 5);
        oldValue = value;
        buffer[n] = oldValue;
    }
}

void memsetPatternHelper(HGdeviceptr buffer, unsigned long long size, unsigned int seed, std::shared_ptr<NodeHelper> nodeHelper) {
    unsigned int* h_pattern;
    HGdeviceptr d_pattern;

    unsigned long long num_elements = size / sizeof(unsigned int);
    unsigned long long num_pattern_elements = _2MiB / sizeof(unsigned int);

    // Allocate 2MB of pattern
    HG_ASSERT(hgMemHostAlloc((void**)&h_pattern, sizeof(char) * _2MiB, HG_MEMHOSTALLOC_PORTABLE));
    xorshift2MBPattern(h_pattern, seed);

    // Copy the pattern to a device buffer
    HG_ASSERT(hgMemAlloc(&d_pattern, sizeof(char) * _2MiB));
    HG_ASSERT(hgMemcpyAsync(d_pattern, (HGdeviceptr)h_pattern, sizeof(char) * _2MiB, HG_STREAM_PER_THREAD));

    // Launch the memset kernel
    HG_ASSERT(memsetKernel(HG_STREAM_PER_THREAD, buffer, d_pattern, num_elements, num_pattern_elements));
    HG_ASSERT(nodeHelper->streamSynchronizeWrapper(HG_STREAM_PER_THREAD));

    HG_ASSERT(hgMemFreeHost((void*)h_pattern));
    HG_ASSERT(hgMemFree(d_pattern));
}

void memclearByWarpParity(HGdeviceptr buffer, unsigned long long size, bool clearOddWarpIndexed, std::shared_ptr<NodeHelper> nodeHelper) {
    HG_ASSERT(memclearKernelByWarpParity(HG_STREAM_PER_THREAD, buffer, size, clearOddWarpIndexed));
    HG_ASSERT(nodeHelper->streamSynchronizeWrapper(HG_STREAM_PER_THREAD));
}

void MemcpyInitiatorCE::memsetPattern(MemcpyDispatchInfo &info) const {
    for (int i = 0; i < info.srcBuffers.size(); i++) {
        HG_ASSERT(hgCtxSetCurrent(info.contexts[i]));
        memsetPatternHelper(info.dstBuffers[i]->getBuffer(), info.adjustedCopySizes[i], VERIFY_DST_SEED, info.nodeHelper);
        memsetPatternHelper(info.srcBuffers[i]->getBuffer(), info.adjustedCopySizes[i], getChunkVerifySrcSeed(info.verifyChunkIndices[i]), info.nodeHelper);
    }
}

// Reset destination buffers to VERIFY_DST_SEED after warmup so missed timed copies cannot pass verification.
void MemcpyInitiatorCE::resetDstPattern(MemcpyDispatchInfo &info) const {
    for (int i = 0; i < info.dstBuffers.size(); i++) {
        HG_ASSERT(hgCtxSetCurrent(info.contexts[i]));
        memsetPatternHelper(info.dstBuffers[i]->getBuffer(), info.adjustedCopySizes[i], VERIFY_DST_SEED, info.nodeHelper);
    }
}

void MemcpyInitiatorSM::memsetPattern(MemcpyDispatchInfo &info) const {
    for (int i = 0; i < info.srcBuffers.size(); i++) {
        HG_ASSERT(hgCtxSetCurrent(info.contexts[i]));
        memsetPatternHelper(info.dstBuffers[i]->getBuffer(), info.adjustedCopySizes[i], VERIFY_DST_SEED, info.nodeHelper);
        memsetPatternHelper(info.srcBuffers[i]->getBuffer(), info.adjustedCopySizes[i], getChunkVerifySrcSeed(info.verifyChunkIndices[i]), info.nodeHelper);
    }
}

void MemcpyInitiatorSM::resetDstPattern(MemcpyDispatchInfo &info) const {
    for (int i = 0; i < info.dstBuffers.size(); i++) {
        HG_ASSERT(hgCtxSetCurrent(info.contexts[i]));
        memsetPatternHelper(info.dstBuffers[i]->getBuffer(), info.adjustedCopySizes[i], VERIFY_DST_SEED, info.nodeHelper);
    }
}

void MemcpyInitiatorMulticastWrite::memsetPattern(MemcpyDispatchInfo &info) const {
    for (int i = 0; i < info.srcBuffers.size(); i++) {
        HG_ASSERT(hgCtxSetCurrent(info.contexts[i]));
        memsetPatternHelper(info.dstBuffers[i]->getBuffer(), info.adjustedCopySizes[i], VERIFY_DST_SEED, info.nodeHelper);
        memsetPatternHelper(info.srcBuffers[i]->getBuffer(), info.adjustedCopySizes[i], getChunkVerifySrcSeed(info.verifyChunkIndices[i]), info.nodeHelper);
    }
}

void MemcpyInitiatorMulticastWrite::resetDstPattern(MemcpyDispatchInfo &info) const {
    for (int i = 0; i < info.dstBuffers.size(); i++) {
        HG_ASSERT(hgCtxSetCurrent(info.contexts[i]));
        memsetPatternHelper(info.dstBuffers[i]->getBuffer(), info.adjustedCopySizes[i], VERIFY_DST_SEED, info.nodeHelper);
    }
}

void MemcpyInitiatorSMSplitWarp::memsetPattern(MemcpyDispatchInfo &info) const {
    for (int i = 0; i < info.srcBuffers.size(); i++) {
        HG_ASSERT(hgCtxSetCurrent(info.contexts[i]));
        const unsigned int chunkSeed = getChunkVerifySrcSeed(info.verifyChunkIndices[i]);
        memsetPatternHelper(info.dstBuffers[i]->getBuffer(), info.adjustedCopySizes[i], chunkSeed, info.nodeHelper);
        memsetPatternHelper(info.srcBuffers[i]->getBuffer(), info.adjustedCopySizes[i], chunkSeed, info.nodeHelper);
        memclearByWarpParity(info.dstBuffers[i]->getBuffer(), info.adjustedCopySizes[i], true /* clearOddWarpIndexed */, info.nodeHelper);
        memclearByWarpParity(info.srcBuffers[i]->getBuffer(), info.adjustedCopySizes[i], false /* clearOddWarpIndexed */, info.nodeHelper);
    }
}

void MemcpyInitiatorSMSplitWarp::resetDstPattern(MemcpyDispatchInfo &info) const {
    memsetPattern(info);
}

double MemcpyInitiatorCE::getAdjustedBandwidth(double bandwidth) {
    return bandwidth;
}

double MemcpyInitiatorSM::getAdjustedBandwidth(double bandwidth) {
    return bandwidth;
}

double MemcpyInitiatorMulticastWrite::getAdjustedBandwidth(double bandwidth) {
    return bandwidth;
}

double MemcpyInitiatorSMSplitWarp::getAdjustedBandwidth(double bandwidth) {
    // For split warp copies, we estimate bandwidth in each direction as 1/2 of measured bandwidth
    return bandwidth / 2;
}

// Add this new typedef for the comparison function pointer
typedef HGresult (*CompareKernelFunc)(HGstream, HGdeviceptr, HGdeviceptr, unsigned long long, unsigned int, HGdeviceptr);

// Which endpoint buffer the check reads after the copy (the bidirectional split-warp copy also
// writes back into src).
enum VerifyTarget {
    VERIFY_DST,
    VERIFY_SRC
};

// Verify that the buffer selected by 'target' matches the transferred pattern (expectedSeed).
// initSeed is that buffer's pre-fill pattern, used only for the failure report.
void memcmpPatternHelper(const MemcpyBuffer* srcBuf, const MemcpyBuffer* dstBuf, VerifyTarget target, unsigned long long size, unsigned int expectedSeed, unsigned int initSeed, CompareKernelFunc compareKernel, std::shared_ptr<NodeHelper> nodeHelper) {
    const MemcpyBuffer* verifiedBuf = (target == VERIFY_SRC) ? srcBuf : dstBuf;
    HGdeviceptr buffer = verifiedBuf->getBuffer();
    unsigned int* h_pattern;
    HGdeviceptr d_pattern;
    int h_errorFlag = 0;
    HGdeviceptr d_errorFlag;
    unsigned long long num_elements = size / sizeof(unsigned int);
    unsigned long long num_pattern_elements = _2MiB / sizeof(unsigned int);

    // Allocate 2MB of pattern
    HG_ASSERT(hgMemHostAlloc((void**)&h_pattern, sizeof(char) * _2MiB, HG_MEMHOSTALLOC_PORTABLE));
    xorshift2MBPattern(h_pattern, expectedSeed);
    HG_ASSERT(hgMemAlloc(&d_pattern, sizeof(char) * _2MiB));
    HG_ASSERT(hgMemcpyAsync(d_pattern, (HGdeviceptr)h_pattern, sizeof(char) * _2MiB, HG_STREAM_PER_THREAD));

    // setup error flag
    HG_ASSERT(hgMemAlloc(&d_errorFlag, sizeof(int)));
    HG_ASSERT(hgMemcpyAsync(d_errorFlag, (HGdeviceptr)&h_errorFlag, sizeof(int), HG_STREAM_PER_THREAD));

    // Optional SAILBW_VERIFY fault injection.
    verifyInjectFaultIfRequested(buffer, size, verifyLinkId(srcBuf), verifyLinkId(dstBuf), nodeHelper);

    // launch kernel to compare
    HG_ASSERT(compareKernel(HG_STREAM_PER_THREAD, buffer, d_pattern, num_elements, num_pattern_elements, d_errorFlag));
    HG_ASSERT(nodeHelper->streamSynchronizeWrapper(HG_STREAM_PER_THREAD));
    HG_ASSERT(hgMemcpyAsync((HGdeviceptr)&h_errorFlag, d_errorFlag, sizeof(int), HG_STREAM_PER_THREAD));
    HG_ASSERT(nodeHelper->streamSynchronizeWrapper(HG_STREAM_PER_THREAD));

    HG_ASSERT(hgMemFree(d_errorFlag));
    HG_ASSERT(hgMemFree(d_pattern));

    if (h_errorFlag != 0) {
        // Regenerate the verified buffer's pre-fill pattern for the report; split-warp buffers were
        // half-cleared by warp parity, so no per-word init pattern exists for them.
        unsigned int* h_initPattern = nullptr;
        if (initSeed != expectedSeed) {
            HG_ASSERT(hgMemHostAlloc((void**)&h_initPattern, sizeof(char) * _2MiB, HG_MEMHOSTALLOC_PORTABLE));
            xorshift2MBPattern(h_initPattern, initSeed);
        }
        verifyReportFailure(srcBuf, dstBuf, verifiedBuf, h_pattern, h_initPattern, num_elements, num_pattern_elements);
        if (h_initPattern != nullptr) {
            HG_ASSERT(hgMemFreeHost((void*)h_initPattern));
        }
    }
    HG_ASSERT(hgMemFreeHost((void*)h_pattern));
    ASSERT(h_errorFlag == 0);
}

void MemcpyInitiatorCE::memcmpPattern(MemcpyDispatchInfo &info) const {
    for (int i = 0; i < info.srcBuffers.size(); i++) {
        HG_ASSERT(hgCtxSetCurrent(info.contexts[i]));
        memcmpPatternHelper(info.srcBuffers[i], info.dstBuffers[i], VERIFY_DST, info.adjustedCopySizes[i], getChunkVerifySrcSeed(info.verifyChunkIndices[i]), VERIFY_DST_SEED, memcmpKernel, info.nodeHelper);
    }
}

void MemcpyInitiatorSM::memcmpPattern(MemcpyDispatchInfo &info) const {
    for (int i = 0; i < info.srcBuffers.size(); i++) {
        HG_ASSERT(hgCtxSetCurrent(info.contexts[i]));
        memcmpPatternHelper(info.srcBuffers[i], info.dstBuffers[i], VERIFY_DST, info.adjustedCopySizes[i], getChunkVerifySrcSeed(info.verifyChunkIndices[i]), VERIFY_DST_SEED, memcmpKernel, info.nodeHelper);
    }
}

void MemcpyInitiatorMulticastWrite::memcmpPattern(MemcpyDispatchInfo &info) const {
    for (int i = 0; i < info.srcBuffers.size(); i++) {
        HG_ASSERT(hgCtxSetCurrent(info.contexts[i]));
        memcmpPatternHelper(info.srcBuffers[i], info.dstBuffers[i], VERIFY_DST, info.adjustedCopySizes[i], getChunkVerifySrcSeed(info.verifyChunkIndices[i]), VERIFY_DST_SEED, multicastMemcmpKernel, info.nodeHelper);
    }
}

void MemcpyInitiatorSMSplitWarp::memcmpPattern(MemcpyDispatchInfo &info) const {
    for (int i = 0; i < info.srcBuffers.size(); i++) {
        HG_ASSERT(hgCtxSetCurrent(info.contexts[i]));
        const unsigned int chunkSeed = getChunkVerifySrcSeed(info.verifyChunkIndices[i]);
        // src and dst buffer contents must match after the bidirectional split warp copy
        memcmpPatternHelper(info.srcBuffers[i], info.dstBuffers[i], VERIFY_DST, info.adjustedCopySizes[i], chunkSeed, chunkSeed, memcmpKernel, info.nodeHelper);
        memcmpPatternHelper(info.srcBuffers[i], info.dstBuffers[i], VERIFY_SRC, info.adjustedCopySizes[i], chunkSeed, chunkSeed, memcmpKernel, info.nodeHelper);
    }
}

int MemcpyBuffer::getMPIRank() const {
    return -1;
}

HGresult MemcpyBuffer::streamSynchronizeWrapper(HGstream stream) const {
    return hgStreamSynchronize(stream);
}

HostBuffer::HostBuffer(size_t bufferSize, int targetDeviceId): MemcpyBuffer(bufferSize) {
    HGcontext targetCtx = nullptr;

    // Before allocating host memory, set correct NUMA affinity
    setOptimalCpuAffinity(targetDeviceId);
    HG_ASSERT(hgDevicePrimaryCtxRetain(&targetCtx, targetDeviceId));
    HG_ASSERT(hgCtxSetCurrent(targetCtx));

    if (gSettings.useHugePages) {
        buffer = aligned_alloc(2 * 1024 * 1024, bufferSize);
        int err = madvise(buffer, bufferSize, MADV_HUGEPAGE);
        ASSERT(err == 0);
        HG_ASSERT(hgMemHostRegister(buffer, bufferSize, HG_MEMHOSTREGISTER_PORTABLE));
        VERBOSE << "Allocated THP memory [" << buffer << ", " << (void*)((char*)buffer + bufferSize)
                << ") size " << bufferSize << "\n";
    } else {
        HG_ASSERT(hgMemHostAlloc(&buffer, bufferSize, HG_MEMHOSTALLOC_PORTABLE));
    }
}

HostBuffer::~HostBuffer() {
    if (isMemoryOwnedByHGGC(buffer)) {
        if (gSettings.useHugePages) {
            HG_ASSERT(hgMemHostUnregister(buffer));
            free(buffer);
        } else {
            HG_ASSERT(hgMemFreeHost(buffer));
        }
    } else {
        free(buffer);
    }
}

// Host nodes don't have a context, return null
HGcontext HostBuffer::getPrimaryCtx() const {
    return nullptr;
}

// Host buffers always return zero as they always represent one row in the bandwidth matrix
int HostBuffer::getBufferIdx() const {
    return 0;
}

bool HostBuffer::isDeviceBuffer() const {
    return false;
}

std::string HostBuffer::getBufferString() const {
    return "Host";
}

DeviceBuffer::DeviceBuffer(size_t bufferSize, int deviceIdx): MemcpyBuffer(bufferSize), deviceIdx(deviceIdx) {
    HG_ASSERT(hgDevicePrimaryCtxRetain(&primaryCtx, deviceIdx));
    HG_ASSERT(hgCtxSetCurrent(primaryCtx));
    HG_ASSERT(hgMemAlloc((HGdeviceptr*)&buffer, bufferSize));
}

DeviceBuffer::~DeviceBuffer() {
    HG_ASSERT(hgCtxSetCurrent(primaryCtx));
    HG_ASSERT(hgMemFree((HGdeviceptr)buffer));
    HG_ASSERT(hgDevicePrimaryCtxRelease(deviceIdx));
}

HGcontext DeviceBuffer::getPrimaryCtx() const {
    return primaryCtx;
}

int DeviceBuffer::getBufferIdx() const {
    return deviceIdx;
}

bool DeviceBuffer::isDeviceBuffer() const {
    return true;
}

std::string DeviceBuffer::getBufferString() const {
    return "Device " + std::to_string(deviceIdx);
}

bool DeviceBuffer::enablePeerAccess(const DeviceBuffer &peerBuffer) {
    int canAccessPeer = 0;
    HG_ASSERT(hgDeviceCanAccessPeer(&canAccessPeer, getBufferIdx(), peerBuffer.getBufferIdx()));
    if (canAccessPeer) {
        HGresult res;
        HG_ASSERT(hgCtxSetCurrent(peerBuffer.getPrimaryCtx()));
        res = hgCtxEnablePeerAccess(getPrimaryCtx(), 0);
        if (res != HGGC_ERROR_PEER_ACCESS_ALREADY_ENABLED)
            HG_ASSERT(res);

        HG_ASSERT(hgCtxSetCurrent(getPrimaryCtx()));
        res = hgCtxEnablePeerAccess(peerBuffer.getPrimaryCtx(), 0);
        if (res != HGGC_ERROR_PEER_ACCESS_ALREADY_ENABLED)
            HG_ASSERT(res);

        return true;
    }
    return false;
}

DeviceBufferVm::DeviceBufferVm(size_t bufferSize, int deviceIdx) : MemcpyBuffer(bufferSize), deviceIdx(deviceIdx), handle(0), gidHandle(0) {
    HG_ASSERT(hgDevicePrimaryCtxRetain(&primaryCtx, deviceIdx));
    HG_ASSERT(hgCtxSetCurrent(primaryCtx));

    HGmemAllocationProp prop = {};
    prop.type = HG_MEM_ALLOCATION_TYPE_PINNED;
    prop.location.type = HG_MEM_LOCATION_TYPE_DEVICE;
    prop.location.id = deviceIdx;
    size_t granularity;
    HG_ASSERT(hgMemGetAllocationGranularity(&granularity, &prop, HG_MEM_ALLOC_GRANULARITY_MINIMUM));
    // Ensure size matches granularity requirements for the allocation
    allocationSize = ROUND_UP(bufferSize, granularity);
    
    if (ppuVpipeIdEnable) {
        // Allocate gid memory
        HG_ASSERT(EitTableProvider::hgMemCreateEx(&gidHandle, allocationSize, &prop, HG_MEM_CREATE_COPY_PRIMITIVE));
        HG_ASSERT(hgMemAddressReserve((HGdeviceptr *)&gidBuffer, allocationSize, 0, 0, 0));
        HG_ASSERT(hgMemMap((HGdeviceptr)gidBuffer, allocationSize, 0, gidHandle, 0));

        HGmemAccessDesc gidAccessDesc = {};
        gidAccessDesc.location.type = HG_MEM_LOCATION_TYPE_DEVICE;
        gidAccessDesc.location.id = deviceIdx;
        gidAccessDesc.flags = HG_MEM_ACCESS_FLAGS_PROT_READWRITE;
        HG_ASSERT(hgMemSetAccess((HGdeviceptr)gidBuffer, allocationSize, &gidAccessDesc, 1));
    }
    // Allocate physical memory
    HG_ASSERT(hgMemCreate(&handle, allocationSize, &prop, 0));
    HG_ASSERT(hgMemAddressReserve((HGdeviceptr *)&buffer, allocationSize, 0, 0, 0));
    HG_ASSERT(hgMemMap((HGdeviceptr)buffer, allocationSize, 0, handle, 0));

    HGmemAccessDesc accessDesc = {};
    accessDesc.location.type = HG_MEM_LOCATION_TYPE_DEVICE;
    accessDesc.location.id = deviceIdx;
    accessDesc.flags = HG_MEM_ACCESS_FLAGS_PROT_READWRITE;
    HG_ASSERT(hgMemSetAccess((HGdeviceptr)buffer, allocationSize, &accessDesc, 1));
}

DeviceBufferVm::~DeviceBufferVm() {
    HG_ASSERT(hgCtxSetCurrent(primaryCtx));
    HG_ASSERT(hgMemUnmap((HGdeviceptr)buffer, allocationSize));
    HG_ASSERT(hgMemRelease(handle));
    HG_ASSERT(hgMemAddressFree((HGdeviceptr)buffer, allocationSize));

    if (ppuVpipeIdEnable) {
        HG_ASSERT(hgMemUnmap((HGdeviceptr)gidBuffer, allocationSize));
        HG_ASSERT(hgMemRelease(gidHandle));
        HG_ASSERT(hgMemAddressFree((HGdeviceptr)gidBuffer, allocationSize));
    }

    HG_ASSERT(hgDevicePrimaryCtxRelease(deviceIdx));
}

HGcontext DeviceBufferVm::getPrimaryCtx() const {
    return primaryCtx;
}

HGdeviceptr DeviceBufferVm::getGidBuffer() const {
    return (HGdeviceptr)gidBuffer;
}

int DeviceBufferVm::getBufferIdx() const {
    return deviceIdx;
}

bool DeviceBufferVm::isDeviceBuffer() const {
    return true;
}

std::string DeviceBufferVm::getBufferString() const {
    return "DeviceVm " + std::to_string(deviceIdx);
}

bool DeviceBufferVm::enableReadOnlyAccessFromPeer(const DeviceBufferVm &peerBuffer) {
    int canAccessPeer = 0;
    HG_ASSERT(hgDeviceCanAccessPeer(&canAccessPeer, getBufferIdx(), peerBuffer.getBufferIdx()));
    if (canAccessPeer) {
        HG_ASSERT(hgCtxSetCurrent(peerBuffer.getPrimaryCtx()));
        HGmemAccessDesc accessDesc = {};
        accessDesc.location.type = HG_MEM_LOCATION_TYPE_DEVICE;
        accessDesc.location.id = deviceIdx;
        accessDesc.flags = HG_MEM_ACCESS_FLAGS_PROT_READWRITE;
        HG_ASSERT(hgMemSetAccess(peerBuffer.getBuffer(), peerBuffer.allocationSize, &accessDesc, 1));

        return true;
    }
    return false;
}

MemcpyDescriptor::MemcpyDescriptor(const MemcpyBuffer* dstBuffer, const MemcpyBuffer* srcBuffer, HGstream mainstream, HGstream die0stream, HGstream die1stream, 
                                    size_t copySize, unsigned long long loopCount, const IcnReadConfig& icnReadConfig) :
    dstBuffer(dstBuffer), srcBuffer(srcBuffer), mainstream(mainstream), die0stream(die0stream), die1stream(die1stream), copySize(copySize), loopCount(loopCount), icnReadConfig(icnReadConfig) {}

MemcpyOperation::MemcpyOperation(unsigned long long loopCount, MemcpyInitiator* memcpyInitiator, ContextPreference ctxPreference, BandwidthValue bandwidthValue) :
    MemcpyOperation(loopCount, memcpyInitiator, new NodeHelperSingle(), ctxPreference, bandwidthValue) {}

MemcpyOperation::MemcpyOperation(unsigned long long loopCount, MemcpyInitiator* memcpyInitiator, NodeHelper* nodeHelper, ContextPreference ctxPreference, BandwidthValue bandwidthValue) :
        ctxPreference(ctxPreference), loopCount(loopCount), memcpyInitiator(memcpyInitiator), nodeHelper(nodeHelper), bandwidthValue(bandwidthValue) {
    procMask = (size_t *)calloc(1, PROC_MASK_SIZE);
    PROC_MASK_SET(procMask, getFirstEnabledCPU());
}

MemcpyOperation::~MemcpyOperation() {
    PROC_MASK_CLEAR(procMask, 0);
    free(procMask);
}

double MemcpyOperation::doMemcpy(const MemcpyBuffer &srcBuffer, const MemcpyBuffer &dstBuffer) {
    std::vector<const MemcpyBuffer*> srcBuffers = {&srcBuffer};
    std::vector<const MemcpyBuffer*> dstBuffers = {&dstBuffer};
    return doMemcpy(srcBuffers, dstBuffers);
}

MemcpyDispatchInfo::MemcpyDispatchInfo(P2PType p2pType, bool isSingleDie, std::vector<HGcontext> contexts, std::vector<const MemcpyBuffer*> srcBuffers,
                                       std::vector<const MemcpyBuffer*> dstBuffers, std::vector<int> originalRanks,
                                       std::vector<size_t> verifyChunkIndices, const IcnReadConfig& icnReadConfig) :
    p2pType(p2pType), isSingleDie(isSingleDie), icnReadConfig(icnReadConfig), contexts(contexts), srcBuffers(srcBuffers), dstBuffers(dstBuffers), originalRanks(originalRanks), verifyChunkIndices(std::move(verifyChunkIndices)) {
    if (this->verifyChunkIndices.empty()) {
        this->verifyChunkIndices.resize(this->srcBuffers.size());
        for (size_t i = 0; i < this->srcBuffers.size(); ++i) {
            this->verifyChunkIndices[i] = i;
        }
    }
    ASSERT(this->verifyChunkIndices.size() == this->srcBuffers.size());
}

void MemcpyDispatchInfo::initInfo(const std::shared_ptr<MemcpyInitiator>& memcpyInitiator) {
    size_t buffSize = srcBuffers.size();
    if (buffSize == 0) return;

    adjustedCopySizes.resize(buffSize);
    bool use_bulk = !gSettings.useNormalCopy && dstBuffers[0]->isDeviceBuffer() && srcBuffers[0]->isDeviceBuffer();
    P2PType p2pType = memcpyInitiator->getP2PType();
    if (p2pType == P2PType::CE && sm >= 89 && !icnReadConfig.useSingleLinkForIcnRead) {
        die0streams.resize(buffSize);
        die1streams.resize(buffSize);
        die0StartFlags.resize(buffSize);
        die0StopFlags.resize(buffSize);
        die1StartFlags.resize(buffSize);
        die1StopFlags.resize(buffSize);

        bool isRead = (contexts[0] == dstBuffers[0]->getPrimaryCtx());
#ifdef MULTINODE
        if (!allSrcBuffers.empty()) isRead = isPeerRead;
#endif

        for (int i = 0; i < buffSize; i++) {
            HG_ASSERT(hgCtxSetCurrent(contexts[i]));
            // allocate the per simultaneous copy resources
            HG_ASSERT(hgStreamCreate(&die0streams[i], HG_STREAM_NON_BLOCKING));
            HG_ASSERT(hgStreamCreate(&die1streams[i], HG_STREAM_NON_BLOCKING));
            HG_ASSERT(hgEventCreate(&die0StartFlags[i], HG_EVENT_DEFAULT));
            HG_ASSERT(hgEventCreate(&die0StopFlags[i], HG_EVENT_DEFAULT));
            HG_ASSERT(hgEventCreate(&die1StartFlags[i], HG_EVENT_DEFAULT));
            HG_ASSERT(hgEventCreate(&die1StopFlags[i], HG_EVENT_DEFAULT));
            
            // bind streams to special vpipe id
            if (icnReadConfig.enableVpipeIdReadOptimize && isRead && !gSettings.disableVm) {
                int linkIdx = i % PPU_ICN_LINK_PER_DIE();
                HG_ASSERT(EitTableProvider::setStreamToVpipeId(die0streams[i], dstBuffers[i]->getGidBuffer(), linkIdx));
                HG_ASSERT(EitTableProvider::setStreamToVpipeId(die1streams[i], dstBuffers[i]->getGidBuffer(), linkIdx));
            }

            // Get the final copy size that will be used.
            // CE and SM copy sizes will differ due to possible truncation
            // during SM copies.
            adjustedCopySizes[i] = memcpyInitiator->getAdjustedCopySize(srcBuffers[i]->getBufferSize(), dstBuffers[i]->getBufferSize(), die0streams[i], use_bulk);
        }
    } else {
        mainstreams.resize(buffSize);
        mainStartFlags.resize(buffSize);
        mainStopFlags.resize(buffSize);

        for (int i = 0; i < buffSize; i++) {
            HG_ASSERT(hgCtxSetCurrent(contexts[i]));
            // allocate the per simultaneous copy resources
            HG_ASSERT(hgStreamCreate(&mainstreams[i], HG_STREAM_NON_BLOCKING));
            HG_ASSERT(hgEventCreate(&mainStartFlags[i], HG_EVENT_DEFAULT));
            HG_ASSERT(hgEventCreate(&mainStopFlags[i], HG_EVENT_DEFAULT));

            // single stream binds to special vpipe id
            if(icnReadConfig.useSingleLinkForIcnRead && sm >= 89 && !gSettings.disableVm) {
                int linkIdx = GET_ICN_LINK_NUMBER();
                // bind to special ring buffer
                if (linkIdx <= PPU_ICN_LINK_PER_DIE()-1) {
                    HG_ASSERT(EitTableProvider::setStreamToRingId(mainstreams[i], PPU_DIE0_DMA_RING_ID_BASE)); // DIE0 ring
                } else if (linkIdx <= PPU_ICN_LINK()-1) {
                    HG_ASSERT(EitTableProvider::setStreamToRingId(mainstreams[i], PPU_DIE1_DMA_RING_ID_BASE)); // DIE1 ring
                } else {
                    std::printf("Invalid link id: %u, valid range is 0-%u \n", linkIdx, PPU_ICN_LINK() - 1);
                    ASSERT(false);
                }
                // bind to link number
                HG_ASSERT(EitTableProvider::setStreamToVpipeId(mainstreams[i], dstBuffers[i]->getGidBuffer(), static_cast<uint32_t>(linkIdx)));
            }
            // Get the final copy size that will be used.
            // CE and SM copy sizes will differ due to possible truncation
            // during SM copies.
            adjustedCopySizes[i] = memcpyInitiator->getAdjustedCopySize(srcBuffers[i]->getBufferSize(), dstBuffers[i]->getBufferSize(), mainstreams[i], use_bulk);
        }
    }
}

void MemcpyDispatchInfo::freeInfo(const std::shared_ptr<MemcpyInitiator>& memcpyInitiator) {
    P2PType p2pType = memcpyInitiator->getP2PType();

    if (p2pType == P2PType::CE && sm >= 89 && !icnReadConfig.useSingleLinkForIcnRead) {
        for (int i = 0; i < srcBuffers.size(); i++) {
            HG_ASSERT(hgStreamDestroy(die0streams[i]));
            HG_ASSERT(hgStreamDestroy(die1streams[i]));
            HG_ASSERT(hgEventDestroy(die0StartFlags[i]));
            HG_ASSERT(hgEventDestroy(die0StopFlags[i]));
            HG_ASSERT(hgEventDestroy(die1StartFlags[i]));
            HG_ASSERT(hgEventDestroy(die1StopFlags[i]));
        }
    } else {
        for (int i = 0; i < srcBuffers.size(); i++) {
            HG_ASSERT(hgStreamDestroy(mainstreams[i]));
            HG_ASSERT(hgEventDestroy(mainStartFlags[i]));
            HG_ASSERT(hgEventDestroy(mainStopFlags[i]));
        }
    }
}

void MemcpyDispatchInfo::sync(int buffIdx) {
    const auto *pairHandler = nodeHelper ? nodeHelper->getPairSampleHandler() : nullptr;
    const bool isConcurrent = pairHandler && pairHandler->isConcurrent();
    if (p2pType == P2PType::CE && sm >= 89 && !icnReadConfig.useSingleLinkForIcnRead) {
        HG_ASSERT(isConcurrent ? nodeHelper->streamSynchronizeWrapper(die0streams[buffIdx]) : hgStreamSynchronize(die0streams[buffIdx]));
        if (!isSingleDie) {
            HG_ASSERT(isConcurrent ? nodeHelper->streamSynchronizeWrapper(die1streams[buffIdx]) : hgStreamSynchronize(die1streams[buffIdx]));
        }
    } else {
        HG_ASSERT(isConcurrent ? nodeHelper->streamSynchronizeWrapper(mainstreams[buffIdx]) : hgStreamSynchronize(mainstreams[buffIdx]));
    }
}

void MemcpyDispatchInfo::recordStart(int buffIdx) {
    if (p2pType == P2PType::CE  && sm >= 89 && !icnReadConfig.useSingleLinkForIcnRead) {
        HG_ASSERT(hgEventRecord(die0StartFlags[buffIdx], die0streams[buffIdx]));
        if (!isSingleDie) {
            HG_ASSERT(hgEventRecord(die1StartFlags[buffIdx], die1streams[buffIdx]));
        }
    } else {
        HG_ASSERT(hgEventRecord(mainStartFlags[buffIdx], mainstreams[buffIdx]));
    }
}

void MemcpyDispatchInfo::recordStop(int buffIdx) {
    if (p2pType == P2PType::CE && sm >= 89 && !icnReadConfig.useSingleLinkForIcnRead) {
        HG_ASSERT(hgEventRecord(die0StopFlags[buffIdx], die0streams[buffIdx]));
        if (!isSingleDie) {
            HG_ASSERT(hgEventRecord(die1StopFlags[buffIdx], die1streams[buffIdx]));
        }
    } else {
        HG_ASSERT(hgEventRecord(mainStopFlags[buffIdx], mainstreams[buffIdx]));
    }
}

void MemcpyDispatchInfo::waitStart(int buffIdx, int waitIdx) {
    if (p2pType == P2PType::CE && sm >= 89 && !icnReadConfig.useSingleLinkForIcnRead) {
        HG_ASSERT(hgStreamWaitEvent(die0streams[buffIdx], die0StartFlags[waitIdx], 0));
        if (!isSingleDie) {
            HG_ASSERT(hgStreamWaitEvent(die1streams[buffIdx], die1StartFlags[waitIdx], 0));
        }
    } else {
        HG_ASSERT(hgStreamWaitEvent(mainstreams[buffIdx], mainStartFlags[waitIdx], 0));
    }
}

void MemcpyDispatchInfo::waitStop(int buffIdx, int waitIdx) {
    if (p2pType == P2PType::CE && sm >= 89 && !icnReadConfig.useSingleLinkForIcnRead) {
        HG_ASSERT(hgStreamWaitEvent(die0streams[buffIdx], die0StopFlags[waitIdx], 0));
        if (!isSingleDie) {
            HG_ASSERT(hgStreamWaitEvent(die1streams[buffIdx], die1StopFlags[waitIdx], 0));
        }
    } else {
        HG_ASSERT(hgStreamWaitEvent(mainstreams[buffIdx], mainStopFlags[waitIdx], 0));
    }
}

void MemcpyDispatchInfo::elapsedTime(int buffIdx, double *bandwidth, unsigned long long loopCount) {
    const bool useDieEvents = p2pType == P2PType::CE && sm >= 89 && !icnReadConfig.useSingleLinkForIcnRead;
    const bool measureDie1 = useDieEvents && !isSingleDie;
    const auto &startFlags = useDieEvents ? die0StartFlags : mainStartFlags;
    const auto &stopFlags = useDieEvents ? die0StopFlags : mainStopFlags;
    float firstTimeMs = 0.0f, die1TimeMs = 0.0f;
    HG_ASSERT(hgEventElapsedTime(&firstTimeMs, startFlags[buffIdx], stopFlags[buffIdx]));
    if (measureDie1) {
        HG_ASSERT(hgEventElapsedTime(&die1TimeMs, die1StartFlags[buffIdx], die1StopFlags[buffIdx]));
    }

    const bool valid = std::isfinite(firstTimeMs) && firstTimeMs > 0.0f &&
                       (!measureDie1 || (std::isfinite(die1TimeMs) && die1TimeMs > 0.0f));
    if (!valid) {
        auto *pairHandler = nodeHelper ? nodeHelper->getPairSampleHandler() : nullptr;
        ASSERT(pairHandler != nullptr && "invalid copy event duration");
        std::ostringstream report;
        report << srcBuffers[buffIdx]->getBufferString() << " -> " << dstBuffers[buffIdx]->getBufferString()
               << ", executor=" << worldRank << (useDieEvents ? ", die0_ms=" : ", main_ms=") << firstTimeMs;
        if (measureDie1) report << ", die1_ms=" << die1TimeMs;
        pairHandler->recordInvalidEventTiming(report.str());
        *bandwidth = 0;
        return;
    }
    const float elapsedMs = measureDie1 ? std::max(firstTimeMs, die1TimeMs) : firstTimeMs;
    *bandwidth = (static_cast<double>(adjustedCopySizes[buffIdx]) * loopCount * 1000.0) / elapsedMs;
}

NodeHelperSingle::NodeHelperSingle() {
    HG_ASSERT(hgMemHostAlloc((void **)&blockingVarHost, sizeof(*blockingVarHost), HG_MEMHOSTALLOC_PORTABLE));
}

NodeHelperSingle::~NodeHelperSingle() {
    HG_ASSERT(hgMemFreeHost((void*)blockingVarHost));
}

MemcpyDispatchInfo NodeHelperSingle::dispatchMemcpy(const std::vector<const MemcpyBuffer*> &srcBuffers, const std::vector<const MemcpyBuffer*> &dstBuffers,
                                                    P2PType p2pType, ContextPreference ctxPreference) {
    std::vector<HGcontext> contexts(srcBuffers.size());

    for (int i = 0; i < srcBuffers.size(); i++) {
        // prefer source context
        if (ctxPreference == PREFER_SRC_CONTEXT && srcBuffers[i]->getPrimaryCtx() != nullptr) {
            contexts[i] = srcBuffers[i]->getPrimaryCtx();
        } else if (dstBuffers[i]->getPrimaryCtx() != nullptr) {
            contexts[i] = dstBuffers[i]->getPrimaryCtx();
        }
    }

    return MemcpyDispatchInfo(p2pType, gSettings.isSingleDie, contexts, srcBuffers, dstBuffers);
}

double NodeHelperSingle::calculateTotalBandwidth(double totalTime, double totalSize, size_t loopCount) {
    return (totalSize * loopCount * 1000ull * 1000ull) / totalTime;
}

double NodeHelperSingle::calculateSumBandwidth(std::vector<PerformanceStatistic> &bandwidthStats) {
    double sum = 0.0;
    for (auto stat : bandwidthStats) {
        sum += stat.returnAppropriateMetric() * 1e-9;
    }
    return sum;
}

double NodeHelperSingle::calculateFirstBandwidth(std::vector<PerformanceStatistic> &bandwidthStats) {
    return bandwidthStats[0].returnAppropriateMetric() * 1e-9;
}

std::vector<double> NodeHelperSingle::calculateVectorBandwidth(std::vector<double> &results, std::vector<int> originalRanks) {
    return results;
}

void NodeHelperSingle::synchronizeProcess() {
    // NOOP
}

HGresult NodeHelperSingle::streamSynchronizeWrapper(HGstream stream) const {
    return hgStreamSynchronize(stream);
}

void NodeHelperSingle::streamBlockerReset() {
    *blockingVarHost = 0;
}

void NodeHelperSingle::streamBlockerRelease() {
    *blockingVarHost = 1;
}

void NodeHelperSingle::streamBlockerBlock(HGstream mainstream, HGstream die0stream, HGstream die1stream) {
    // start the spin kernel on the stream
    HG_ASSERT(spinKernel(blockingVarHost, mainstream, die0stream, die1stream));
}

double MemcpyOperation::doMemcpy(const std::vector<const MemcpyBuffer*> &srcBuffers, const std::vector<const MemcpyBuffer*> &dstBuffers) {
    MemcpyDispatchInfo dispatchInfo = nodeHelper->dispatchMemcpy(srcBuffers, dstBuffers, memcpyInitiator->getP2PType(), ctxPreference);
    dispatchInfo.icnReadConfig = icnReadConfig;
    auto result = doMemcpyCore(dispatchInfo);
    return result[0];
}

std::vector<double> MemcpyOperation::doMemcpyVector(const std::vector<const MemcpyBuffer*> &srcBuffers, const std::vector<const MemcpyBuffer*> &dstBuffers, size_t copiesPerResult) {
    ASSERT(copiesPerResult > 0);
    ASSERT(srcBuffers.size() == dstBuffers.size());
    ASSERT(srcBuffers.size() % copiesPerResult == 0);
    MemcpyDispatchInfo dispatchInfo = nodeHelper->dispatchMemcpy(srcBuffers, dstBuffers, memcpyInitiator->getP2PType(), ctxPreference);
    ASSERT(dispatchInfo.srcBuffers.size() % copiesPerResult == 0);
    ASSERT(dispatchInfo.originalRanks.size() % copiesPerResult == 0);
    for (size_t i = 0; i < dispatchInfo.originalRanks.size(); i += copiesPerResult) {
        for (size_t j = 1; j < copiesPerResult; ++j) {
            ASSERT(dispatchInfo.originalRanks[i + j] == dispatchInfo.originalRanks[i]);
        }
    }
    dispatchInfo.icnReadConfig = icnReadConfig;
    auto results = doMemcpyCore(dispatchInfo, copiesPerResult);
    if (copiesPerResult > 1) {
        for (size_t i = 0; i < dispatchInfo.originalRanks.size(); i += copiesPerResult) {
            dispatchInfo.originalRanks[i / copiesPerResult] = dispatchInfo.originalRanks[i];
        }
        dispatchInfo.originalRanks.resize(dispatchInfo.originalRanks.size() / copiesPerResult);
    }

    return nodeHelper->calculateVectorBandwidth(results, dispatchInfo.originalRanks);
}

void MemcpyOperation::recordCoefficientOfVariation(double cv) {
    if (cv > worstCoeffOfVariation_) {
        worstCoeffOfVariation_ = cv;
    }
}

std::vector<double> MemcpyOperation::doMemcpyCore(MemcpyDispatchInfo &info, size_t copiesPerResult) {
    ASSERT(copiesPerResult > 0);
    ASSERT(info.srcBuffers.size() == info.dstBuffers.size());
    ASSERT(info.srcBuffers.size() == info.contexts.size());
    ASSERT(info.srcBuffers.size() % copiesPerResult == 0);

    std::vector<PerformanceStatistic> bandwidthStats(info.srcBuffers.size() / copiesPerResult);
    const bool usesCeDieStreams = memcpyInitiator->getP2PType() == P2PType::CE && sm >= 89 && !info.icnReadConfig.useSingleLinkForIcnRead;
    PerformanceStatistic totalBandwidth;
    PerformanceStatistic sumBandwidthStat;
    HGevent totalStart;
    HGevent totalEnd;

    info.loopCount = loopCount;
    info.copiesPerResult = copiesPerResult;
    info.initInfo(memcpyInitiator);
    info.nodeHelper = nodeHelper;
    if (info.contexts.size() > 0) {
        HG_ASSERT(hgCtxSetCurrent(info.contexts[0]));
    }
    // If no memcpy operations are happening on this node, let's still record totalStart and totalEnd event to simplify code
    HG_ASSERT(hgEventCreate(&totalStart, HG_EVENT_DEFAULT));
    HG_ASSERT(hgEventCreate(&totalEnd, HG_EVENT_DEFAULT));

    auto *pairHandler = nodeHelper->getPairSampleHandler();
    const bool verifyPairWarmup = pairHandler && !gSettings.skipVerification;
    const bool usesTotalBandwidth = bandwidthValue == BandwidthValue::TOTAL_BW ||
                                    bandwidthValue == BandwidthValue::PAIR_TOTAL_BW;
    if (bandwidthValue == BandwidthValue::PAIR_TOTAL_BW) {
        ASSERT(pairHandler != nullptr);
        ASSERT(info.srcBuffers.empty() || info.srcBuffers.size() == copiesPerResult);
    }
    std::string pairSampleError;
    // This loop is for sampling the testcase (which itself has a loop count)
    for (unsigned int sampleIndex = 0; sampleIndex < gSettings.averageLoopCount; sampleIndex++) {
        if (pairHandler != nullptr) {
            pairSampleError = pairHandler->preparePairSample(info, sampleIndex + 1);
            if (!pairSampleError.empty()) {
                break;
            }
        } else {
            nodeHelper->streamBlockerReset();
            memcpyInitiator->memsetPattern(info);
        }
        auto enqueueCopyStartWait = [&](size_t i) {
            if (usesCeDieStreams) nodeHelper->streamBlockerBlock(nullptr, info.die0streams[i], info.die1streams[i]);
            else nodeHelper->streamBlockerBlock(info.mainstreams[i], nullptr, nullptr);
        };
        for (size_t i = 0; i < info.srcBuffers.size(); ++i) {
            HG_ASSERT(hgCtxSetCurrent(info.contexts[i]));
            MemcpyDescriptor desc(info.dstBuffers[i], info.srcBuffers[i],
                                  usesCeDieStreams ? nullptr : info.mainstreams[i],
                                  usesCeDieStreams ? info.die0streams[i] : nullptr,
                                  usesCeDieStreams ? info.die1streams[i] : nullptr,
                                  info.srcBuffers[i]->getBufferSize(), WARMUP_COUNT, info.icnReadConfig);
            const size_t warmupBytes = memcpyInitiator->memcpyFunc(desc, nullptr);
            if (pairHandler) ASSERT(warmupBytes == info.adjustedCopySizes[i]);
        }

        // A warmup already writes the expected payload. Verify it and restore the
        // destination marker on its owner before queuing the timed work.
        if (pairHandler) {
            if (verifyPairWarmup) {
                pairSampleError = pairHandler->verifyWarmupAndResetDestinations(info);
                if (!pairSampleError.empty()) break;
            } else {
                for (size_t i = 0; i < info.srcBuffers.size(); ++i) {
                    HG_ASSERT(hgCtxSetCurrent(info.contexts[i]));
                    info.sync(i);
                }
                nodeHelper->synchronizeProcess();
            }
            for (size_t i = 0; i < info.srcBuffers.size(); ++i) {
                HG_ASSERT(hgCtxSetCurrent(info.contexts[i]));
                enqueueCopyStartWait(i);
            }
        } else {
            for (size_t i = 0; i < info.srcBuffers.size(); ++i) {
                HG_ASSERT(hgCtxSetCurrent(info.contexts[i]));
                info.sync(i);
            }
            nodeHelper->synchronizeProcess();

            if (!gSettings.skipVerification) {
                memcpyInitiator->resetDstPattern(info);
                nodeHelper->synchronizeProcess();
            }

            for (size_t i = 0; i < info.srcBuffers.size(); ++i) {
                HG_ASSERT(hgCtxSetCurrent(info.contexts[i]));
                enqueueCopyStartWait(i);
            }
        }

        if (info.srcBuffers.size() > 0) {
            HG_ASSERT(hgCtxSetCurrent(info.contexts[0]));
            if (usesCeDieStreams) {
                HG_ASSERT(hgEventRecord(totalStart, info.die0streams[0]));
                if (usesTotalBandwidth && !info.isSingleDie) {
                    HG_ASSERT(hgStreamWaitEvent(info.die1streams[0], totalStart, 0));
                }
            } else {
                HG_ASSERT(hgEventRecord(totalStart, info.mainstreams[0]));
            }
        }

        for (int i = 0; i < info.srcBuffers.size(); i++) {
            // ensure that all copies are launched at the same time
            HG_ASSERT(hgCtxSetCurrent(info.contexts[i]));
            if (i > 0) {
                int groupStart = static_cast<int>(i - i % copiesPerResult);
                info.waitStart(i, i == groupStart ? 0 : groupStart);
            }
            info.recordStart(i);
        }

        for (int i = 0; i < info.srcBuffers.size(); i++) {
            HG_ASSERT(hgCtxSetCurrent(info.contexts[i]));
            size_t copySize = info.srcBuffers[i]->getBufferSize();

            if (usesCeDieStreams) {
                MemcpyDescriptor desc(info.dstBuffers[i], info.srcBuffers[i],
                                      nullptr, info.die0streams[i], info.die1streams[i],
                                      copySize, loopCount,
                                      info.icnReadConfig);
                info.adjustedCopySizes[i] = memcpyInitiator->memcpyFunc(desc, &info);
            } else {
                MemcpyDescriptor desc(info.dstBuffers[i], info.srcBuffers[i],
                                      info.mainstreams[i], nullptr, nullptr,
                                      copySize, loopCount,
                                      info.icnReadConfig);
                if (!info.verificationBuffers.empty()) {
                    desc.verificationBuffer = info.verificationBuffers[i];
                }
                info.adjustedCopySizes[i] = memcpyInitiator->memcpyFunc(desc, &info);
            }

            int groupStart = static_cast<int>(i - i % copiesPerResult);
            if (i != groupStart) {
                info.recordStop(i);
                info.waitStop(groupStart, i);
            }
            if ((i + 1) % copiesPerResult == 0) info.recordStop(groupStart);
            if (usesTotalBandwidth && i != 0) {
                // make stream0 wait on the all the others so we can measure total completion time
                info.waitStop(0, i);
            }
        }

        // record the total end - only valid for total modes due to StreamWaitEvent above
        if (info.srcBuffers.size() > 0) {
            HG_ASSERT(hgCtxSetCurrent(info.contexts[0]));
            if (usesCeDieStreams) {
                if (usesTotalBandwidth && !info.isSingleDie) {
                    for (size_t i = 0; i < info.srcBuffers.size(); ++i) {
                        HG_ASSERT(hgStreamWaitEvent(info.die0streams[0], info.die1StopFlags[i], 0));
                    }
                }
                HG_ASSERT(hgEventRecord(totalEnd, info.die0streams[0]));
            } else {
                HG_ASSERT(hgEventRecord(totalEnd, info.mainstreams[0]));
            }
        }

        // unblock the streams
        nodeHelper->streamBlockerRelease();
        for (int i = 0; i < info.srcBuffers.size(); i++) {
            info.sync(i);
        }
        nodeHelper->synchronizeProcess();

        if (!pairHandler && !gSettings.skipVerification) memcpyInitiator->memcmpPattern(info);
        for (int i = 0; i < info.verificationBuffers.size(); i++) {
            HG_ASSERT(hgCtxSetCurrent(info.contexts[i]));
            HG_ASSERT(hgMemFree(info.verificationBuffers[i]));
        }
        info.verificationBuffers.clear();
        info.verificationSizes.clear();

        std::vector<double> localSampleBandwidths;
        double sampleSumBandwidth = 0.0;
        for (int i = 0; i < bandwidthStats.size(); i++) {
            double bandwidth;
            int buffIdx = static_cast<int>(i * copiesPerResult);
            info.elapsedTime(buffIdx, &bandwidth, loopCount);
            if (copiesPerResult > 1) {
                size_t copySize = 0;
                for (size_t j = 0; j < copiesPerResult; j++) copySize += info.adjustedCopySizes[buffIdx + j];
                bandwidth *= static_cast<double>(copySize) / info.adjustedCopySizes[buffIdx];
            }

            bandwidth = memcpyInitiator->getAdjustedBandwidth(bandwidth);
            bandwidthStats[i](bandwidth);
            sampleSumBandwidth += (double) bandwidth;
            if (pairHandler) {
                if (bandwidthValue != BandwidthValue::PAIR_TOTAL_BW && gSettings.verbose && !gSettings.isPerfOutput()) {
                    localSampleBandwidths.push_back(bandwidth);
                }
                continue;
            }

            if (bandwidthValue == BandwidthValue::SUM_BW || bandwidthValue == BandwidthValue::TOTAL_BW || i == 0) {
                // Verbose print only the values that are used for the final output
                VERBOSE << "\tSample " << sampleIndex << ": " << info.srcBuffers[buffIdx]->getBufferString() << " -> " << info.dstBuffers[buffIdx]->getBufferString() << ": " <<
                    std::fixed << std::setprecision(2) << (double)bandwidth * 1e-9 << " GB/s\n";
            }
        }

        if (bandwidthValue == BandwidthValue::PAIR_TOTAL_BW) {
            double bandwidth = 0;
            if (!info.srcBuffers.empty()) {
                float totalTimeMs = 0.0f;
                HG_ASSERT(hgEventElapsedTime(&totalTimeMs, totalStart, totalEnd));
                double totalSize = 0;
                for (const size_t size : info.adjustedCopySizes) totalSize += size;
                if (std::isfinite(totalTimeMs) && totalTimeMs > 0.0f) {
                    bandwidth = totalSize * loopCount * 1000.0 / totalTimeMs;
                } else {
                    pairHandler->recordInvalidEventTiming("pair total event duration, executor=" +
                                                          std::to_string(worldRank) +
                                                          ", main_ms=" + std::to_string(totalTimeMs));
                }
            }
            totalBandwidth(bandwidth);
            if (!info.srcBuffers.empty() && gSettings.verbose && !gSettings.isPerfOutput()) {
                localSampleBandwidths.push_back(bandwidth);
            }
        }

        if (pairHandler != nullptr) {
            pairSampleError = pairHandler->finishPairSample(info, localSampleBandwidths);
            if (!pairSampleError.empty()) break;
        }
        sumBandwidthStat(sampleSumBandwidth);

        if (bandwidthValue == BandwidthValue::TOTAL_BW) {
            float totalTime = 0.0f;
            if (info.srcBuffers.size() > 0) {
                HG_ASSERT(hgEventElapsedTime(&totalTime, totalStart, totalEnd));
            }
            double elapsedTotalInUs = ((double) totalTime * 1000.0);

            // get total bytes copied
            double totalSize = 0;
            for (double size : info.adjustedCopySizes) {
                totalSize += size;
            }

            double bandwidth = nodeHelper->calculateTotalBandwidth(elapsedTotalInUs, totalSize, loopCount);
            totalBandwidth(bandwidth);
            VERBOSE << "\tSample " << sampleIndex << ": Total Bandwidth : " <<
                std::fixed << std::setprecision(2) << (double)bandwidth * 1e-9 << " GB/s\n";
        }
    }

    // cleanup
    HG_ASSERT(hgEventDestroy(totalStart));
    HG_ASSERT(hgEventDestroy(totalEnd));

    info.freeInfo(memcpyInitiator);

    if (!pairSampleError.empty()) pairHandler->throwCoordinatedPairError(pairSampleError);

    if (bandwidthValue == BandwidthValue::SUM_BW) {
        recordCoefficientOfVariation(sumBandwidthStat.coefficientOfVariation());
        return {nodeHelper->calculateSumBandwidth(bandwidthStats)};
    } else if (bandwidthValue == BandwidthValue::TOTAL_BW || bandwidthValue == BandwidthValue::PAIR_TOTAL_BW) {
        recordCoefficientOfVariation(totalBandwidth.coefficientOfVariation());
        return {totalBandwidth.returnAppropriateMetric() * 1e-9};
    } else if (bandwidthValue == BandwidthValue::VECTOR_BW) {
        std::vector<double> ret;
        for (auto stat : bandwidthStats) {
            recordCoefficientOfVariation(stat.coefficientOfVariation());
            ret.push_back(stat.returnAppropriateMetric() * 1e-9);
        }
        return ret;
    } else {
        if (!bandwidthStats.empty()) {
            recordCoefficientOfVariation(bandwidthStats[0].coefficientOfVariation());
        }
        return {nodeHelper->calculateFirstBandwidth(bandwidthStats)};
    }
}

size_t MemcpyInitiatorSM::memcpyFunc(MemcpyDescriptor &desc, MemcpyDispatchInfo* info) {
    return copyKernel(desc, unroll_);
}

size_t MemcpyInitiatorSM::getAdjustedCopySize(size_t srcSize, size_t dstSize, HGstream stream, bool use_bulk) {
    ASSERT(srcSize == dstSize);
    if (!use_bulk) {
        HGdevice dev;
        HGcontext ctx;
        HG_ASSERT(hgStreamGetCtx(stream, &ctx));
        HG_ASSERT(hgCtxGetDevice(&dev));

        int blocks = gSettings.nBlocks, threads = gSettings.nThreads;
        if (blocks == -1 || threads == -1) {
            HG_ASSERT(hgDeviceGetAttribute(&blocks, HG_DEVICE_ATTRIBUTE_MULTIPROCESSOR_COUNT, dev));
            ADJUST_SM_COUNT_FOR_SINGLE_DIE(blocks);
            threads = numThreadPerBlock;
        }

        // We want to calculate the exact copy sizes that will be
        // used by the copy kernels.
        if (srcSize < (smallBufferThreshold * _MiB)) {
            // copy size is rounded down to 16 bytes
            int numUint4 = srcSize / sizeof(uint4);
            return numUint4 * sizeof(uint4);
        }
        // adjust size to elements (size is multiple of MB, so no truncation here)
        size_t sizeInElement = srcSize / sizeof(uint4);
        const uint64_t totalThreadCount = static_cast<uint64_t>(blocks) * threads;
        ASSERT(totalThreadCount > 0 && totalThreadCount <= UINT32_MAX);
        // this truncates the copy
        sizeInElement = totalThreadCount * (sizeInElement / totalThreadCount);
        return sizeInElement * sizeof(uint4);
    } else {
        return srcSize;
    }
}

size_t MemcpyInitiatorCE::memcpyFunc(MemcpyDescriptor &desc, MemcpyDispatchInfo* info) {
    HGdeviceptr dst = desc.dstBuffer->getBuffer();
    HGdeviceptr src = desc.srcBuffer->getBuffer();

    HGcontext dstContext = desc.dstBuffer->getPrimaryCtx();
    HGcontext srcContext = desc.srcBuffer->getPrimaryCtx();

    if (desc.mainstream == nullptr) {
        if (gSettings.isSingleDie) {
            for (unsigned int l = 0; l < desc.loopCount; l++) {
                HG_ASSERT(hgMemcpyAsync(dst, src, desc.copySize, desc.die0stream));
            }
        } else if (desc.icnReadConfig.enableVpipeIdReadOptimize) {
            size_t die1Offset = desc.copySize / 2;
            for (unsigned int l = 0; l < desc.loopCount; l++) {
                HG_ASSERT(hgMemcpyPeerAsync( 
                    dst, 
                    dstContext,
                    src,
                    srcContext,
                    desc.copySize / 2,
                    desc.die0stream));
                HG_ASSERT(hgMemcpyPeerAsync( 
                    dst + die1Offset, 
                    dstContext,
                    src + die1Offset,
                    srcContext,
                    desc.copySize - die1Offset,
                    desc.die1stream));  
            }          
        } else {
            size_t die1Offset  = desc.copySize / 2;
            for (unsigned int l = 0; l < desc.loopCount; l++) {
                HG_ASSERT(hgMemcpyAsync(dst, src, desc.copySize / 2, desc.die0stream));
                HG_ASSERT(hgMemcpyAsync(dst + die1Offset, src + die1Offset, desc.copySize - die1Offset, desc.die1stream));
            }
        }
    } else {
        if (desc.icnReadConfig.useSingleLinkForIcnRead && sm >= 89) {
            for (unsigned int l = 0; l < desc.loopCount; l++) {
                HG_ASSERT(hgMemcpyPeerAsync( 
                    dst, 
                    dstContext,
                    src,
                    srcContext,
                    desc.copySize,
                    desc.mainstream));
            }
        } else {
            for (unsigned int l = 0; l < desc.loopCount; l++) {
                HG_ASSERT(hgMemcpyAsync(dst, src, desc.copySize, desc.mainstream));
            }
        }
    }

    return desc.copySize;
}

size_t MemcpyInitiatorCE::getAdjustedCopySize(size_t srcSize, size_t dstSize, HGstream stream, bool use_bulk) {
    ASSERT(srcSize == dstSize);
    // CE does not change/truncate buffer size
    return srcSize;
}

size_t MemcpyInitiatorSMSplitWarp::getAdjustedCopySize(size_t srcSize, size_t dstSize, HGstream stream, bool use_bulk) {
    ASSERT(srcSize == dstSize);
    int numUint4 = srcSize / sizeof(uint4);
    return numUint4 * sizeof(uint4);
}

size_t MemcpyInitiatorMulticastWrite::memcpyFunc(MemcpyDescriptor &desc, MemcpyDispatchInfo* info) {
    return multicastCopy(desc.dstBuffer->getBuffer(), desc.srcBuffer->getBuffer(), desc.copySize, desc.mainstream, desc.loopCount);
}

size_t MemcpyInitiatorMulticastWrite::getAdjustedCopySize(size_t srcSize, size_t dstSize, HGstream stream, bool use_bulk) {
    ASSERT(srcSize == dstSize);
    srcSize = srcSize / sizeof(unsigned);
    return srcSize * sizeof(unsigned);
}

size_t MemcpyInitiatorSMSplitWarp::memcpyFunc(MemcpyDescriptor &desc, MemcpyDispatchInfo* info) {
    return copyKernelSplitWarp(desc);
}

size_t MemcpyInitiatorTMA::memcpyFunc(MemcpyDescriptor &desc, MemcpyDispatchInfo* info) {
    if (desc.copySize == 0) return 0;
    return copyKernelTMA(desc);
}

size_t MemcpyInitiatorTMA::getAdjustedCopySize(size_t srcSize, size_t dstSize, HGstream stream, bool use_bulk) {
    ASSERT(srcSize == dstSize);
    return srcSize;
}

void MemcpyInitiatorTMA::memsetPattern(MemcpyDispatchInfo &info) const {
    MemcpyInitiatorSM smInitiator;
    smInitiator.memsetPattern(info);
}

void MemcpyInitiatorTMA::resetDstPattern(MemcpyDispatchInfo &info) const {
    MemcpyInitiatorSM smInitiator;
    smInitiator.resetDstPattern(info);
}

void MemcpyInitiatorTMA::memcmpPattern(MemcpyDispatchInfo &info) const {
    MemcpyInitiatorSM smInitiator;
    smInitiator.memcmpPattern(info);
}

double MemcpyInitiatorTMA::getAdjustedBandwidth(double bandwidth) {
    return bandwidth;
}

MemPtrChaseOperation::MemPtrChaseOperation(unsigned long long loopCount, int deviceId) : loopCount(loopCount) {
    hggcDeviceProp prop;
    HGGC_ASSERT(hggcGetDeviceProperties(&prop, deviceId));
    smCount = prop.multiProcessorCount;
}

double MemPtrChaseOperation::doPtrChase(const int srcId, const MemcpyBuffer &peerBuffer, PtrChasingKernel kernel,
                                        StreamSyncFunc streamSync) {
    return latencyPtrChaseKernel(srcId, (void*)peerBuffer.getBuffer(), peerBuffer.getBufferSize(),
                                 loopCount, smCount, kernel, streamSync);
}

namespace {
// Keep the helper rank-local while routing stream syncs through multinode MPI progress polling when needed.
class LatencyNodeHelper final : public NodeHelperSingle {
    StreamSyncFunc streamSync_;
 public:
    explicit LatencyNodeHelper(StreamSyncFunc streamSync) : streamSync_(streamSync) {}
    HGresult streamSynchronizeWrapper(HGstream stream) const override {
        return streamSync_ ? streamSync_(stream) : hgStreamSynchronize(stream);
    }
};
}  // namespace

MemLatencyCEOperation::MemLatencyCEOperation(unsigned long long loopCount, StreamSyncFunc streamSync)
    : loopCount(loopCount), nodeHelper(std::make_shared<LatencyNodeHelper>(streamSync)) {}

CeLatencyResult MemLatencyCEOperation::doLatencyCE(const MemcpyBuffer &srcBuffer, const MemcpyBuffer &dstBuffer) {
    ASSERT(loopCount > 0);
    ASSERT(srcBuffer.getBufferSize() == dstBuffer.getBufferSize());
    const size_t copySize = srcBuffer.getBufferSize();
    ASSERT(copySize > 0 && copySize % sizeof(unsigned int) == 0);

    const bool isMultinode = (srcBuffer.getMPIRank() != -1 || dstBuffer.getMPIRank() != -1);
    HGcontext srcCtx = srcBuffer.getPrimaryCtx();
    HGcontext dstCtx = dstBuffer.getPrimaryCtx();
    ASSERT(srcCtx != nullptr && dstCtx != nullptr);
    HGdeviceptr srcPtr = srcBuffer.getBuffer();
    HGdeviceptr dstPtr = dstBuffer.getBuffer();

    struct ResourceGuard {
        HGcontext ctx;
        HGstream stream = nullptr;
        HGevent startEvent = nullptr;
        HGevent stopEvent = nullptr;
        HGdeviceptr dstInitBuf = 0;
        HGdeviceptr dstReadbackBuf = 0;
        ~ResourceGuard() {
            if (ctx != nullptr) {
                HG_ASSERT(hgCtxSetCurrent(ctx));
            }
            if (dstReadbackBuf != 0) {
                HG_ASSERT(hgMemFree(dstReadbackBuf));
            }
            if (dstInitBuf != 0) {
                HG_ASSERT(hgMemFree(dstInitBuf));
            }
            if (stopEvent != nullptr) {
                HG_ASSERT(hgEventDestroy(stopEvent));
            }
            if (startEvent != nullptr) {
                HG_ASSERT(hgEventDestroy(startEvent));
            }
            if (stream != nullptr) {
                HG_ASSERT(hgStreamDestroy(stream));
            }
        }
    } resources{srcCtx};

    HG_ASSERT(hgCtxSetCurrent(srcCtx));
    HG_ASSERT(hgStreamCreate(&resources.stream, HG_STREAM_NON_BLOCKING));
    HG_ASSERT(hgEventCreate(&resources.startEvent, HG_EVENT_DEFAULT));
    HG_ASSERT(hgEventCreate(&resources.stopEvent, HG_EVENT_DEFAULT));

    const size_t numWords = copySize / sizeof(unsigned int);
    std::vector<unsigned int> srcPattern;
    std::vector<unsigned int> dstInitPattern;
    std::vector<unsigned int> actualPattern;
    if (!gSettings.skipVerification) {
        srcPattern.resize(numWords);
        unsigned int oldValue = VERIFY_SRC_SEED;
        for (size_t i = 0; i < numWords; ++i) {
            unsigned int value = oldValue;
            value = value ^ (value << 13);
            value = value ^ (value >> 17);
            value = value ^ (value << 5);
            oldValue = value;
            srcPattern[i] = oldValue;
        }
        dstInitPattern.assign(numWords, VERIFY_DST_SEED);
        actualPattern.resize(numWords);
        if (isMultinode) {
            HG_ASSERT(hgMemAlloc(&resources.dstInitBuf, copySize));
            HG_ASSERT(hgMemAlloc(&resources.dstReadbackBuf, copySize));
            HG_ASSERT(hgMemcpyHtoD(resources.dstInitBuf, dstInitPattern.data(), copySize));
        }
    }

    auto enqueueCopy = [&]() {
        if (isMultinode) {
            HG_ASSERT(hgMemcpyAsync(dstPtr, srcPtr, copySize, resources.stream));
        } else {
            HG_ASSERT(hgMemcpyPeerAsync(dstPtr, dstCtx, srcPtr, srcCtx, copySize, resources.stream));
        }
    };
    auto resetDstSentinel = [&]() {
        if (isMultinode) {
            HG_ASSERT(hgCtxSetCurrent(srcCtx));
            HG_ASSERT(hgMemcpyAsync(dstPtr, resources.dstInitBuf, copySize, resources.stream));
            HG_ASSERT(nodeHelper->streamSynchronizeWrapper(resources.stream));
        } else {
            HG_ASSERT(hgCtxSetCurrent(dstCtx));
            HG_ASSERT(hgMemcpyHtoD(dstPtr, dstInitPattern.data(), copySize));
            HG_ASSERT(hgCtxSetCurrent(srcCtx));
        }
    };

    PerformanceStatistic latencyStat;
    for (unsigned int sampleIndex = 0; sampleIndex < gSettings.averageLoopCount; ++sampleIndex) {
        nodeHelper->streamBlockerReset();
        if (!gSettings.skipVerification) {
            resetDstSentinel();
            HG_ASSERT(hgCtxSetCurrent(srcCtx));
            HG_ASSERT(hgMemcpyHtoD(srcPtr, srcPattern.data(), copySize));
        } else {
            HG_ASSERT(hgCtxSetCurrent(srcCtx));
        }

        // Warm up peer access and CE path outside the timed interval.
        for (unsigned int w = 0; w < WARMUP_COUNT; ++w) {
            enqueueCopy();
        }
        HG_ASSERT(nodeHelper->streamSynchronizeWrapper(resources.stream));

        if (!gSettings.skipVerification) {
            // Reset destination sentinel after warmup so missed timed copies cannot pass verification.
            resetDstSentinel();
        }

        // Block the stream so queued copies execute back-to-back without host launch gaps.
        nodeHelper->streamBlockerBlock(resources.stream, nullptr, nullptr);
        HG_ASSERT(hgEventRecord(resources.startEvent, resources.stream));
        for (unsigned long long l = 0; l < loopCount; ++l) {
            enqueueCopy();
        }
        HG_ASSERT(hgEventRecord(resources.stopEvent, resources.stream));
        nodeHelper->streamBlockerRelease();
        HG_ASSERT(nodeHelper->streamSynchronizeWrapper(resources.stream));

        if (!gSettings.skipVerification) {
            if (isMultinode) {
                HG_ASSERT(hgCtxSetCurrent(srcCtx));
                HG_ASSERT(hgMemcpyAsync(resources.dstReadbackBuf, dstPtr, copySize, resources.stream));
                HG_ASSERT(nodeHelper->streamSynchronizeWrapper(resources.stream));
                HG_ASSERT(hgMemcpyDtoH(actualPattern.data(), resources.dstReadbackBuf, copySize));
            } else {
                HG_ASSERT(hgCtxSetCurrent(dstCtx));
                HG_ASSERT(hgMemcpyDtoH(actualPattern.data(), dstPtr, copySize));
                HG_ASSERT(hgCtxSetCurrent(srcCtx));
            }
            if (actualPattern != srcPattern) {
                size_t firstBad = 0;
                while (firstBad < numWords && actualPattern[firstBad] == srcPattern[firstBad]) {
                    ++firstBad;
                }
                std::ostringstream report;
                report << "Data verification FAILED: " << srcBuffer.getBufferString() << " -> "
                       << dstBuffer.getBufferString() << " (sample " << (sampleIndex + 1) << "/"
                       << gSettings.averageLoopCount << ", word " << firstBad
                       << ", expected=0x" << std::hex << std::setw(8) << std::setfill('0') << srcPattern[firstBad]
                       << ", actual=0x" << std::setw(8) << actualPattern[firstBad] << std::dec << ")\n";
                return {0.0, report.str()};
            }
        }

        float elapsedMs = 0.0f;
        HG_ASSERT(hgEventElapsedTime(&elapsedMs, resources.startEvent, resources.stopEvent));
        if (!std::isfinite(elapsedMs) || elapsedMs <= 0.0f) {
            std::ostringstream report;
            report << "Timing FAILED: " << srcBuffer.getBufferString() << " -> "
                   << dstBuffer.getBufferString() << " (sample " << (sampleIndex + 1) << "/"
                   << gSettings.averageLoopCount << ", elapsed_ms=" << elapsedMs << ")\n";
            return {0.0, report.str()};
        }
        const double latencyNs = (static_cast<double>(elapsedMs) * 1.0e6) / static_cast<double>(loopCount);
        latencyStat(latencyNs);
        if (!isMultinode) {
            VERBOSE << "\tSample " << sampleIndex << ": " << srcBuffer.getBufferString() << " -> "
                    << dstBuffer.getBufferString() << ": " << std::fixed << std::setprecision(2)
                    << latencyNs << " ns\n";
        }
    }

    return {latencyStat.returnAppropriateMetric(), {}};
}

size_t MemcpyInitiatorSMReadOnly::getAdjustedCopySize(size_t srcSize, size_t dstSize, HGstream stream, bool) {
    return MemcpyInitiatorSM::getAdjustedCopySize(srcSize, srcSize, stream, false);
}

size_t MemcpyInitiatorSMReadOnly::memcpyFunc(MemcpyDescriptor& desc, MemcpyDispatchInfo* info) {
    HGdeviceptr d_verify = desc.verificationBuffer;
    size_t result = readOnlyKernel(desc, d_verify);
    if (info) {
        info->verificationSizes.push_back(result);
    }
    return result;
}

void MemcpyInitiatorSMReadOnly::memsetPattern(MemcpyDispatchInfo& info) const {
    // Only need to initialize source buffer for read-only test
    for (int i = 0; i < info.srcBuffers.size(); i++) {
        HG_ASSERT(hgCtxSetCurrent(info.contexts[i]));
        // Pattern: (j, j+0x12345678, j+0xABCDEF01, j+0xDEADBEEF)
        size_t bufferSize = info.srcBuffers[i]->getBufferSize();
        uint4* h_pattern = nullptr;
        HG_ASSERT(hgMemHostAlloc(reinterpret_cast<void**>(&h_pattern), bufferSize, HG_MEMHOSTALLOC_PORTABLE));
        size_t numElements = bufferSize / sizeof(uint4);
        for (size_t j = 0; j < numElements; j++) {
            h_pattern[j] = make_uint4(j, j + 0x12345678, j + 0xABCDEF01, j + 0xDEADBEEF);
        }
        HG_ASSERT(hgMemcpyHtoDAsync(info.srcBuffers[i]->getBuffer(), h_pattern, bufferSize, info.mainstreams[i]));
        HG_ASSERT(info.nodeHelper->streamSynchronizeWrapper(info.mainstreams[i]));
        HG_ASSERT(hgMemFreeHost(h_pattern));
        HGdevice dev;
        HG_ASSERT(hgCtxGetDevice(&dev));
        int numSm;
        HG_ASSERT(hgDeviceGetAttribute(&numSm, HG_DEVICE_ATTRIBUTE_MULTIPROCESSOR_COUNT, dev));
        ADJUST_SM_COUNT_FOR_SINGLE_DIE(numSm);
        const size_t totalThreadCount = numSm * numThreadPerBlock;
        // Allocate before stream blocking so allocation cannot wait on the blocked work.
        HGdeviceptr d_verify;
        HG_ASSERT(hgMemAlloc(&d_verify, totalThreadCount * sizeof(uint4)));
        info.verificationBuffers.push_back(d_verify);
        HG_ASSERT(hgMemsetD32Async(d_verify, 0, totalThreadCount * 4, info.mainstreams[i]));
        HG_ASSERT(info.nodeHelper->streamSynchronizeWrapper(info.mainstreams[i]));
    }
}

void MemcpyInitiatorSMReadOnly::memcmpPattern(MemcpyDispatchInfo& info) const {
    for (int i = 0; i < info.srcBuffers.size(); i++) {
        HG_ASSERT(hgCtxSetCurrent(info.contexts[i]));
        HGdevice dev;
        HG_ASSERT(hgCtxGetDevice(&dev));
        int numSm;
        HG_ASSERT(hgDeviceGetAttribute(&numSm, HG_DEVICE_ATTRIBUTE_MULTIPROCESSOR_COUNT, dev));
        ADJUST_SM_COUNT_FOR_SINGLE_DIE(numSm);
        const size_t totalThreadCount = numSm * numThreadPerBlock;
        const size_t verificationWords = totalThreadCount * 4;
        const size_t verificationBytes = verificationWords * sizeof(uint32_t);
        verifyInjectFaultIfRequested(info.verificationBuffers[i], verificationBytes,
                                    verifyLinkId(info.srcBuffers[i]), verifyLinkId(info.dstBuffers[i]), info.nodeHelper);
        std::vector<uint32_t> matchMasks(verificationWords);
        HG_ASSERT(hgMemcpyDtoHAsync(matchMasks.data(), info.verificationBuffers[i], verificationBytes, info.mainstreams[i]));
        HG_ASSERT(info.nodeHelper->streamSynchronizeWrapper(info.mainstreams[i]));
        const size_t totalElements = info.verificationSizes[i] / sizeof(uint4);
        const unsigned int expected = 0xffffffffu;
        if (std::any_of(matchMasks.begin(), matchMasks.end(),
                        [expected](uint32_t mask) { return mask != expected; })) {
            verifyReportPatternFailure(info.srcBuffers[i], info.verificationBuffers[i],
                                       &expected, verificationWords, 1,
                                       "timed-read match bits (word offset / 4 = global thread index; word offset % 4 = x/y/z/w)");
            MPI_ABORT;
            std::exit(1);
        }
        VERBOSE << "Read-only test: Verified timed-read match bits for " << totalThreadCount
                << " threads over " << totalElements << " elements and " << info.loopCount << " iterations\n";
    }
}

size_t MemcpyInitiatorSMWriteOnly::getAdjustedCopySize(size_t srcSize, size_t dstSize, HGstream stream, bool) {
    return MemcpyInitiatorSM::getAdjustedCopySize(dstSize, dstSize, stream, false);
}

size_t MemcpyInitiatorSMWriteOnly::memcpyFunc(MemcpyDescriptor& desc, MemcpyDispatchInfo* info) {
    // Warmup retains the 4-byte source size (no writes); timed execution uses the destination size.
    if (info) {
        desc.copySize = desc.dstBuffer->getBufferSize();
    }
    return writeOnlyKernel(desc);
}

void MemcpyInitiatorSMWriteOnly::memsetPattern(MemcpyDispatchInfo& info) const {
    for (int i = 0; i < info.dstBuffers.size(); i++) {
        HG_ASSERT(hgCtxSetCurrent(info.contexts[i]));
        size_t bufferSize = info.dstBuffers[i]->getBufferSize();
        HG_ASSERT(hgMemsetD32Async(info.dstBuffers[i]->getBuffer(), 0xffffffff,
                                 bufferSize / sizeof(unsigned int), info.mainstreams[i]));
        HG_ASSERT(info.nodeHelper->streamSynchronizeWrapper(info.mainstreams[i]));
    }
}

void MemcpyInitiatorSMWriteOnly::resetDstPattern(MemcpyDispatchInfo& info) const {
    memsetPattern(info);
}

void MemcpyInitiatorSMWriteOnly::memcmpPattern(MemcpyDispatchInfo& info) const {
    for (int i = 0; i < info.dstBuffers.size(); i++) {
        HG_ASSERT(hgCtxSetCurrent(info.contexts[i]));
        size_t bufferElements = info.adjustedCopySizes[i] / sizeof(uint4);
        if (bufferElements == 0) {
            VERBOSE << "Write-only test: Buffer too small to verify\n";
            continue;
        }
        verifyInjectFaultIfRequested(info.dstBuffers[i]->getBuffer(), info.adjustedCopySizes[i],
                                    verifyLinkId(info.srcBuffers[i]), verifyLinkId(info.dstBuffers[i]), info.nodeHelper);
        unsigned int expectedIteration = info.loopCount - 1;
        HGdeviceptr d_errorCount;
        HG_ASSERT(hgMemAlloc(&d_errorCount, sizeof(unsigned int)));
        HG_ASSERT(hgMemsetD32(d_errorCount, 0, 1));
        HG_ASSERT(verifyWriteOnlyKernel(info.mainstreams[i], info.dstBuffers[i]->getBuffer(), bufferElements,
                                      numThreadPerBlock, expectedIteration, d_errorCount));
        HG_ASSERT(info.nodeHelper->streamSynchronizeWrapper(info.mainstreams[i]));
        unsigned int h_errorCount = 0;
        HG_ASSERT(hgMemcpyDtoH(&h_errorCount, d_errorCount, sizeof(unsigned int)));
        HG_ASSERT(hgMemFree(d_errorCount));
        if (h_errorCount > 0) {
            HGdevice dev;
            HG_ASSERT(hgCtxGetDevice(&dev));
            int numSm;
            HG_ASSERT(hgDeviceGetAttribute(&numSm, HG_DEVICE_ATTRIBUTE_MULTIPROCESSOR_COUNT, dev));
            ADJUST_SM_COUNT_FOR_SINGLE_DIE(numSm);
            const size_t totalThreadCount = numSm * numThreadPerBlock;
            std::vector<unsigned int> expected(totalThreadCount * 4);
            for (size_t thread = 0; thread < totalThreadCount; thread++) {
                expected[thread * 4] = thread % numThreadPerBlock;
                expected[thread * 4 + 1] = thread / numThreadPerBlock;
                expected[thread * 4 + 2] = expectedIteration;
                expected[thread * 4 + 3] = 0xCAFEBABE;
            }
            verifyReportPatternFailure(info.dstBuffers[i], info.dstBuffers[i]->getBuffer(),
                                       expected.data(), bufferElements * 4, expected.size(),
                                       "write uint4 (thread index, block index, final iteration, 0xcafebabe)");
            MPI_ABORT;
            std::exit(1);
        }
        VERBOSE << "Write-only test: Verified ALL " << bufferElements << " elements correctly written (in parallel)\n";
        VERBOSE << "  Last iteration counter: " << expectedIteration << " (loop completed "
                << (expectedIteration + 1) << " times)\n";
    }
}
