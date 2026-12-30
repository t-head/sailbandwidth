/*
 * SPDX-FileCopyrightText: Copyright (c) 2025-2026 T-Head (Shanghai) Semiconductor Co., Ltd. All rights reserved.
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

#ifndef PPU_COMMON_H_
#define PPU_COMMON_H_

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <float.h>
#include <iomanip>
#include <iostream>
#include <limits>
#include <limits.h>
#include <optional>
#include <ostream>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <hggc.h>
#include <hggc_runtime.h>
#include <hgml.h>

#include "drv_eit/hggc_eit_pccl.h"
#include "error_handling.h"

// ICN link
#define MAX_ICNLINK_PPU0010 7
#define MAX_ICNLINK_PPU0015 8

#define PER_DIE_ICNLINK_PPU0015 4
// Dma ring
#define MAX_DMA_RING_PPU0015 16

// icn link define
#define PPU_DIE() ((sm < 89)  ? 1 : 2)

#define PPU_ICN_LINK() \
    ((sm < 89)  ? MAX_ICNLINK_PPU0010 : MAX_ICNLINK_PPU0015)

#define PPU_DMA_RING() MAX_DMA_RING_PPU0015

#define PPU_ICN_LINK_PER_DIE() PER_DIE_ICNLINK_PPU0015

#define PPU_DIE0_DMA_RING_ID_BASE 0
#define PPU_DIE1_DMA_RING_ID_BASE (PPU_DMA_RING() / 2)

#define GET_ICN_LINK_NUMBER() \
    ((gSettings.vpipeIdForDie0 >= 0) ? (gSettings.vpipeIdForDie0) : \
     (gSettings.vpipeIdForDie1 >= 0) ? (gSettings.vpipeIdForDie1 + (PPU_ICN_LINK_PER_DIE())) : \
                             (gSettings.linkId))

#define ADJUST_SM_COUNT_FOR_SINGLE_DIE(nBlocks) \
    do { \
        if (sm >= 89 && gSettings.isSingleDie) (nBlocks) = ((nBlocks) / 2 > 0) ? (nBlocks) / 2 : 1; \
    } while(0)


extern bool ppuVpipeIdEnable;

#define SAILBW_PPU_MODELS(X)                 \
    X(_PPU_ZW610,    1, "PPU-ZW610")        \
    X(_PPU_ZW810,    2, "PPU-ZW810")        \
    X(_PPU_ZW805,    3, "PPU-ZW805")        \
    X(_PPU_ZW610E,   4, "PPU-ZW610E")       \
    X(_PPU_ZW810E,   5, "PPU-ZW810E")       \
    X(_PPU_ZW810_H,  6, "PPU-ZW810-H")      \
    X(_PPU_ZW805_H,  7, "PPU-ZW805-H")      \
    X(_ZW_M890P,     8, "ZW-M890P")         \
    X(_ZW_M890L,     9, "ZW-M890L")         \
    X(_ZW_M530,     10, "ZW-M530")          \
    X(_ZW_M530P,    11, "ZW-M530P")

typedef enum : int {
    _PPU_TYPE_ANY = -1,
    _PPU_UNKNOWN = 0,
#define SAILBW_PPU_ENUM(type, id, name) type = id,
    SAILBW_PPU_MODELS(SAILBW_PPU_ENUM)
#undef SAILBW_PPU_ENUM
    _PPU_TYPE_COUNT
} PPU_TYPE;

constexpr PPU_TYPE ppuTypeFromName(std::string_view name) {
#define SAILBW_PPU_MATCH(type, id, label) if (name == label) return type;
    SAILBW_PPU_MODELS(SAILBW_PPU_MATCH)
#undef SAILBW_PPU_MATCH
    return _PPU_UNKNOWN;
}

#undef SAILBW_PPU_MODELS

enum class sailbandwidthIcnRemoteType {
    Unknown = 0,
    DirectPPU,
    Switch,
};

typedef struct IcnReadConfig {
   bool enableVpipeIdReadOptimize = false;
   bool enableSplitSizeReadOptimize = false;

   bool useSingleLinkForIcnRead = false;
   uint32_t vpipeId = 0;
   int vpipeIdForDie0 = -1;
   int vpipeIdForDie1 = -1;
} IcnReadConfig;

struct ReadCeUtilizationPlan {
    int splitCount = 1;
    bool useSingleLinkForIcnRead = false;
};

IcnReadConfig getReadCeConfig();
bool isReadCeSplitEnabled(bool isMultinode = false, bool isAggregate = false);
int getReadCeSplitCount(bool isMultinode, const std::vector<int>& remoteTypes, const std::vector<int>& endpointIds, const char* endpointName, bool isAggregate = false);
std::vector<unsigned long long> splitReadSize(unsigned long long size, int splitCount);

// vpipe id class
class EitTableProvider {
 public:
    static HGresult hgMemCreateEx(HGmemGenericAllocationHandle* handle, size_t size, const HGmemAllocationProp* prop, unsigned long long flags);
    static HGresult setStreamToVpipeId(HGstream stream, HGdeviceptr buffer, uint32_t vpipeId);
    static HGresult setStreamToRingId(HGstream stream, uint32_t ringId);

 private:
    EitTableProvider();

    static const EitTableProvider& getInstance();

    const HGeitPccl* eitTable = nullptr;
    hggcError_t eitTableResult = hggcErrorInvalidValue;
    hggcError_t copyPrimitiveResult = hggcErrorInvalidValue;
    hggcError_t streamHintResult = hggcErrorInvalidValue;
};

int getDeviceCompCap(int hggcDev = -1);
PPU_TYPE getPpuType();
void setCUMask(int dev, const void* func);
bool getIcnTotalBW(int srcDev, int dstDev, std::string key, int *icnTotalBW, bool isMultiTest,
                   const ReadCeUtilizationPlan &readCePlan = {});

sailbandwidthIcnRemoteType detectIcnRemoteType(unsigned int deviceIndex);

#endif  // PPU_COMMON_H_
