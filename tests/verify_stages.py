# SPDX-FileCopyrightText: Copyright (c) 2026 T-Head (Shanghai) Semiconductor Co., Ltd. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
# See LICENSE for license information.

"""Exercise optional copy checkpoints with two visible PPUs on one host."""

import argparse
import json
import os
from pathlib import Path
import subprocess
import tempfile

STAGES = ["preparation", "warmup", "destination reinitialization", "post-copy"]
AGGREGATES = [f"{route}_{direction}_{engine}" for route in ("all_to_one", "one_to_all")
              for direction in ("read", "write") for engine in ("ce", "sm")]
MULTI = ["multinode_device_to_device_all_to_one_write_sm", "multinode_device_to_device_all_from_one_read_sm"]


def check(binary, cases, fault=None, mpi=False):
    with tempfile.TemporaryDirectory(prefix="stage-checks-") as directory:
        env = os.environ.copy()
        env.pop("SAILBW_VERIFY", None)
        env["SAILBW_DUMP_PATH"] = directory
        command = []
        if fault:
            env["SAILBW_VERIFY"] = fault
        if mpi:
            command.extend(["mpirun", "-np", "2", "-x", "HGGC_VISIBLE_DEVICES", "-x", "SAILBW_DUMP_PATH"])
            if fault:
                command.extend(["-x", "SAILBW_VERIFY"])
        command.extend([str(binary.resolve()), "-b", "8", "-i", "1", "--loopCount", "2", "-F", "json",
                        "--verifyStages", "-v", "-t", *cases])
        result = subprocess.run(command, env=env, cwd=directory, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                universal_newlines=True, timeout=120)
        assert (result.returncode != 0) == bool(fault), result.stderr
        observed = json.loads(result.stdout)["sailbandwidth"]["testcases"]
        assert [item["name"] for item in observed] == cases
        dumps = list(Path(directory).glob("sailbw_dump_*.txt"))
        if fault:
            assert len(observed) == 1 and observed[0]["status"] == "Error"
            report = observed[0]["message"]
            assert "Post-copy verification FAILED" in report and "simulated fault" in report
            assert "sample 1, transport" in report and "first xor" in report
            assert dumps and all(dump.name in report for dump in dumps)
            if mpi:
                assert "destination, owner rank 1" in report
                assert "Multinode node 0 -> Multinode node 1" in report
            return
        assert not dumps
        for item in observed:
            assert item["status"] == "Passed", item
            if "latency" in item["name"]:
                continue
            steps = STAGES
            if item["name"] == "device_local_read_sm":
                steps = STAGES[:2]
            if item["name"] == "device_local_write_sm":
                steps = STAGES[:3]
            entries = [line for line in item["phase_diagnostics"] if " checkpoint " in line]
            assert entries and len(entries) % len(steps) == 0
            for index, entry in enumerate(entries):
                assert "checkpoint " + steps[index % len(steps)] + " passed" in entry, entry


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True, type=Path)
    parser.add_argument("--mpi-binary", type=Path)
    args = parser.parse_args()
    invalid = subprocess.run([str(args.binary.resolve()), "--verifyStages", "-s"], stdout=subprocess.PIPE,
                             stderr=subprocess.PIPE, universal_newlines=True, timeout=15)
    assert invalid.returncode != 0 and "--verifyStages" in invalid.stdout + invalid.stderr
    check(args.binary, [*AGGREGATES, "host_to_device_bidirectional_memcpy_sm", "device_local_read_sm",
                        "device_local_write_sm", "host_device_latency_sm", "device_to_device_latency_sm"])
    for case in ("all_to_one_read_ce", "one_to_all_write_sm"):
        check(args.binary, [case], fault="0,1")
    if args.mpi_binary:
        check(args.mpi_binary, MULTI, mpi=True)
        for case in MULTI:
            check(args.mpi_binary, [case], fault="0,1", mpi=True)
    print("PASS: copy checkpoint order and post-copy fault diagnostics")


if __name__ == "__main__":
    main()
