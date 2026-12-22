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

#include "testcase.h"
#include "output.h"

#include <type_traits>

namespace {

enum class Pattern { AllToOne, OneToAll, Scan, Spread };

// All-to-one in this benchmark means the peers issue copies against a
// central allocation. In a read the payload travels away from the center.
struct Profile {
    unsigned id;
    const char* name;
    int physical;
    Pattern pattern;
    AccessType access;
    CopyInitiator engine;
};

// Explicit selectors are stable across builds and independent of registration order.
constexpr Profile profiles[] = {
    {10000, "debug_single_ppu_all_to_one_read_ce", 1, Pattern::AllToOne, AccessType::Read, CopyInitiator::CE},
    {10001, "debug_single_ppu_all_to_one_write_ce", 1, Pattern::AllToOne, AccessType::Write, CopyInitiator::CE},
    {10002, "debug_single_ppu_one_to_all_read_ce", 1, Pattern::OneToAll, AccessType::Read, CopyInitiator::CE},
    {10003, "debug_single_ppu_one_to_all_write_ce", 1, Pattern::OneToAll, AccessType::Write, CopyInitiator::CE},
    {10004, "debug_single_ppu_all_to_one_read_sm", 1, Pattern::AllToOne, AccessType::Read, CopyInitiator::SM},
    {10005, "debug_single_ppu_all_to_one_write_sm", 1, Pattern::AllToOne, AccessType::Write, CopyInitiator::SM},
    {10006, "debug_single_ppu_one_to_all_read_sm", 1, Pattern::OneToAll, AccessType::Read, CopyInitiator::SM},
    {10007, "debug_single_ppu_one_to_all_write_sm", 1, Pattern::OneToAll, AccessType::Write, CopyInitiator::SM},
    {10100, "debug_two_ppu_all_to_one_read_ce", 2, Pattern::AllToOne, AccessType::Read, CopyInitiator::CE},
    {10101, "debug_two_ppu_all_to_one_write_ce", 2, Pattern::AllToOne, AccessType::Write, CopyInitiator::CE},
    {10102, "debug_two_ppu_one_to_all_read_ce", 2, Pattern::OneToAll, AccessType::Read, CopyInitiator::CE},
    {10103, "debug_two_ppu_one_to_all_write_ce", 2, Pattern::OneToAll, AccessType::Write, CopyInitiator::CE},
    {10104, "debug_two_ppu_all_to_one_read_sm", 2, Pattern::AllToOne, AccessType::Read, CopyInitiator::SM},
    {10105, "debug_two_ppu_all_to_one_write_sm", 2, Pattern::AllToOne, AccessType::Write, CopyInitiator::SM},
    {10106, "debug_two_ppu_one_to_all_read_sm", 2, Pattern::OneToAll, AccessType::Read, CopyInitiator::SM},
    {10107, "debug_two_ppu_one_to_all_write_sm", 2, Pattern::OneToAll, AccessType::Write, CopyInitiator::SM},
    {10200, "debug_two_ppu_link_scan_ce", 2, Pattern::Scan, AccessType::Read, CopyInitiator::CE},
    {10201, "debug_two_ppu_link_spread_ce", 2, Pattern::Spread, AccessType::Read, CopyInitiator::CE},
};

template <class Buffer>
class LaneBuffer final : public Buffer {
    const int lane;
    const size_t split;

 public:
    LaneBuffer(size_t bytes, int device, int lane, size_t split)
        : Buffer(bytes, device), lane(lane), split(split) {}
    std::string getBufferString() const override {
        return Buffer::getBufferString() + " [lane " + std::to_string(lane) + ", split " + std::to_string(split) + "]";
    }
};

using Sizes = std::vector<unsigned long long>;

// This estimate includes alignment, the optional VM auxiliary allocation and
// pattern storage. The runtime still checks every allocation.
void checkCapacity(int device, const Sizes& sizes, int lanes, bool local, bool useVm) {
    int previous = 0;
    HGGC_ASSERT(hggcGetDevice(&previous));
    HGGC_ASSERT(hggcSetDevice(device));
    size_t available = 0, total = 0;
    HGGC_ASSERT(hggcMemGetInfo(&available, &total));
    HGGC_ASSERT(hggcSetDevice(previous));
    size_t granularity = 1;
    if (useVm) {
        HGmemAllocationProp prop{};
        prop.type = HG_MEM_ALLOCATION_TYPE_PINNED;
        prop.location.type = HG_MEM_LOCATION_TYPE_DEVICE;
        prop.location.id = device;
        HG_ASSERT(hgMemGetAllocationGranularity(&granularity, &prop, HG_MEM_ALLOC_GRANULARITY_MINIMUM));
        ASSERT(granularity > 0);
    }
    const size_t buffers = static_cast<size_t>(lanes) * (local ? 2 : 1) * (useVm && ppuVpipeIdEnable ? 2 : 1);
    size_t budget = available > _2MiB ? (available - _2MiB) / buffers : 0;
    for (auto size : sizes) {
        if (size > SIZE_MAX - (granularity - 1) || ROUND_UP(size, granularity) > budget) {
            throw std::string("Insufficient free memory on device ") + std::to_string(device) +
                  " for the requested diagnostic. Reduce the number of lanes or --bufferSize.";
        }
        budget -= ROUND_UP(size, granularity);
    }
}

template <class Buffer>
double measure(MemcpyOperation& op, const Sizes& sizes, int lanes, int initiator, int peer, bool read) {
    std::vector<std::unique_ptr<LaneBuffer<Buffer>>> storage;
    std::vector<const MemcpyBuffer*> sources, destinations;
    for (int lane = 0; lane < lanes; ++lane) {
        for (size_t split = 0; split < sizes.size(); ++split) {
            auto local = std::make_unique<LaneBuffer<Buffer>>(sizes[split], initiator, lane, split);
            auto other = std::make_unique<LaneBuffer<Buffer>>(sizes[split], peer, lane, split);
            if (initiator != peer) {
                if constexpr (std::is_same_v<Buffer, DeviceBufferVm>) {
                    if (!local->enableReadOnlyAccessFromPeer(*other)) throw std::string("Cannot map diagnostic peer buffer");
                } else if (storage.empty() && !local->enablePeerAccess(*other)) {
                    throw std::string("Cannot enable diagnostic peer access");
                }
            }
            sources.push_back(read ? other.get() : local.get());
            destinations.push_back(read ? local.get() : other.get());
            storage.push_back(std::move(local));
            storage.push_back(std::move(other));
        }
    }
    // Match the benchmark's lane-major, split-minor order and TOTAL_BW window.
    return op.doMemcpy(sources, destinations);
}

class ConcurrentCopyDiagnostic final : public Testcase {
    const Profile& profile;
    bool local() const { return profile.physical == 1; }
    bool scan() const { return profile.pattern == Pattern::Scan; }
    bool spread() const { return profile.pattern == Pattern::Spread; }
    int first() const { return hasPpuPair() ? ppuPairDev0 : 0; }
    int second() const { return hasPpuPair() ? ppuPairDev1 : 1; }

 public:
    explicit ConcurrentCopyDiagnostic(const Profile& p)
        : Testcase(p.name, p.pattern == Pattern::Scan ? "Scan CE reads by link on two PPUs." :
                           p.pattern == Pattern::Spread ? "Spread CE read lanes over links on two PPUs." :
                           p.physical == 1 ? "Local pressure only. Logical peers share one PPU." :
                                             "Peer pressure. Logical peers share the second PPU."), profile(p) {}

    unsigned diagnosticId() const override { return profile.id; }
    bool usesSmDeviceCopy() const override { return profile.engine == CopyInitiator::SM; }

    FilterResult filter() override {
        if (worldSize != 1) return FilterResult::waive("requires a single process");
        if (local()) return deviceCount == 1 ? FilterResult::pass() : FilterResult::waive("requires one visible PPU");
        if (deviceCount != 2 && !hasPpuPair()) return FilterResult::waive("requires two visible PPUs or --pair");
        if ((scan() || spread()) && (!ppuVpipeIdEnable || sm != 89 || gSettings.disableVm || gSettings.isSingleDie))
            return FilterResult::waive("requires dual-die SM 89 peer VM and vpipe support");
        if ((scan() || spread()) && !EitTableProvider::supportsLinkControl(scan()))
            return FilterResult::waive("link controls unavailable in this runtime");
        int ab = 0, ba = 0;
        HG_ASSERT(hgDeviceCanAccessPeer(&ab, first(), second()));
        HG_ASSERT(hgDeviceCanAccessPeer(&ba, second(), first()));
        if (!ab || !ba) return FilterResult::waive("requires mutual peer access");
        return FilterResult::pass();
    }

    void run(unsigned long long size, unsigned long long loopCount) override {
        const bool read = profile.access == AccessType::Read;
        const bool ceRead = read && profile.engine == CopyInitiator::CE;
        const bool vm = ceRead && !gSettings.disableVm;
        const int a = first(), b = local() ? a : second();
        const std::vector<int> devices = local() ? std::vector<int>{a} : std::vector<int>{a, b};
        const Sizes sizes = scan() || spread() ? Sizes{size} : aggregateCopySizes(size, ceRead, devices);
        const int lanes = scan() ? 1 : spread() ? PPU_ICN_LINK_PER_DIE() : gSettings.congestionStreams;
        const int rows = scan() ? PPU_ICN_LINK() : deviceCount;
        PeerValueMatrix<double> values(rows, deviceCount, key);
        values.dataFlow = scan() ? "peer -> column (link by row)" : local() ? "local" :
                          ((profile.pattern == Pattern::AllToOne) == read ? "row -> column" : "column -> row");
        if (spread()) values.dataFlow = "column -> row";
        MemcpyInitiator* copy = nullptr;
        if (usesSmDeviceCopy()) copy = new MemcpyInitiatorSM();
        else copy = new MemcpyInitiatorCE();
        MemcpyOperation op(loopCount, copy, read ? PREFER_DST_CONTEXT : PREFER_SRC_CONTEXT, MemcpyOperation::TOTAL_BW);
        op.requireStageChecks = true;
        if (ceRead && !local()) op.icnReadConfig = getReadCeConfig();
        if (spread()) op.icnReadConfig.enableVpipeIdReadOptimize = true;
        op.icnReadConfig.useSingleLinkForIcnRead = scan();
        op.icnReadConfig.localRead = local() && read;
        checkCapacity(a, sizes, lanes, local(), vm);
        if (!local()) checkCapacity(b, sizes, lanes, false, vm);
        bool measured = false;
        for (int center : devices) {
            const int other = center == a ? b : a;
            const int initiator = profile.pattern == Pattern::AllToOne ? other : center;
            const int peer = initiator == center ? other : center;
            if (!gSettings.includesTransfer(initiator, peer)) continue;
            for (int link = 0; link < (scan() ? rows : 1); ++link) {
                op.icnReadConfig.diagnosticLink = scan() ? link : -1;
                const auto result = vm ? measure<DeviceBufferVm>(op, sizes, lanes, initiator, peer, read)
                                       : measure<DeviceBuffer>(op, sizes, lanes, initiator, peer, read);
                values.value(scan() ? link : center, scan() ? initiator : other) = result;
                measured = true;
            }
        }
        if (!measured) throw std::string("Device filters exclude every diagnostic transfer");
        recordStability(values, op);
        const std::string scope = scan() || spread() ? "" : ", logical PPUs=" + std::to_string(lanes + 1);
        output->addTestcaseResults(values, key + " aggregate bandwidth (GB/s), physical PPUs=" +
            std::to_string(profile.physical) + scope + ", lanes=" + std::to_string(lanes) +
            ", splits per lane=" + std::to_string(sizes.size()) + ", bytes per lane=" + std::to_string(size));
    }
};

}  // namespace

void appendConcurrentCopyDiagnostics(std::vector<Testcase*>& tests) {
    for (const auto& profile : profiles) tests.push_back(new ConcurrentCopyDiagnostic(profile));
}
