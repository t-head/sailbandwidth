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

#include "utilization_threshold.h"

#include <cmath>

namespace {
constexpr int kDefaultArchitecture = 0;

struct UtilizationThreshold {
    int architecture;
    const char *testcaseKey;
    double minimumPercent;
};

// Architecture-specific entries override the default for the same testcase.
constexpr UtilizationThreshold kUtilizationThresholds[] = {
    {kDefaultArchitecture, "device_to_device_memcpy_read_ce", 89.0},
    {kDefaultArchitecture, "device_to_device_memcpy_write_ce", 89.0},
    {kDefaultArchitecture, "device_to_device_bidirectional_memcpy_read_ce_total", 89.0},
    {kDefaultArchitecture, "device_to_device_bidirectional_memcpy_write_ce_total", 89.0},
    {kDefaultArchitecture, "device_to_device_memcpy_read_sm", 85.0},
    {kDefaultArchitecture, "device_to_device_memcpy_write_sm", 85.0},
    {kDefaultArchitecture, "device_to_device_bidirectional_memcpy_read_sm_total", 75.0},
    {kDefaultArchitecture, "device_to_device_bidirectional_memcpy_write_sm_total", 80.0},
};
}  // namespace

std::optional<double> getD2DUtilizationThreshold(const std::string &testcaseKey, int architecture) {
    const std::string multinodePrefix = "multinode_";
    const std::string key = testcaseKey.compare(0, multinodePrefix.size(), multinodePrefix) == 0
        ? testcaseKey.substr(multinodePrefix.size()) : testcaseKey;

    std::optional<double> defaultThreshold;
    for (const auto &threshold : kUtilizationThresholds) {
        if (key != threshold.testcaseKey) continue;
        if (threshold.architecture == architecture) return threshold.minimumPercent;
        if (threshold.architecture == kDefaultArchitecture) defaultThreshold = threshold.minimumPercent;
    }
    return defaultThreshold;
}

bool meetsD2DUtilizationThreshold(double utilization, double threshold) {
    return std::isfinite(utilization) && utilization >= threshold;
}
