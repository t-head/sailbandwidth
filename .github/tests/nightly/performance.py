# SPDX-FileCopyrightText: Copyright (c) 2026 T-Head (Shanghai) Semiconductor Co., Ltd. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Interpret SailBandwidth's -F perf output, not human-readable matrices."""

from collections import deque
import json
import math
import re

from cases import VPIPE, is_multinode_pair_function_arguments, is_vpipe_default_case, validate_arguments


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


# These are the matrix shapes of the reviewed single-node and two-node profiles.
# Full pair tests report every ordered off-diagonal cell; collective and host
# tests report one row with one value per PPU or MPI rank.
VECTORS = frozenset({
    *(f"{route}_{mode}memcpy_{engine}" for route in
      ("host_to_device", "device_to_host", "host_to_all", "all_to_host")
      for mode in ("", "bidirectional_") for engine in ("ce", "sm")),
    *(f"{route}_{access}_{engine}" for route in ("all_to_one", "one_to_all")
      for access in ("read", "write") for engine in ("ce", "sm")),
    "device_local_copy", "device_local_copy_sm", "device_local_read_sm", "device_local_write_sm",
    "host_device_latency_sm",
})
MPI_VECTORS = {"multinode_device_to_device_all_from_one_read_sm", "multinode_device_to_device_all_to_one_write_sm"}
PAIR_TRANSFERS = frozenset(f"device_to_device_{mode}memcpy_{access}_{engine}"
                           for mode in ("", "bidirectional_") for access in ("read", "write")
                           for engine in ("ce", "sm"))
VPIPE_OPERATIONS = VECTORS | PAIR_TRANSFERS | {"device_to_device_latency_sm"}
DEVICE_HEADER = re.compile(r"Devices: ([0-9]+)\Z")


def expected_cells(operation, ranks):
    operations = VPIPE_OPERATIONS if operation is None else (operation,)
    vector = {(0, col) for col in range(ranks)}
    directed = {(row, col) for row in range(ranks) for col in range(ranks) if row != col}
    cells = set()
    for name in operations:
        base = name.removeprefix("multinode_")
        if name in VECTORS or name in MPI_VECTORS:
            shape = vector
        elif base in PAIR_TRANSFERS or base == "device_to_device_latency_sm":
            shape = directed
        else:
            raise ValueError("No reviewed measurement coverage for this operation")
        suffixes = ("",)
        if base in PAIR_TRANSFERS and "_bidirectional_" in base:
            access = "read" if "_read_" in base else "write"
            suffixes = (f"_{access}1", f"_{access}2", "_total")
        unit = "ns" if "latency" in name else "GB/s"
        cells.update((name+suffix, row, col, unit) for suffix in suffixes for row, col in shape)
    return cells


def coverage_error(operation, ranks, metrics, pair_sample=None):
    try:
        expected = expected_cells(operation, ranks)
    except ValueError as error:
        return str(error)
    observed = {tuple(row[key] for key in METRIC_FIELDS[:-1]) for row in metrics}
    if pair_sample == 0:
        if observed:
            return "Pair sampling with -P 0 emitted unexpected measurements"
        return None
    if pair_sample is not None and pair_sample > 0:
        sampled_pairs = {(row, col) for _, row, col, _ in observed}
        sampled_expected = {cell for cell in expected if cell[1:3] in sampled_pairs}
        if len(sampled_pairs) != pair_sample or observed != sampled_expected or not observed <= expected:
            return (f"Sampled measurement coverage mismatch: expected {pair_sample} directed pairs, "
                    f"observed {len(sampled_pairs)}; {len(sampled_expected-observed)} missing, "
                    f"{len(observed-sampled_expected)} unexpected")
        return None
    if observed != expected:
        return f"Measurement coverage mismatch: {len(expected-observed)} missing, {len(observed-expected)} unexpected"
    return None


def matrix_metrics(rows, operation):
    metrics = []
    unit = "ns" if "latency" in operation else "GB/s"
    seen = set()
    for row, values in enumerate(rows):
        if not isinstance(values, list):
            raise ValueError("Malformed bandwidth matrix row")
        for column, text in enumerate(values):
            if text == "N/A":
                continue
            value = float(text)
            if not math.isfinite(value) or value < 0 or (unit == "ns" and value == 0):
                raise ValueError("Out-of-range matrix value")
            key = (operation, row, column, unit)
            if key in seen:
                raise ValueError("Duplicate performance cell")
            seen.add(key)
            metrics.append(dict(zip(METRIC_FIELDS, (*key, value))))
    return metrics


def interpret_json_case(text, operation, ranks):
    try:
        document = json.loads(text)
        root = document["sailbandwidth"]
        if root.get("error"):
            return "FAILED", str(root["error"]), []
        selected = [row for row in root["testcases"] if row.get("name") == operation]
        if len(selected) != 1 or len(root["testcases"]) != 1:
            return "INVALID_OUTPUT", "Expected exactly one selected JSON testcase", []
        testcase = selected[0]
        if testcase.get("status") == "Waived":
            return "WAIVED", testcase.get("waiver_reason", ""), []
        if testcase.get("status") != "Passed":
            return "FAILED", f"JSON testcase status is {testcase.get('status')}", []
        layout = testcase.get("matrix_layout", [])
        if layout and (len(layout) != 1 or layout[0].get("key") != operation
                       or layout[0].get("first_row") != 0 or layout[0].get("row_count") != ranks):
            return "INVALID_OUTPUT", "Unexpected JSON matrix layout", []
        metrics = matrix_metrics(testcase["bandwidth_matrix"], operation)
    except (AttributeError, KeyError, TypeError, ValueError, json.JSONDecodeError) as error:
        return "INVALID_OUTPUT", f"Malformed JSON testcase output: {error}", []
    error = coverage_error(operation, ranks, metrics)
    if error:
        return "INVALID_OUTPUT", error, []
    return "PASSED", f"Validated JSON output for {operation}", metrics


def interpret_text_case(text, operation, ranks):
    if text.count(f"Running {operation}.") != 1:
        return "INVALID_OUTPUT", "Expected exactly one running text testcase", []
    if ERROR.search(text):
        return "FAILED", failed_diagnostic(text.splitlines(), 0), []
    rows = []
    row_indices = []
    for line in text.splitlines():
        fields = line.split()
        if len(fields) != ranks + 1 or not fields[0].isdigit():
            continue
        if all(value == "N/A" or re.fullmatch(r"[+-]?(?:\d+(?:\.\d*)?|\.\d+)(?:[eE][+-]?\d+)?", value)
               for value in fields[1:]):
            row_indices.append(int(fields[0]))
            rows.append(fields[1:])
    if row_indices != list(range(ranks)):
        return "INVALID_OUTPUT", "Text matrix rows do not match the allocation", []
    try:
        metrics = matrix_metrics(rows, operation)
    except ValueError as error:
        return "INVALID_OUTPUT", str(error), []
    error = coverage_error(operation, ranks, metrics)
    if error:
        return "INVALID_OUTPUT", error, []
    return "PASSED", f"Validated text output for {operation}", metrics


def interpret_alternative_case(text, returncode, case, ranks, timed_out):
    if timed_out:
        return "TIMED_OUT", "Case exceeded its time limit", []
    if returncode != 0:
        return "FAILED", failed_diagnostic(text.splitlines(), returncode), []
    operation = validate_arguments(case.arguments)
    output_format = case.arguments[case.arguments.index("-F") + 1]
    if output_format == "json":
        return interpret_json_case(text, operation, ranks)
    if output_format == "text":
        return interpret_text_case(text, operation, ranks)
    raise ValueError("Alternative output handling requires JSON or text")


def interpret_case(lines, returncode, case, group, timed_out=False):
    """Use the same generated Case policy in execution and reconciliation."""
    allow_tma_skips = (is_vpipe_default_case(case) and
                       (group.get("platform"), group["nodes"], group["cards_per_node"]) == ("m890p-cx8", 1, 8))
    operation = validate_arguments(case.arguments)
    pair_sample = int(case.arguments[case.arguments.index("-P") + 1]) if "-P" in case.arguments else None
    cards = group["cards_per_node"]
    ranks = group["nodes"] * cards
    if "-F" in case.arguments and case.arguments[case.arguments.index("-F") + 1] != "perf":
        return interpret_alternative_case("".join(lines), returncode, case, ranks, timed_out)
    visible_counts = []

    def counted_lines():
        for line in lines:
            if match := DEVICE_HEADER.fullmatch(line.strip()):
                visible_counts.append(int(match[1]))
            yield line

    status, detail, metrics = interpret(counted_lines(), returncode, operation, ranks,
                                        bool(VPIPE.intersection(case.arguments)), timed_out,
                                        allow_tma_skips=allow_tma_skips, pair_sample=pair_sample)
    if status != "PASSED":
        return status, detail, metrics
    if len(visible_counts) != 1 or visible_counts[0] < cards:
        return "INVALID_OUTPUT", "Runtime device count does not match the allocation", []
    # Prefix-selected functional Cases verify every selected transfer rather than
    # claiming the fixed performance-matrix coverage of a single -t operation.
    if is_multinode_pair_function_arguments(case.arguments):
        return status, detail, metrics
    error = coverage_error(operation, ranks, metrics, pair_sample)
    if error:
        return "INVALID_OUTPUT", error, []
    return status, detail, metrics


def failed_diagnostic(lines, returncode):
    # Keep errors and their following context in private case details. If the
    # launcher did not emit a benchmark error marker, keep its last few lines.
    errors = []
    tail = deque(maxlen=6)
    in_error = False
    for line in lines:
        line = line.strip()
        if not line or line.startswith("&&&&"):
            in_error = False
            continue
        tail.append(line[:2048])
        in_error = in_error or bool(ERROR.match(line))
        if in_error and len(errors) < 12:
            errors.append(line[:2048])
    detail = f"Benchmark exited with status {returncode}"
    return "; ".join([detail, *(errors or tail)])


def interpret(lines, returncode, operation, devices, requires_vpipe, timed_out=False, *, allow_tma_skips=False,
              pair_sample=None):
    """Return status, diagnostic and validated matrix entries from raw output."""
    if timed_out:
        return "TIMED_OUT", "Case exceeded its time limit", []
    if returncode != 0:
        return "FAILED", failed_diagnostic(lines, returncode), []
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
    expect_tma_skips = allow_tma_skips and operation is None and requires_vpipe
    if waivers or expect_tma_skips:
        if operation and metrics:
            return "INVALID_OUTPUT", "One testcase emitted both measurements and a waiver", []
        detail = "; ".join(f"{test}: {reason}" for test, reason in waivers)
        if not (expect_tma_skips and all(
                test in VPIPE_TMA_SKIP_TESTS and reason == VPIPE_TMA_SKIP_REASON for test, reason in waivers)):
            return "WAIVED", detail, metrics
        skipped = {test for test, _ in waivers}
        if len(skipped) != len(waivers):
            return "INVALID_OUTPUT", "Duplicate TMA capability skip", []
        if skipped != VPIPE_TMA_SKIP_TESTS:
            return "INVALID_OUTPUT", "Missing expected TMA capability skips", []
        if any(any(row["matrix"] == test or row["matrix"].startswith(test + "_") for test in skipped)
               for row in metrics):
            return "INVALID_OUTPUT", "A skipped TMA testcase also emitted measurements", []
        detail = "Expected TMA capability skips: " + detail
    if not metrics:
        if pair_sample == 0:
            return "PASSED", detail, []
        return "INVALID_OUTPUT", "No measured performance cells", []
    return "PASSED", detail, metrics
