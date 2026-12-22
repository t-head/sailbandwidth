/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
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

#include <algorithm>
#include <argparse/argparse.hpp>
#include <cstdio>
#include <cstdlib>
#include <hgml.h>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <set>
#ifdef MULTINODE
#include "multinode_memcpy.h"
#include "multinode_pairs/pair_sample.h"
#endif

#include "environment.h"
#include "debug_options.h"
#include "hggc_version_check.h"
#include "inline_common.h"
#include "json_output.h"
#include "perf_parser_output.h"
#include "kernels.cuh"
#include "output.h"
#include "test_settings.h"
#include "testcase.h"
#include "sailbandwidth_version.h"
#include "verify_utils.h"

TestSettings gSettings;
std::string ppuPairUuid0, ppuPairUuid1;
int ppuPairDev0 = -1, ppuPairDev1 = -1;

int sm;
int deviceCount;
bool shouldOutput = true;

Verbosity VERBOSE(gSettings.verbose);
Verbosity OUTPUT(shouldOutput);

// Device ordinal of the PPU owned by the process (multinode only)
int localDevice = 0;
// Process rank within one OS
int localRank = 0;
int worldRank = 0;
int worldSize = 1;
std::string currentTestcaseName;
#ifdef MULTINODE
std::string errorContext;
#endif
Output *output;

std::unique_ptr<Environment> env;

// Define testcases here
std::vector<Testcase*> createNodeTestcases() {
    std::vector<Testcase*> tests = {
        new HostDeviceTransfer(CopyInitiator::CE, Direction::HostToDevice),
        new HostDeviceTransfer(CopyInitiator::CE, Direction::DeviceToHost),
        new HostDeviceBidirTransfer(CopyInitiator::CE, Direction::HostToDevice),
        new HostDeviceBidirTransfer(CopyInitiator::CE, Direction::DeviceToHost),
        new DeviceToDeviceTransfer(CopyInitiator::CE, AccessType::Read),
        new DeviceToDeviceTransfer(CopyInitiator::CE, AccessType::Write),
        new DeviceToDeviceBidirTransfer(CopyInitiator::CE, AccessType::Read),
        new DeviceToDeviceBidirTransfer(CopyInitiator::CE, AccessType::Write),
        new AllToHostTransfer(CopyInitiator::CE),
        new AllToHostBidirTransfer(CopyInitiator::CE),
        new HostToAllTransfer(CopyInitiator::CE),
        new HostToAllBidirTransfer(CopyInitiator::CE),
        new AllToOneTransfer(CopyInitiator::CE, AccessType::Write),
        new AllToOneTransfer(CopyInitiator::CE, AccessType::Read),
        new OneToAllTransfer(CopyInitiator::CE, AccessType::Write),
        new OneToAllTransfer(CopyInitiator::CE, AccessType::Read),
        new HostDeviceTransfer(CopyInitiator::SM, Direction::HostToDevice),
        new HostDeviceTransfer(CopyInitiator::SM, Direction::DeviceToHost),
        new HostDeviceBidirTransfer(CopyInitiator::SM, Direction::HostToDevice),
        new HostDeviceBidirTransfer(CopyInitiator::SM, Direction::DeviceToHost),
        new DeviceToDeviceTransfer(CopyInitiator::SM, AccessType::Read),
        new DeviceToDeviceTransfer(CopyInitiator::SM, AccessType::Write),
        new DeviceToDeviceBidirTransfer(CopyInitiator::SM, AccessType::Read),
        new DeviceToDeviceBidirTransfer(CopyInitiator::SM, AccessType::Write),
        new AllToHostTransfer(CopyInitiator::SM),
        new AllToHostBidirTransfer(CopyInitiator::SM),
        new HostToAllTransfer(CopyInitiator::SM),
        new HostToAllBidirTransfer(CopyInitiator::SM),
        new AllToOneTransfer(CopyInitiator::SM, AccessType::Write),
        new AllToOneTransfer(CopyInitiator::SM, AccessType::Read),
        new OneToAllTransfer(CopyInitiator::SM, AccessType::Write),
        new OneToAllTransfer(CopyInitiator::SM, AccessType::Read),
        new HostDeviceLatencySM(),
        new DeviceToDeviceLatencySM(),
        new DeviceToDeviceTransfer(CopyInitiator::TMA, AccessType::Read),
        new DeviceToDeviceTransfer(CopyInitiator::TMA, AccessType::Write),
        new DeviceToDeviceBidirTransfer(CopyInitiator::TMA, AccessType::Read),
        new DeviceToDeviceBidirTransfer(CopyInitiator::TMA, AccessType::Write),
        new DeviceLocalCopyTransfer(CopyInitiator::CE),
        new DeviceLocalCopyTransfer(CopyInitiator::SM),
        new DeviceLocalReadSM(),
        new DeviceLocalWriteSM(),
        new DeviceToDeviceLatencyTMA(),
        new DeviceLocalCopyTransfer(CopyInitiator::TMA),
    };
#ifdef MULTINODE
    // Multinode testcases are only listed when running with more than one process
    if (env->getSize() > 1) {
        tests.insert(tests.end(), {
            new MultinodeDeviceToDeviceTransfer(CopyInitiator::CE, AccessType::Read),
            new MultinodeDeviceToDeviceTransfer(CopyInitiator::CE, AccessType::Write),
            new MultinodeDeviceToDeviceBidirTransfer(CopyInitiator::CE, AccessType::Read),
            new MultinodeDeviceToDeviceBidirTransfer(CopyInitiator::CE, AccessType::Write),
            new MultinodeDeviceToDeviceTransfer(CopyInitiator::SM, AccessType::Read),
            new MultinodeDeviceToDeviceTransfer(CopyInitiator::SM, AccessType::Write),
            new MultinodeDeviceToDeviceBidirTransfer(CopyInitiator::SM, AccessType::Read),
            new MultinodeDeviceToDeviceBidirTransfer(CopyInitiator::SM, AccessType::Write),
            new MultinodeDeviceToDeviceTransfer(CopyInitiator::TMA, AccessType::Read),
            new MultinodeDeviceToDeviceTransfer(CopyInitiator::TMA, AccessType::Write),
            new MultinodeDeviceToDeviceBidirTransfer(CopyInitiator::TMA, AccessType::Read),
            new MultinodeDeviceToDeviceBidirTransfer(CopyInitiator::TMA, AccessType::Write),
            new MultinodeAllToOneWriteSM(),
            new MultinodeAllFromOneReadSM(),
            // new MultinodeBroadcastOneToAllSM(),
            // new MultinodeBroadcastAllToAllSM(),
            // new MultinodeBisectWriteCE(),
            // new MultinodeMulticastFabricPut(CopyInitiator::SM),
            // new MultinodeMulticastFabricPut(CopyInitiator::TMA),
        });
    }
#endif
    // Append only, preserving existing numeric IDs in both build modes.
    appendConcurrentCopyDiagnostics(tests);
    std::set<unsigned int> ids;
    for (size_t i = 0; i < tests.size(); ++i) {
        ASSERT(ids.insert(tests[i]->listId(i)).second);
    }
    return tests;
}

// Single-node testcases only run on world rank 0; the other ranks skip them so the
// testcase list and indices stay identical across ranks.
static bool isSingleNodeTestcase(Testcase *test) {
    return test->testKey().rfind("multinode_", 0) != 0;
}

Testcase* findTestcase(std::vector<Testcase*> &testcases, std::string id) {
    // Check if testcase ID is index
    char* p;
    long index = strtol(id.c_str(), &p, 10);
    if (*p) {
        // Conversion failed so key is ID
        auto it = find_if(testcases.begin(), testcases.end(), [&id](Testcase* test) {return test->testKey() == id;});
        if (it != testcases.end()) {
            return testcases.at(std::distance(testcases.begin(), it));
        } else {
            throw "Testcase " + id + " not found!";
        }
    } else {
        // ID is index
        if (index >= 0 && index <= INT_MAX) {
            for (size_t i = 0; i < testcases.size(); ++i) {
                if (testcases[i]->listId(i) == static_cast<unsigned int>(index)) return testcases[i];
            }
        }
        throw "Testcase index " + id + " out of bound!";
    }
}

// Testcases whose device-to-device sweep is restricted (single-node) or PPU-bound (multinode) by --pair.
static bool testcaseKeyUsesPpuPairSelection(const std::string &k) {
    if (k == "device_to_device_latency_sm" || k == "device_to_device_latency_tma") return true;
    static const char *const prefixes[] = {
        "debug_two_ppu_",
        "device_to_device_memcpy_",
        "device_to_device_bidirectional_memcpy_",
        "multinode_device_to_device_memcpy_",
        "multinode_device_to_device_bidirectional_memcpy_",
    };
    for (const char *pre : prefixes) {
        if (k.rfind(pre, 0) == 0) return true;
    }
    return false;
}

static bool selectedTestcasesIncludePpuPairRelevant(std::vector<Testcase *> &testcases,
                                                    const std::vector<std::string> &testcasesToRun) {
    if (testcasesToRun.empty()) {
        return true;
    }
    for (const std::string &id : testcasesToRun) {
        try {
            Testcase *t = findTestcase(testcases, id);
            if (testcaseKeyUsesPpuPairSelection(t->testKey())) return true;
        } catch (const std::string &) {
            continue;
        }
    }
    return false;
}

std::vector<std::string> expandTestcases(std::vector<Testcase*> &testcases, std::vector<std::string> prefixes) {
    std::vector<std::string> testcasesToRun;
    for (auto testcase : testcases) {
        const auto match = [testcase](const std::string& prefix) {
            if (testcase->diagnosticOnly() && prefix.rfind("debug", 0) != 0) return false;
            return testcase->testKey().compare(0, prefix.size(), prefix) == 0;
        };
        if (std::any_of(prefixes.begin(), prefixes.end(), match)) testcasesToRun.push_back(testcase->testKey());
    }
    return testcasesToRun;
}

struct SmCopyTargets {
    bool singleNode = false;
    bool multinode = false;
    bool localPairOnly = true;
};

// Resolve names, indices and expanded prefixes before the first test can start.
// An automatic dimension selects automatic geometry for both dimensions.
static SmCopyTargets findSmCopyTargets(std::vector<Testcase*> &testcases, const std::vector<std::string> &ids) {
    if (gSettings.nBlocks == -1 || gSettings.nThreads == -1) return {};
    if (gSettings.useNormalCopy && gSettings.bufferSizeMiB < smallBufferThreshold) return {};

    SmCopyTargets targets;
    auto include = [&](Testcase *test) {
        if (!test->usesSmDeviceCopy()) return;
        if (gSettings.targetNumPairs == 0 && test->supportedPairSchedule() != PairScheduleMode::None) return;
        if (isSingleNodeTestcase(test)) {
            targets.singleNode = true;
            targets.localPairOnly = targets.localPairOnly && testcaseKeyUsesPpuPairSelection(test->testKey());
        } else {
            targets.multinode = true;
        }
    };
    if (ids.empty()) {
        for (auto *test : testcases) {
            if (!test->diagnosticOnly()) include(test);
        }
    } else {
        for (const auto &id : ids) {
            try {
                include(findTestcase(testcases, id));
            } catch (const std::string &) {
                // runTestcase reports unknown selectors in the requested format.
            }
        }
    }
    return targets;
}

static bool validateSmCopyDeviceLimits(const SmCopyTargets &targets) {
    if (!targets.singleNode && !targets.multinode) return true;
    int limits[2] = {INT_MAX, INT_MAX};
    // Single-node cases run on rank 0. Each MPI worker contributes its assigned device.
    for (int id = 0; id < deviceCount; ++id) {
        const bool localCopy = targets.singleNode && worldRank == 0 &&
                               (!targets.localPairOnly || isPpuPairEndpoint(id));
        const bool rankCopy = targets.multinode && id == localDevice;
        if (!localCopy && !rankCopy) continue;
        HGdevice device;
        int threads, blocks;
        HG_ASSERT(hgDeviceGet(&device, id));
        HG_ASSERT(hgDeviceGetAttribute(&threads, HG_DEVICE_ATTRIBUTE_MAX_THREADS_PER_BLOCK, device));
        HG_ASSERT(hgDeviceGetAttribute(&blocks, HG_DEVICE_ATTRIBUTE_MAX_GRID_DIM_X, device));
        limits[0] = std::min(limits[0], threads);
        limits[1] = std::min(limits[1], blocks);
    }
#ifdef MULTINODE
    ASSERT(MPI_Allreduce(MPI_IN_PLACE, limits, 2, MPI_INT, MPI_MIN, MPI_COMM_WORLD) == MPI_SUCCESS);
#endif
    if (gSettings.nThreads <= limits[0] && gSettings.nBlocks <= limits[1]) return true;
    if (shouldOutput) {
        output->recordError("SM copies require --nThreads <= " + std::to_string(limits[0]) +
                            " and --nBlocks <= " + std::to_string(limits[1]) + " on the selected devices");
    }
    return false;
}

enum class TestcaseOutcome { Complete, Waived, Failed, StopSuite };

TestcaseOutcome runTestcase(std::vector<Testcase*> &testcases, const std::string &testcaseID) {
    Testcase* test{nullptr};
    try {
        test = findTestcase(testcases, testcaseID);
    } catch (const std::string &s) {
        output->addTestcase(testcaseID, "ERROR", s);
        return TestcaseOutcome::Failed;
    }

    if (worldRank != 0 && isSingleNodeTestcase(test)) {
        return TestcaseOutcome::Complete;
    }

    bool running = false;
    try {
        auto filterResult = test->filter();
        if (!filterResult) {
            output->addTestcase(test->testKey(), SBW_WAIVED, filterResult.reason);
            return TestcaseOutcome::Waived;
        }

        output->addTestcase(test->testKey(), SBW_RUNNING);
        running = true;
        currentTestcaseName = test->testKey();

        // Run the testcase
        if (test->testKey() == "host_device_latency_sm" || test->testKey() == "device_to_device_latency_sm" ||
            test->testKey() == "device_to_device_latency_tma") {
            // use fixed-size buffer for latency tests
            test->run(2 * _MiB, gSettings.loopCount);
        } else {
            test->run(gSettings.bufferSizeMiB * _MiB, gSettings.loopCount);
        }
    } catch (const std::string &s) {
        if (running) output->setTestcaseStatusAndAddIfNeeded(test->testKey(), SBW_ERROR_STATUS, s);
        else output->addTestcase(test->testKey(), SBW_ERROR_STATUS, s);
        return TestcaseOutcome::Failed;
#ifdef MULTINODE
    } catch (const CoordinatedPairError &error) {
        if (running) output->setTestcaseStatusAndAddIfNeeded(test->testKey(), SBW_ERROR_STATUS, error.what());
        else output->addTestcase(test->testKey(), SBW_ERROR_STATUS, error.what());
        return TestcaseOutcome::StopSuite;
    } catch (const std::exception &err) {
        if (worldSize == 1) throw;
        std::fprintf(stderr, "Unrecoverable MPI testcase exception on rank %d, testcase=%s: %s\n",
                     worldRank, testcaseID.c_str(), err.what());
        MPI_Abort(MPI_COMM_WORLD, 1);
        std::exit(1);
#endif
    }
    return TestcaseOutcome::Complete;
}

// Keep rank-local checks free of collectives so all ranks can report failures together.
static std::string validateStartupEnvironment(int &hggcDriverApiVersion) {
    const std::string error = validateVerificationSpec();
    if (!error.empty()) return error;

    std::string versionError;
    if (!validateHggcRuntimeAndDriver(output, nullptr, &hggcDriverApiVersion, versionError)) return versionError;

    const HGresult hgInitStatus = hgInit(0);
    if (hgInitStatus == HGGC_ERROR_NO_DEVICE) {
        return "No visible PPU devices (hgInit(0) returned HGGC_ERROR_NO_DEVICE)";
    }
    HG_ASSERT(hgInitStatus);

    const HGresult hgDeviceGetCountStatus = hgDeviceGetCount(&deviceCount);
    if (hgDeviceGetCountStatus == HGGC_ERROR_NO_DEVICE) {
        return "No visible PPU devices (hgDeviceGetCount returned HGGC_ERROR_NO_DEVICE)";
    }
    HG_ASSERT(hgDeviceGetCountStatus);
    if (deviceCount <= 0) {
        return "No visible PPU devices (hgDeviceGetCount reported " + std::to_string(deviceCount) + ")";
    }
    return {};
}

// Check device selection and a small allocation before running any testcase.
static bool runtimeSanityCheck() {
#ifdef MULTINODE
    const int startDevice = localDevice;
    const int endDevice = localDevice + 1;
#else
    const int startDevice = 0;
    const int endDevice = deviceCount;
#endif
    hggcError_t result = hggcSuccess;
    int api = 0;
    int device = startDevice;
    for (; device < endDevice; device++) {
        api = 0;
        result = hggcSetDevice(device);
        if (result != hggcSuccess) break;

        void* testPtr = nullptr;
        api = 1;
        result = hggcMalloc(&testPtr, 1024);
        if (result != hggcSuccess) break;

        api = 2;
        result = hggcFree(testPtr);
        if (result != hggcSuccess) break;
    }

    const int local[] = {static_cast<int>(result), api, device};
    std::vector<int> gathered(local, local + 3);
#ifdef MULTINODE
    // Gather failures before reporting: nonzero ranks do not print JSON or perf output.
    gathered.resize(static_cast<size_t>(worldSize) * 3);
    ASSERT(MPI_Allgather(local, 3, MPI_INT, gathered.data(), 3, MPI_INT, MPI_COMM_WORLD) == MPI_SUCCESS);
#endif
    const char* apiNames[] = {"hggcSetDevice", "hggcMalloc", "hggcFree"};
    std::ostringstream errors;
    for (size_t rank = 0; rank < gathered.size() / 3; rank++) {
        const auto status = static_cast<hggcError_t>(gathered[rank * 3]);
        if (status == hggcSuccess) continue;
#ifdef MULTINODE
        const std::string& hostname = ppuHostByRank[rank];
#else
        const std::string hostname = env->getHostname();
#endif
        errors << "HGGC runtime sanity check failed on " << hostname
               << ", rank = " << rank << ", device = " << gathered[rank * 3 + 2]
               << ": " << apiNames[gathered[rank * 3 + 1]] << " returned "
               << hggcGetErrorString(status) << " (" << static_cast<int>(status) << ")\n";
    }
    if (worldRank == 0 && !errors.str().empty()) output->recordError(errors.str());
    return errors.str().empty();
}

int main(int argc, char **argv) {
    output = new Output();

    env = Environment::create(argc, argv);
    env->initialize(argc, argv);
    // Finalize the environment on every return path, including early exits
    struct EnvFinalizer {
        ~EnvFinalizer() {
            env->finalize();
        }
    } envFinalizer;

#ifdef MULTINODE
    worldSize = env->getSize();
    worldRank = env->getRank();
    localRank = env->getLocalRank();
    // Avoid excessive output by limit output to rank 0
    shouldOutput = (worldRank == 0);
#endif

    bool legacyJson = false;
    std::string requestedFormat = "text";
    // Use argparse for the format pre-scan as well, including combined short options.
    // Missing values and duplicates are reported by the full parser below.
    argparse::ArgumentParser formatParser("sailbandwidth", SAILBANDWIDTH_VERSION, argparse::default_arguments::none);
    formatParser.add_argument("-j", "--json").store_into(legacyJson).append();
    formatParser.add_argument("-F", "--format").nargs(argparse::nargs_pattern::optional)
        .store_into(requestedFormat).append();
    formatParser.add_argument("-h", "-l", "-v", "-s", "-d", "-m", "-H").flag().append();
    formatParser.add_argument("-b", "-i", "-P").nargs(argparse::nargs_pattern::optional).append();
    formatParser.add_argument("-t", "-p").nargs(argparse::nargs_pattern::any).append();
    std::vector<std::string> formatArgs(argv, argv + argc);
    formatArgs.erase(std::find(formatArgs.begin() + 1, formatArgs.end(), "--"), formatArgs.end());
    formatParser.parse_known_args(formatArgs);
    std::string initialFormat = requestedFormat;
    if (initialFormat == "text" && legacyJson) initialFormat = "json";
    auto setOutputFormat = [](const std::string &format) {
        delete output;
        if (format == "json") {
            output = new JsonOutput(shouldOutput);
        } else if (format == "perf") {
            output = new PerfParserOutput(shouldOutput);
        } else {
            output = new Output();
        }
    };
    setOutputFormat(initialFormat);
    const char *debugLevel = getenv("SAILBW_DEBUG");
    gSettings.checkUtilizationThreshold = debugLevel && std::string(debugLevel) == "INFO";

    std::vector<Testcase*> testcases = createNodeTestcases();
    std::vector<std::string> testcasesToRun;
    std::vector<std::string> testcasePrefixes;

    long long bufferSizeArg = kDefaultBufferSizeMiB;
    int averageLoopCountArg = kDefaultAverageLoopCount;
    long long loopCountArg = kDefaultLoopCount;

    // Args parsing
    argparse::ArgumentParser program("sailbandwidth", SAILBANDWIDTH_VERSION, argparse::default_arguments::none);
    program.add_argument("--version").help("Print release version, HGGC build API version and HGGC SDK version").flag();
    program.add_argument("-F", "--format").help("Output format: text, json or perf").store_into(gSettings.outputFormat);
    program.add_argument("-h", "--help").help("Produce help message").flag();
    program.add_argument("-b", "--bufferSize")
        .help("Memcpy buffer size in MiB [default: " + std::to_string(kDefaultBufferSizeMiB) + "]")
        .store_into(bufferSizeArg);
    program.add_argument("-l", "--list").help("List available testcases").flag();
    program.add_argument("-t", "--testcase").help("Testcase(s) to run (by name or index)")
        .nargs(argparse::nargs_pattern::at_least_one).append().store_into(testcasesToRun);
    program.add_argument("-p", "--testcasePrefixes").help("Testcase(s) to run (by prefix)")
        .nargs(argparse::nargs_pattern::at_least_one).append().store_into(testcasePrefixes);
    program.add_argument("-v", "--verbose").help("Verbose output").store_into(gSettings.verbose);
    program.add_argument("-s", "--skipVerification")
        .help("Skip post-copy data verification. For multinode pairs, also skip preparation, warmup and destination reset checks.")
        .store_into(gSettings.skipVerification);
    program.add_argument("--verifyStages")
        .help("Check prepared buffers, warmup and reset outside timed copies; multinode pairs already do this")
        .store_into(gSettings.verifyStages);
    program.add_argument("-d", "--disableAffinity").help("Disable automatic CPU affinity control")
        .store_into(gSettings.disableAffinity);
    program.add_argument("-i", "--testSamples")
        .help("Iterations of the benchmark [default: " + std::to_string(kDefaultAverageLoopCount) + "]")
        .store_into(averageLoopCountArg);
    program.add_argument("-m", "--useMean").help("Use mean instead of median for results").store_into(gSettings.useMean);

    program.add_argument("--nBlocks").help("Block count for SM bulk/striding copy and pointer-chase tests [default: -1, automatic]").store_into(gSettings.nBlocks);
    program.add_argument("--nThreads").help("Threads per block for SM copies. Explicit bulk geometry requires a multiple of 32 [default: -1, automatic]").store_into(gSettings.nThreads);
    program.add_argument("--displayUR").help("Show utilization ratio matrices in D2D Tests").store_into(gSettings.displayUR);
    debug::registerOptions(program);
    program.add_argument("--enableSplitSizeReadOptimize").help("Split single-node and multinode CE reads [true|false, default: true]")
        .default_value(gSettings.enableSplitSizeReadOptimize)
        .nargs(argparse::nargs_pattern::optional)
        .action([](const std::string &value) {
            if (value == "true") return true;
            if (value == "false") return false;
            throw std::runtime_error("--enableSplitSizeReadOptimize expects true or false");
        });
    program.add_argument("-P", "--targetNumPairs")
        .help("Target pairs for multinode device-to-device pair tests; specifying this option shuffles pair order [default: -1, rank order]")
        .metavar("N").store_into(gSettings.targetNumPairs);
    program.add_argument("--maxConcurrentPairs")
        .help("Schedule of multinode device-to-device pair tests: -1 keeps the sequential path, 0 runs phases of up to "
              "floor(MPI ranks / 2) endpoint-disjoint rank pairs, N caps each phase at N pairs [default: -1]")
        .metavar("N").store_into(gSettings.maxConcurrentPairs);
    program.add_argument("-H", "--useHugePages").help("Use Transparent Huge Pages for host allocations").store_into(gSettings.useHugePages);
    std::vector<std::string> pairUuids;
    program.add_argument("--pair")
        .help("Restrict D2D tests to two PPU UUIDs; with two MPI ranks, bind the first UUID to rank 0 and the second UUID to rank 1")
        .metavar("UUID")
        .nargs(2)
        .store_into(pairUuids);

    program.add_argument("--loopCount").help("Iterations of memcpy to be performed within a test sample")
        .store_into(loopCountArg).hidden();
    program.add_argument("--disablePerformanceCache")
        .help("Disable bidirectional result cache (enabled by default)")
        .flag()
        .store_into(gSettings.disablePerformanceCache)
        .hidden();
    program.add_argument("--perfFormatter").help("Use perf formatter prefix (&&&& PERF) in output")
        .store_into(gSettings.perfFormatter).hidden();
    program.add_argument("--useNormalCopy").help("Use normal copy for sm test").store_into(gSettings.useNormalCopy).hidden();
    program.add_argument("--disableVm").help("Disable virtual mode").store_into(gSettings.disableVm).hidden();
    program.add_argument("--isSingleDie").help("Use single die for ce test").store_into(gSettings.isSingleDie).hidden();
    program.add_argument("--testLocalCopy").help("Test local copy in D2D Tests").store_into(gSettings.testLocalCopy).hidden();
    program.add_argument("-j", "--json").help("Print output in json format instead of plain text.")
        .flag().hidden();
    // ICN read vpipe id controls, only effective when built with Vpipe ID support
    program.add_argument("--enableVpipeIdReadOptimize").help("Enable vpipe id read optimization [default: disabled]")
        .flag().default_value(gSettings.enableVpipeIdReadOptimize)
        .store_into(gSettings.enableVpipeIdReadOptimize).hidden();
    program.add_argument("--useSingleLinkForIcnRead").help("Use specified vpipe ids for ICN read DMA")
        .store_into(gSettings.useSingleLinkForIcnRead).hidden();
    program.add_argument("--linkId").help("Set link number, valid range is 0-PPU_ICN_LINK-1")
        .store_into(gSettings.linkId).hidden();
    program.add_argument("--vpipeIdForDie0").help("Vpipe id for die0, valid range is 0-PPU_ICN_LINK_PER_DIE-1")
        .store_into(gSettings.vpipeIdForDie0).hidden();
    program.add_argument("--vpipeIdForDie1").help("Vpipe id for die1, valid range is 0-PPU_ICN_LINK_PER_DIE-1")
        .store_into(gSettings.vpipeIdForDie1).hidden();

    try {
        program.parse_args(argc, argv);
        gSettings.enableSplitSizeReadOptimize = program.get<bool>("--enableSplitSizeReadOptimize");
    } catch (const std::exception &err) {
        gSettings.outputFormat = initialFormat;
        output->addVersionInfo();

        std::stringstream errmsg;
        errmsg << "ERROR: Invalid Arguments: " << err.what() << std::endl;
        for (int i = 0; i < argc; i++) {
            errmsg << argv[i] << " ";
        }
        std::vector<std::string> messageParts;
        std::stringstream buf;
        buf << program;
        messageParts.emplace_back(errmsg.str());
        messageParts.emplace_back(buf.str());
        if (shouldOutput) output->recordError(messageParts);
        return 1;
    }

    // The full parse is authoritative for all successful commands.
    std::string parsedFormat = gSettings.outputFormat;
    if (parsedFormat == "text" && program.get<bool>("--json")) parsedFormat = "json";
    if (parsedFormat != initialFormat) setOutputFormat(parsedFormat);
    output->addVersionInfo();
    if (gSettings.outputFormat != "text" && gSettings.outputFormat != "json" && gSettings.outputFormat != "perf") {
        if (shouldOutput) output->recordError("--format must be text, json or perf");
        return 1;
    }
    if (program.get<bool>("--json")) {
        if (gSettings.outputFormat != "text") {
            if (shouldOutput) output->recordError("Cannot use --json with --format; use --format json instead");
            return 1;
        }
        gSettings.outputFormat = "json";
    }

#ifdef MULTINODE
    // Include the mode and its negation in the existing settings exchange.
    // A mismatch could otherwise strand one rank at a checkpoint.
    const int mode = (gSettings.verifyStages ? 1 : 0) | (gSettings.skipVerification ? 2 : 0);
    // Avoid negating unvalidated signed input.
    long long warmup = gSettings.warmupCount, rounds = gSettings.stressRounds;
    long long debugSettings[] = {gSettings.checkUtilizationThreshold ? 1 : 0, mode, -mode,
                                 warmup, -warmup, rounds, -rounds};
    ASSERT(MPI_Allreduce(MPI_IN_PLACE, debugSettings, 7, MPI_LONG_LONG_INT, MPI_MAX, MPI_COMM_WORLD) == MPI_SUCCESS);
    if (debugSettings[1] != -debugSettings[2] || debugSettings[3] != -debugSettings[4] ||
        debugSettings[5] != -debugSettings[6]) {
        if (shouldOutput) output->recordError("All MPI ranks must use the same verification, warmup and round settings");
        return 1;
    }
    gSettings.checkUtilizationThreshold = debugSettings[0] != 0;
#endif
    gSettings.checkUtilizationThreshold = gSettings.checkUtilizationThreshold && gSettings.outputFormat == "text";
    gSettings.displayUR = gSettings.displayUR || gSettings.checkUtilizationThreshold;

    if (program.get<bool>("--version")) {
        output->addSdkVersion(getHggcSdkVersion());
        output->print();
        return 0;
    }

    if (program.get<bool>("--help")) {
        output->printHelp(program.help().str());
        return 0;
    }

    if (program.get<bool>("--list")) {
        output->listTestcases(testcases);
        return 0;
    }

    if (pairUuids.size() >= 2) {
        if (pairUuids[0].empty() || pairUuids[1].empty()) {
            if (shouldOutput) output->recordError("ERROR: --pair requires two non-empty PPU UUIDs");
            return 1;
        }
        ppuPairUuid0 = pairUuids[0];
        ppuPairUuid1 = pairUuids[1];
    }

    if (testcasePrefixes.size() != 0 && testcasesToRun.size() != 0) {
        if (shouldOutput) output->recordError("You cannot specify both testcase and testcasePrefixes options at the same time");
        return 1;
    }

    if (gSettings.skipVerification && gSettings.verifyStages) {
        if (shouldOutput) output->recordError("--verifyStages cannot be used with --skipVerification");
        return 1;
    }
    if (bufferSizeArg <= 0 || averageLoopCountArg <= 0 || loopCountArg <= 0) {
        if (shouldOutput) output->recordError("bufferSize, testSamples and loopCount must be greater than 0");
        return 1;
    }
    constexpr int kMaxLoopCount = std::numeric_limits<int>::max();
    if (loopCountArg > kMaxLoopCount) {
        if (shouldOutput) output->recordError("--loopCount must not exceed " + std::to_string(kMaxLoopCount));
        return 1;
    }
    if (static_cast<unsigned long long>(bufferSizeArg) > std::numeric_limits<size_t>::max() / _MiB) {
        if (shouldOutput) output->recordError("bufferSize is too large to represent in bytes");
        return 1;
    }
    if (gSettings.nBlocks != -1 && gSettings.nBlocks <= 0) {
        if (shouldOutput) output->recordError("nBlocks must be -1 (auto) or greater than 0");
        return 1;
    }
    if (gSettings.nThreads != -1 && gSettings.nThreads <= 0) {
        if (shouldOutput) output->recordError("nThreads must be -1 (auto) or greater than 0");
        return 1;
    }
    if (gSettings.maxConcurrentPairs < -1) {
        std::stringstream errmsg;
        errmsg << "ERROR: Invalid maxConcurrentPairs value: " << gSettings.maxConcurrentPairs
               << ". Use -1 for the sequential path, 0 for full phases, or a positive phase limit.";
        if (shouldOutput) output->recordError(errmsg.str());
        return 1;
    }
    if (gSettings.maxConcurrentPairs > worldSize / 2) {
        if (shouldOutput) {
            if (worldSize < 2) {
                output->recordError("A positive --maxConcurrentPairs limit requires at least two MPI ranks");
            } else {
                output->recordError("--maxConcurrentPairs " + std::to_string(gSettings.maxConcurrentPairs) +
                                    " exceeds the maximum of " + std::to_string(worldSize / 2) +
                                    " rank pairs per phase for " + std::to_string(worldSize) + " MPI ranks");
            }
        }
        return 1;
    }

    gSettings.bufferSizeMiB = static_cast<unsigned long long>(bufferSizeArg);
    gSettings.averageLoopCount = static_cast<unsigned int>(averageLoopCountArg);
    gSettings.loopCount = static_cast<unsigned long long>(loopCountArg);
    gSettings.targetNumPairsSpecified = program.is_used("--targetNumPairs");

    if (gSettings.targetNumPairs < -1) {
        std::stringstream errmsg;
        errmsg << "ERROR: Invalid targetNumPairs value: " << gSettings.targetNumPairs
               << ". Must be -1 (all pairs), 0 (no pairs), or a positive number.";
        if (shouldOutput) output->recordError(errmsg.str());
        return 1;
    }
#ifdef MULTINODE
    if (gSettings.targetNumPairs > 0) {
        long long maxPairs = static_cast<long long>(worldSize) * (worldSize - 1);
        if (gSettings.targetNumPairs > maxPairs) {
            std::stringstream errmsg;
            errmsg << "ERROR: targetNumPairs (" << gSettings.targetNumPairs
                   << ") exceeds maximum possible pairs (" << maxPairs
                   << ") for worldSize " << worldSize
                   << ". Use -1 for all pairs or specify a value <= " << maxPairs << ".";
            if (shouldOutput) output->recordError(errmsg.str());
            return 1;
        }
    }
#endif

    if (testcasePrefixes.size() > 0) {
        testcasesToRun = expandTestcases(testcases, testcasePrefixes);
        if (testcasesToRun.size() == 0) {
            if (shouldOutput) output->recordError("Specified list of testcase prefixes did not match any testcases");
            return 1;
        }
    }

    std::vector<std::string> selectedKeys;
    for (const auto& id : testcasesToRun) {
        try {
            auto* test = findTestcase(testcases, id);
            selectedKeys.push_back(test->testKey());
        } catch (const std::string&) {
            // Keep the existing diagnostic for unknown selectors in runTestcase().
        }
    }
    const auto optionError = debug::validateOptions(program, selectedKeys);
    if (!optionError.empty()) {
        if (shouldOutput) output->recordError(optionError);
        return 1;
    }
    if (gSettings.selectsDevices() && gSettings.testLocalCopy) {
        if (shouldOutput) output->recordError("Device filters cannot be combined with --testLocalCopy");
        return 1;
    }
    const auto smCopyTargets = findSmCopyTargets(testcases, testcasesToRun);
    if (smCopyTargets.singleNode || smCopyTargets.multinode) {
        if (!gSettings.useNormalCopy && gSettings.nThreads % WARP_SIZE != 0) {
            if (shouldOutput) output->recordError("SM bulk copies require --nThreads to be a multiple of " + std::to_string(WARP_SIZE));
            return 1;
        }
        if (gSettings.useNormalCopy) {
            const auto maxGridThreads = std::min<uint64_t>(UINT32_MAX, gSettings.bufferSizeMiB * _MiB / sizeof(uint4));
            if (static_cast<uint64_t>(gSettings.nBlocks) * gSettings.nThreads > maxGridThreads) {
                if (shouldOutput) output->recordError("--useNormalCopy requires --nBlocks * --nThreads <= " +
                                                      std::to_string(maxGridThreads) + " for this buffer size");
                return 1;
            }
        }
    }

#ifdef MULTINODE
    const bool concurrentPairsRequested = gSettings.isConcurrentPairSchedule();
    bool hasConcurrentPairTests = false;
    const bool noteShuffledPairOrder = gSettings.verbose && gSettings.targetNumPairsSpecified && gSettings.targetNumPairs != 0;
    if (worldSize > 1 && (concurrentPairsRequested || noteShuffledPairOrder)) {
        bool hasRankPairTestcase = testcasesToRun.empty();
        hasConcurrentPairTests = concurrentPairsRequested && testcasesToRun.empty();
        for (const auto& testcaseID : testcasesToRun) {
            Testcase* test;
            try {
                test = findTestcase(testcases, testcaseID);
            } catch (const std::string&) {
                continue;
            }
            const auto support = test->supportedPairSchedule();
            if (support != PairScheduleMode::None) hasRankPairTestcase = true;
            if (concurrentPairsRequested && support == PairScheduleMode::Concurrent) {
                hasConcurrentPairTests = true;
                break;
            }
        }
        if (hasConcurrentPairTests) {
            if (gSettings.targetNumPairs == 0) {
                if (shouldOutput) output->recordError("-P 0 selects no pairs for concurrent D2D measurement");
                return 1;
            }
            std::string note = "NOTE: Multinode D2D rank pairs are measured concurrently in phases; "
                               "each PPU takes part in at most one rank pair per phase.";
            if (gSettings.targetNumPairsSpecified) note += " -P selects the pair set; the scheduler determines phase order.";
            output->recordWarning(note);
        } else if (hasRankPairTestcase && noteShuffledPairOrder) {
            OUTPUT << "NOTE: Multinode D2D rank pairs are executed in a shuffled order, "
                      "final result matrices remain ordered by rank."
                   << std::endl << std::endl;
        }
    }
#endif

    int hggcDriverApiVersion = 0;
    const std::string startupError = validateStartupEnvironment(hggcDriverApiVersion);
    int startupFailed = !startupError.empty();
#ifdef MULTINODE
    ASSERT(MPI_Allreduce(MPI_IN_PLACE, &startupFailed, 1, MPI_INT, MPI_MAX, MPI_COMM_WORLD) == MPI_SUCCESS);
#endif
    if (startupFailed) {
        std::string errors;
        if (!startupError.empty()) {
            std::ostringstream msg;
            msg << startupError << " on " << env->getHostname() << ", rank = " << worldRank << '\n';
            errors = msg.str();
        }
#ifdef MULTINODE
        const int localSize = static_cast<int>(errors.size());
        std::vector<int> sizes(worldSize);
        ASSERT(MPI_Allgather(&localSize, 1, MPI_INT, sizes.data(), 1, MPI_INT, MPI_COMM_WORLD) == MPI_SUCCESS);
        std::vector<int> offsets(worldSize);
        int totalSize = 0;
        for (int rank = 0; rank < worldSize; rank++) {
            offsets[rank] = totalSize;
            totalSize += sizes[rank];
        }
        std::vector<char> gathered(totalSize);
        ASSERT(MPI_Allgatherv(errors.data(), localSize, MPI_CHAR, gathered.data(), sizes.data(), offsets.data(), MPI_CHAR, MPI_COMM_WORLD) == MPI_SUCCESS);
        errors.assign(gathered.begin(), gathered.end());
#endif
        if (worldRank == 0) output->recordError(errors);
        return 1;
    }

    HGML_ASSERT(hgmlInit());

    if (hasPpuPair()) {
        if (normalizeUuidString(ppuPairUuid0) == normalizeUuidString(ppuPairUuid1)) {
            if (shouldOutput) output->recordError("ERROR: --pair requires two distinct PPU UUIDs, got the same UUID twice: " +
                                                ppuPairUuid0);
            return 1;
        }
        int idx0 = getDeviceIndexByUuid(ppuPairUuid0, deviceCount);
        int idx1 = getDeviceIndexByUuid(ppuPairUuid1, deviceCount);
#ifdef MULTINODE
        if (worldSize > 1) {
            if (worldSize != 2) {
                if (shouldOutput) output->recordError("ERROR: --pair requires exactly 2 MPI ranks (one PPU per rank). Got worldSize=" +
                                                     std::to_string(worldSize));
                return 1;
            }
            const int pairDevice = (worldRank == 0) ? idx0 : idx1;
            int pairDevices[2];
            ASSERT(MPI_Allgather(&pairDevice, 1, MPI_INT, pairDevices, 1, MPI_INT, MPI_COMM_WORLD) == MPI_SUCCESS);
            std::ostringstream errors;
            for (int rank = 0; rank < worldSize; rank++) {
                if (pairDevices[rank] < 0) {
                    errors << "ERROR: PPU UUID not found on rank " << rank << ": "
                           << (rank == 0 ? ppuPairUuid0 : ppuPairUuid1) << '\n';
                }
            }
            if (!errors.str().empty()) {
                if (shouldOutput) output->recordError(errors.str());
                return 1;
            }
            localDevice = pairDevice;
        } else  // NOLINT(readability/braces)
#endif
        {
            if (idx0 < 0 || idx1 < 0) {
                if (shouldOutput) output->recordError("ERROR: One or both PPU UUIDs not found on this machine: " +
                                                    ppuPairUuid0 + ", " + ppuPairUuid1);
                return 1;
            }
            if (idx0 == idx1) {
                if (shouldOutput) output->recordError("ERROR: Both UUIDs resolved to the same device index (" +
                                                    std::to_string(idx0) + "); UUIDs: " +
                                                    ppuPairUuid0 + ", " + ppuPairUuid1);
                return 1;
            }
            ppuPairDev0 = idx0;
            ppuPairDev1 = idx1;
        }
    }

    if (gSettings.bufferSizeMiB < kDefaultBufferSizeMiB) {
        output->recordWarning("NOTE: You have chosen a buffer size that is smaller than the default buffer size. It is suggested to use the default buffer size (512MB) to achieve maximal peak bandwidth.");
    }

    if (gSettings.useHugePages && !hugePagesEnabled()) {
        output->recordWarning("NOTE: Huge pages were requested, but Transparent Huge Pages (THP) are not enabled on this system.");
    }

    char driverVersion[HGML_SYSTEM_DRIVER_VERSION_BUFFER_SIZE];
    HGML_ASSERT(hgmlSystemGetDriverVersion(driverVersion, HGML_SYSTEM_DRIVER_VERSION_BUFFER_SIZE));

    output->addHggcAndDriverInfo(hggcDriverApiVersion, driverVersion, getHggcSdkVersion());

    output->recordDevices(deviceCount);

#ifdef MULTINODE
    if (worldSize > 1 && !rankDevicesAreDistinct()) {
        if (hasConcurrentPairTests) {
            if (shouldOutput) output->recordError("Concurrent pairs require a distinct PPU per MPI rank");
            return 1;
        }
        output->recordWarning("Repeated PPU UUID: cells between ranks on the same PPU measure loopback bandwidth.");
    }
#endif
    if (!validateSmCopyDeviceLimits(smCopyTargets)) return 1;
    if (!runtimeSanityCheck()) return 1;

    // Collect requested vpipe-id options and warn if build-time support is disabled.
    std::vector<std::string> requestedVpipeIdOptions;
    if (program.is_used("--enableVpipeIdReadOptimize")) {
        requestedVpipeIdOptions.emplace_back("--enableVpipeIdReadOptimize");
    }
    if (gSettings.useSingleLinkForIcnRead) {
        requestedVpipeIdOptions.emplace_back("--useSingleLinkForIcnRead");
    }
    if (program.is_used("--linkId")) {
        requestedVpipeIdOptions.emplace_back("--linkId " + std::to_string(gSettings.linkId));
    }
    if (program.is_used("--vpipeIdForDie0")) {
        requestedVpipeIdOptions.emplace_back("--vpipeIdForDie0 " + std::to_string(gSettings.vpipeIdForDie0));
    }
    if (program.is_used("--vpipeIdForDie1")) {
        requestedVpipeIdOptions.emplace_back("--vpipeIdForDie1 " + std::to_string(gSettings.vpipeIdForDie1));
    }

    if (!ppuVpipeIdEnable && !requestedVpipeIdOptions.empty()) {
        std::stringstream warning;
        warning << "Warning: sailbandwidth was built without Vpipe ID support; ignoring the following command(s):";
        for (const auto& option : requestedVpipeIdOptions) {
            warning << " " << option;
        }
        warning << ".\n";
        output->recordWarning(warning.str());
        gSettings.useSingleLinkForIcnRead = false;
        gSettings.linkId = 0;
        gSettings.vpipeIdForDie0 = -1;
        gSettings.vpipeIdForDie1 = -1;
    }

    sm = getDeviceCompCap();
    const auto debugError = debug::validateDevices(selectedKeys);
    if (!debugError.empty()) {
        if (shouldOutput) output->recordError(debugError);
        return 1;
    }

    if (hasPpuPair() && !selectedTestcasesIncludePpuPairRelevant(testcases, testcasesToRun)) {
        std::string warning = "NOTE: --pair is set but none of the selected testcases are device-to-device tests that use the "
            "PPU pair (single-node memcpy/latency or multinode device-to-device). The pair filter has no effect "
            "on the current selection.";
        output->recordWarning(warning);
    }

    // Preload the listed kernels on this rank's applicable devices, even with lazy loading enabled.
    // Some tests can create complex dependencies between devices and function loading requires a
    // device synchronization, so loading in the middle of a test can deadlock.
    preloadKernels(deviceCount);

    int failed = 0;
    bool stopRemainingTestcases = false;
    if (testcasesToRun.empty()) {
        for (auto *testcase : testcases) {
            if (!testcase->diagnosticOnly()) testcasesToRun.push_back(testcase->testKey());
        }
    }
    for (uint64_t round = 1; gSettings.stressRounds == 0 || round <= static_cast<uint64_t>(gSettings.stressRounds); ++round) {
        int ran = 0;
        if (gSettings.stressRounds != 1) {
            gSettings.stressRound = round;
            Testcase::clearPerformanceCache();
            OUTPUT << "Stress round " << round << std::endl;
        }
        // Suppress the separator before the first testcase.
        bool firstTestcase = true;
        for (const auto &id : testcasesToRun) {
            if (gSettings.checkUtilizationThreshold && !firstTestcase) {
                int matrixColumns = deviceCount;
                try {
                    Testcase *test = findTestcase(testcases, id);
                    if (!isSingleNodeTestcase(test)) matrixColumns = worldSize;
                } catch (const std::string &) {
                    // Keep the single-node width when the selector is invalid.
                }
                OUTPUT << std::string(2 + 10 * matrixColumns, '-') << std::endl;
            }
            firstTestcase = false;
            if (stopRemainingTestcases) {
                if (shouldOutput) {
                    std::string name = id;
                    try {
                        name = findTestcase(testcases, id)->testKey();
                    } catch (const std::string &) {
                        // Keep the selector when it has no registered testcase.
                    }
                    output->addTestcase(name, SBW_SKIPPED, "Stopped after a pair testcase failure");
                }
                continue;
            }
            const auto outcome = runTestcase(testcases, id);
            failed |= outcome == TestcaseOutcome::Failed || outcome == TestcaseOutcome::StopSuite;
            ran |= outcome == TestcaseOutcome::Complete;
            stopRemainingTestcases = outcome == TestcaseOutcome::StopSuite;
        }

        if (gSettings.stressRounds == 1) break;
#ifdef MULTINODE
        ASSERT(MPI_Allreduce(MPI_IN_PLACE, &failed, 1, MPI_INT, MPI_MAX, MPI_COMM_WORLD) == MPI_SUCCESS);
        ASSERT(MPI_Bcast(&ran, 1, MPI_INT, 0, MPI_COMM_WORLD) == MPI_SUCCESS);
#endif
        if (failed || !ran) break;
    }

    output->print();

    for (auto testcase : testcases) {
        delete testcase;
    }

    output->printInfo();
#ifdef MULTINODE
    ASSERT(MPI_Allreduce(MPI_IN_PLACE, &failed, 1, MPI_INT, MPI_MAX, MPI_COMM_WORLD) == MPI_SUCCESS);
#endif
    return failed;
}
