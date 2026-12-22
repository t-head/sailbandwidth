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

#ifndef SAILBANDWIDTH_DEBUG_OPTIONS_H_
#define SAILBANDWIDTH_DEBUG_OPTIONS_H_

#include <argparse/argparse.hpp>
#include "test_settings.h"

namespace debug {
void registerOptions(argparse::ArgumentParser& parser);
std::string validateOptions(const argparse::ArgumentParser& parser, const std::vector<std::string>& keys);
std::string validateDevices(const std::vector<std::string>& keys);
}  // namespace debug

#endif
