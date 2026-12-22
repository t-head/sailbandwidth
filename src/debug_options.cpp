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

#include "debug_options.h"
#include "common.h"
#include "testcase.h"

#include <charconv>
#include <sstream>

bool TestSettings::includesTransfer(int initiator, int peer) const {
    return (initiators.empty() || std::find(initiators.begin(), initiators.end(), initiator) != initiators.end()) &&
           (peers.empty() || std::find(peers.begin(), peers.end(), peer) != peers.end());
}

namespace debug {
namespace {

// Indices are the template selector values in kernels.cu.
const std::vector<std::string> load{"volatile", "ca", "g", "cg", "cv", "cs", "ce", "bl", "ba"};
const std::vector<std::string> store{"volatile", "wb", "cg", "wt", "cs", "bl", "ba"};
const std::vector<std::string> remote{"c", "volatile", "ncp", "bypass"};
const std::vector<std::string> routes{"normal", "pa", "ar"};

bool parseDevices(const std::string& text, std::vector<int>& ids) {
    if (text.empty() || text.back() == ',') return false;
    std::istringstream input(text);
    std::string item;
    while (std::getline(input, item, ',')) {
        int id = -1;
        auto end = item.data() + item.size();
        const auto result = std::from_chars(item.data(), end, id);
        if (result.ec != std::errc{} || result.ptr != end || id < 0 ||
            std::find(ids.begin(), ids.end(), id) != ids.end()) return false;
        ids.push_back(id);
    }
    return true;
}

bool endsWith(const std::string& key, const std::string& suffix) {
    return key.size() >= suffix.size() && key.compare(key.size() - suffix.size(), suffix.size(), suffix) == 0;
}

}  // namespace

void registerOptions(argparse::ArgumentParser& p) {
    p.add_argument("--simulateCards").metavar("N").help("Model one aggregate group of 2, 4 or 8 logical PPUs [default: 8]")
        .store_into(gSettings.simulateCards);
    p.add_argument("--congestionStreams").metavar("N").help("Custom peer lanes per simulation, before CE read splitting [1-32]")
        .store_into(gSettings.congestionStreams);
    p.add_argument("--warmupCount").metavar("N").help("Warmup copies per sample [default: 4, 0 skips warmup]")
        .store_into(gSettings.warmupCount);
    p.add_argument("--stressTest").metavar("N").help("Repeat the selected suite N times [default: 1, 0 until failure in text mode]")
        .store_into(gSettings.stressRounds);
    p.add_argument("--srcDevices").metavar("IDs").help("Single-process copy initiators, comma-separated local ordinals");
    p.add_argument("--dstDevices").metavar("IDs").help("Single-process copy peers, comma-separated local ordinals");
    p.add_argument("--dieId").metavar("ID").help("Select one die for supported copy tests [-1 both, 0 or 1]")
        .store_into(gSettings.dieId);
    p.add_argument("--cuMask").metavar("HEX").help("Explicit SM CU dispatch mask, e.g. 0xfffff");
    p.add_argument("--ldCachePolicy").help("Bulk SM local loads: volatile, ca, g, cg, cv, cs, ce, bl or ba");
    p.add_argument("--stCachePolicy").help("Bulk SM local stores: volatile, wb, cg, wt, cs, bl or ba");
    p.add_argument("--rmtCachePolicy").help("Bulk SM peer accesses: c, volatile, ncp or bypass");
    p.add_argument("--routeMode").help("Bulk SM peer route: normal, pa or ar");
}

std::string validateOptions(const argparse::ArgumentParser& p, const std::vector<std::string>& keys) {
    auto& s = gSettings;
    if (s.warmupCount < 0) return "--warmupCount must be nonnegative";
    if (s.stressRounds == 0 && s.targetNumPairs == 0) return "--stressTest 0 requires a nonempty selection";
    if (s.stressRounds < 0) return "--stressTest must be nonnegative";
    if (s.stressRounds == 0 && (s.outputFormat != "text" || s.skipVerification || keys.empty()))
        return "--stressTest 0 requires explicit tests, verification and text output";
    if (s.stressRounds != 1 && s.isPerfOutput()) return "Repeated suites require text or JSON output";
    const bool sim = p.is_used("--simulateCards") || p.is_used("--congestionStreams");
    if (p.is_used("--simulateCards") && p.is_used("--congestionStreams"))
        return "Choose --simulateCards or --congestionStreams, not both";
    if (s.simulateCards != 2 && s.simulateCards != 4 && s.simulateCards != 8)
        return "--simulateCards must be 2, 4 or 8";
    if (p.is_used("--congestionStreams")) {
        if (s.congestionStreams < 1 || s.congestionStreams > 32) return "--congestionStreams must be between 1 and 32";
        s.simulateCards = s.congestionStreams + 1;
    } else {
        s.congestionStreams = s.simulateCards - 1;
    }
    if (p.is_used("--srcDevices") && !parseDevices(p.get<std::string>("--srcDevices"), s.initiators))
        return "Invalid --srcDevices list";
    if (p.is_used("--dstDevices") && !parseDevices(p.get<std::string>("--dstDevices"), s.peers))
        return "Invalid --dstDevices list";
    if (s.dieId < -1 || s.dieId > 1) return "--dieId must be -1, 0 or 1";
    if (p.is_used("--cuMask")) {
        const auto arg = p.get<std::string>("--cuMask");
        if (arg.size() < 3 || arg.substr(0, 2) != "0x") return "--cuMask requires a hexadecimal value with 0x prefix";
        const auto end = arg.data() + arg.size();
        const auto parsed = std::from_chars(arg.data() + 2, end, s.cuMask, 16);
        if (parsed.ec != std::errc{} || parsed.ptr != end || !s.cuMask || (s.cuMask & ~0x000fffff000fffffULL))
            return "Invalid or empty --cuMask for this dispatch layout";
        if (s.dieId != -1) return "Choose --cuMask or --dieId, not both";
    }
    const bool isolate = s.dieId >= 0 || s.cuMask;
    if (isolate && (s.isSingleDie || s.useSingleLinkForIcnRead || s.enableVpipeIdReadOptimize))
        return "Die or CU selection conflicts with legacy die or link selection";
    if (s.cuMask && (!(s.cuMask >> 32) || !(s.cuMask & 0xfffff))) s.dieId = (s.cuMask >> 32) ? 1 : 0;
    if (s.dieId >= 0) s.isSingleDie = true;

    bool policies = false;
    auto parse = [&](const char* name, const std::vector<std::string>& table, int& value) {
        if (!p.is_used(name)) return true;
        policies = true;
        auto it = std::find(table.begin(), table.end(), p.get<std::string>(name));
        if (it == table.end()) return false;
        value = static_cast<int>(it - table.begin());
        return true;
    };
    if (!parse("--ldCachePolicy", load, s.ldPolicy) || !parse("--stCachePolicy", store, s.stPolicy) ||
        !parse("--rmtCachePolicy", remote, s.remotePolicy) || !parse("--routeMode", routes, s.routeMode))
        return "Unknown bulk SM cache policy or route mode";
    if (policies && s.useNormalCopy) return "Cache policies and routing require bulk SM copies";
    if ((policies || isolate) && worldSize != 1)
        return "Select die, CU and cache controls in a single-process run";
    if (s.selectsDevices() && (worldSize != 1 || hasPpuPair()))
        return "Use ordinal filters only in single-process tests without --pair";
    if ((sim || s.selectsDevices() || isolate || policies) && keys.empty())
        return "Select compatible tests explicitly with -t or -p for debug controls";
    bool foundSim = false;
    for (const auto& key : keys) {
        const bool synthetic = key.find("debug_single_ppu_") == 0 || key.find("debug_two_ppu_") == 0;
        const bool link = key.find("debug_two_ppu_link_") == 0;
        foundSim |= synthetic && !link;
        const bool d2d = key.find("device_to_device_") == 0 && key.find("memcpy") != std::string::npos;
        const bool aggregate = key.find("all_to_one_") == 0 || key.find("one_to_all_") == 0;
        const bool local = key.find("debug_single_ppu_") == 0 || key == "device_local_copy_sm";
        if (s.selectsDevices() && !synthetic && !aggregate && !d2d) return "Device filters do not apply to " + key;
        if (synthetic && s.useSingleLinkForIcnRead)
            return "Use the link scan diagnostic without legacy single-link steering";
        if (isolate && (link || (!synthetic && !aggregate && !d2d && !local) ||
                        (!endsWith(key, "_sm") && (!endsWith(key, "_ce") || local))))
            return "Die selection requires SM copies or peer CE copies on one host";
        if ((s.cuMask || policies) && (!endsWith(key, "_sm") || (!synthetic && !aggregate && !d2d && !local)))
            return "CU and cache controls require local or peer SM copy tests";
        if (policies && local && (p.is_used("--routeMode") || p.is_used("--rmtCachePolicy")))
            return "Local traffic has no peer cache or route";
        if (policies && !local && ((endsWith(key, "read_sm") && p.is_used("--ldCachePolicy")) ||
                                  (endsWith(key, "write_sm") && p.is_used("--stCachePolicy"))))
            return "Select the remote policy for the peer side of a bulk copy";
    }
    if (sim && !foundSim) return "--simulateCards and --congestionStreams require a simulation testcase";
    if (s.selectsDevices() || policies) s.disablePerformanceCache = true;
    return {};
}

std::string validateDevices(const std::vector<std::string>& keys) {
    for (const auto* ids : {&gSettings.initiators, &gSettings.peers}) {
        for (int id : *ids) if (id >= deviceCount) return "Selected ordinal is not visible: " + std::to_string(id);
    }
    if (gSettings.selectsDevices()) {
        for (const auto& key : keys) {
            const bool local = key.find("debug_single_ppu_") == 0;
            bool match = false;
            for (int a = 0; a < deviceCount; ++a) {
                for (int b = 0; b < deviceCount; ++b) {
                    if ((a == b) == local && gSettings.includesTransfer(a, b)) match = true;
                }
            }
            if (!match) return "Device filters select no eligible transfer for " + key;
        }
    }
    if (gSettings.dieId < 0 && !gSettings.cuMask && gSettings.routeMode == 1) return {};
    if (gSettings.dieId >= 0) {
        for (const auto& key : keys) {
            if (endsWith(key, "_ce") && !EitTableProvider::supportsLinkControl(true))
                return "CE die selection requires runtime stream hints";
        }
    }
    for (int id = 0; id < deviceCount; ++id) {
        if (!isPpuPairEndpoint(id)) continue;
        if (getDeviceCompCap(id) != 89) return "Selected die, CU or route control requires the supported SM 89 layout";
        if (gSettings.dieId == 1 || (gSettings.cuMask >> 32)) {
            hgmlDevice_t handle;
            hgmlEnableState_t active;
            if (hgmlDeviceGetHandleByUUID(getDeviceUuidString(id).c_str(), &handle) != HGML_SUCCESS ||
                hgmlDeviceGetIcnLinkState(handle, PPU_ICN_LINK_PER_DIE(), &active) != HGML_SUCCESS ||
                active != HGML_FEATURE_ENABLED) return "Cannot confirm the second die on a selected PPU";
        }
    }
    return {};
}
}  // namespace debug
