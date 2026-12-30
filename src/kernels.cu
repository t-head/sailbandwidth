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

#include "kernels.cuh"
#include "memcpy.h"
#ifdef MULTINODE
#include "multinode_pairs/pair_pattern.h"
#endif
#if 0
#include <hggc_awbarrier_primitives.h>
#endif

union Pack128 {
  int4 i4;
  uint4 u4;
  ulong2 l2;
};

// local load cache policy
#define NUM_LD_CP 9
#define LD_VOLATILE 0
#define LD_CA 1 // kp0 cache in all level
#define LD_G 2  // kp1 (read only) read through L1, cache in L2 and LLC
#define LD_CG 3 // kp2 read through L1/L2, cache in LLC
#define LD_CV 4 // kp3 (don't cache), read through L1/L2/LLC bulk write policy
#define LD_CS 5
                /* kp4 (cache streaming), streaming cache replacement policy for current.     \
                   cache line last: kp5 last use cache replacement policy for current         \
                   cache line */
#define LD_CE 6
#define LD_BL 7 // kp6 (bypass local), bypass L1/L2
#define LD_BA 8 // kp7 (bypass all), bypass L1/L2/LLC bulk read policy

// local store cache policy
#define NUM_ST_CP 7
#define ST_VOLATILE 0
#define ST_WB 1 // kp0 write back, cache in L1
#define ST_CG 2 // kp2 write through L1/L2, cache in LLC
#define ST_WT 3 // kp3, write through L1/L2/LLC, write to memory
#define ST_CS 4
#define ST_BL 5 // kp6 (bypass local), bypass L1/L2
#define ST_BA 6 // kp7 (bypass all), bypass L1/L2/LLC bulk read policy

// remote load/store cache policy
#define NUM_RMT_CP 4
#define RMT_C 0        // LLC kp2
#define RMT_VOLATILE 1 // LLC kp2
#define RMT_NCP 2      // LLC kp3
#define RMT_BYPASS 3   // LLC kp7

// [ppu1.5] remote route mode
#define NUM_RTMD 3
#define RTMD_NORMAL 0
#define RTMD_PA 1
#define RTMD_AR 2

#define REPEAT_P2P_BULK(func, ...)                                                                      \
    setCUMask(dev, reinterpret_cast<const void *>(func<__VA_ARGS__>));                                  \
    if (blocks == -1 || threads == -1) {                                                                \
        HGGC_ASSERT(hggcOccupancyMaxPotentialBlockSize(&blocks, &threads, func<__VA_ARGS__>));          \
        ASSERT(blocks > 0);                                                                             \
        if (blocks <= 1024) blocks = (1024 / blocks) * blocks;                                          \
        ADJUST_SM_COUNT_FOR_SINGLE_DIE(blocks);                                                         \
    }                                                                                                   \
    ASSERT(blocks > 0 && threads >= WARP_SIZE && threads % WARP_SIZE == 0);                            \
    for (unsigned long long r = 0; r < desc.loopCount; r++) {                                           \
        func<__VA_ARGS__><<<blocks, threads, 0, stream>>>(                                              \
            (Pack128 *)dst, (Pack128 *)src, desc.copySize / sizeof(Pack128));                           \
    }                                                                                                   \
    HGGC_ASSERT(hggcGetLastError());

#define SWITCH_P2P_BULK_RTM(FUNC, _LD_CP, _ST_CP, rmt)                          \
    if (sm >= 89) {                                                             \
        switch (rmt) {                                                          \
            case RTMD_NORMAL:                                                   \
                REPEAT_P2P_BULK(FUNC, _LD_CP, _ST_CP, RTMD_NORMAL) break;       \
            case RTMD_PA:                                                       \
                REPEAT_P2P_BULK(FUNC, _LD_CP, _ST_CP, RTMD_PA) break;           \
            case RTMD_AR:                                                       \
                REPEAT_P2P_BULK(FUNC, _LD_CP, _ST_CP, RTMD_AR) break;           \
            default:                                                            \
                printf("Error: unknown remote route mode %d\n", rmt);           \
        }                                                                       \
    } else {                                                                    \
        if (rmt == -1) {                                                        \
            REPEAT_P2P_BULK(FUNC, _LD_CP, _ST_CP, -1) break;                    \
        } else {                                                                \
            REPEAT_P2P_BULK(FUNC, _LD_CP, _ST_CP, 0) break;                     \
        }                                                                       \
    }

#define SWITCH_P2P_BULK_LOAD_RTM(FUNC, ld_cp, _ST_CP, rmt)                      \
    switch (ld_cp) {                                                            \
        case RMT_C:                                                             \
            SWITCH_P2P_BULK_RTM(FUNC, RMT_C, _ST_CP, rmt) break;                \
        case RMT_VOLATILE:                                                      \
            SWITCH_P2P_BULK_RTM(FUNC, RMT_VOLATILE, _ST_CP, rmt) break;         \
        case RMT_NCP:                                                           \
            SWITCH_P2P_BULK_RTM(FUNC, RMT_NCP, _ST_CP, rmt) break;              \
        case RMT_BYPASS:                                                        \
            SWITCH_P2P_BULK_RTM(FUNC, RMT_BYPASS, _ST_CP, rmt) break;           \
        default:                                                                \
            printf("Error: unknown load cache policy %d\n", ld_cp);             \
    }                                                                           \

#define SWITCH_P2P_BULK_LOAD_KERN1(FUNC, ld_cp, _ST_CP, rmt)                    \
    if (rmt < 0) {                                                              \
        switch (ld_cp) {                                                        \
            case LD_VOLATILE:                                                   \
                REPEAT_P2P_BULK(FUNC, LD_VOLATILE, _ST_CP, -1) break;           \
            case LD_CA:                                                         \
                REPEAT_P2P_BULK(FUNC, LD_CA, _ST_CP, -1) break;                 \
            case LD_G:                                                          \
                REPEAT_P2P_BULK(FUNC, LD_G, _ST_CP, -1) break;                  \
            case LD_CG:                                                         \
                REPEAT_P2P_BULK(FUNC, LD_CG, _ST_CP, -1) break;                 \
            case LD_CV:                                                         \
                REPEAT_P2P_BULK(FUNC, LD_CV, _ST_CP, -1) break;                 \
            case LD_CS:                                                         \
                REPEAT_P2P_BULK(FUNC, LD_CS, _ST_CP, -1) break;                 \
            case LD_CE:                                                         \
                REPEAT_P2P_BULK(FUNC, LD_CE, _ST_CP, -1) break;                 \
            case LD_BL:                                                         \
                REPEAT_P2P_BULK(FUNC, LD_BL, _ST_CP, -1) break;                 \
            case LD_BA:                                                         \
                REPEAT_P2P_BULK(FUNC, LD_BA, _ST_CP, -1) break;                 \
            default:                                                            \
                printf("Error: unknown load cache policy %d\n", ld_cp);         \
        }                                                                       \
    } else {                                                                    \
        SWITCH_P2P_BULK_LOAD_RTM(FUNC, ld_cp, _ST_CP, rmt)                      \
    }

#define SWITCH_P2P_BULK_LOAD_KERN(FUNC, ld_cp, st_cp, rmt)                      \
    switch (st_cp) {                                                            \
        case ST_VOLATILE:                                                       \
            SWITCH_P2P_BULK_LOAD_KERN1(FUNC, ld_cp, ST_VOLATILE, rmt) break;    \
        case ST_WB:                                                             \
            SWITCH_P2P_BULK_LOAD_KERN1(FUNC, ld_cp, ST_WB, rmt) break;          \
        case ST_CG:                                                             \
            SWITCH_P2P_BULK_LOAD_KERN1(FUNC, ld_cp, ST_CG, rmt) break;          \
        case ST_WT:                                                             \
            SWITCH_P2P_BULK_LOAD_KERN1(FUNC, ld_cp, ST_WT, rmt) break;          \
        case ST_CS:                                                             \
            SWITCH_P2P_BULK_LOAD_KERN1(FUNC, ld_cp, ST_CS, rmt) break;          \
        case ST_BL:                                                             \
            SWITCH_P2P_BULK_LOAD_KERN1(FUNC, ld_cp, ST_BL, rmt) break;          \
        case ST_BA:                                                             \
            SWITCH_P2P_BULK_LOAD_KERN1(FUNC, ld_cp, ST_BA, rmt) break;          \
        default:                                                                \
            printf("Error: unknown store cache policy %d\n", st_cp);            \
    }

#define SWITCH_P2P_BULK_STORE_RTM(FUNC, _LD_CP, st_cp, rmt)                     \
{                                                                               \
    switch (st_cp) {                                                            \
        case RMT_C:                                                             \
            SWITCH_P2P_BULK_RTM(FUNC, _LD_CP, RMT_C, rmt) break;                \
        case RMT_VOLATILE:                                                      \
            SWITCH_P2P_BULK_RTM(FUNC, _LD_CP, RMT_VOLATILE, rmt) break;         \
        case RMT_NCP:                                                           \
            SWITCH_P2P_BULK_RTM(FUNC, _LD_CP, RMT_NCP, rmt) break;              \
        case RMT_BYPASS:                                                        \
            SWITCH_P2P_BULK_RTM(FUNC, _LD_CP, RMT_BYPASS, rmt) break;           \
        default:                                                                \
            printf("Error: unknown store cache policy %d\n", st_cp);            \
    }                                                                           \
}

#define SWITCH_P2P_BULK_STORE_KERN1(FUNC, _LD_CP, st_cp, rmt)                   \
    if (rmt < 0) {                                                              \
        switch (st_cp) {                                                        \
            case ST_VOLATILE:                                                   \
                REPEAT_P2P_BULK(FUNC, _LD_CP, ST_VOLATILE, -1) break;           \
            case ST_WB:                                                         \
                REPEAT_P2P_BULK(FUNC, _LD_CP, ST_WB, -1) break;                 \
            case ST_CG:                                                         \
                REPEAT_P2P_BULK(FUNC, _LD_CP, ST_CG, -1) break;                 \
            case ST_WT:                                                         \
                REPEAT_P2P_BULK(FUNC, _LD_CP, ST_WT, -1) break;                 \
            case ST_CS:                                                         \
                REPEAT_P2P_BULK(FUNC, _LD_CP, ST_CS, -1) break;                 \
            case ST_BL:                                                         \
                REPEAT_P2P_BULK(FUNC, _LD_CP, ST_BL, -1) break;                 \
            case ST_BA:                                                         \
                REPEAT_P2P_BULK(FUNC, _LD_CP, ST_BA, -1) break;                 \
            default:                                                            \
                printf("Error: unknown store cache policy %d\n", st_cp);        \
        }                                                                       \
    } else {                                                                    \
        SWITCH_P2P_BULK_STORE_RTM(FUNC, _LD_CP, st_cp, rmt)                     \
    }

#define SWITCH_P2P_BULK_STORE_KERN(FUNC, ld_cp, st_cp, rmt)                     \
    switch (ld_cp) {                                                            \
        case LD_VOLATILE:                                                       \
            SWITCH_P2P_BULK_STORE_KERN1(FUNC, LD_VOLATILE, st_cp, rmt) break;   \
        case LD_CA:                                                             \
            SWITCH_P2P_BULK_STORE_KERN1(FUNC, LD_CA, st_cp, rmt) break;         \
        case LD_G:                                                              \
            SWITCH_P2P_BULK_STORE_KERN1(FUNC, LD_G, st_cp, rmt) break;          \
        case LD_CG:                                                             \
            SWITCH_P2P_BULK_STORE_KERN1(FUNC, LD_CG, st_cp, rmt) break;         \
        case LD_CV:                                                             \
            SWITCH_P2P_BULK_STORE_KERN1(FUNC, LD_CV, st_cp, rmt) break;         \
        case LD_CS:                                                             \
            SWITCH_P2P_BULK_STORE_KERN1(FUNC, LD_CS, st_cp, rmt) break;         \
        case LD_CE:                                                             \
            SWITCH_P2P_BULK_STORE_KERN1(FUNC, LD_CE, st_cp, rmt) break;         \
        case LD_BL:                                                             \
            SWITCH_P2P_BULK_STORE_KERN1(FUNC, LD_BL, st_cp, rmt) break;         \
        case LD_BA:                                                             \
            SWITCH_P2P_BULK_STORE_KERN1(FUNC, LD_BA, st_cp, rmt) break;         \
        default:                                                                \
            printf("Error: unknown load cache policy %d\n", ld_cp);             \
    }

template <int CACHE_POLICY>
inline __device__ void bulk_fetch128(Pack128 &v, const Pack128 *p) {
    if (CACHE_POLICY == LD_VOLATILE) {
        v.u4 = __ppu_global_load_bulk_volatile_b32x4((volatile const void *)(p));
    } else if (CACHE_POLICY == LD_CA) {
        v.u4 = __ppu_global_ldca_bulk_b32x4((const void *)(p));
    } else if (CACHE_POLICY == LD_G) {
        v.u4 = __ppu_global_ldg_bulk_b32x4((const void *)(p));
    } else if (CACHE_POLICY == LD_CG) {
        v.u4 = __ppu_global_ldcg_bulk_b32x4((const void *)(p));
    } else if (CACHE_POLICY == LD_CV) {
        v.u4 = __ppu_global_ldcv_bulk_b32x4((const void *)(p));
    } else if (CACHE_POLICY == LD_CS) {
        v.u4 = __ppu_global_ldcs_bulk_b32x4((const void *)(p));
    } else if (CACHE_POLICY == LD_CE) {
        v.u4 = __ppu_global_ldce_bulk_b32x4((const void *)(p));
    } else if (CACHE_POLICY == LD_BL) {
        v.u4 = __ppu_global_ldbl_bulk_b32x4((const void *)(p));
    } else if (CACHE_POLICY == LD_BA) {
        v.u4 = __ppu_global_ldba_bulk_b32x4((const void *)(p));
    }
}

template <int CACHE_POLICY, int RTMD>
inline __device__ void remote_fetch128(Pack128 &v, const Pack128 *p) {
#if __HGGC_ARCH__ >= 150
    if (CACHE_POLICY == RMT_C) {
        v.u4 = __ppu_remote_load_bulk_b32x4((const void *)(p), RTMD);
    } else if (CACHE_POLICY == RMT_VOLATILE) {
        v.u4 = __ppu_remote_load_bulk_volatile_b32x4((volatile const void *)(p), RTMD);
    } else if (CACHE_POLICY == RMT_NCP) {
        v.u4 = __ppu_remote_load_bulk_ncp_b32x4((const void *)(p), RTMD);
    } else if (CACHE_POLICY == RMT_BYPASS) {
        v.u4 = __ppu_remote_load_bulk_bypass_b32x4((const void *)(p), RTMD);
    }
#elif __HGGC_ARCH__ >= 100
    if (CACHE_POLICY == RMT_C) {
        v.u4 = __ppu_remote_load_bulk_b32x4((const void *)(p));
    } else if (CACHE_POLICY == RMT_VOLATILE) {
        v.u4 = __ppu_remote_load_bulk_volatile_b32x4((volatile const void *)(p));
    } else if (CACHE_POLICY == RMT_NCP) {
        v.u4 = __ppu_remote_load_bulk_ncp_b32x4((const void *)(p));
    } else if (CACHE_POLICY == RMT_BYPASS) {
        v.u4 = __ppu_remote_load_bulk_bypass_b32x4((const void *)(p));
    }
#endif
}

template <int CACHE_POLICY>
inline __device__ void bulk_store128(Pack128 *p, Pack128 &v) {
    if (CACHE_POLICY == ST_VOLATILE) {
        __ppu_global_store_bulk_volatile_b32x4((volatile void *)(p), v.u4);
    } else if (CACHE_POLICY == ST_WB) {
        __ppu_global_stwb_bulk_b32x4((void *)(p), v.u4);
    } else if (CACHE_POLICY == ST_CG) {
        __ppu_global_stcg_bulk_b32x4((void *)(p), v.u4);
    } else if (CACHE_POLICY == ST_WT) {
        __ppu_global_stwt_bulk_b32x4((void *)(p), v.u4);
    } else if (CACHE_POLICY == ST_CS) {
        __ppu_global_stcs_bulk_b32x4((void *)(p), v.u4);
    } else if (CACHE_POLICY == ST_BL) {
        __ppu_global_stbl_bulk_b32x4((void *)(p), v.u4);
    } else if (CACHE_POLICY == ST_BA) {
        __ppu_global_stba_bulk_b32x4((void *)(p), v.u4);
    }
}

template <int CACHE_POLICY, int RTMD>
inline __device__ void remote_store128(Pack128 *p, Pack128 &v) {
#if __HGGC_ARCH__ >= 150
    if (CACHE_POLICY == RMT_C) {
        __ppu_remote_store_bulk_b32x4((void *)(p), v.u4, RTMD);
    } else if (CACHE_POLICY == RMT_VOLATILE) {
        __ppu_remote_store_bulk_volatile_b32x4((volatile void *)(p), v.u4, RTMD);
    } else if (CACHE_POLICY == RMT_NCP) {
        __ppu_remote_store_bulk_ncp_b32x4((void *)(p), v.u4, RTMD);
    } else if (CACHE_POLICY == RMT_BYPASS) {
        __ppu_remote_store_bulk_bypass_b32x4((void *)(p), v.u4, RTMD);
    }
#elif __HGGC_ARCH__ >= 100
    if (CACHE_POLICY == RMT_C) {
        __ppu_remote_store_bulk_b32x4((void *)(p), v.u4);
    } else if (CACHE_POLICY == RMT_VOLATILE) {
        __ppu_remote_store_bulk_volatile_b32x4((volatile void *)(p), v.u4);
    } else if (CACHE_POLICY == RMT_NCP) {
        __ppu_remote_store_bulk_ncp_b32x4((void *)(p), v.u4);
    } else if (CACHE_POLICY == RMT_BYPASS) {
        __ppu_remote_store_bulk_bypass_b32x4((void *)(p), v.u4);
    }
#endif
}

#define BULK_V4_DATA_SIZE 512
#define BULK_V4_ELEM_LEN (BULK_V4_DATA_SIZE / 16)

static __host__ __device__ constexpr bool isSupportedBulkUnroll(int factor) {
    return factor == 1 || factor == 2 || factor == 4;
}

template <int LD_CP, int ST_CP, int LOAD_ROUTE, int STORE_ROUTE, int UNROLL>
inline __device__ void copyBulkTiles(Pack128 *__restrict__ dst, const Pack128 *__restrict__ src, size_t numElems) {
    static_assert(isSupportedBulkUnroll(UNROLL), "Unsupported bulk copy unroll factor");
    const int warp = threadIdx.x / WARP_SIZE;
    const int warpsPerBlock = blockDim.x / WARP_SIZE;
    const int block = blockIdx.x;
    const int blocks = gridDim.x;
    const size_t stride = static_cast<size_t>(BULK_V4_ELEM_LEN) * warpsPerBlock * blocks;
    size_t offset = (static_cast<size_t>(block) * warpsPerBlock + warp) * BULK_V4_ELEM_LEN;

    auto load = [](Pack128 &value, const Pack128 *p) {
        if constexpr (LOAD_ROUTE < 0) bulk_fetch128<LD_CP>(value, p);
        else remote_fetch128<LD_CP, LOAD_ROUTE>(value, p);
    };
    auto store = [](Pack128 *p, Pack128 &value) {
        if constexpr (STORE_ROUTE < 0) bulk_store128<ST_CP>(p, value);
        else remote_store128<ST_CP, STORE_ROUTE>(p, value);
    };

    // Issue all loads in a complete group before consuming the first result.
    while (offset + (UNROLL - 1) * stride < numElems) {
        Pack128 values[UNROLL];
        #pragma unroll
        for (int i = 0; i < UNROLL; ++i) {
            load(values[i], src + offset + i * stride);
        }
        #pragma unroll
        for (int i = 0; i < UNROLL; ++i) {
            store(dst + offset + i * stride, values[i]);
        }
        offset += UNROLL * stride;
    }

    if constexpr (UNROLL > 1) {
        while (offset < numElems) {
            Pack128 value;
            load(value, src + offset);
            store(dst + offset, value);
            offset += stride;
        }
    }
}

template <int LD_CP, int ST_CP, int RTMD, int UNROLL = 1>
__global__ void copyp2p_load_bulk_v4(Pack128 *__restrict__ dst, Pack128 *__restrict__ src, size_t numElems) {
    copyBulkTiles<LD_CP, ST_CP, RTMD, -1, UNROLL>(dst, src, numElems);
}

template <int LD_CP, int ST_CP, int RTMD, int UNROLL = 1>
__global__ void copyp2p_store_bulk_v4(Pack128 *__restrict__ dst, Pack128 *__restrict__ src, size_t numElems) {
    copyBulkTiles<LD_CP, ST_CP, -1, RTMD, UNROLL>(dst, src, numElems);
}

__global__ void simpleCopyKernel(unsigned long long loopCount, uint4 *dst, uint4 *src) {
    for (unsigned int i = 0; i < loopCount; i++) {
        const int idx = blockIdx.x * blockDim.x + threadIdx.x;
        size_t offset = idx * sizeof(uint4);
        uint4* dst_uint4 = reinterpret_cast<uint4*>((char*)dst + offset);
        uint4* src_uint4 = reinterpret_cast<uint4*>((char*)src + offset);
        __stcg(dst_uint4, __ldcg(src_uint4));
    }
}

__global__ void stridingMemcpyKernel(unsigned int totalThreadCount, unsigned long long loopCount, uint4* dst, uint4* src, size_t chunkSizeInElement) {
    unsigned long long from = blockDim.x * blockIdx.x + threadIdx.x;
    unsigned long long bigChunkSizeInElement = chunkSizeInElement / 12;
    dst += from;
    src += from;
    uint4* dstBigEnd = dst + (bigChunkSizeInElement * 12) * totalThreadCount;
    uint4* dstEnd = dst + chunkSizeInElement * totalThreadCount;

    for (unsigned int i = 0; i < loopCount; i++) {
        uint4* cdst = dst;
        uint4* csrc = src;

        while (cdst < dstBigEnd) {
            uint4 pipe_0 = *csrc; csrc += totalThreadCount;
            uint4 pipe_1 = *csrc; csrc += totalThreadCount;
            uint4 pipe_2 = *csrc; csrc += totalThreadCount;
            uint4 pipe_3 = *csrc; csrc += totalThreadCount;
            uint4 pipe_4 = *csrc; csrc += totalThreadCount;
            uint4 pipe_5 = *csrc; csrc += totalThreadCount;
            uint4 pipe_6 = *csrc; csrc += totalThreadCount;
            uint4 pipe_7 = *csrc; csrc += totalThreadCount;
            uint4 pipe_8 = *csrc; csrc += totalThreadCount;
            uint4 pipe_9 = *csrc; csrc += totalThreadCount;
            uint4 pipe_10 = *csrc; csrc += totalThreadCount;
            uint4 pipe_11 = *csrc; csrc += totalThreadCount;

            *cdst = pipe_0; cdst += totalThreadCount;
            *cdst = pipe_1; cdst += totalThreadCount;
            *cdst = pipe_2; cdst += totalThreadCount;
            *cdst = pipe_3; cdst += totalThreadCount;
            *cdst = pipe_4; cdst += totalThreadCount;
            *cdst = pipe_5; cdst += totalThreadCount;
            *cdst = pipe_6; cdst += totalThreadCount;
            *cdst = pipe_7; cdst += totalThreadCount;
            *cdst = pipe_8; cdst += totalThreadCount;
            *cdst = pipe_9; cdst += totalThreadCount;
            *cdst = pipe_10; cdst += totalThreadCount;
            *cdst = pipe_11; cdst += totalThreadCount;
        }

        while (cdst < dstEnd) {
            *cdst = *csrc; cdst += totalThreadCount; csrc += totalThreadCount;
        }
    }
}

// This kernel performs a split warp copy, alternating copy directions across warps.
__global__ void splitWarpCopyKernel(unsigned long long loopCount, uint4 *dst, uint4 *src) {
    for (unsigned int i = 0; i < loopCount; i++) {
        unsigned int idx = blockIdx.x * blockDim.x + threadIdx.x;
        unsigned int globalWarpId = idx / warpSize;
        unsigned int warpLaneId = idx % warpSize;
        uint4* dst_uint4;
        uint4* src_uint4;

        // alternate copy directions across warps
        if (globalWarpId & 0x1) {
            // odd warp
            dst_uint4 = dst + (globalWarpId * warpSize + warpLaneId);
            src_uint4 = src + (globalWarpId * warpSize + warpLaneId);
        } else {
            // even warp
            dst_uint4 = src + (globalWarpId * warpSize + warpLaneId);
            src_uint4 = dst + (globalWarpId * warpSize + warpLaneId);
        }

        __stcg(dst_uint4, __ldcg(src_uint4));
    }
}

__global__ void ptrChasingKernel(struct LatencyNode *data, size_t size, unsigned int accesses, unsigned int targetBlock) {
    struct LatencyNode *p = data;
    if (blockIdx.x != targetBlock) return;
    for (auto i = 0; i < accesses; ++i) {
        p = p->next;
    }

    // avoid compiler optimization
    if (p == nullptr) {
        __trap();
    }
}

// multinode preload ptr
// Write the linked list through the owner's local mapping (`localData`) while
// encoding each `next` pointer relative to the executor rank's mapped base
// virtual address (`targetBaseAddr`). Fabric allocations map at independent VAs
// per process, so using the owner's VA would break remote pointer chasing.
__global__ void initPtrChasingBufferKernel(struct LatencyNode *localData, uintptr_t targetBaseAddr, uint64_t numNodes, unsigned int stride) {
    const uint64_t idx = static_cast<uint64_t>(blockIdx.x) * blockDim.x + threadIdx.x;
    if (idx < numNodes) {
        const uint64_t nextIdx = (idx + stride) % numNodes;
        localData[idx].next = reinterpret_cast<struct LatencyNode *>(targetBaseAddr + nextIdx * sizeof(struct LatencyNode));
    }
}

HGresult initPtrChasingBuffer(HGstream stream, HGdeviceptr localBuffer, HGdeviceptr targetBaseAddress, size_t bufferSize, unsigned int stride) {
    const uint64_t numNodes = bufferSize / sizeof(struct LatencyNode);
    ASSERT(numNodes > 0);
    const unsigned int threadsPerBlock = 512;
    const unsigned long long blocks = (numNodes + threadsPerBlock - 1) / threadsPerBlock;
    initPtrChasingBufferKernel<<<blocks, threadsPerBlock, 0, stream>>>(
        reinterpret_cast<struct LatencyNode *>(localBuffer),
        static_cast<uintptr_t>(targetBaseAddress),
        numNodes,
        stride);
    HGGC_ASSERT(hggcGetLastError());
    return HGGC_SUCCESS;
}

static __device__ __noinline__
void mc_st_u32(unsigned int *dst, unsigned int v) {
}

static __device__ __noinline__
void mc_ld_u32(unsigned int *dst, const unsigned int *src) {
}

// Writes from regular memory to multicast memory
__global__ void multicastCopyKernel(unsigned long long loopCount, unsigned int* __restrict__ dst, unsigned int* __restrict__ src, size_t nElems) {
    const size_t totalThreadCount = blockDim.x * gridDim.x;
    const size_t offset = blockDim.x * blockIdx.x + threadIdx.x;
    unsigned int* const enddst = dst + nElems;
    dst += offset;
    src += offset;

    for (unsigned int i = 0; i < loopCount; i++) {
        // Reset pointers to src and dst chunks.
        unsigned int* cur_src_ptr = src;
        unsigned int* cur_dst_ptr = dst;
        #pragma unroll 12
        while (cur_dst_ptr < enddst) {
            mc_st_u32(cur_dst_ptr, *cur_src_ptr);
            cur_dst_ptr += totalThreadCount;
            cur_src_ptr += totalThreadCount;
        }
    }
}

__global__ void ptrChasingKernelTMA(void *data, size_t size, unsigned int accesses, unsigned int targetBlock);

void launchPtrChasingKernelSM(HGstream stream, void* data, size_t size,
                             unsigned int accesses, unsigned int targetBlock, unsigned int smCount) {
    ptrChasingKernel<<<smCount, 1, 0, stream>>>((struct LatencyNode*) data, size, accesses, targetBlock);
}

void launchPtrChasingKernelTMA(HGstream stream, void* data, size_t size,
                              unsigned int accesses, unsigned int targetBlock, unsigned int smCount) {
    ptrChasingKernelTMA <<<smCount, 1, 0, stream>>> (data, size, accesses, targetBlock);
}

double latencyPtrChaseKernel(const int srcId, void* data, size_t size, unsigned long long latencyMemAccessCnt,
                             unsigned smCount, PtrChasingKernel kernel, StreamSyncFunc streamSync) {
    HGstream stream;
    int device, clock_rate_khz;
    double latencySum = 0.0, finalLatencyPerAccessNs = 0.0;
    HGcontext srcCtx;
    hggcEvent_t start, end;
    float latencyMs = 0;

    // Retain and activate the executor context before creating context-bound events and streams.
    HG_ASSERT(hgDevicePrimaryCtxRetain(&srcCtx, srcId));
    HG_ASSERT(hgCtxSetCurrent(srcCtx));

    HGGC_ASSERT(hggcEventCreate(&start));
    HGGC_ASSERT(hggcEventCreate(&end));

    HG_ASSERT(hgStreamCreate(&stream, HG_STREAM_DEFAULT));
    HG_ASSERT(hgCtxGetDevice(&device));
    HG_ASSERT(hgDeviceGetAttribute(&clock_rate_khz, HG_DEVICE_ATTRIBUTE_CLOCK_RATE, device));

    if (kernel == launchPtrChasingKernelSM) {
        setCUMask(device, reinterpret_cast<const void *>(ptrChasingKernel));
    }
    int blocks = gSettings.nBlocks;
    if (blocks == -1) {
        blocks = smCount;
        ADJUST_SM_COUNT_FOR_SINGLE_DIE(blocks);
    }
    ASSERT(blocks > 0);
    const unsigned int accessesPerBlock = static_cast<unsigned int>(std::max<unsigned long long>(1ULL, latencyMemAccessCnt / blocks));
    const unsigned long long totalAccesses = static_cast<unsigned long long>(accessesPerBlock) * blocks;

    for (int targetBlock = 0; targetBlock < blocks; ++targetBlock) {
        HGGC_ASSERT(hggcEventRecord(start, stream));
        kernel(stream, data, size, accessesPerBlock, targetBlock, blocks);
        HGGC_ASSERT(hggcEventRecord(end, stream));
        HGGC_ASSERT(hggcGetLastError());
        // Use the caller's stream sync wrapper (e.g. MPI progress polling) when provided.
        HG_ASSERT(streamSync ? streamSync(stream) : hgStreamSynchronize(stream));
        HGGC_ASSERT(hggcEventElapsedTime(&latencyMs, start, end));
        latencySum += (latencyMs / 1000.0);
    }
    finalLatencyPerAccessNs = (latencySum * 1.0E9) / static_cast<double>(totalAccesses);

    HGGC_ASSERT(hggcEventDestroy(start));
    HGGC_ASSERT(hggcEventDestroy(end));
    HG_ASSERT(hgStreamDestroy(stream));
    HG_ASSERT(hgDevicePrimaryCtxRelease(srcId));

    return finalLatencyPerAccessNs;
}

#if 0
inline __device__ __mbarrier_token_t barrier_arrive1_tx(
__mbarrier_t *barrier, uint32_t expected_tx_count
) {
    __mbarrier_token_t token;

    asm volatile("mbarrier.arrive.expect_tx.release.cta.shared::cta.b64 %0, [%1], %2;"
                 : "=l"(token)
                 : "r"(static_cast<unsigned int>(__cvta_generic_to_shared(barrier))), "r"(expected_tx_count)
                 : "memory");
    return token;
}

inline __device__ bool barrier_try_wait_token(__mbarrier_t *barrier, __mbarrier_token_t token) {
    int __ready;
    asm volatile("{\n\t"
                 ".reg .pred p;\n\t"
                 "mbarrier.try_wait.acquire.cta.shared::cta.b64 p, [%1], %2;\n\t"
                 "selp.b32 %0, 1, 0, p;\n\t"
                 "}"
                 : "=r"(__ready)
                 : "r"(static_cast<unsigned int>(__cvta_generic_to_shared(barrier))),
                 "l"(token)
                 : "memory");
    return __ready;
}

inline __device__ void cp_async_bulk_global_to_shared(void *dest, void * src, __mbarrier_t *barrier, int size) {
    uint32_t smem_ptr = static_cast<uint32_t>(__cvta_generic_to_shared(dest));
    uint64_t gmem_ptr = static_cast<uint64_t>(__cvta_generic_to_global(src));
    uint32_t smem_barrier_ptr = static_cast<uint32_t>(__cvta_generic_to_shared(barrier));

    asm volatile(
        "cp.async.bulk.shared::cluster.global.mbarrier::complete_tx::bytes [%0], [%1], %2, [%3];\n"
        :
        : "r"(smem_ptr),
          "l"(gmem_ptr),
          "r"(size),
          "r"(smem_barrier_ptr)
        : "memory");
}

inline __device__ void cp_async_bulk_shared_to_global(void *dest, void * src, int size) {
    uint64_t dest_gmem_ptr = static_cast<uint64_t>(__cvta_generic_to_global(dest));
    uint32_t src_smem_ptr = static_cast<uint32_t>(__cvta_generic_to_shared(src));

    asm volatile(
    "cp.async.bulk.global.shared::cta.bulk_group [%0], [%1], %2;\n"
    :
    : "l"(dest_gmem_ptr),
      "r"(src_smem_ptr),
      "r"(size)
    : "memory");
}

inline __device__ void cp_async_bulk_commit_group() {
    asm volatile("cp.async.bulk.commit_group;\n" ::: "memory");
}

inline __device__ void cp_async_bulk_wait_all_read() {
    asm volatile("cp.async.bulk.wait_group.read 0; \n" ::: "memory");
}
#endif

#if 0
template <int chunk_size_bytes>
struct SMEMPIPE {
    alignas(16) char buf[chunk_size_bytes];
    __mbarrier_t bar;
};
#endif

static constexpr int TMA_COPY_WARPS      = 4;
static constexpr int TMA_COPY_THREADS    = TMA_COPY_WARPS * WARP_SIZE;
static constexpr int TMA_COPY_BLK_PER_SM = 2;
static constexpr size_t TMA_COPY_CHUNK   = 28672;
static constexpr size_t TMA_SMEM_ALIGN   = 128;

__global__ void tma_memcpy_kernel(char* dest, char *src, size_t num_bytes, unsigned long long loopCount, size_t chunkSize) {
#if 0
    extern __shared__ char smem_bytes[];

    __shared__ __mbarrier_t load_bar[TMA_COPY_WARPS];

    const int lane = threadIdx.x % WARP_SIZE;
    const int warp = threadIdx.x / WARP_SIZE;

    char* smem_aligned = (char*)(((size_t)smem_bytes + TMA_SMEM_ALIGN - 1) & ~(TMA_SMEM_ALIGN - 1));
    char* warp_buf = smem_aligned + warp * chunkSize;

    if (lane == 0) {
        __mbarrier_init(&load_bar[warp], 1);
    }

    size_t warp_offset = (size_t)(blockIdx.x * TMA_COPY_WARPS + warp) * chunkSize;
    size_t grid_stride = (size_t)gridDim.x * TMA_COPY_WARPS * chunkSize;

    for (unsigned long long loop = 0; loop < loopCount; loop++) {
        #pragma unroll 4
        for (size_t offset = warp_offset; offset < num_bytes; offset += grid_stride) {
            size_t chunk = min(chunkSize, num_bytes - offset);
            if (lane == 0) {
                cp_async_bulk_global_to_shared(warp_buf, src + offset, &load_bar[warp], (int)chunk);
                __mbarrier_token_t token = barrier_arrive1_tx(&load_bar[warp], (uint32_t)chunk);
                while (!barrier_try_wait_token(&load_bar[warp], token)) {}
                cp_async_bulk_shared_to_global(dest + offset, warp_buf, (int)chunk);
                cp_async_bulk_commit_group();
                cp_async_bulk_wait_all_read();
            }
        }
    }
#endif
}

__global__ void ptrChasingKernelTMA(void *data, size_t size, unsigned int accesses, unsigned int targetBlock) {
#if 0
    if (blockIdx.x != targetBlock) return;

    __shared__ SMEMPIPE<sizeof(struct TMALatencyNode)> smem;
    __mbarrier_init(&smem.bar, 1);

    struct TMALatencyNode* smem_aligned = reinterpret_cast<struct TMALatencyNode*>(&smem.buf[0]);

    struct TMALatencyNode *p = static_cast<struct TMALatencyNode*>(data);
    for (auto i = 0; i < accesses; ++i) {
        cp_async_bulk_global_to_shared(&smem_aligned->next, p, &smem.bar, sizeof(struct TMALatencyNode));
        __mbarrier_token_t token = barrier_arrive1_tx(&smem.bar, sizeof(struct TMALatencyNode));
        while (!barrier_try_wait_token(&smem.bar, token)) {}

        p = smem_aligned->next;
    }

    if (p == nullptr) {
        __trap();
    }
#endif
}

size_t copyKernelTMA(MemcpyDescriptor &desc) {
    HGdevice dev;
    HGcontext ctx;
    HGstream stream = desc.mainstream;

    HG_ASSERT(hgStreamGetCtx(stream, &ctx));
    HG_ASSERT(hgCtxGetDevice(&dev));

    int numSm;
    HG_ASSERT(hgDeviceGetAttribute(&numSm, HG_DEVICE_ATTRIBUTE_MULTIPROCESSOR_COUNT, dev));
    ADJUST_SM_COUNT_FOR_SINGLE_DIE(numSm);

    HGdeviceptr dst = desc.dstBuffer->getBuffer();
    HGdeviceptr src = desc.srcBuffer->getBuffer();
    if (desc.copySize % 16 != 0 || (size_t) src % 16 != 0 || (size_t) dst % 16 != 0) {
        std::cerr << "ERROR: TMA copy requires 16-byte alignment. copySize=" << desc.copySize
                  << " src=" << src << " dst=" << dst << std::endl;
        return 0;
    }

    setCUMask(dev, reinterpret_cast<const void *>(tma_memcpy_kernel));
    hggcFuncAttributes attrs = {};
    HGGC_ASSERT(hggcFuncGetAttributes(&attrs, tma_memcpy_kernel));

    size_t effectiveChunk = min((size_t)TMA_COPY_CHUNK,
                                (((size_t)attrs.maxDynamicSharedSizeBytes - TMA_SMEM_ALIGN) / TMA_COPY_WARPS) & ~(TMA_SMEM_ALIGN - 1));
    size_t effectiveSmem = TMA_COPY_WARPS * effectiveChunk + TMA_SMEM_ALIGN;

    HGGC_ASSERT(hggcFuncSetAttribute(tma_memcpy_kernel, hggcFuncAttributeMaxDynamicSharedMemorySize, (int)effectiveSmem));

    size_t numChunks = (desc.copySize + effectiveChunk - 1) / effectiveChunk;
    int numBlocks = min((int)numChunks, numSm * TMA_COPY_BLK_PER_SM);
    if (numBlocks < 1) numBlocks = 1;
    tma_memcpy_kernel<<<numBlocks, TMA_COPY_THREADS, effectiveSmem, stream>>>(
        (char*)dst, (char*)src, desc.copySize, desc.loopCount, effectiveChunk);

    return desc.copySize;
}

size_t copyKernel(MemcpyDescriptor &desc, SmCopyUnroll unroll) {
    HGdevice dev;
    HGcontext ctx;
    HGstream stream = desc.mainstream;
    // Keep auto-derived launch geometry local so it cannot leak into later testcases.
    int blocks = gSettings.nBlocks, threads = gSettings.nThreads;

    HG_ASSERT(hgStreamGetCtx(stream, &ctx));
    HG_ASSERT(hgCtxGetDevice(&dev));

    HGdeviceptr dst = desc.dstBuffer->getBuffer();
    HGdeviceptr src = desc.srcBuffer->getBuffer();
    bool isD2D = desc.dstBuffer->isDeviceBuffer() && desc.srcBuffer->isDeviceBuffer();
    bool isWrite = false;
    bool isLocalCopy = false;
    if (desc.dstBuffer->getMPIRank() == -1 && desc.srcBuffer->getMPIRank() == -1) {
        isWrite = desc.srcBuffer->getPrimaryCtx() == ctx;
        isLocalCopy = desc.dstBuffer->getBufferIdx() == desc.srcBuffer->getBufferIdx();
    }
#ifdef MULTINODE
    else {
        isWrite = (worldRank == desc.srcBuffer->getMPIRank());
        isLocalCopy = desc.dstBuffer->getMPIRank() == desc.srcBuffer->getMPIRank();
    }
#endif

    if (gSettings.useNormalCopy || !isD2D) {
        // Buffers smaller than the 64 MiB small-buffer threshold use the simple
        // copy kernel so the buffer size is not truncated; buffers at or above
        // the threshold use the optimized kernel.
        if (desc.copySize < (smallBufferThreshold * _MiB)) {
            // copy size is rounded down to 16 bytes
            unsigned int numUint4 = desc.copySize / sizeof(uint4);
            // we allow max 1024 threads per block, and then scale out the copy across multiple blocks
            dim3 block(std::min(numUint4, static_cast<unsigned int>(1024)));
            dim3 grid(numUint4/block.x);
            setCUMask(dev, reinterpret_cast<const void *>(simpleCopyKernel));
            simpleCopyKernel<<<grid, block, 0 , stream>>> (desc.loopCount, (uint4 *)dst, (uint4 *)src);
            return numUint4 * sizeof(uint4);
        }

        if (blocks == -1 || threads == -1) {
            HG_ASSERT(hgDeviceGetAttribute(&blocks, HG_DEVICE_ATTRIBUTE_MULTIPROCESSOR_COUNT, dev));
            ADJUST_SM_COUNT_FOR_SINGLE_DIE(blocks);
            threads = numThreadPerBlock;
        }

        const uint64_t gridThreads = static_cast<uint64_t>(blocks) * threads;
        ASSERT(gridThreads > 0 && gridThreads <= UINT32_MAX);
        const auto totalThreadCount = static_cast<unsigned int>(gridThreads);
        // adjust size to elements (size is multiple of MB, so no truncation here)
        size_t sizeInElement = desc.copySize / sizeof(uint4);
        // this truncates the copy
        sizeInElement = totalThreadCount * (sizeInElement / totalThreadCount);
        size_t chunkSizeInElement = sizeInElement / totalThreadCount;

        setCUMask(dev, reinterpret_cast<const void *>(stridingMemcpyKernel));
        stridingMemcpyKernel<<<blocks, threads, 0, stream>>> (totalThreadCount, desc.loopCount, (uint4 *)dst, (uint4 *)src, chunkSizeInElement);

        return sizeInElement * sizeof(uint4);
    } else {
        constexpr int ldCp = LD_VOLATILE, stCp = ST_VOLATILE, rmtCp = RMT_VOLATILE;
        const int route = isLocalCopy ? -1 : (sm < 89 ? RTMD_NORMAL : RTMD_PA);
        const int requested = isWrite ? unroll.write : unroll.read;
        ASSERT(isSupportedBulkUnroll(requested));
        const int factor = (route == RTMD_PA && !gSettings.isSingleDie) ? requested : 1;

        if (factor > 1) ASSERT(route == RTMD_PA);
        switch (factor) {
            case 2:
                if (isWrite) {
                    REPEAT_P2P_BULK(copyp2p_store_bulk_v4, ldCp, rmtCp, RTMD_PA, 2)
                } else {
                    REPEAT_P2P_BULK(copyp2p_load_bulk_v4, rmtCp, stCp, RTMD_PA, 2)
                }
                break;
            case 4:
                if (isWrite) {
                    REPEAT_P2P_BULK(copyp2p_store_bulk_v4, ldCp, rmtCp, RTMD_PA, 4)
                } else {
                    REPEAT_P2P_BULK(copyp2p_load_bulk_v4, rmtCp, stCp, RTMD_PA, 4)
                }
                break;
            case 1:
                if (isWrite) {
                    const int storePolicy = isLocalCopy ? stCp : rmtCp;
                    SWITCH_P2P_BULK_STORE_KERN(copyp2p_store_bulk_v4, ldCp, storePolicy, route)
                } else {
                    const int loadPolicy = isLocalCopy ? ldCp : rmtCp;
                    SWITCH_P2P_BULK_LOAD_KERN(copyp2p_load_bulk_v4, loadPolicy, stCp, route)
                }
                break;
        }

        return desc.copySize;
    }
}

size_t copyKernelSplitWarp(MemcpyDescriptor &desc) {
    HGdevice dev;
    HGcontext ctx;

    HG_ASSERT(hgStreamGetCtx(desc.mainstream, &ctx));
    HG_ASSERT(hgCtxGetDevice(&dev));

    // copy size is rounded down to 16 bytes
    unsigned int numUint4 = desc.copySize / sizeof(uint4);

    // we allow max 1024 threads per block, and then scale out the copy across multiple blocks
    dim3 block(std::min(numUint4, static_cast<unsigned int>(1024)));
    dim3 grid(numUint4/block.x);
    setCUMask(dev, reinterpret_cast<const void *>(splitWarpCopyKernel));
    splitWarpCopyKernel<<<grid, block, 0 , desc.mainstream>>> (desc.loopCount, (uint4 *)desc.dstBuffer->getBuffer(), (uint4 *)desc.srcBuffer->getBuffer());
    return numUint4 * sizeof(uint4);
}

size_t multicastCopy(HGdeviceptr dstBuffer, HGdeviceptr srcBuffer, size_t size, HGstream stream, unsigned long long loopCount) {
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

    // adjust size to elements (size is multiple of MB, so no truncation here)
    size_t sizeInElement = size / sizeof(unsigned);
    setCUMask(dev, reinterpret_cast<const void *>(multicastCopyKernel));
    multicastCopyKernel<<<blocks, threads, 0, stream>>> (loopCount, (unsigned *)dstBuffer, (unsigned *)srcBuffer, sizeInElement);
    return sizeInElement * sizeof(unsigned);
}

__global__ void spinKernelDevice(volatile int *latch, const unsigned long long timeoutClocks) {
    unsigned long long endTime = clock64() + timeoutClocks;
    while (!*latch) {
        if (timeoutClocks != ~0ULL && clock64() > endTime) {
            break;
        }
    }
}

HGresult spinKernel(volatile int *latch, HGstream mainstream, HGstream die0stream, HGstream die1stream, unsigned long long timeoutMs) {
    int clocksPerMs = 0;
    HGcontext ctx;
    HGdevice dev;
    if (mainstream == nullptr) {
        HG_ASSERT(hgStreamGetCtx(die0stream, &ctx));
        HG_ASSERT(hgCtxGetDevice(&dev));
        HG_ASSERT(hgDeviceGetAttribute(&clocksPerMs, HG_DEVICE_ATTRIBUTE_CLOCK_RATE, dev));

        unsigned long long timeoutClocks = clocksPerMs * timeoutMs;
        spinKernelDevice<<<1, 1, 0, die0stream>>>(latch, timeoutClocks);
        spinKernelDevice<<<1, 1, 0, die1stream>>>(latch, timeoutClocks);
    } else {
        HG_ASSERT(hgStreamGetCtx(mainstream, &ctx));
        HG_ASSERT(hgCtxGetDevice(&dev));
        HG_ASSERT(hgDeviceGetAttribute(&clocksPerMs, HG_DEVICE_ATTRIBUTE_CLOCK_RATE, dev));

        unsigned long long timeoutClocks = clocksPerMs * timeoutMs;
        spinKernelDevice<<<1, 1, 0, mainstream>>>(latch, timeoutClocks);
    }


    return HGGC_SUCCESS;
}

__global__ void spinKernelDeviceReportTimeout(volatile int *latch, volatile int *timedOut, const unsigned long long timeoutClocks) {
    unsigned long long endTime = clock64() + timeoutClocks;
    while (!*latch) {
        if (timeoutClocks != ~0ULL && clock64() > endTime) {
            *timedOut = 1;
            __threadfence_system();
            break;
        }
    }
}

HGresult spinKernelReportTimeout(volatile int *latch, volatile int *timedOut, HGstream mainstream, HGstream die0stream, HGstream die1stream, unsigned long long timeoutMs) {
    int clocksPerMs = 0;
    HGcontext ctx;
    HGdevice dev;

    HGstream firstStream = mainstream != nullptr ? mainstream : die0stream;
    HG_ASSERT(hgStreamGetCtx(firstStream, &ctx));
    HG_ASSERT(hgCtxGetDevice(&dev));
    HG_ASSERT(hgDeviceGetAttribute(&clocksPerMs, HG_DEVICE_ATTRIBUTE_CLOCK_RATE, dev));
    setCUMask(dev, reinterpret_cast<const void *>(spinKernelDeviceReportTimeout));

    const unsigned long long timeoutClocks = clocksPerMs * timeoutMs;
    spinKernelDeviceReportTimeout<<<1, 1, 0, firstStream>>>(latch, timedOut, timeoutClocks);
    HGGC_ASSERT(hggcGetLastError());
    if (mainstream == nullptr && die1stream != nullptr) {
        spinKernelDeviceReportTimeout<<<1, 1, 0, die1stream>>>(latch, timedOut + 1, timeoutClocks);
        HGGC_ASSERT(hggcGetLastError());
    }
    return HGGC_SUCCESS;
}

__global__ void spinKernelDeviceMultistage(volatile int *latch1, volatile int *latch2, const unsigned long long timeoutClocks, volatile int *timedOut) {
    if (latch1) {
        unsigned long long endTime = clock64() + timeoutClocks;
        while (!*latch1) {
            if (timeoutClocks != ~0ULL && clock64() > endTime) {
                if (timedOut) *timedOut = 1;
                return;
            }
        }

        *latch2 = 1;
    }

    unsigned long long endTime = clock64() + timeoutClocks;
    while (!*latch2) {
        if (timeoutClocks != ~0ULL && clock64() > endTime) {
            if (timedOut) *timedOut = 1;
            break;
        }
    }
}

// Implement a 2-stage spin kernel for multi-node synchronization.
// One of the host nodes releases the first latch. Subsequently,
// the second latch is released, that is polled by all other devices
// latch1 argument is optional. If defined, kernel will spin on it until released, and then will release latch2.
// latch2 argument is mandatory. Kernel will spin on it until released.
// timeoutMs argument applies to each stage separately.
// However, since each kernel will spin on only one stage, total runtime is still limited by timeoutMs
HGresult spinKernelMultistage(volatile int *latch1, volatile int *latch2, HGstream mainstream, HGstream die0stream, HGstream die1stream,
                              volatile int *timedOut, unsigned long long timeoutMs) {
    int clocksPerMs = 0;
    HGcontext ctx;
    HGdevice dev;

    ASSERT(latch2 != nullptr);

    if (mainstream == nullptr) {
        HG_ASSERT(hgStreamGetCtx(die0stream, &ctx));
        HG_ASSERT(hgCtxGetDevice(&dev));
        HG_ASSERT(hgDeviceGetAttribute(&clocksPerMs, HG_DEVICE_ATTRIBUTE_CLOCK_RATE, dev));

        unsigned long long timeoutClocks = clocksPerMs * timeoutMs;
        spinKernelDeviceMultistage<<<1, 1, 0, die0stream>>>(latch1, latch2, timeoutClocks, timedOut);
        HGGC_ASSERT(hggcGetLastError());
        if (die1stream != nullptr) {
            spinKernelDeviceMultistage<<<1, 1, 0, die1stream>>>(latch1, latch2, timeoutClocks, timedOut ? timedOut + 1 : nullptr);
            HGGC_ASSERT(hggcGetLastError());
        }
    } else {
        HG_ASSERT(hgStreamGetCtx(mainstream, &ctx));
        HG_ASSERT(hgCtxGetDevice(&dev));
        HG_ASSERT(hgDeviceGetAttribute(&clocksPerMs, HG_DEVICE_ATTRIBUTE_CLOCK_RATE, dev));

        unsigned long long timeoutClocks = clocksPerMs * timeoutMs;
        spinKernelDeviceMultistage<<<1, 1, 0, mainstream>>>(latch1, latch2, timeoutClocks, timedOut);
        HGGC_ASSERT(hggcGetLastError());
    }

    return HGGC_SUCCESS;
}

__global__ void memsetKernelDevice(HGdeviceptr buffer, HGdeviceptr pattern, unsigned long long num_elements, unsigned int num_pattern_elements) {
    const unsigned long long idx = static_cast<unsigned long long>(blockIdx.x) * blockDim.x + threadIdx.x;
    unsigned int* buf = reinterpret_cast<unsigned int*>(buffer);
    unsigned int* pat = reinterpret_cast<unsigned int*>(pattern);

    if (idx < num_elements) {
        buf[idx] = pat[idx % num_pattern_elements];
    }
}

// This kernel clears memory locations in the buffer based on warp parity.
// If clearOddWarpIndexed is true, it clears buffer locations indexed by odd warps.
// Otherwise, it clears buffer locations indexed by even warps.
__global__ void memclearKernelByWarpParityDevice(HGdeviceptr buffer, bool clearOddWarpIndexed) {
    unsigned int idx = blockIdx.x * blockDim.x + threadIdx.x;
    uint4* buf = reinterpret_cast<uint4*>(buffer);
    unsigned int globalWarpId = idx / warpSize;
    unsigned int thread_idx_in_warp = idx % warpSize;

    if (clearOddWarpIndexed) {
        // clear memory locations in buffer indexed by odd warps
        if (globalWarpId & 0x1) {
            buf[globalWarpId * warpSize + thread_idx_in_warp] = make_uint4(0x0, 0x0, 0x0, 0x0);
        }
    } else {
        // clear memory locations in buffer indexed by even warps
        if (!(globalWarpId & 0x1)) {
            buf[globalWarpId * warpSize + thread_idx_in_warp] = make_uint4(0x0, 0x0, 0x0, 0x0);
        }
    }
}

__global__ void memcmpKernelDevice(HGdeviceptr buffer, HGdeviceptr pattern, unsigned long long num_elements, unsigned int num_pattern_elements, HGdeviceptr errorFlag) {
    const unsigned long long idx = static_cast<unsigned long long>(blockIdx.x) * blockDim.x + threadIdx.x;
    unsigned int* buf = reinterpret_cast<unsigned int*>(buffer);
    unsigned int* pat = reinterpret_cast<unsigned int*>(pattern);

    if (idx < num_elements) {
        if (buf[idx] != pat[idx % num_pattern_elements]) {
            atomicExch((int*)errorFlag, 1);
        }
    }
}

__global__ void multicastMemcmpKernelDevice(HGdeviceptr buffer, HGdeviceptr pattern, unsigned long long num_elements, unsigned int num_pattern_elements, HGdeviceptr errorFlag) {
    unsigned long long idx = blockIdx.x * blockDim.x + threadIdx.x;
    unsigned int* buf = reinterpret_cast<unsigned int*>(buffer);
    unsigned int* pat = reinterpret_cast<unsigned int*>(pattern);

    if (idx < num_elements) {
        unsigned buf_val;
        mc_ld_u32(&buf_val, &buf[idx]);
        if (buf_val != pat[idx % num_pattern_elements]) {
            atomicExch((int*)errorFlag, 1);
        }
    }
}

HGresult memsetKernel(HGstream stream, HGdeviceptr buffer, HGdeviceptr pattern, unsigned long long num_elements, unsigned int num_pattern_elements) {
    unsigned threadsPerBlock = 1024;
    unsigned long long blocks = (num_elements + threadsPerBlock - 1) / threadsPerBlock;

    memsetKernelDevice<<<blocks, threadsPerBlock, 0, stream>>>(buffer, pattern, num_elements, num_pattern_elements);
    HGGC_ASSERT(hggcGetLastError());
    return HGGC_SUCCESS;
}

HGresult memclearKernelByWarpParity(HGstream stream, HGdeviceptr buffer, size_t size, bool clearOddWarpIndexed) {
    HGdevice dev;
    HGcontext ctx;

    HG_ASSERT(hgStreamGetCtx(stream, &ctx));
    HG_ASSERT(hgCtxGetDevice(&dev));

    int numSm;
    HG_ASSERT(hgDeviceGetAttribute(&numSm, HG_DEVICE_ATTRIBUTE_MULTIPROCESSOR_COUNT, dev));
    // copy size is rounded down to 16 bytes
    unsigned int numUint4 = size / sizeof(uint4);

    // we allow max 1024 threads per block, and then scale out the copy across multiple blocks
    dim3 block(std::min(numUint4, static_cast<unsigned int>(1024)));

    dim3 grid(numUint4/block.x);
    memclearKernelByWarpParityDevice<<<grid, block, 0 , stream>>> (buffer, clearOddWarpIndexed);
    HGGC_ASSERT(hggcGetLastError());
    return HGGC_SUCCESS;
}

HGresult memcmpKernel(HGstream stream, HGdeviceptr buffer, HGdeviceptr pattern, unsigned long long num_elements, unsigned int num_pattern_elements, HGdeviceptr errorFlag) {
    unsigned threadsPerBlock = 1024;
    unsigned long long blocks = (num_elements + threadsPerBlock - 1) / threadsPerBlock;

    memcmpKernelDevice<<<blocks, threadsPerBlock, 0, stream>>>(buffer, pattern, num_elements, num_pattern_elements, errorFlag);
    HGGC_ASSERT(hggcGetLastError());
    return HGGC_SUCCESS;
}

HGresult multicastMemcmpKernel(HGstream stream, HGdeviceptr buffer, HGdeviceptr pattern, unsigned long long num_elements, unsigned int num_pattern_elements, HGdeviceptr errorFlag) {
    unsigned threadsPerBlock = 1024;
    unsigned long long blocks = (num_elements + threadsPerBlock - 1) / threadsPerBlock;

    multicastMemcmpKernelDevice<<<blocks, threadsPerBlock, 0, stream>>>(buffer, pattern, num_elements, num_pattern_elements, errorFlag);
    HGGC_ASSERT(hggcGetLastError());
    return HGGC_SUCCESS;
}

__device__ __forceinline__ void accumulateReadErrors(uint4& errors, const uint4& value, unsigned int index) {
    errors.x |= value.x ^ index;
    errors.y |= value.y ^ (index + 0x12345678u);
    errors.z |= value.z ^ (index + 0xABCDEF01u);
    errors.w |= value.w ^ (index + 0xDEADBEEFu);
}

// Read-only kernel - retains mismatched bits across all timed reads without cancellation.
__global__ void stridingReadOnlyKernel(unsigned int totalThreadCount, unsigned long long loopCount, uint4* src, size_t chunkSizeInElement, uint4* verifyOut) {
    unsigned long long from = blockDim.x * blockIdx.x + threadIdx.x;
    unsigned long long bigChunkSizeInElement = chunkSizeInElement / 12;
    src += from;
    uint4* srcBigEnd = src + (bigChunkSizeInElement * 12) * totalThreadCount;
    uint4* srcEnd = src + chunkSizeInElement * totalThreadCount;

    uint4 errors = make_uint4(0, 0, 0, 0);

    for (unsigned long long i = 0; i < loopCount; i++) {
        uint4* csrc = src;
        unsigned int index = static_cast<unsigned int>(from);

        while (csrc < srcBigEnd) {
            uint4 pipe_0 = __ldcg(csrc); csrc += totalThreadCount;
            uint4 pipe_1 = __ldcg(csrc); csrc += totalThreadCount;
            uint4 pipe_2 = __ldcg(csrc); csrc += totalThreadCount;
            uint4 pipe_3 = __ldcg(csrc); csrc += totalThreadCount;
            uint4 pipe_4 = __ldcg(csrc); csrc += totalThreadCount;
            uint4 pipe_5 = __ldcg(csrc); csrc += totalThreadCount;
            uint4 pipe_6 = __ldcg(csrc); csrc += totalThreadCount;
            uint4 pipe_7 = __ldcg(csrc); csrc += totalThreadCount;
            uint4 pipe_8 = __ldcg(csrc); csrc += totalThreadCount;
            uint4 pipe_9 = __ldcg(csrc); csrc += totalThreadCount;
            uint4 pipe_10 = __ldcg(csrc); csrc += totalThreadCount;
            uint4 pipe_11 = __ldcg(csrc); csrc += totalThreadCount;

            // Consume all four components to prevent hgcc register reuse from serializing PPU loads.
            accumulateReadErrors(errors, pipe_0, index); index += totalThreadCount;
            accumulateReadErrors(errors, pipe_1, index); index += totalThreadCount;
            accumulateReadErrors(errors, pipe_2, index); index += totalThreadCount;
            accumulateReadErrors(errors, pipe_3, index); index += totalThreadCount;
            accumulateReadErrors(errors, pipe_4, index); index += totalThreadCount;
            accumulateReadErrors(errors, pipe_5, index); index += totalThreadCount;
            accumulateReadErrors(errors, pipe_6, index); index += totalThreadCount;
            accumulateReadErrors(errors, pipe_7, index); index += totalThreadCount;
            accumulateReadErrors(errors, pipe_8, index); index += totalThreadCount;
            accumulateReadErrors(errors, pipe_9, index); index += totalThreadCount;
            accumulateReadErrors(errors, pipe_10, index); index += totalThreadCount;
            accumulateReadErrors(errors, pipe_11, index); index += totalThreadCount;
        }

        while (csrc < srcEnd) {
            uint4 val = *csrc;
            csrc += totalThreadCount;
            accumulateReadErrors(errors, val, index);
            index += totalThreadCount;
        }
    }

    if (verifyOut) {
        // All-one match masks distinguish success from an unwritten or zeroed result.
        verifyOut[from] = make_uint4(~errors.x, ~errors.y, ~errors.z, ~errors.w);
    }
}

// Write-only kernel - only writes to destination buffer, no reads
__global__ void stridingWriteOnlyKernel(unsigned int totalThreadCount, unsigned long long loopCount, uint4* __restrict__ dst, size_t chunkSizeInElement) {
    unsigned long long from = blockDim.x * blockIdx.x + threadIdx.x;
    unsigned long long bigChunkSizeInElement = chunkSizeInElement / 12;
    dst += from;
    uint4* dstBigEnd = dst + (bigChunkSizeInElement * 12) * totalThreadCount;
    uint4* dstEnd = dst + chunkSizeInElement * totalThreadCount;

    for (unsigned long long i = 0; i < loopCount; i++) {
        uint4* cdst = dst;
        // Include loop iteration in pattern to verify all iterations completed
        uint4 pattern = make_uint4(threadIdx.x, blockIdx.x, i, 0xCAFEBABE);

        while (cdst < dstBigEnd) {
            __stcg(cdst, pattern); cdst += totalThreadCount;
            __stcg(cdst, pattern); cdst += totalThreadCount;
            __stcg(cdst, pattern); cdst += totalThreadCount;
            __stcg(cdst, pattern); cdst += totalThreadCount;
            __stcg(cdst, pattern); cdst += totalThreadCount;
            __stcg(cdst, pattern); cdst += totalThreadCount;
            __stcg(cdst, pattern); cdst += totalThreadCount;
            __stcg(cdst, pattern); cdst += totalThreadCount;
            __stcg(cdst, pattern); cdst += totalThreadCount;
            __stcg(cdst, pattern); cdst += totalThreadCount;
            __stcg(cdst, pattern); cdst += totalThreadCount;
            __stcg(cdst, pattern); cdst += totalThreadCount;
        }

        while (cdst < dstEnd) {
            __stcg(cdst, pattern);
            cdst += totalThreadCount;
        }
    }
}

// Verification kernel for write-only test - checks pattern in parallel
__global__ void verifyWritePattern(uint4* dst, size_t numElements, unsigned int numThreadPerBlock,
                                    unsigned int expectedIteration, unsigned int* errorCount,
                                    unsigned int totalThreadCount) {
    unsigned long long idx = blockIdx.x * blockDim.x + threadIdx.x;
    unsigned long long stride = blockDim.x * gridDim.x;

    for (unsigned long long i = idx; i < numElements; i += stride) {
        uint4 val = dst[i];

        // The write kernel uses strided access: each thread writes to positions offset by totalThreadCount
        // So element at position i was written by thread with globalThreadId = i % totalThreadCount
        unsigned int writingGlobalThreadId = i % totalThreadCount;
        unsigned int expectedThreadIdx = writingGlobalThreadId % numThreadPerBlock;
        unsigned int expectedBlockIdx = writingGlobalThreadId / numThreadPerBlock;

        if (val.x != expectedThreadIdx ||
            val.y != expectedBlockIdx ||
            val.z != expectedIteration ||
            val.w != 0xCAFEBABE) {
            atomicAdd(errorCount, 1);
        }
    }
}

size_t readOnlyKernel(MemcpyDescriptor& desc, HGdeviceptr verificationBuffer) {
    HGdevice dev;
    HGcontext ctx;
    HG_ASSERT(hgStreamGetCtx(desc.mainstream, &ctx));
    HG_ASSERT(hgCtxGetDevice(&dev));

    int numSm;
    HG_ASSERT(hgDeviceGetAttribute(&numSm, HG_DEVICE_ATTRIBUTE_MULTIPROCESSOR_COUNT, dev));
    ADJUST_SM_COUNT_FOR_SINGLE_DIE(numSm);
    unsigned int totalThreadCount = numSm * numThreadPerBlock;
    size_t sizeInElement = desc.copySize / sizeof(uint4);
    sizeInElement = totalThreadCount * (sizeInElement / totalThreadCount);

    size_t chunkSizeInElement = sizeInElement / totalThreadCount;

    dim3 gridDim(numSm, 1, 1);
    dim3 blockDim(numThreadPerBlock, 1, 1);

    uint4* verificationOut = reinterpret_cast<uint4*>(verificationBuffer);
    setCUMask(dev, reinterpret_cast<const void *>(stridingReadOnlyKernel));
    stridingReadOnlyKernel<<<gridDim, blockDim, 0, desc.mainstream>>> (totalThreadCount, desc.loopCount, (uint4 *)desc.srcBuffer->getBuffer(), chunkSizeInElement, verificationOut);

    HGGC_ASSERT(hggcGetLastError());
    return sizeInElement * sizeof(uint4);
}

size_t writeOnlyKernel(MemcpyDescriptor& desc) {
    HGdevice dev;
    HGcontext ctx;
    HG_ASSERT(hgStreamGetCtx(desc.mainstream, &ctx));
    HG_ASSERT(hgCtxGetDevice(&dev));

    int numSm;
    HG_ASSERT(hgDeviceGetAttribute(&numSm, HG_DEVICE_ATTRIBUTE_MULTIPROCESSOR_COUNT, dev));
    ADJUST_SM_COUNT_FOR_SINGLE_DIE(numSm);
    unsigned int totalThreadCount = numSm * numThreadPerBlock;
    size_t sizeInElement = desc.copySize / sizeof(uint4);
    sizeInElement = totalThreadCount * (sizeInElement / totalThreadCount);
    size_t chunkSizeInElement = sizeInElement / totalThreadCount;

    dim3 gridDim(numSm, 1, 1);
    dim3 blockDim(numThreadPerBlock, 1, 1);
    setCUMask(dev, reinterpret_cast<const void *>(stridingWriteOnlyKernel));
    stridingWriteOnlyKernel<<<gridDim, blockDim, 0, desc.mainstream>>> (totalThreadCount, desc.loopCount, (uint4 *)desc.dstBuffer->getBuffer(), chunkSizeInElement);

    HGGC_ASSERT(hggcGetLastError());
    return sizeInElement * sizeof(uint4);
}

HGresult verifyWriteOnlyKernel(HGstream stream, HGdeviceptr dstBuffer, size_t numElements,
                                unsigned int numThreadPerBlock, unsigned int expectedIteration,
                                HGdeviceptr d_errorCount) {
    HGdevice dev;
    HGcontext ctx;
    HG_ASSERT(hgStreamGetCtx(stream, &ctx));
    HG_ASSERT(hgCtxGetDevice(&dev));

    int numSm;
    HG_ASSERT(hgDeviceGetAttribute(&numSm, HG_DEVICE_ATTRIBUTE_MULTIPROCESSOR_COUNT, dev));
    ADJUST_SM_COUNT_FOR_SINGLE_DIE(numSm);
    unsigned int totalThreadCount = numSm * numThreadPerBlock;
    dim3 gridDim(numSm * 4, 1, 1);
    dim3 blockDim(numThreadPerBlock, 1, 1);
    setCUMask(dev, reinterpret_cast<const void *>(verifyWritePattern));
    verifyWritePattern<<<gridDim, blockDim, 0, stream>>>(
        (uint4*)dstBuffer,
        numElements,
        numThreadPerBlock,
        expectedIteration,
        (unsigned int*)d_errorCount,
        totalThreadCount);

    HGGC_ASSERT(hggcGetLastError());
    return HGGC_SUCCESS;
}

#ifdef MULTINODE
// Keep pair verification independent of the 2 MiB table used by other tests.
__global__ void fillPairKernel(uint32_t *data, size_t words, uint32_t seed) {
    const size_t i = static_cast<size_t>(blockIdx.x) * blockDim.x + threadIdx.x;
    if (i < words) data[i] = pairPatternWord(seed, i);
}

__global__ void checkPairKernel(const uint32_t *data, size_t words, uint32_t seed, int *mismatch) {
    const size_t i = static_cast<size_t>(blockIdx.x) * blockDim.x + threadIdx.x;
    if (i < words && data[i] != pairPatternWord(seed, i)) atomicExch(mismatch, 1);
}

void fillPairBuffer(HGdeviceptr buffer, size_t bytes, uint32_t seed) {
    const size_t words = bytes / sizeof(uint32_t);
    fillPairKernel<<<(words + 511) / 512, 512, 0, HG_STREAM_PER_THREAD>>>(reinterpret_cast<uint32_t*>(buffer), words, seed);
    HGGC_ASSERT(hggcGetLastError());
}

void checkPairBuffer(HGdeviceptr buffer, size_t bytes, uint32_t seed, HGdeviceptr mismatch) {
    const size_t words = bytes / sizeof(uint32_t);
    checkPairKernel<<<(words + 511) / 512, 512, 0, HG_STREAM_PER_THREAD>>>(
        reinterpret_cast<const uint32_t*>(buffer), words, seed, reinterpret_cast<int*>(mismatch));
    HGGC_ASSERT(hggcGetLastError());
}

void preloadPairKernels() {
    hggcFuncAttributes unused;
    HGGC_ASSERT(hggcFuncGetAttributes(&unused, &spinKernelDeviceReportTimeout));
    HGGC_ASSERT(hggcFuncGetAttributes(&unused, &fillPairKernel));
    HGGC_ASSERT(hggcFuncGetAttributes(&unused, &checkPairKernel));
}
#endif

void preloadKernels(int deviceCount) {
    hggcFuncAttributes unused;
#ifdef MULTINODE
    // Rank 0 needs every local primary context kept alive across single-node testcases.
    const int startDevice = worldRank == 0 ? 0 : localDevice;
    const int endDevice = worldRank == 0 ? deviceCount : localDevice + 1;
#else
    const int startDevice = 0;
    const int endDevice = deviceCount;
#endif
    for (int iDev = startDevice; iDev < endDevice; iDev++) {
        hggcSetDevice(iDev);
        hggcFuncGetAttributes(&unused, &stridingMemcpyKernel);
        hggcFuncGetAttributes(&unused, &spinKernelDevice);
        hggcFuncGetAttributes(&unused, &spinKernelDeviceMultistage);
        hggcFuncGetAttributes(&unused, &simpleCopyKernel);
        hggcFuncGetAttributes(&unused, &splitWarpCopyKernel);
        hggcFuncGetAttributes(&unused, &multicastCopyKernel);
        hggcFuncGetAttributes(&unused, &ptrChasingKernel);
#ifdef MULTINODE
        if (iDev == localDevice) {
            HGGC_ASSERT(hggcFuncGetAttributes(&unused, &initPtrChasingBufferKernel));
        }
#endif
        hggcFuncGetAttributes(&unused, &multicastCopyKernel);
        hggcFuncGetAttributes(&unused, &memsetKernelDevice);
        hggcFuncGetAttributes(&unused, &stridingReadOnlyKernel);
        hggcFuncGetAttributes(&unused, &stridingWriteOnlyKernel);
        hggcFuncGetAttributes(&unused, &verifyWritePattern);
        hggcFuncGetAttributes(&unused, &memclearKernelByWarpParityDevice);
        hggcFuncGetAttributes(&unused, &memcmpKernelDevice);
        hggcFuncGetAttributes(&unused, &multicastMemcmpKernelDevice);
        // hggcFuncGetAttributes(&unused, &tma_memcpy_kernel);
    }
}



