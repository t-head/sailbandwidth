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

#ifndef MULTINODE_PAIR_PATTERN_H_
#define MULTINODE_PAIR_PATTERN_H_

#include <cstddef>
#include <cstdint>
#include <hggc.h>
#include <hggc_runtime.h>

// Each word depends on the transport and its absolute position. The odd
// multiplier and xor shifts preserve distinct seeds at the same offset.
__host__ __device__ inline uint32_t pairPatternWord(uint32_t seed, uint64_t word) {
    // Vary the stride as well as the starting value across 16 GiB regions.
    // An additive region tag alone would repeat an entire shifted interval.
    const uint32_t region = static_cast<uint32_t>(word >> 32);
    const uint32_t stride = 0x9e3779b9u + 2u * region;
    uint32_t value = seed + static_cast<uint32_t>(word) * stride + region * 0x85ebca6bu;
    value ^= value << 13;
    value ^= value >> 17;
    return value ^ (value << 5);
}

void fillPairBuffer(HGdeviceptr buffer, size_t bytes, uint32_t seed);
void checkPairBuffer(HGdeviceptr buffer, size_t bytes, uint32_t seed, HGdeviceptr mismatch);
void preloadPairKernels();

#endif  // MULTINODE_PAIR_PATTERN_H_
