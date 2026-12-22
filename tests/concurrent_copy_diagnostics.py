# SPDX-FileCopyrightText: Copyright (c) 2026 T-Head (Shanghai) Semiconductor Co., Ltd. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
# See LICENSE for license information.

"""Compare one aggregate group with an explicitly selected physical layout."""

import argparse
import json
import math
import os
from pathlib import Path
import re
import subprocess
import tempfile


def run(binary, directory, args, fault=None):
    env = os.environ.copy()
    env.pop("SAILBW_VERIFY", None)
    env["SAILBW_DUMP_PATH"] = str(directory)
    if fault:
        env["SAILBW_VERIFY"] = fault
    return subprocess.run([binary, *args], env=env, cwd=directory, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, universal_newlines=True, timeout=180)


def profile(binary, directory, layout, cards, route):
    prefix = {"single": "debug_single_ppu_", "two": "debug_two_ppu_", "real": ""}[layout]
    names = [prefix + route + "_" + access + "_" + engine
             for access in ("read", "write") for engine in ("ce", "sm")]
    # Measure only the group with physical PPU 0 at the center.
    scope = "--dstDevices" if route == "all_to_one" else "--srcDevices"
    args = ["-b", "8", "-i", "1", "--loopCount", "2", "-F", "json",
            "-v", "--verifyStages", scope, "0", "-t", *names]
    if prefix:
        args += ["--simulateCards", str(cards)]
    result = run(binary, directory, args)
    assert result.returncode == 0, (result.stdout, result.stderr)
    cases = json.loads(result.stdout)["sailbandwidth"]["testcases"]
    assert [case["name"] for case in cases] == names
    records = {}
    for case in cases:
        assert case["status"] == "Passed", case
        cells = {(i, j): float(value) for i, row in enumerate(case["bandwidth_matrix"])
                 for j, value in enumerate(row) if value != "N/A"}
        assert cells.keys() == {(0, 1 if layout == "two" else 0)}, cells
        assert all(math.isfinite(bw) and bw > 0 for bw in cells.values())
        trace = "".join(case["phase_diagnostics"])
        checkpoints = re.findall(r"checkpoint (.+?) passed, transports=(\d+)", trace)
        assert [k for k, _ in checkpoints] == ["preparation", "warmup", "destination reinitialization", "post-copy"]
        copies, = {int(v) for _, v in checkpoints}
        payload, = re.findall(r"Payload per iteration=(\d+) bytes, loops=2", trace)
        assert int(payload) == (cards - 1) * 8 * 1024**2, trace
        assert copies % (cards - 1) == 0 and copies >= cards - 1
        if not case["name"].endswith("_read_ce"):
            assert copies == cards - 1
        if prefix:
            assert f"lanes={cards-1}, splits per lane={copies//(cards-1)}," in case["bandwidth_description"]
            outward = (route == "all_to_one") == ("_read_" in case["name"])
            expected = "local" if layout == "single" else ("row -> column" if outward else "column -> row")
            assert case["matrix_layout"][0]["data_flow"] == expected
        records[case["name"][len(prefix):]] = {"copies": copies, "bytes": int(payload)}
    return records


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True, type=Path)
    parser.add_argument("--layout", required=True, choices=["single", "two", "real"])
    parser.add_argument("--cards", required=True, type=int, choices=[2, 4, 8])
    parser.add_argument("--reference", type=Path, help="JSON profile printed by the matching real run")
    args = parser.parse_args()
    binary = str(args.binary.resolve())
    with tempfile.TemporaryDirectory(prefix="copy-lanes-") as folder:
        directory = Path(folder)
        profiles = {}
        for route in ("all_to_one", "one_to_all"):
            profiles.update(profile(binary, directory, args.layout, args.cards, route))
        assert not list(directory.glob("sailbw_dump_*.txt"))
        if args.reference:
            assert json.loads(args.reference.read_text()) == profiles, "Logical payload or split count differs"
        if args.layout != "real":
            key = "debug_" + args.layout + "_ppu_all_to_one_write_sm"
            for invalid in (["--congestionStreams", "0"], ["--simulateCards", "3"],
                            ["--simulateCards", "4", "--congestionStreams", "3"]):
                bad = run(binary, directory, ["-t", key, *invalid])
                assert bad.returncode != 0
            result = run(binary, directory, ["-t", key, "--simulateCards", str(args.cards), "-b", "8",
                                            "-i", "1", "--loopCount", "2"],
                         "0,0" if args.layout == "single" else "1,0")
            assert result.returncode != 0 and "lane 0" in result.stdout + result.stderr
            dumps = list(directory.glob("sailbw_dump_*.txt"))
            assert len(dumps) == args.cards - 1
            for lane in range(args.cards - 1):
                assert any(f"[lane {lane}, split 0]" in dump.read_text() for dump in dumps)
        print(json.dumps(profiles, sort_keys=True))


if __name__ == "__main__":
    main()
