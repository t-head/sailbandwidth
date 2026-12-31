# SPDX-FileCopyrightText: Copyright (c) 2026 T-Head (Shanghai) Semiconductor Co., Ltd. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Offline nightly contract tests; no Sail SDK, MPI installation or PPUs needed."""

import io
import os
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile
import unittest
from unittest.mock import patch
import zipfile

import build_cache
import cases
import daily_handoff
import performance
import report
import run_cases
import smoke_ci


OP = "device_to_device_memcpy_read_ce"
LATENCY = "device_to_device_latency_sm"


def record(matrix=OP, cell="PPU0/PPU1", number="12.5", unit="+GB/s"):
    return f"&&&& PERF sailbandwidth/{matrix}/{cell} {number} {unit}"


def complete_perf_lines(operation, devices, nodes=1):
    yield f"Devices: {devices}"
    for name, row, col, unit in sorted(performance.expected_cells(operation, devices * nodes)):
        yield record(name, f"PPU{row}/PPU{col}", unit="-ns" if unit == "ns" else "+GB/s")
    yield performance.PASS


def build_fixture(root, script, link=False):
    root.mkdir()
    archive = root / "package.tar.gz"
    with tarfile.open(archive, "w:gz") as tar:
        for index, name in enumerate(sorted(build_cache.BINARIES)):
            data = script.encode()
            entry = tarfile.TarInfo(name)
            if link and index == 0:
                entry.type = tarfile.SYMTYPE
                entry.linkname = "/bin/sh"
                tar.addfile(entry)
            else:
                entry.size = len(data)
                tar.addfile(entry, io.BytesIO(data))
    expected = {"revision": "a" * 40, "package": "sailbandwidth_hggcrt13_ubuntu2404",
                "sdk": "2.2.1-184ee6", "sha256": build_cache.digest(archive)}
    identity = root / "expected.json"
    cases.write_json(identity, expected)
    cache = root / expected["sha256"]
    return archive, identity, expected, cache


class SelectionTests(unittest.TestCase):
    def test_exact_groups_and_case_identity(self):
        for dataset, expected in (("full", [37, 11, 46, 3, 10, 11]), ("smoke", [4, 3, 2, 1, 1, 1])):
            with self.subTest(dataset=dataset), tempfile.TemporaryDirectory() as temp:
                root = Path(temp) / "selection"
                manifest = cases.generate(cases.ROOT / "families.json", root, dataset)
                self.assertEqual([group["case_count"] for group in manifest["groups"]], expected)
                identities = set()
                longer_budgets = []
                for group in manifest["groups"]:
                    _, env, selected = cases.load_group(root / group["id"])
                    self.assertEqual(env["ALIPPU_RESET_CE_MASK"], "1")
                    self.assertEqual(group["rack_policy"], "same" if group["nodes"] == 2 else "")
                    for case in selected:
                        if case.timeout != 300:
                            longer_budgets.append((case.family, case.name, case.timeout))
                        self.assertNotIn((case.family, case.name), identities)
                        identities.add((case.family, case.name))
                self.assertEqual(len(identities), sum(expected))
                expected_budgets = {("810e-performance", "test_op_device_to_device_latency_sm_i_1", 1200)}
                if dataset == "full":
                    expected_budgets.add((*cases.VPIPE_CASE, 1200))
                    expected_budgets.add((
                        "m890p-mpi-functional",
                        "test_op_multinode_device_to_device_latency_sm_maxconcurrentpairs_0_p16", 1200))
                    expected_budgets.add(("m890p-mpi",
                                          "test_sailbandwidth_perf_device_to_device_latency_sm_ranks_16_nnodes2", 1200))
                    expected_budgets.update(("810e-performance", name, 1200) for name in (
                        "test_op_all_to_host_bidirectional_memcpy_ce_i_1",
                        "test_op_all_to_host_memcpy_ce_i_1",
                        "test_op_all_to_host_memcpy_sm_i_1",
                        "test_op_host_to_all_bidirectional_memcpy_ce_i_1",
                        "test_op_host_to_all_memcpy_ce_i_1",
                        "test_op_host_to_all_memcpy_sm_i_1",
                    ))
                self.assertCountEqual(longer_budgets, expected_budgets)

    def test_multinode_maxconcurrentpairs_function_cases(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp) / "selection"
            manifest = cases.generate(cases.ROOT / "families.json", root, "full")
            group = next(row for row in manifest["groups"] if row["nodes"] == 2 and row["cards_per_node"] == 8)
            _, _, selected = cases.load_group(root / group["id"])
            observed = {case.name: case.arguments for case in selected
                        if case.name.startswith("test_op_multinode_maxconcurrentpairs_")}
            expected = {f"test_op_multinode_maxconcurrentpairs_{limit}_v":
                        ["-p", "multinode", "--maxConcurrentPairs", limit, "-v"]
                        for limit in ("0", "1", "2", "4")}
            self.assertEqual(observed, expected)
            self.assertEqual(group["case_count"], 10)
        for limit in ("-1", "3", "8"):
            with self.subTest(limit=limit), self.assertRaises(ValueError):
                cases.make_case("m890p-mpi-functional", "invalid_pair_limit", 300,
                                ["-p", "multinode", "--maxConcurrentPairs", limit, "-v"])

    def test_shm_alignment_cases_and_np4_allocation(self):
        expected = set('''
            test_op_device_to_device_bidirectional_memcpy_write_ce_v_disablepc
            test_op_device_to_device_memcpy_write_ce_f_json
            test_op_device_to_device_memcpy_write_ce_f_perf
            test_op_device_to_device_memcpy_write_ce_f_text
            test_op_device_to_host_memcpy_sm_h
            test_op_host_to_device_memcpy_ce_h
            test_op_multinode_device_to_device_bidirectional_memcpy_write_ce_v_disablepc
            test_op_multinode_device_to_device_latency_sm_maxconcurrentpairs_0_p16
            test_op_multinode_device_to_device_memcpy_write_ce_v
            test_op_multinode_device_to_device_memcpy_write_ce_v_p0
            test_op_multinode_device_to_device_memcpy_write_ce_v_p8
            test_op_multinode_device_to_device_memcpy_write_ce_v_pneg1
            test_op_multinode_device_to_device_memcpy_write_ce_np4_f_json
            test_op_multinode_device_to_device_memcpy_write_ce_np4_f_perf
            test_op_multinode_device_to_device_memcpy_write_ce_np4_f_text
            test_op_device_local_copy_sm
            test_op_device_local_read_sm
            test_op_device_local_write_sm
            test_sailbandwidth_perf_device_to_device_latency_sm_ranks_16_nnodes2
        '''.split())
        catalog = cases.read_json(cases.ROOT / "families.json")
        observed = {name for family in catalog["families"] for name in family["cases"]}
        self.assertTrue(expected <= observed)
        np4 = next(family for family in catalog["families"] if family["id"] == "m890p-mpi-np4")
        self.assertEqual((np4["platform"], np4["nodes"], np4["cards_per_node"]), ("m890p-cx8", 2, 2))
        self.assertEqual(len(np4["cases"]), 3)
        for name, args in np4["cases"].items():
            self.assertEqual(args[:2], ["-t", "multinode_device_to_device_memcpy_write_ce"])
            self.assertEqual(args[2], "-F")

    def test_eic_execution_budget_does_not_reduce_source_timeout(self):
        for op in (LATENCY, "all_to_host_memcpy_ce"):
            with self.subTest(operation=op):
                case = cases.make_case("810e-performance", f"test_op_{op}_i_1", 1500, ["-t", op, "-i", "1"])
                self.assertIs(cases.execution_budget(case), case)

    def test_vpipe_execution_budget_preserves_larger_source_timeout_and_other_invocations(self):
        args = ["--enableVpipeIdReadOptimize"]
        for case in (cases.make_case(*cases.VPIPE_CASE, 1500, args),
                     cases.make_case(*cases.VPIPE_CASE, 300, ["-t", OP, *args]),
                     cases.make_case(cases.VPIPE_CASE[0], "another_default_invocation", 300, args)):
            with self.subTest(case=case):
                self.assertIs(cases.execution_budget(case), case)

    def test_reject_foreign_arguments_and_incorrect_mode(self):
        for args in (["-t", OP, "--skipVerification"], ["-t", "echo;shutdown"], ["-t"],
                     ["-t", OP, "-i", "0"], ["-t", OP, "-t", OP], ["-t", f"multinode_{OP}"]):
            with self.subTest(args=args), self.assertRaises(ValueError):
                cases.make_case("m890p-performance", "case", 300, args)

    def test_duplicate_json_keys_are_not_silently_dropped(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            path = root / "families.json"
            path.write_text('{"families": [], "families": []}', encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "Duplicate JSON key"):
                cases.generate(path, root / "output", "full")
            self.assertFalse((root / "output").exists())


class DailyHandoffTests(unittest.TestCase):
    def test_release_tarball_handoff_can_be_restored_and_consumed(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            archive, _, original, cache = build_fixture(root / "inputs", "benchmark")
            sdk_release = root / "release.yaml"
            sdk_release.write_text("version: v2.2.1+184ee6\n", encoding="ascii")
            mpi = root / "openmpi.version"
            mpi.write_text("4.1.6-7ubuntu2\n4.1.6-7ubuntu2\n", encoding="ascii")
            installer = "ppu_hggcrt3_ubuntu2404-2.2.1-184ee6.run"
            metadata = daily_handoff.create(archive, original["revision"], sdk_release, mpi, installer, "123", "2")
            stage = root / "stage"
            stage.mkdir()
            manifest = stage / daily_handoff.HANDOFF
            cases.write_json(manifest, metadata)
            build = daily_handoff.restore(archive, manifest, "123", "2", stage)
            self.assertEqual(build, daily_handoff.verify_staged(stage, "123", "2"))
            self.assertEqual(build["revision"], original["revision"])
            self.assertEqual(build["sdk"], "2.2.1-184ee6")
            self.assertEqual((stage / "openmpi.version").read_bytes(), mpi.read_bytes())
            self.assertEqual(build_cache.publish(archive, cache, build), "published")
            build_cache.extract(cache, root / "extracted", build)
            self.assertTrue(all((root / "extracted" / binary).is_file() for binary in build_cache.BINARIES))

            # Attempt 3 reruns some unrelated failed row, so only attempt 2
            # has a handoff for the successful Ubuntu/HGGCRT 13 row.
            for run, attempt in (("456", "2"), ("123", "1"), ("123", "3")):
                with self.subTest(run=run, attempt=attempt), self.assertRaisesRegex(ValueError, "producer run"):
                    daily_handoff.restore(archive, manifest, run, attempt, stage)
            cases.write_json(stage / build_cache.IDENTITY, dict(build, revision="b" * 40))
            with self.assertRaisesRegex(ValueError, "Staged build identity"):
                daily_handoff.verify_staged(stage, "123", "2")
            archive.write_bytes(b"wrong release tarball")
            with self.assertRaisesRegex(ValueError, "producer SHA-256"):
                daily_handoff.restore(archive, manifest, "123", "2", stage)

    def test_handoff_rejects_missing_sdk_hash_and_nonmatching_mpi_or_installer(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            archive, _, original, _ = build_fixture(root / "inputs", "benchmark")
            sdk_release = root / "release.yaml"
            mpi = root / "openmpi.version"
            mpi.write_text("4.1.6-7ubuntu2\n", encoding="ascii")
            installer = "ppu_hggcrt3_ubuntu2404-2.2.1-184ee6.run"
            for version, message in (("2.2.1", "version and build hash"), ("2.2.1-wrong", "selected release installer"),
                                     ("2.2.1-184ee6", "both build-time Open MPI")):
                with self.subTest(version=version), self.assertRaisesRegex(ValueError, message):
                    sdk_release.write_text(f"version: {version}\n", encoding="ascii")
                    daily_handoff.create(archive, original["revision"], sdk_release, mpi, installer, "123", "1")


class ParserTests(unittest.TestCase):
    def parse(self, lines, operation=OP, exit_code=0, vpipe=False, timed_out=False):
        return performance.interpret(lines, exit_code, operation, 8, vpipe, timed_out)

    def test_accept_zero_bandwidth_and_positive_latency(self):
        status, _, values = self.parse([record(number="0"), performance.PASS])
        self.assertEqual(status, "PASSED")
        self.assertEqual(values, [{"matrix": OP, "row": 0, "column": 1, "unit": "GB/s", "value": 0.0}])
        self.assertEqual(self.parse([record(LATENCY, number="2e1", unit="-ns"), performance.PASS], LATENCY)[0],
                         "PASSED")

    def test_multiple_matrices_with_shared_endpoints(self):
        lines = [record(f"{OP}{suffix}") for suffix in ("_read1", "_read2", "_total")]
        self.assertEqual(len(self.parse([*lines, performance.PASS])[2]), 3)

    def test_reject_invalid_numeric_unit_index_and_matrix(self):
        for line in (record(number="-1"), record(number="nan"), record(number="inf"), record(unit="-ns"),
                     record(cell="PPU0/PPU8"), record("wrong_case"), record(unit="GB/s")):
            with self.subTest(line=line):
                self.assertEqual(self.parse([line, performance.PASS])[0], "INVALID_OUTPUT")
        self.assertEqual(self.parse([record(LATENCY, number="0", unit="-ns"), performance.PASS], LATENCY)[0],
                         "INVALID_OUTPUT")

    def test_zero_exit_does_not_override_failure_or_waiver(self):
        self.assertEqual(self.parse([performance.FAIL])[0], "FAILED")
        self.assertEqual(self.parse([performance.PASS, "ERROR: rank failed"])[0], "FAILED")
        self.assertEqual(self.parse([f"Waived {OP}: unsupported device", performance.PASS])[0], "WAIVED")
        self.assertEqual(self.parse([performance.VPIPE_UNSUPPORTED, record(), performance.PASS], vpipe=True)[0],
                         "WAIVED")
        self.assertEqual(self.parse([performance.PASS])[0], "INVALID_OUTPUT")
        self.assertEqual(self.parse([record(), record(), performance.PASS])[0], "INVALID_OUTPUT")
        self.assertEqual(self.parse([record(), performance.PASS], exit_code=-9)[0], "FAILED")
        self.assertEqual(self.parse([record(), performance.PASS], timed_out=True)[0], "TIMED_OUT")

    def test_vpipe_default_case_passes_known_tma_skips_with_valid_metrics(self):
        case = cases.make_case(*cases.VPIPE_CASE, 1200, ["--enableVpipeIdReadOptimize"])
        group = {"platform": "m890p-cx8", "nodes": 1, "cards_per_node": 8}
        lines = [f"Waived {key}: TMA is not implemented on PPU" for key in sorted(performance.VPIPE_TMA_SKIP_TESTS)]
        complete = list(complete_perf_lines(None, 8))
        status, detail, metrics = performance.interpret_case([*lines, *complete], 0, case, group)
        self.assertEqual(status, "PASSED")
        self.assertEqual(detail.count("TMA is not implemented on PPU"), 6)
        self.assertEqual(len(metrics), 1184)
        for count in range(len(lines)):
            with self.subTest(skip_records=count):
                incomplete = performance.interpret_case([*lines[:count], *complete], 0, case, group)
                self.assertEqual(incomplete[:2], ("INVALID_OUTPUT", "Missing expected TMA capability skips"))
        dropped = [line for line in complete if "/device_local_read_sm/" not in line]
        self.assertEqual(len(dropped), len(complete) - 8)
        self.assertEqual(performance.interpret_case([*lines, *dropped], 0, case, group)[0], "INVALID_OUTPUT")

    def test_json_and_text_outputs_require_complete_real_matrices(self):
        operation = "multinode_device_to_device_memcpy_write_ce"
        group = {"platform": "m890p-cx8", "nodes": 2, "cards_per_node": 2}
        grid = '[["N/A", "12.5", "12.5", "12.5"], ["12.5", "N/A", "12.5", "12.5"], '
        grid += '["12.5", "12.5", "N/A", "12.5"], ["12.5", "12.5", "12.5", "N/A"]]'
        for output_format in ("json", "text"):
            case = cases.make_case("m890p-mpi-np4", f"fixture_{output_format}", 300,
                                   ["-t", operation, "-F", output_format])
            if output_format == "json":
                valid = ('{"sailbandwidth":{"testcases":[{"name":"' + operation +
                         '","status":"Passed","bandwidth_matrix":' + grid + '}]} }')
                missing = valid.replace('"12.5"', '"N/A"', 1)
            else:
                valid = (f"Running {operation}.\n0 N/A 12.5 12.5 12.5\n1 12.5 N/A 12.5 12.5\n"
                         "2 12.5 12.5 N/A 12.5\n3 12.5 12.5 12.5 N/A\n")
                missing = valid.replace("0 N/A 12.5", "0 N/A N/A")
            with self.subTest(output_format=output_format):
                status, _, metrics = performance.interpret_case(io.StringIO(valid), 0, case, group)
                self.assertEqual(status, "PASSED")
                self.assertEqual(len(metrics), 12)
                self.assertEqual(performance.interpret_case(io.StringIO(missing), 0, case, group)[0],
                                 "INVALID_OUTPUT")

    def test_mpi_requires_all_directed_pairs_and_runtime_inventory(self):
        op = "multinode_device_to_device_memcpy_write_ce"
        case = cases.make_case("m890p-mpi", "fixture", 300, ["-t", op])
        group = {"platform": "m890p-cx8", "nodes": 2, "cards_per_node": 8}
        pairs = [record(op, f"PPU{src}/PPU{dst}") for src in range(16) for dst in range(16) if src != dst]
        self.assertEqual(len(pairs), 240)
        for devices, cells, status in ((8, pairs, "PASSED"), (16, pairs, "PASSED"),
                                       (8, pairs[:-1], "INVALID_OUTPUT"),
                                       (8, pairs[:1], "INVALID_OUTPUT"), (2, pairs, "INVALID_OUTPUT")):
            with self.subTest(devices=devices, cells=len(cells)):
                self.assertEqual(performance.interpret_case([f"Devices: {devices}", *cells, performance.PASS],
                                                            0, case, group)[0], status)
        for platform, family, cards in (("m890p-cx8", "m890p-performance", 8), ("810e-eic", "810e-performance", 16)):
            local = cases.make_case(family, "local", 300, ["-t", OP])
            allocation = {"platform": platform, "nodes": 1, "cards_per_node": cards}
            output = list(complete_perf_lines(OP, cards))
            self.assertEqual(performance.interpret_case(output, 0, local, allocation)[0], "PASSED")
            output[0] = "Devices: 2"
            self.assertEqual(performance.interpret_case(output, 0, local, allocation)[0], "INVALID_OUTPUT")

    def test_pair_sampling_validates_the_selected_directed_pairs(self):
        operation = "multinode_device_to_device_memcpy_write_ce"
        group = {"platform": "m890p-cx8", "nodes": 2, "cards_per_node": 8}
        pairs = [(src, dst) for src in range(16) for dst in range(16) if src != dst]

        def run(limit, selected, op=operation):
            case = cases.make_case("m890p-mpi-functional", "sampled", 300,
                                   ["-t", op, "-P", str(limit)])
            unit = "-ns" if "latency" in op else "+GB/s"
            lines = [record(op, f"PPU{src}/PPU{dst}", unit=unit) for src, dst in selected]
            return performance.interpret_case(["Devices: 8", *lines, performance.PASS], 0, case, group)

        self.assertEqual(run(0, []), ("PASSED", "", []))
        self.assertEqual(run(0, pairs[:1])[0], "INVALID_OUTPUT")
        status, _, metrics = run(8, pairs[:8])
        self.assertEqual((status, len(metrics)), ("PASSED", 8))
        for selected in (pairs[:7], pairs[:9], [(0, 0), *pairs[:7]]):
            with self.subTest(selected=selected):
                self.assertEqual(run(8, selected)[0], "INVALID_OUTPUT")
        latency = run(16, pairs[:16], "multinode_device_to_device_latency_sm")
        self.assertEqual((latency[0], len(latency[2])), ("PASSED", 16))

    def test_np4_perf_accepts_extra_visible_devices_but_keeps_four_ranks(self):
        operation = "multinode_device_to_device_memcpy_write_ce"
        case = cases.make_case("m890p-mpi-np4", "np4", 300, ["-t", operation])
        group = {"platform": "m890p-cx8", "nodes": 2, "cards_per_node": 2}
        lines = list(complete_perf_lines(operation, 2, nodes=2))
        lines[0] = "Devices: 8"
        status, _, metrics = performance.interpret_case(lines, 0, case, group)
        self.assertEqual((status, len(metrics)), ("PASSED", 12))

    def test_nonzero_exit_preserves_original_case_and_mpi_rank_diagnostics(self):
        for family, nodes, lines in (
            ("m890p-performance", 1, ["ERROR: failing expression hggcMalloc(&buffer, size)"]),
            ("m890p-mpi", 2, ["ERROR: Runtime sanity check failed", "worker-1, rank = 9: hggcMalloc returned an error"]),
            ("m890p-mpi", 2, ["[worker-1] mpirun detected rank 9 exited unexpectedly"]),
        ):
            with self.subTest(family=family, lines=lines):
                op = OP if nodes == 1 else "multinode_" + OP
                case = cases.make_case(family, "fixture", 300, ["-t", op])
                group = {"platform": "m890p-cx8", "nodes": nodes, "cards_per_node": 8}
                with tempfile.TemporaryDirectory() as tmp:
                    root = Path(tmp)
                    (root / "raw.log").write_text("\n".join(lines) + "\n", encoding="utf-8")
                    cases.write_json(root / "result.json", {"family": family, "name": case.name, "status": "FAILED",
                                     "returncode": 7, "build": {}, "detail": "old detail", "duration_seconds": 0,
                                     "metric_count": 0})
                    status, detail, _, metrics = report.verify_case(root, case, group, {})
                self.assertEqual((status, metrics), ("FAILED", []))
                self.assertIn("exited with status 7", detail)
                for line in lines:
                    self.assertIn(line, detail)

    def test_only_reviewed_vpipe_case_and_skip_reasons_can_pass(self):
        case = cases.make_case(*cases.VPIPE_CASE, 1200, ["--enableVpipeIdReadOptimize"])
        group = {"platform": "m890p-cx8", "nodes": 1, "cards_per_node": 8}
        tma = "device_to_device_memcpy_read_tma"
        waived = f"Waived {tma}: TMA is not implemented on PPU"
        for lines, exit_code, expected in (
            ([waived, performance.PASS], 0, "INVALID_OUTPUT"),
            ([waived, waived, record(), performance.PASS], 0, "INVALID_OUTPUT"),
            ([waived, record(f"{tma}_total"), performance.PASS], 0, "INVALID_OUTPUT"),
            ([waived, record(), "Waived another_tma: TMA is not implemented on PPU", performance.PASS], 0, "WAIVED"),
            ([f"Waived {tma}: device initialization failed", record(), performance.PASS], 0, "WAIVED"),
            ([waived, record(), performance.VPIPE_UNSUPPORTED, performance.PASS], 0, "WAIVED"),
            ([waived, record(), performance.FAIL, performance.PASS], 0, "FAILED"),
            ([waived, record(), performance.PASS], 1, "FAILED"),
        ):
            with self.subTest(lines=lines, exit_code=exit_code):
                self.assertEqual(performance.interpret_case(lines, exit_code, case, group)[0], expected)
        lines = [waived, record(), performance.PASS]
        for other, allocation in (
            (cases.make_case(case.family, "another_case", case.timeout, case.arguments), group),
            (case, dict(group, platform="810e-eic", cards_per_node=16)),
        ):
            with self.subTest(case=other, allocation=allocation):
                self.assertEqual(performance.interpret_case(lines, 0, other, allocation)[0], "WAIVED")
        explicit = cases.make_case("m890p-performance", "explicit_tma", 300, ["-t", tma])
        self.assertEqual(performance.interpret_case([waived, performance.PASS], 0, explicit, group)[0], "WAIVED")


class BuildTests(unittest.TestCase):
    def test_hash_invalid_content_can_be_republished_and_extract_both_modes(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            archive, _, expected, cache = build_fixture(root / "inputs", "benchmark")
            self.assertEqual(build_cache.seal(archive, expected["revision"], expected["package"], expected["sdk"]),
                             expected)
            self.assertEqual(build_cache.publish(archive, cache, expected), "published")
            self.assertEqual(build_cache.publish(archive, cache, expected), "hit")
            (cache / build_cache.ARCHIVE).write_bytes(b"corrupt")
            with self.assertRaisesRegex(ValueError, "digest mismatch"):
                build_cache.validate(cache, expected)
            self.assertEqual(build_cache.publish(archive, cache, expected), "published")
            build_cache.extract(cache, root / "unpack", expected)
            for binary in build_cache.BINARIES:
                path = root / "unpack" / binary
                self.assertEqual(path.read_text(encoding="utf-8"), "benchmark")
                self.assertTrue(os.access(path, os.X_OK))

    def test_reclaim_removes_only_current_or_expired_daily_caches(self):
        with tempfile.TemporaryDirectory() as temp:
            base = Path(temp).resolve()
            names = ("100-1", "101-2", "102-1",
                     "sailbandwidth-smoke-103-1", "other-daily-104-1", "105-1")
            current, expired, fresh, experiment, unrelated, cache_link = [base / name for name in names]
            other_repository = base / "200-1"
            now = 2_000_000_000
            for run in (current, expired, fresh, experiment, unrelated, cache_link, other_repository):
                (run / "reports").mkdir(parents=True)
                (run / "reports/summary.json").write_text("keep")
                if run != cache_link:
                    (run / "cache").mkdir()
                    (run / "cache/build.tar.gz").write_text("temporary")
                    stamp = now if run == fresh else now - build_cache.CACHE_RETENTION_SECONDS - 1
                    os.utime(run / "cache", (stamp, stamp))
                if run in (current, expired, fresh, cache_link):
                    (run / build_cache.OWNER_FILE).write_text(build_cache.OWNER)
            (cache_link / "cache").symlink_to(experiment / "cache", target_is_directory=True)
            (base / "106-1").symlink_to(experiment, target_is_directory=True)
            build_cache.reclaim_run_cache(current, stale=True, now=now)
            self.assertFalse((expired / "cache").exists())
            for run in (current, fresh, experiment, unrelated, cache_link, other_repository):
                self.assertTrue((run / "cache/build.tar.gz").is_file())
            build_cache.reclaim_run_cache(current)
            build_cache.reclaim_run_cache(current)  # Idempotent on missing cache.
            self.assertFalse((current / "cache").exists())
            for run in (base / name for name in names):
                self.assertEqual((run / "reports/summary.json").read_text(), "keep")
            self.assertEqual((other_repository / "reports/summary.json").read_text(), "keep")
            with self.assertRaises(ValueError):
                build_cache.reclaim_run_cache(unrelated)
            with self.assertRaises(ValueError):
                build_cache.reclaim_run_cache(base / "106-1")

    def test_linked_binary_is_rejected(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            archive, _, expected, cache = build_fixture(root / "inputs", "benchmark", link=True)
            build_cache.publish(archive, cache, expected)
            with self.assertRaisesRegex(ValueError, "Invalid benchmark package member"):
                build_cache.extract(cache, root / "unpack", expected)
            self.assertFalse((root / "unpack").exists())

    def test_publication_lock_serializes_processes(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            archive, manifest, expected, cache = build_fixture(root / "inputs", "benchmark")
            argv = [sys.executable, "-S", "-B", str(cases.ROOT / "build_cache.py"), "publish",
                    "--archive", str(archive), "--identity", str(manifest), "--cache", str(cache)]
            with subprocess.Popen(argv, stdout=subprocess.PIPE, text=True) as first, \
                    subprocess.Popen(argv, stdout=subprocess.PIPE, text=True) as second:
                outputs = [process.communicate(timeout=10)[0].strip() for process in (first, second)]
                self.assertEqual((first.returncode, second.returncode), (0, 0))
                self.assertCountEqual(outputs, ["published", "hit"])
            build_cache.validate(cache, expected)

    def test_permission_error_is_not_an_invalid_cache_to_replace(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            archive, _, expected, cache = build_fixture(root / "inputs", "benchmark")
            with patch.object(build_cache, "validate", side_effect=PermissionError("unreadable")):
                with self.assertRaises(PermissionError):
                    build_cache.publish(archive, cache, expected)
            self.assertFalse(cache.exists())


class ExecutionTests(unittest.TestCase):
    def test_launcher_uses_allocated_hostfile_and_environment(self):
        with tempfile.TemporaryDirectory() as temp:
            hostfile = Path(temp) / "hosts"
            hostfile.write_text("worker-0 slots=8\nworker-1 slots=8\n", encoding="utf-8")
            env = {"PATH": "/usr/bin", "ALIPPU_RESET_CE_MASK": "1"}
            group = {"nodes": 2, "cards_per_node": 8}
            command = run_cases.mpi_launch(group, hostfile, "eth0", env)
            self.assertEqual(command[:8], ["mpirun", "--allow-run-as-root", "-np", "16", "-npernode", "8",
                                          "--hostfile", str(hostfile.resolve())])
            self.assertEqual(env["OMPI_MCA_plm_rsh_agent"], "cluster-ssh")
            self.assertEqual(env["HWLOC_COMPONENTS"], "-gl")
            self.assertEqual(env["OMPI_MCA_orte_launch_agent"], "env HWLOC_COMPONENTS=-gl orted")
            self.assertEqual(env["OMPI_MCA_btl_tcp_if_include"], "eth0")
            hostfile.write_text("worker-0 slots=8\nworker-0 slots=8\n", encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "unique"):
                run_cases.mpi_launch(group, hostfile, "eth0", env)

    def test_single_node_leaves_mpi_environment_unchanged(self):
        env = {"PATH": "/usr/bin"}
        group = {"nodes": 1, "cards_per_node": 8}
        self.assertEqual(run_cases.mpi_launch(group, None, None, env), [])
        self.assertEqual(env, {"PATH": "/usr/bin"})

    def test_real_subprocess_timeout(self):
        case = cases.make_case("m890p-performance", "timeout", 1, ["-t", OP])
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp) / "case"
            result = run_cases.execute_case(case, {"nodes": 1, "cards_per_node": 8}, os.environ.copy(),
                                            [sys.executable, "-c", "import time; time.sleep(30)"], root, {})
            self.assertEqual(result["status"], "TIMED_OUT")
            self.assertTrue((root / "result.json").is_file())

    def test_null_json_entries_are_case_local_during_execution_and_reconciliation(self):
        operation = "multinode_device_to_device_memcpy_write_ce"
        case = cases.make_case("m890p-mpi-np4", "malformed_json", 300,
                               ["-t", operation, "-F", "json"])
        group = {"platform": "m890p-cx8", "nodes": 2, "cards_per_node": 2}
        build = {"revision": "fixture"}
        payloads = {
            "root": {"sailbandwidth": None},
            "testcase": {"sailbandwidth": {"testcases": [None]}},
            "layout": {"sailbandwidth": {"testcases": [{
                "name": operation, "status": "Passed", "matrix_layout": [None], "bandwidth_matrix": [],
            }]}},
        }
        for kind, payload in payloads.items():
            with self.subTest(kind=kind), tempfile.TemporaryDirectory() as temp:
                output = Path(temp) / "result"
                command = [sys.executable, "-c", f"import json; print(json.dumps({payload!r}))"]
                result = run_cases.execute_case(case, group, os.environ.copy(), command, output, build)
                self.assertEqual(result["status"], "INVALID_OUTPUT")
                self.assertIn("Malformed JSON testcase output", result["detail"])
                status, detail, _, metrics = report.verify_case(output, case, group, build)
                self.assertEqual((status, metrics), ("INVALID_OUTPUT", []))
                self.assertIn("Malformed JSON testcase output", detail)

    def test_single_node_stops_when_process_wait_cannot_confirm_cleanup(self):
        first, later = [cases.make_case("m890p-performance", name, 300, ["-t", OP])
                        for name in ("first", "later")]
        group = {"platform": "m890p-cx8", "nodes": 1, "cards_per_node": 8}
        with tempfile.TemporaryDirectory() as tmp, patch.object(run_cases.os, "killpg") as killpg, \
                patch.object(run_cases.subprocess, "Popen") as launch:
            output = Path(tmp) / "results"
            process = launch.return_value
            process.pid = 12345
            process.wait.side_effect = subprocess.TimeoutExpired("benchmark", 5)
            run_cases.run_group(group, [first, later], {}, [], Path("binary"), output, {})
            self.assertEqual(process.wait.call_count, 3)
            self.assertEqual(killpg.call_count, 2)
            self.assertEqual(launch.call_count, 1)
            self.assertEqual(cases.read_json(output / first.family / first.name / "result.json")["status"],
                             "EXECUTION_ERROR")
            result = cases.read_json(output / later.family / later.name / "result.json")
            self.assertEqual(result["status"], "NOT_RUN")
            self.assertIn("Process cleanup", result["detail"])

    def test_mpi_stops_only_its_own_group_after_unclean_launcher_exit(self):
        first, later = [cases.make_case("m890p-mpi", name, 300, ["-t", "multinode_" + OP])
                        for name in ("first", "later")]
        group = {"platform": "m890p-cx8", "nodes": 2, "cards_per_node": 8}
        for status, returncode in (("FAILED", 1), ("TIMED_OUT", None), ("EXECUTION_ERROR", None)):
            with self.subTest(status=status), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                with patch.object(run_cases, "execute_case", side_effect=[
                        {"status": status, "returncode": returncode}, {"status": "PASSED", "returncode": 0},
                        {"status": "PASSED", "returncode": 0}]) as launch:
                    run_cases.run_group(group, [first, later], {}, ["mpirun"], Path("binary"), root / "bad", {})
                    launch.assert_called_once()
                    evidence = root / "bad" / later.family / later.name / "result.json"
                    self.assertEqual(cases.read_json(evidence)["status"], "NOT_RUN")
                    run_cases.run_group(group, [first, later], {}, ["mpirun"], Path("binary"), root / "fresh", {})
                    self.assertEqual(launch.call_count, 3)
                    self.assertFalse((root / "fresh" / later.family / later.name / "result.json").exists())

    def test_real_subprocess_full_generation_execution_and_excel(self):
        self.check_execution_and_excel("full", {"810e-eic": {"PASSED": 37}, "m890p-cx8": {"PASSED": 81}})

    def test_real_subprocess_smoke_generation_execution_and_excel(self):
        self.check_execution_and_excel("smoke", {"810e-eic": {"PASSED": 4}, "m890p-cx8": {"PASSED": 8}})

    def check_execution_and_excel(self, dataset, expected_counts):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            manifest = cases.generate(cases.ROOT / "families.json", root / "selection", dataset)
            command = f'''#!{sys.executable}
import json, os, sys
sys.path.insert(0, {str(cases.ROOT)!r})
from performance import VPIPE_TMA_SKIP_TESTS, expected_cells
args = sys.argv[1:]
name = args[args.index('-t') + 1] if '-t' in args else None
if name is None and '-p' in args:
    assert args[:-2] in (['-p', 'multinode', '--maxConcurrentPairs', limit, '-v']
                         for limit in ('0', '1', '2', '4'))
    name = 'multinode_device_to_device_memcpy_write_ce'
elif name is None:
    assert args == ['--enableVpipeIdReadOptimize', '-F', 'perf']
    for test in sorted(VPIPE_TMA_SKIP_TESTS):
        print(f'Waived {{test}}: TMA is not implemented on PPU')
cards = int(os.environ['FIXTURE_CARDS'])
ranks = cards * int(os.environ['FIXTURE_NODES'])
cells = sorted(expected_cells(name, ranks))
if '-P' in args:
    limit = int(args[args.index('-P') + 1])
    cells = [] if limit == 0 else cells[:limit] if limit > 0 else cells
output_format = args[args.index('-F') + 1] if '-F' in args else 'perf'
if output_format in ('json', 'text'):
    assert '_bidirectional_' not in name
    grid = [['N/A' for _ in range(ranks)] for _ in range(ranks)]
    for matrix, row, col, unit in cells:
        grid[row][col] = '12.5'
    if output_format == 'json':
        print(json.dumps({{'sailbandwidth': {{'testcases': [{{'name': name, 'status': 'Passed',
                          'bandwidth_matrix': grid}}]}}}}))
    else:
        print(f'Running {{name}}.')
        for row, values in enumerate(grid):
            print(row, *values)
    sys.exit(0)
assert args[-2:] == ['-F', 'perf']
print(f'Devices: {{cards}}')
for matrix, row, col, unit in cells:
    tag = '-ns' if unit == 'ns' else '+GB/s'
    print(f'&&&& PERF sailbandwidth/{{matrix}}/PPU{{row}}/PPU{{col}} 12.5 {{tag}}')
print('&&&& sailbandwidth test PASSED')
'''
            archive, identity, expected, cache = build_fixture(root / "inputs", command)
            build_cache.publish(archive, cache, expected)
            # A local launcher fixture exercises the argument and result wiring,
            # but cannot validate MPI, device support or remote cleanup.
            launcher = root / "mpirun"
            launcher.write_text(f'''#!{sys.executable}
import os, sys
args = sys.argv[1:]
cards = int(os.environ['FIXTURE_CARDS'])
ranks = cards * int(os.environ['FIXTURE_NODES'])
assert args[:6] == ['--allow-run-as-root', '-np', str(ranks), '-npernode', str(cards), '--hostfile']
idx = next(i for i, arg in enumerate(args) if arg.endswith('/multi_process/sailbandwidth'))
os.execv(args[idx], args[idx:])
''', encoding="utf-8")
            launcher.chmod(0o755)
            hostfile = root / "hosts"
            hostfile.write_text("worker-0 slots=8\nworker-1 slots=8\n", encoding="utf-8")
            for group in manifest["groups"]:
                mpi = group["nodes"] > 1
                with patch.dict(os.environ, {"PATH": str(root) + os.pathsep + os.environ["PATH"],
                                             "FIXTURE_CARDS": str(group["cards_per_node"]),
                                             "FIXTURE_NODES": str(group["nodes"])}):
                    run_cases.run(root / "selection" / group["id"], cache, identity,
                                  root / "results" / group["id"], root, hostfile if mpi else None,
                                  "eth0" if mpi else None)
            counts = report.report(root / "selection", root / "results", expected, root / "csv")
            self.assertEqual(counts["platforms"], expected_counts)
            self.assertEqual(smoke_ci.public_summary(counts, dataset=dataset)["platforms"], expected_counts)
            if dataset == "full":
                row, = (root / "results").glob(f"*/{'/'.join(cases.VPIPE_CASE)}/result.json")
                self.assertEqual(cases.read_json(row)["status"], "PASSED")
                self.assertIn("Expected TMA capability skips", cases.read_json(row)["detail"])
                csv_report = root / "csv" / "m890p-cx8-cases.csv"
                self.assertIn("Expected TMA capability skips", csv_report.read_text(encoding="utf-8"))
            # Exercise optional Excel output when the reporting dependency is available.
            try:
                import xlsxwriter  # noqa: F401
            except ImportError:
                pass
            else:
                report.report(root / "selection", root / "results", expected, root / "excel", excel=True)
                for platform in counts["platforms"]:
                    with zipfile.ZipFile(root / "excel" / f"{platform}.xlsx") as book:
                        self.assertIn("xl/worksheets/sheet2.xml", book.namelist())
                        self.assertIn(b"12.5", book.read("xl/worksheets/sheet2.xml"))
            result_path = next((root / "results" / manifest["groups"][0]["id"]).glob("*/*/result.json"))
            original = cases.read_json(result_path)
            cases.write_json(result_path, dict(original, duration_seconds=10**400))
            overflow = report.report(root / "selection", root / "results", expected, root / "oversized-duration")
            self.assertEqual(overflow["platforms"]["810e-eic"].get("INVALID_RESULT"), 1)
            self.assertEqual(overflow["platforms"]["m890p-cx8"], expected_counts["m890p-cx8"])
            cases.write_json(result_path, original)
            log = next((root / "results" / manifest["groups"][0]["id"]).glob("*/*/raw.log"))
            log.write_text(performance.PASS + "\n", encoding="utf-8")
            unexpected = root / "results" / "unknown" / "family" / "case" / "result.json"
            unexpected.parent.mkdir(parents=True)
            cases.write_json(unexpected, {})
            rejected = report.report(root / "selection", root / "results", expected, root / "rejected")
            self.assertEqual(len(rejected["unexpected_results"]), 1)
            self.assertEqual(sum(row.get("INVALID_RESULT", 0) for row in rejected["platforms"].values()), 1)
            # An unreadable Case log and a separate unreadable group identity must
            # leave results from the other allocations intact in the reports.
            log.unlink()
            log.mkdir()
            broken_group = manifest["groups"][-1]
            identity_file = root / "results" / broken_group["id"] / "group.json"
            identity_file.unlink()
            identity_file.mkdir()
            reconciled = report.report(root / "selection", root / "results", expected, root / "partly-unreadable")
            self.assertEqual(sum(row.get("INVALID_RESULT", 0) for row in reconciled["platforms"].values()),
                             broken_group["case_count"] + 1)
            self.assertGreater(sum(row.get("PASSED", 0) for row in reconciled["platforms"].values()), 0)
            self.assertTrue((root / "partly-unreadable/810e-eic-cases.csv").is_file())
            self.assertTrue((root / "partly-unreadable/m890p-cx8-cases.csv").is_file())
            self.assertFalse(list(root.glob("sailbandwidth-*")))

    def test_missing_groups_are_reported_not_accepted(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            cases.generate(cases.ROOT / "families.json", root / "selection", "smoke")
            result = report.report(root / "selection", root / "results", {}, root / "reports")
        self.assertEqual(result["platforms"], {"810e-eic": {"MISSING": 4}, "m890p-cx8": {"MISSING": 8}})


if __name__ == "__main__":
    unittest.main()
