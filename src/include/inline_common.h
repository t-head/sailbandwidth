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

#ifndef INLINE_COMMON_H_
#define INLINE_COMMON_H_

#include "common.h"
#include "error_handling.h"

#ifdef MULTINODE
#include <mpi.h>
#endif

template <class T> struct PeerValueMatrix {
    std::vector<std::optional <T>> m_matrix;
    int m_rows, m_columns;
    std::string key;
    std::string dataFlow;
    std::vector<std::string> column_labels;
    std::vector<std::string> row_labels;
    bool pFormatter;
    UnitType uType;
    std::optional<double> coefficientOfVariation;

    PeerValueMatrix(int rows, int columns, std::string key = "", bool pFormatter = gSettings.perfFormatter, UnitType uType = BANDWIDTH): m_matrix(rows * columns), m_rows(rows), m_columns(columns), key(key), pFormatter(pFormatter), uType(uType) {
    }

    std::optional <T> &value(int src, int dst) {
        ASSERT(src >= 0 && src < m_rows);
        ASSERT(dst >= 0 && dst < m_columns);
        return m_matrix[src * m_columns + dst];
    }
    const std::optional <T> &value(int src, int dst) const {
        ASSERT(src >= 0 && src < m_rows);
        ASSERT(dst >= 0 && dst < m_columns);
        return m_matrix[src * m_columns + dst];
    }

    void setRowLabels(std::vector<std::string> _row_labels) {
        row_labels = _row_labels;
    }

    void setColumnLabels(std::vector<std::string> _column_labels) {
        column_labels = _column_labels;
    }
};

template <class T>
std::ostream &operator<<(std::ostream &o, const PeerValueMatrix<T> &matrix) {
    // This assumes T is numeric
    T maxVal = std::numeric_limits<T>::lowest();
    T minVal = std::numeric_limits<T>::max();
    T sum = 0;
    int count = 0;

    // First square of the table should be blank, calculate and print appropriately many spaces
    int columnIdWidth = 2;
    for (auto s : matrix.row_labels) {
        columnIdWidth = std::max(columnIdWidth, (int) s.size());
    }

    for (int i = 0; i < columnIdWidth; i++) {
        o << " ";
    }

    for (int currentDevice = 0; currentDevice < matrix.m_columns; currentDevice++) {
        if (matrix.column_labels.size() > 0) {
            o << std::setw(10) << matrix.column_labels[currentDevice];
        } else {
            o << std::setw(10) << currentDevice;
        }
    }
    o << std::endl;

    for (int currentDevice = 0; currentDevice < matrix.m_rows; currentDevice++) {
        if (matrix.row_labels.size() > 0) {
            o << std::setw(columnIdWidth) << matrix.row_labels[currentDevice];
        } else {
            o << std::setw(2) << currentDevice;
        }

        for (int peer = 0; peer < matrix.m_columns; peer++) {
            std::optional <T> val = matrix.value(currentDevice, peer);
            if (val) {
                o << std::setw(10) << val.value();
            } else {
                o << std::setw(10) << "N/A";
            }
            if (val.has_value()) {
                sum += *val;
                maxVal = std::max(maxVal, *val);
                minVal = std::min(minVal, *val);
                ++count;
            }
        }
        o << std::endl;
    }
    o << std::endl;
    if (matrix.pFormatter) {
        o << "&&&& PERF " << matrix.key << " " << sum << getUnitString(matrix.uType) << std::endl;
    } else {
        o << "SUM " << matrix.key << " " << sum << std::endl;
    }

    if (matrix.coefficientOfVariation &&
        gSettings.averageLoopCount >= kMinAverageLoopCountForCV) {
        o << "\nCOEFFICIENT_OF_VARIATION " << matrix.key << " " << matrix.coefficientOfVariation.value() << "\n";
    }

    VERBOSE << "MIN " << matrix.key << " " << (count ? minVal : 0) << '\n';
    VERBOSE << "MAX " << matrix.key << " " << (count ? maxVal : 0) << '\n';
    VERBOSE << "AVG " << matrix.key << " " << (count ? sum / count : 0) << '\n';
    return o;
}

// NUMA optimal affinity
inline void setOptimalCpuAffinity(int hggcDeviceID) {
#ifdef _WIN32
    // HGML doesn't support setting affinity on Windows
    return;
#endif
    if (gSettings.disableAffinity) {
        return;
    }

    hgmlDevice_t device;
    HGuuid dev_uuid;

    std::stringstream s;
    std::unordered_set <unsigned char> dashPos {0, 4, 6, 8, 10};

    HG_ASSERT(hgDeviceGetUuid(&dev_uuid, hggcDeviceID));

    s << "GPU";
    for (int i = 0; i < 16; i++) {
        if (dashPos.count(i)) {
            s << '-';
        }
        s << std::hex << std::setfill('0') << std::setw(2) << (0xFF & (int)dev_uuid.bytes[i]);
    }

    HGML_ASSERT(hgmlDeviceGetHandleByUUID(s.str().c_str(), &device));
    hgmlReturn_t result = hgmlDeviceSetCpuAffinity(device);
    if (result != HGML_ERROR_NOT_SUPPORTED) {
        HGML_ASSERT(result);
    }
}

inline bool isMemoryOwnedByHGGC(void *memory) {
    HGmemorytype memorytype;
    HGresult status = hgPointerGetAttribute(&memorytype, HG_POINTER_ATTRIBUTE_MEMORY_TYPE, (HGdeviceptr)memory);
    if (status == HGGC_ERROR_INVALID_VALUE) {
        return false;
    } else {
        HG_ASSERT(status);
        return true;
    }
}

inline std::string getDeviceUuidString(int deviceOrdinal) {
    HGdevice dev;
    HGuuid dev_uuid;
    HG_ASSERT(hgDeviceGet(&dev, deviceOrdinal));
    HG_ASSERT(hgDeviceGetUuid(&dev_uuid, dev));
    static constexpr bool kDashBefore[16] = {1, 0, 0, 0, 1, 0, 1, 0, 1, 0, 1, 0, 0, 0, 0, 0};
    std::stringstream s;
    s << "GPU";
    for (int i = 0; i < 16; i++) {
        if (kDashBefore[i]) s << '-';
        s << std::hex << std::setfill('0') << std::setw(2) << (0xFF & (int)dev_uuid.bytes[i]);
    }
    return s.str();
}

inline std::string normalizeUuidString(const std::string& u) {
    std::size_t start = 0;
    if (u.size() >= 4 &&
        (std::tolower((unsigned char)u[0]) == 'p' || std::tolower((unsigned char)u[0]) == 'g') &&
        std::tolower((unsigned char)u[1]) == 'p' &&
        std::tolower((unsigned char)u[2]) == 'u' && u[3] == '-') {
        start = 4;
    }
    std::string out(u, start);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    return out;
}

inline int getDeviceIndexByUuid(const std::string& uuid, int deviceCount) {
    std::string want = normalizeUuidString(uuid);
    for (int i = 0; i < deviceCount; i++) {
        if (normalizeUuidString(getDeviceUuidString(i)) == want) return i;
    }
    return -1;
}

inline bool computeUR(const PeerValueMatrix<double> &bandwidthValues, PeerValueMatrix<double> &bandwidthURValues,
                      bool isMultiTest, const ReadCeUtilizationPlan &readCePlan = {})
{
#ifdef MULTINODE
    if (isMultiTest) {
        int localTotalBW = 0;
        const int localSuccess = getIcnTotalBW(localDevice, localDevice, bandwidthValues.key,
                                               &localTotalBW, true, readCePlan) && localTotalBW > 0 ? 1 : 0;
        std::vector<int> rankTotalBW(worldSize);
        ASSERT(MPI_Allgather(&localTotalBW, 1, MPI_INT, rankTotalBW.data(), 1, MPI_INT,
                             MPI_COMM_WORLD) == MPI_SUCCESS);
        int globalSuccess = 0;
        ASSERT(MPI_Allreduce(&localSuccess, &globalSuccess, 1, MPI_INT, MPI_MIN,
                             MPI_COMM_WORLD) == MPI_SUCCESS);
        if (!globalSuccess) return false;

        const bool isBidirectional = bandwidthValues.key.find("bidirectional") != std::string::npos;
        for (int r = 0; r < bandwidthURValues.m_rows; ++r) {
            for (int c = 0; c < bandwidthURValues.m_columns; ++c) {
                if (r == c) continue;
                const auto &bw = bandwidthValues.value(r, c);
                if (!bw) continue;

                // A bidirectional pair is bounded by its slower endpoint.
                const double totalBW = isBidirectional
                    ? std::min(rankTotalBW[r], rankTotalBW[c]) : rankTotalBW[r];
                bandwidthURValues.value(r, c) = (*bw / totalBW) * 100.0;
            }
        }
        return true;
    }
#endif
    for (int r = 0; r < bandwidthURValues.m_rows; ++r) {
        for (int c = 0; c < bandwidthURValues.m_columns; ++c) {
            if (r == c) continue;

            const auto& bw = bandwidthValues.value(r, c);
            // Pairs skipped by --targetNumPairs sampling stay N/A
            if (!bw) continue;

            int icnTotalBW = 1;
            if (!getIcnTotalBW(r, c, bandwidthValues.key, &icnTotalBW, isMultiTest, readCePlan)) return false;

            bandwidthURValues.value(r, c) = (*bw / (double)icnTotalBW) * 100.0;
        }
    }
    return true;
}

#endif  // INLINE_COMMON_H_