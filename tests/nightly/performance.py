# SPDX-FileCopyrightText: Copyright (c) 2026 T-Head (Shanghai) Semiconductor Co., Ltd. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Interpret SailBandwidth's -F perf output, not human-readable matrices."""

import math
import re

from cases import VPIPE, is_vpipe_default_case, validate_arguments


PASS = "&&&& sailbandwidth test PASSED"
FAIL = "&&&& sailbandwidth test FAILED"
METRIC_PREFIX = "&&&& PERF sailbandwidth/"
METRIC = re.compile(r"&&&& PERF sailbandwidth/([A-Za-z0-9_.-]+)/PPU(\d+)/PPU(\d+) (\S+) ([+-])((?:GB/s)|ns)\Z")
WAIVER = re.compile(r"(?:Waived|Skipping) ([A-Za-z0-9_.-]+): (.*)\Z")
ERROR = re.compile(r"(?:ERROR:|(?:Error|ERROR|Not Found) [A-Za-z0-9_.-]+:)")
VPIPE_UNSUPPORTED = "sailbandwidth was built without Vpipe ID support"
METRIC_FIELDS = ("matrix", "row", "column", "unit", "value")
VPIPE_TMA_SKIP_REASON = "TMA is not implemented on PPU"
VPIPE_TMA_SKIP_TESTS = frozenset({
    "device_to_device_memcpy_read_tma",
    "device_to_device_memcpy_write_tma",
    "device_to_device_bidirectional_memcpy_read_tma",
    "device_to_device_bidirectional_memcpy_write_tma",
    "device_to_device_latency_tma",
    "device_local_copy_tma",
})


def interpret_case(lines, returncode, case, group, timed_out=False):
    """Use the same generated Case policy in execution and reconciliation."""
    allow_tma_skips = (is_vpipe_default_case(case) and
                       (group.get("platform"), group["nodes"], group["cards_per_node"]) == ("m890p-cx8", 1, 8))
    return interpret(lines, returncode, validate_arguments(case.arguments), group["nodes"] * group["cards_per_node"],
                     bool(VPIPE.intersection(case.arguments)), timed_out, allow_tma_skips=allow_tma_skips)


def interpret(lines, returncode, operation, devices, requires_vpipe, timed_out=False, *, allow_tma_skips=False):
    """Return status, diagnostic and validated matrix entries from raw output."""
    if timed_out:
        return "TIMED_OUT", "Case exceeded its time limit", []
    if returncode != 0:
        return "FAILED", f"Benchmark exited with status {returncode}", []
    passed = 0
    waivers = []
    metrics = []
    seen = set()
    ignored_vpipe = False
    for line in lines:
        line = line.strip()
        if line == FAIL or ERROR.match(line):
            return "FAILED", line, []
        if line == PASS:
            passed += 1
        elif VPIPE_UNSUPPORTED in line:
            ignored_vpipe = True
        elif (match := WAIVER.fullmatch(line)):
            if operation and match[1] != operation:
                return "INVALID_OUTPUT", f"Unexpected waived testcase: {match[1]}", []
            waivers.append((match[1], match[2]))
        elif line.startswith(METRIC_PREFIX):
            match = METRIC.fullmatch(line)
            if not match:
                return "INVALID_OUTPUT", "Malformed performance record", []
            matrix, row, column, number, direction, unit = match.groups()
            if operation and matrix not in {operation, *(operation + suffix for suffix in
                    ("_read1", "_read2", "_write1", "_write2", "_total"))}:
                return "INVALID_OUTPUT", f"Unexpected matrix: {matrix}", []
            try:
                row, column, value = int(row), int(column), float(number)
            except ValueError:
                return "INVALID_OUTPUT", "Malformed matrix index or value", []
            if (row >= devices or column >= devices or not math.isfinite(value) or value < 0 or
                    (operation and ("latency" in operation) != (unit == "ns")) or
                    (unit == "ns" and (value == 0 or direction != "-")) or
                    (unit == "GB/s" and direction != "+")):
                return "INVALID_OUTPUT", "Out-of-range matrix index, value or unit", []
            key = (matrix, row, column, unit)
            if key in seen:
                return "INVALID_OUTPUT", "Duplicate performance cell", []
            seen.add(key)
            metrics.append(dict(zip(METRIC_FIELDS, (*key, value))))
    if passed != 1:
        return "INVALID_OUTPUT", "Expected exactly one SailBandwidth completion marker", []
    if requires_vpipe and ignored_vpipe:
        return "WAIVED", "Vpipe options were ignored by the benchmark build", []
    detail = ""
    if waivers:
        if operation and metrics:
            return "INVALID_OUTPUT", "One testcase emitted both measurements and a waiver", []
        detail = "; ".join(f"{test}: {reason}" for test, reason in waivers)
        if not (allow_tma_skips and operation is None and requires_vpipe and all(
                test in VPIPE_TMA_SKIP_TESTS and reason == VPIPE_TMA_SKIP_REASON for test, reason in waivers)):
            return "WAIVED", detail, metrics
        skipped = {test for test, _ in waivers}
        if len(skipped) != len(waivers):
            return "INVALID_OUTPUT", "Duplicate TMA capability skip", []
        if any(any(row["matrix"] == test or row["matrix"].startswith(test + "_") for test in skipped)
               for row in metrics):
            return "INVALID_OUTPUT", "A skipped TMA testcase also emitted measurements", []
        detail = "Expected TMA capability skips: " + detail
    if not metrics:
        return "INVALID_OUTPUT", "No measured performance cells", []
    return "PASSED", detail, metrics
