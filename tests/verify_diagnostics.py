#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright (c) 2026 T-Head (Shanghai) Semiconductor Co., Ltd. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
# http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile


FIELDS = (
    "verification stage", "verified buffer", "first bad offset", "first expected", "first actual",
    "first xor", "bit error counts",
)
CASES = (
    "device_to_device_memcpy_read_ce", "device_to_device_memcpy_write_ce",
    "device_to_device_memcpy_read_sm", "device_to_device_memcpy_write_sm",
)
SAMPLE_ARGS = ["-b", "8", "-i", "1", "--loopCount", "2"]


def run(command, directory, fault=None, dump_size=None, extra=()):
    environment = dict(os.environ)
    environment.pop("SAILBW_VERIFY", None)
    environment.pop("SAILBW_DUMP_SIZE", None)
    environment["SAILBW_DUMP_PATH"] = str(directory)
    if fault is not None:
        environment["SAILBW_VERIFY"] = fault
    if dump_size is not None:
        environment["SAILBW_DUMP_SIZE"] = dump_size
    return subprocess.run(
        command + list(extra), env=environment, stdout=subprocess.PIPE,
        stderr=subprocess.PIPE, universal_newlines=True, timeout=60,
    )


def json_documents(text):
    decoder = json.JSONDecoder()
    documents = []
    while text.strip():
        text = text.lstrip()
        document, end = decoder.raw_decode(text)
        documents.append(document["sailbandwidth"])
        text = text[end:]
    return documents


def report_fields(text):
    pattern = r"^[ \t]*(?:#[ \t]+)?(" + "|".join(FIELDS) + r")[ \t]*:[ \t]*(.+)$"
    return dict(re.findall(pattern, text, re.MULTILINE))


def check_dump(report, path, dump_size, owner, stage):
    dump = path.read_text()
    fields = report_fields(report)
    assert set(fields) == set(FIELDS), "Missing failure diagnostics"
    assert fields == report_fields(dump), "Report and dump disagree"
    assert fields["verification stage"] == stage
    assert fields["verified buffer"].startswith(owner)
    # Cross-check both summaries against the payload, not just against each other.
    rows = re.findall(r"^[ \t]*(\d+)[ \t]+(0x[0-9a-f]{8})[ \t]+(0x[0-9a-f]{8})[ \t]+(0x[0-9a-f]{8})\b",
                      dump, re.MULTILINE)
    assert len(rows) == (8 if dump_size == "ALL" else 1), "Incorrect injection or dump size"
    offset, expected, actual, xor = rows[0]
    assert int(offset) == 0 and int(expected, 16) != 0 and int(actual, 16) == 0
    assert fields["first bad offset"] == f"{offset} (word) / {int(offset) * 4} (byte)"
    assert fields["first expected"] == expected and fields["first actual"] == actual
    assert fields["first xor"] == xor
    counts = {int(bit): int(count) for bit, count in
              re.findall(r"b(\d+)=(\d+)", fields["bit error counts"])}
    assert counts and all(0 <= bit < 32 and 0 < count <= 8 for bit, count in counts.items())
    masks = []
    for index, (word, wanted, received, mask) in enumerate(rows):
        assert int(word) == index and int(received, 16) == 0
        diff = int(wanted, 16) ^ int(received, 16)
        assert int(mask, 16) == diff and diff != 0
        masks.append(diff)
    if dump_size == "ALL":
        expected_counts = {bit: sum((mask >> bit) & 1 for mask in masks) for bit in range(32)}
        assert counts == {bit: count for bit, count in expected_counts.items() if count}
    else:
        assert "1 of 8 bad values" in dump
    return counts


def check_failure(command, output_format, dump_size, fault="1,0", owner="dst: "):
    with tempfile.TemporaryDirectory(prefix="sailbw-diagnostic-") as directory:
        directory = Path(directory)
        result = run(command, directory, fault, dump_size)
        assert result.returncode != 0, "Injected failure unexpectedly passed"
        if output_format == "json":
            documents = json_documents(result.stdout)
            report = next(item["error"] for item in documents
                          if "Data verification FAILED" in item.get("error", ""))
            assert not any(test.get("status") == "Passed" for item in documents
                           for test in item.get("testcases", []))
        else:
            report = result.stdout + result.stderr
        assert "Data verification FAILED" in report
        dumps = list(directory.glob("sailbw_dump_*.txt"))
        assert len(dumps) == 1, "Expected exactly one mismatch dump"
        return check_dump(report, dumps[0], dump_size, owner, "post-copy only (preparation not checked)")


def check_mpi_pair(binary):
    # Rank 1 checks the injected destination, but only rank 0 emits JSON.
    case = "multinode_device_to_device_memcpy_read_ce"
    command = ["mpirun", "-np", "2", "-x", "HGGC_VISIBLE_DEVICES", "-x", "SAILBW_VERIFY",
               "-x", "SAILBW_DUMP_PATH", "-x", "SAILBW_DUMP_SIZE", str(binary.resolve()),
               "-t", case, "multinode_device_to_device_memcpy_write_sm", "--maxConcurrentPairs", "0",
               *SAMPLE_ARGS, "-F", "json"]
    with tempfile.TemporaryDirectory(prefix="sailbw-mpi-diagnostic-") as directory:
        directory = Path(directory)
        result = run(command, directory, "0,1", "ALL")
        assert result.returncode != 0
        document, = json_documents(result.stdout)
        failed, skipped = document["testcases"]
        assert failed["name"] == case and failed["status"] == "Error"
        assert skipped["status"] == "Skipped"
        # One injected direction can have multiple CE read splits. Match by
        # the actual dump path so a missing, duplicate or mislabeled split fails.
        reports = failed["message"].split("Post-copy verification FAILED")[1:]
        dumps = set(directory.glob("sailbw_dump_*.txt"))
        assert reports and len(reports) == len(dumps)
        for report in reports:
            path, = [f for f in dumps if f.name in report]
            dumps.remove(path)
            assert "Multinode node 0 -> Multinode node 1" in report
            assert "first bad logical offset" in report
            check_dump(report, path, "ALL", "destination, owner rank 1", "post-copy")
        assert not dumps


def main():
    parser = argparse.ArgumentParser(description="Run on two idle PPUs selected with HGGC_VISIBLE_DEVICES")
    parser.add_argument("--binary", type=Path, required=True)
    parser.add_argument("--baseline", type=Path)
    parser.add_argument("--mpi-binary", type=Path)
    args = parser.parse_args()
    binary = str(args.binary.resolve())
    with tempfile.TemporaryDirectory(prefix="sailbw-diagnostic-") as directory:
        directory = Path(directory)
        listing = run([binary, "--list", "-F", "json"], directory)
        assert listing.returncode == 0
        entries = json.loads(listing.stdout)["sailbandwidth"]["available_testcases"]
        assert len(set(item["index"] for item in entries)) == len(entries)
        ids = {item["name"]: item["index"] for item in entries}
        assert len(ids) == len(entries)
        assert ids["debug_single_ppu_all_to_one_read_ce"] == 10000
        assert ids["debug_two_ppu_all_to_one_read_ce"] == 10100
        assert ids["debug_two_ppu_link_scan_ce"] == 10200
        if args.baseline:
            old = run([str(args.baseline.resolve()), "--list", "-F", "json"], directory)
            assert old.returncode == 0
            for item in json.loads(old.stdout)["sailbandwidth"]["available_testcases"]:
                assert ids[item["name"]] == item["index"], item["name"]
        for option in ("--help", "--list"):
            result = run([binary, option], directory)
            assert result.returncode == 0
            if option == "--help":
                assert "--verifyStages" in result.stdout and "--simulateCards" in result.stdout
        for testcase in CASES:
            command = [binary, "-t", testcase] + SAMPLE_ARGS + ["-F", "json"]
            result = run(command, directory)
            assert result.returncode == 0
            document, = json_documents(result.stdout)
            assert "error" not in document
            assert any(test.get("status") == "Passed" for test in document["testcases"])
            skipped = run(command, directory, "1,0", extra=["--skipVerification"])
            assert skipped.returncode == 0 and "Data verification FAILED" not in skipped.stdout
        assert not list(directory.glob("sailbw_dump_*.txt"))
    print("PASS: help/list, CE/SM read/write success, and skipped verification")
    for testcase in CASES:
        command = [binary, "-t", testcase] + SAMPLE_ARGS
        counts = None
        for output_format in ("text", "json", "perf"):
            for limit in ("1", "ALL"):
                observed = check_failure(command + ["-F", output_format], output_format, limit)
                if counts is not None:
                    assert counts == observed, "Counts depend on dump limit or output format"
                counts = observed
        print("PASS: " + testcase + " failure diagnostics in text/json/perf, dump size 1/ALL")
    for case in ("all_to_one_read_ce", "one_to_all_write_sm"):
        check_failure([binary, "-t", case, *SAMPLE_ARGS, "-F", "json"], "json", "ALL")
    check_failure([binary, "-t", "device_local_read_sm", *SAMPLE_ARGS, "-F", "json"],
                  "json", "ALL", fault="0,0", owner="generated: ")
    print("PASS: aggregate and generated read-mask diagnostics")
    if args.mpi_binary:
        check_mpi_pair(args.mpi_binary)
        print("PASS: rank 1 diagnostics in rank 0 JSON and matching CE read dumps")


if __name__ == "__main__":
    main()
