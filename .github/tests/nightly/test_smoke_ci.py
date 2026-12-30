# SPDX-FileCopyrightText: Copyright (c) 2026 T-Head (Shanghai) Semiconductor Co., Ltd. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Offline checks for nightly workflow integration."""

import ctypes
import os
from pathlib import Path
import subprocess
import tempfile
from textwrap import dedent
import unittest
from unittest.mock import patch

import cases
import smoke_ci


class SmokeCI(unittest.TestCase):
    def test_manual_fulltest_requires_a_bound_successful_producer(self):
        workflows = cases.ROOT.parents[2] / ".github/workflows"
        daily = (workflows / "sailbandwidth-daily-test.yml").read_text()
        build = (workflows / "build-artifactory-ppu.yml").read_text()
        for name in ("producer_run_id", "producer_run_attempt", "producer_head_sha"):
            self.assertIn(f"      {name}:\n", daily)
            self.assertIn(f"inputs.{name}", daily)
        self.assertIn("github.event_name == 'workflow_dispatch'", daily)
        self.assertIn("ref: ${{ env.PRODUCER_HEAD }}", daily)
        self.assertIn('producer.get("head_sha") != os.environ["PRODUCER_HEAD"]', daily)
        self.assertIn('producer.get("path") != ".github/workflows/build-artifactory-ppu.yml"', daily)
        self.assertIn('producer.get("conclusion") != "success"', daily)
        self.assertIn('producer["run_attempt"] < int(os.environ["PRODUCER_ATTEMPT"])', daily)
        self.assertIn("github.event_name == 'schedule' || github.event_name == 'workflow_dispatch'", build)

    def test_daily_concurrency_serializes_manual_and_scheduled_fulltests(self):
        workflow = (cases.ROOT.parents[2] / ".github/workflows/sailbandwidth-daily-test.yml").read_text()
        settings = workflow.split("\nconcurrency:\n", 1)[1].split("\nenv:\n", 1)[0]
        # Manual runs share the successful scheduled Run's key. Other producer
        # completions keep separate keys because their jobs are filtered out.
        key = ("sailbandwidth-daily-test-${{ github.repository }}-${{ github.event_name == 'workflow_dispatch' "
               "&& 'schedule-success' || format('{0}-{1}', github.event.workflow_run.event, "
               "github.event.workflow_run.conclusion) }}-workflow_run")
        self.assertIn(key, settings)
        self.assertIn("  queue: max\n", settings)
        self.assertNotIn("cancel-in-progress: true", settings)
        self.assertNotIn("workflow_run.id", settings)
        self.assertIn("github.event.workflow_run.event", settings)
        self.assertIn("github.event.workflow_run.conclusion", settings)
        # Documented GitHub behavior: queue:max retains up to 100 pending runs.
        # With one active run and two more producer completions, both must queue.

    def test_daily_nas_settings_use_masked_secrets_instead_of_variables(self):
        workflow = (cases.ROOT.parents[2] / ".github/workflows/sailbandwidth-daily-test.yml").read_text()
        self.assertNotIn("vars.SAILBANDWIDTH_NAS_", workflow)
        self.assertNotIn("SMOKE_NAS_PREFIX", workflow)
        for setting in ("CONTROLLER_MOUNT", "WORKER_MOUNT"):
            self.assertIn(f"secrets.SAILBANDWIDTH_NAS_{setting} }}" + "}", workflow)
        self.assertNotIn("SAILBANDWIDTH_NAS_SUBDIR", workflow)
        self.assertEqual(workflow.count("SMOKE_NAS_SUBDIR: github/comm"), 3)

    def test_nas_run_directory_is_created_and_mounted_on_worker(self):
        run = '${{ github.run_id }}-${{ github.run_attempt }}'
        runner = '- /wl_nas/github/comm:/wl_nas/github/comm:rw'
        worker = f'/wl_nas/github/comm/{run}:/mnt/wl_nas/github/comm/{run}:rw'
        for name in ('pr-test-ppu.yml', 'sailbandwidth-daily-test.yml'):
            workflow = (cases.ROOT.parents[2] / '.github/workflows' / name).read_text()
            self.assertNotIn(runner, workflow)
            self.assertEqual(workflow.count(worker), workflow.count('uses: t-head/ci-infra/cluster-run@main'))
            self.assertEqual(workflow.count('name: Initialize the run-owned NAS directory'), workflow.count('uses: t-head/ci-infra/cluster-run@main'))

    def test_daily_missing_mount_diagnostic_names_only_mount_secrets(self):
        workflow = (cases.ROOT.parents[2] / ".github/workflows/sailbandwidth-daily-test.yml").read_text()
        stage = workflow.split("\n  stage:\n", 1)[1].split("\n  execute:\n", 1)[0]
        verify = stage.split("      - id: stage\n", 1)[1]
        command = dedent(verify.split("        run: |\n", 1)[1].split("          archive=", 1)[0])
        validation = ': "${WORKER_NAS_MOUNT:?}" "${SMOKE_NAS_MOUNT:?}" "${SMOKE_NAS_SUBDIR:?}"'
        self.assertIn(validation, command)
        # Inject the mount-validation failure and verify the public EXIT diagnostic.
        command = command.replace(validation, "false")
        with tempfile.TemporaryDirectory() as temp:
            env = {"PATH": os.environ["PATH"], "RUNNER_TEMP": temp, "WORKER_NAS_MOUNT": "",
                   "SMOKE_NAS_MOUNT": "", "SMOKE_NAS_SUBDIR": "github/comm"}
            missing = subprocess.run(["bash", "-c", command], env=env, text=True, capture_output=True)
        self.assertNotEqual(missing.returncode, 0)
        self.assertEqual(missing.stdout, "")
        self.assertIn("::error::Daily stage failed during NAS configuration "
                      "(set SAILBANDWIDTH_NAS_CONTROLLER_MOUNT and SAILBANDWIDTH_NAS_WORKER_MOUNT "
                      "Actions secrets)", missing.stderr)
        self.assertNotIn("three SAILBANDWIDTH_NAS", missing.stderr)

    def test_daily_marks_run_ownership_before_reclaiming_shared_numeric_roots(self):
        workflow = (cases.ROOT.parents[2] / ".github/workflows/sailbandwidth-daily-test.yml").read_text()
        marker = '''          printf '%s\\n' 'sailbandwidth' > "$root/run-owner"'''
        reclaim = "build_cache.py reclaim --run-root \"$root\" --stale"
        self.assertIn(marker, workflow)
        self.assertLess(workflow.index(marker), workflow.index(reclaim))

    def test_cluster_run_masks_controller_mount_without_exporting_it_to_workers(self):
        workflow = (cases.ROOT.parents[2] / ".github/workflows/sailbandwidth-daily-test.yml").read_text()
        execute = workflow.split("\n  execute:\n", 1)[1].split("\n  report:\n", 1)[0]
        marker = "      - name: Mask the controller NAS mount before cluster-run\n"
        before, mask = execute.split(marker, 1)
        mask, cluster_run = mask.split("      - name: Allocate PPUs and run the group\n", 1)
        self.assertNotIn("CONTROLLER_NAS_MOUNT", before + cluster_run)
        self.assertIn("CONTROLLER_NAS_MOUNT: ${{ secrets.SAILBANDWIDTH_NAS_CONTROLLER_MOUNT }}", mask)
        command = dedent(mask.split("        run: |\n", 1)[1])
        env = dict(os.environ, CONTROLLER_NAS_MOUNT="/masked-fixture%mount\r\n")
        result = subprocess.run(["bash", "-c", command], env=env, text=True, capture_output=True, check=True)
        self.assertEqual(result.stdout, "::add-mask::/masked-fixture%25mount%0D%0A\n")
        self.assertEqual(result.stderr, "")
        env["CONTROLLER_NAS_MOUNT"] = ""
        missing = subprocess.run(["bash", "-c", command], env=env, text=True, capture_output=True)
        self.assertNotEqual(missing.returncode, 0)
        self.assertEqual(missing.stdout, "")

    def test_runtime_probe_queries_driver_visible_device_count(self):
        class Driver:
            @staticmethod
            def hgInit(flags):
                return flags

            @staticmethod
            def hgDeviceGetCount(output):
                ctypes.cast(output, ctypes.POINTER(ctypes.c_int)).contents.value = 8
                return 0

        with patch.object(smoke_ci.ctypes, "CDLL", return_value=Driver()) as load:
            self.assertEqual(smoke_ci.runtime_device_count(), 8)
            load.assert_called_once_with("libhg_wrapper.so")

    def test_only_generated_smoke_allocations_are_admitted(self):
        with tempfile.TemporaryDirectory() as tmp:
            output = Path(tmp) / "selection"
            cases.generate(cases.ROOT / "families.json", output, "smoke")
            rows = smoke_ci.smoke_matrix(output)["include"]
            self.assertEqual(len(rows), 6)
            self.assertEqual(sum(row["case_count"] for row in rows), 12)
            self.assertTrue(all((row["cluster_timeout_minutes"], row["job_timeout_minutes"]) == (90, 115)
                                for row in rows))
            manifest = cases.load_manifest(output)
            mpi_group = next(group for group in manifest["groups"] if group["nodes"] == 2)
            mpi_group["rack_policy"] = "spread"
            cases.write_json(output / "groups.json", manifest)
            with self.assertRaisesRegex(ValueError, "rack policy"):
                smoke_ci.smoke_matrix(output)
            manifest["dataset"] = "full"
            cases.write_json(output / "groups.json", manifest)
            with self.assertRaisesRegex(ValueError, "full dataset"):
                smoke_ci.smoke_matrix(output)

    def test_full_requires_exact_coverage_and_budgets_with_dedicated_function_and_performance_groups(self):
        with tempfile.TemporaryDirectory() as tmp:
            output = Path(tmp) / "selection"
            cases.generate(cases.ROOT / "families.json", output, "full")
            with self.assertRaisesRegex(ValueError, "full dataset"):
                smoke_ci.smoke_matrix(output)
            rows = smoke_ci.selection_matrix(output, "full")["include"]
            self.assertEqual(len(rows), 6)
            observed = {}
            for row in rows:
                spec = (row["platform"], row["nodes"], row["cards_per_node"])
                budget = (row["case_count"], row["cluster_timeout_minutes"], row["job_timeout_minutes"])
                observed.setdefault(spec, []).append(budget)
            self.assertEqual(observed, {("m890p-cx8", 1, 8): [(11, 1440, 1465), (46, 1440, 1465)],
                                        ("m890p-cx8", 2, 2): [(3, 1440, 1465)],
                                        ("m890p-cx8", 2, 8): [(10, 1440, 1465), (11, 1440, 1465)],
                                        ("810e-eic", 1, 16): [(37, 1440, 1465)]})
            manifest = cases.load_manifest(output)
            manifest["groups"].pop()
            cases.write_json(output / "groups.json", manifest)
            with self.assertRaisesRegex(ValueError, "Wrong full coverage"):
                smoke_ci.selection_matrix(output, "full")

    def test_public_summary_excludes_details_and_requires_complete_counts(self):
        summary = {"dataset": "smoke", "platforms": {"m890p-cx8": {"PASSED": 5, "MISSING": 3},
                                                     "810e-eic": {"PASSED": 4}},
                   "unexpected_results": ["diagnostic path"], "source_revision": "source metadata"}
        self.assertEqual(smoke_ci.public_summary(summary), {"dataset": "smoke", "platforms": summary["platforms"],
                                                           "unexpected_result_count": 1})
        summary["platforms"]["m890p-cx8"] = {"path in a status key": 7}
        with self.assertRaisesRegex(ValueError, "status totals"):
            smoke_ci.public_summary(summary)
        summary["platforms"]["m890p-cx8"] = {"PASSED": 5}
        with self.assertRaisesRegex(ValueError, "status totals"):
            smoke_ci.public_summary(summary)

    def test_full_public_summary_counts_not_run_but_does_not_publish_details(self):
        summary = {"dataset": "full", "platforms": {"m890p-cx8": {"PASSED": 71, "TIMED_OUT": 1, "NOT_RUN": 9},
                                                    "810e-eic": {"PASSED": 36, "MISSING": 1}},
                   "unexpected_results": ["diagnostic path"], "source_revision": "source metadata"}
        with self.assertRaisesRegex(ValueError, "smoke platform totals"):
            smoke_ci.public_summary(summary)
        self.assertEqual(smoke_ci.public_summary(summary, dataset="full"),
                         {"dataset": "full", "platforms": summary["platforms"], "unexpected_result_count": 1})
        summary["platforms"]["m890p-cx8"]["NOT_RUN"] = 8
        with self.assertRaisesRegex(ValueError, "full status totals"):
            smoke_ci.public_summary(summary, dataset="full")


class WorkerDependencies(unittest.TestCase):
    def test_setup_checks_sdk_and_both_mpi_packages_before_recording_proof(self):
        script = cases.ROOT / "smoke_ci.sh"
        command = """
            source "$1"
            root=$2 group=test-group rank=0
            sdk_env() { PPU_SDK=$root; }
            ulimit() { :; }
            bash() { :; }
            ubuntu_packages() { :; }
            mpi_version() { printf '%s\n' "$ACTUAL_MPI"; }
            test() { [[ $2 == /dev/infiniband ]] || builtin test "$@"; }
            ppu-smi() { :; }
            python3() {
                if [[ $* == *record-nas-probe* ]]; then
                    touch "$root/proof"
                else
                    command python3 "$@"
                fi
            }
            setup_worker
        """
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "release.yaml").write_text("version: 'v2.2.1+184ee6'\n")
            (root / "openmpi.version").write_text("4.1.6-7ubuntu2\n4.1.6-7ubuntu2\n")
            for sdk, mpi, failure in (
                ("2.2.1-184ee6", "4.1.6-7ubuntu2\n4.1.6-7ubuntu2", ""),
                ("2.2.1-other", "4.1.6-7ubuntu2\n4.1.6-7ubuntu2", "worker SDK differs"),
                ("2.2.1-184ee6", "4.1.6-7ubuntu3\n4.1.6-7ubuntu2", "Open MPI package versions differ"),
                ("2.2.1-184ee6", "4.1.6-7ubuntu2\n4.1.6-7ubuntu3", "Open MPI package versions differ"),
            ):
                with self.subTest(sdk=sdk, mpi=mpi):
                    proof = root / "proof"
                    proof.unlink(missing_ok=True)
                    env = dict(os.environ, SMOKE_NODES="2", DAILY_BUILD_SDK=sdk, ACTUAL_MPI=mpi)
                    result = subprocess.run(["bash", "-c", command, "test", str(script), str(root)],
                                            env=env, text=True, capture_output=True, timeout=10)
                    self.assertEqual(result.returncode, int(bool(failure)), result.stderr)
                    self.assertEqual(proof.exists(), not failure)
                    if failure:
                        self.assertIn(failure, result.stderr)

    def test_apt_uses_unique_source_list_and_cleans_it_on_success_or_failure(self):
        script = Path(__file__).with_name("smoke_ci.sh")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            tmpdir = root / "tmp with spaces"
            tmpdir.mkdir()
            dpkg = root / "dpkg-query"
            dpkg.write_text("#!/bin/bash\nexit 1\n", encoding="utf-8")
            dpkg.chmod(0o755)
            apt = root / "apt-get"
            apt.write_text("""#!/bin/bash
set -euo pipefail
file= operation=
for arg in "$@"; do
    case $arg in
        Dir::Etc::sourcelist=*) file=${arg#*=} ;;
        update|install) operation=$arg ;;
    esac
done
[[ -f $file && ! -L $file && $file == "$TMPDIR/"* && -n $operation ]]
grep -q '^deb https://mirrors.aliyun.com/ubuntu noble main universe$' "$file"
printf '%s|%s\n' "$operation" "$file" >> "$TRACE"
if [[ $operation == "$FAIL_APT" ]]; then exit 17; fi
""", encoding="utf-8")
            apt.chmod(0o755)
            used = set()
            for failure, operations in (("", ["update", "install"]), ("update", ["update"]),
                                        ("install", ["update", "install"])):
                with self.subTest(failure=failure):
                    trace = root / f"trace-{failure or 'success'}"
                    env = dict(os.environ, PATH=f"{root}:{os.environ['PATH']}", TMPDIR=str(tmpdir),
                               TRACE=str(trace), FAIL_APT=failure)
                    result = subprocess.run(["bash", "-c", 'source "$1"; ubuntu_packages openmpi-bin', "--", str(script)],
                                            env=env, capture_output=True, text=True)
                    self.assertEqual(result.returncode, 17 if failure else 0, result.stderr)
                    calls = [line.split("|", 1) for line in trace.read_text(encoding="utf-8").splitlines()]
                    self.assertEqual([operation for operation, _ in calls], operations)
                    source, = {path for _, path in calls}
                    self.assertNotIn(source, used)
                    used.add(source)
                    self.assertFalse(Path(source).exists())


class SmokeNAS(unittest.TestCase):
    def test_run_path_needs_a_mounted_canonical_child(self):
        script = Path(__file__).with_name("smoke_ci.sh")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            mount = root / "mnt"
            base = mount / "parent" / "smoke"
            base.mkdir(parents=True)
            outside = root / "outside"
            outside.mkdir()
            (mount / "alias").symlink_to(outside, target_is_directory=True)
            stub = root / "mountpoint"
            stub.write_text('#!/bin/sh\n[ "$*" = "-q -- $SMOKE_NAS_MOUNT" ] && [ "$MOCK_MOUNTED" = 1 ]\n')
            stub.chmod(0o755)
            env = dict(os.environ, PATH=f"{root}:{os.environ['PATH']}", SMOKE_NAS_MOUNT=str(mount),
                       SMOKE_KEY="123-2", MOCK_MOUNTED="1")

            def run(subdir, mounted="1"):
                return subprocess.run(["bash", str(script), "nas-run"], capture_output=True, text=True,
                                      env=dict(env, SMOKE_NAS_SUBDIR=subdir, MOCK_MOUNTED=mounted))

            accepted = run("parent/smoke")
            self.assertEqual(accepted.returncode, 0, accepted.stderr)
            self.assertEqual(accepted.stdout.strip(), str(base / "123-2"))
            self.assertFalse(Path(accepted.stdout.strip()).exists())
            for subdir in ("../outside", "/parent/smoke", "parent//smoke", "parent/./smoke",
                           "parent/smoke/", "alias", "parent/missing", "parent/\nsmoke"):
                with self.subTest(subdir=subdir):
                    self.assertNotEqual(run(subdir).returncode, 0)
            self.assertIn("not mounted", run("parent/smoke", "0").stderr)

    def test_short_worker_inventory_cannot_be_recorded_or_reconciled(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            probes = root / smoke_ci.NAS_PROBES
            probes.mkdir()
            manifest = cases.generate(cases.ROOT / "families.json", root / "selection", "full")
            smoke_ci.write_nas_challenge(root)
            for item in (g for g in manifest["groups"] if g["platform"] == "m890p-cx8"):
                group = item["id"]
                with self.subTest(group=group):
                    for rank in range(item["nodes"] - 1):
                        smoke_ci.record_nas_probe(root, group, rank, item["cards_per_node"], dataset="full")
                    rank = item["nodes"] - 1
                    short = item["cards_per_node"] - 1
                    with self.assertRaisesRegex(ValueError,
                            f"sees {short} PPUs; expected at least {item['cards_per_node']}"):
                        smoke_ci.record_nas_probe(root, group, rank, short, dataset="full")
                    cases.write_json(probes / f"{group}-{rank}",
                                     {"challenge": smoke_ci.read_nas_challenge(root), "devices": short})
                    with self.assertRaisesRegex(ValueError, "PPU inventory"):
                        smoke_ci.verify_nas_probes(root, group, dataset="full")

    def test_worker_failure_does_not_publish_nas_paths(self):
        script = Path(__file__).with_name("smoke_ci.sh")
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp).resolve()
            mount = base / "private-mount"
            subdir = mount / "private-subdir"
            subdir.mkdir(parents=True)
            worker_root = subdir / "123-1"
            worker_root.mkdir()
            mock = base / "mountpoint"
            mock.write_text("#!/bin/sh\nexit 0\n", encoding="ascii")
            mock.chmod(0o755)
            env = dict(os.environ, PATH=f"{base}:{os.environ['PATH']}", SMOKE_NAS_MOUNT=str(mount),
                       SMOKE_NAS_SUBDIR=subdir.name, SMOKE_KEY="123-1",
                       SMOKE_GROUP="m890p-1n-g01", NODE_RANK="0")
            for log_dir in (None, "blocked by a file", "directory"):
                with self.subTest(log_dir=log_dir):
                    path = worker_root / "logs"
                    if log_dir == "blocked by a file":
                        path.write_text(log_dir)
                    elif log_dir == "directory":
                        path.unlink()
                        path.mkdir()
                    proc = subprocess.run(["bash", str(script), "run"], env=env, text=True, capture_output=True)
                    self.assertNotEqual(proc.returncode, 0)
                    self.assertNotIn(str(mount), proc.stdout+proc.stderr)
                    self.assertNotIn(subdir.name, proc.stdout+proc.stderr)
                    self.assertIn("Worker run failed", proc.stderr)
                    if log_dir == "directory":
                        self.assertIn(str(mount), (path / "m890p-1n-g01-0.run.log").read_text())

    def test_controller_nas_failures_keep_paths_out_of_public_output(self):
        workflow = (cases.ROOT.parents[2] / ".github/workflows/sailbandwidth-daily-test.yml").read_text()

        def step(step_id):
            stanza = workflow.split(f"      - id: {step_id}\n", 1)[1]
            shell = stanza.split("        run: |\n", 1)[1]
            lines = []
            for line in shell.splitlines():
                if line and not line.startswith("          "):
                    break
                lines.append(line)
            return dedent("\n".join(lines))

        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp).resolve()
            mount = base / "secret-controller-mount"
            subdir = mount / "secret-controller-subdir"
            subdir.mkdir(parents=True)
            run_root = subdir / "123-1"
            run_root.write_text("blocks the staged directory")
            commands = {"mountpoint": "", "curl": "", "git": "case $FAIL_FIXTURE:$1 in ancestry:merge-base|checkout:checkout) fail;; esac",
                        "sha256sum": '[ "$FAIL_FIXTURE" != wheel ] || fail'}
            for name, body in commands.items():
                command = base / name
                command.write_text("#!/bin/sh\nfail() { echo \"private: $SMOKE_NAS_MOUNT/$SMOKE_NAS_SUBDIR\" >&2; exit 1; }\n"
                                   + body + "\nexit 0\n", encoding="ascii")
                command.chmod(0o755)
            python = base / "python3"
            python.write_text("#!/bin/sh\ncase \"$*\" in\n"
                              "*restore*) if [ \"$FAIL_FIXTURE\" = restore ]; then "
                              "echo \"archive $SMOKE_NAS_MOUNT/$SMOKE_NAS_SUBDIR\" >&2; exit 1; fi;;\n"
                              "*verify-staged*) echo \"Unreadable: $SMOKE_NAS_MOUNT/$SMOKE_NAS_SUBDIR\" >&2; exit 1;;\n"
                              "esac\nprintf '%s\\n' 'revision sha256 sdk'\n", encoding="ascii")
            python.chmod(0o755)
            env = dict(os.environ, PATH=f"{base}:{os.environ['PATH']}", SMOKE_NAS_MOUNT=str(mount),
                       SMOKE_NAS_SUBDIR=subdir.name, SMOKE_KEY="123-1",
                       WORKER_NAS_MOUNT=str(mount), RUNNER_TEMP=str(base), PRODUCER_RUN="10", PRODUCER_ATTEMPT="1",
                       PRODUCER_HEAD="revision", XLSXWRITER_SHA256="hash", XLSXWRITER_WHEEL="xlsxwriter.whl")
            env.update(GITHUB_API_URL="https://api.github.com", GITHUB_REPOSITORY="t-head/sailbandwidth",
                       PRODUCER_TOKEN="test-token")
            for stage, failure, label in (
                ("stage", "restore", "producer handoff and archive SHA-256 verification"),
                ("stage", "ancestry", "producer revision ancestry verification"),
                ("stage", "checkout", "verified producer revision checkout"),
                ("stage", "wheel", "report dependency SHA-256 verification"),
                ("stage", "", "NAS preparation"),
                ("report", "", "identity verification"),
            ):
                with self.subTest(stage=stage, failure=failure):
                    if stage == "report":
                        run_root.unlink()
                        (run_root / "logs").mkdir(parents=True)
                    proc = subprocess.run(["bash", "-c", step(stage)], env=dict(env, FAIL_FIXTURE=failure),
                                          cwd=cases.ROOT.parents[2],
                                          text=True, capture_output=True)
                    self.assertNotEqual(proc.returncode, 0)
                    self.assertIn(label, proc.stderr)
                    self.assertNotIn(str(mount), proc.stdout+proc.stderr)
                    self.assertNotIn(subdir.name, proc.stdout+proc.stderr)
            self.assertIn(str(mount), (run_root / "logs/report.log").read_text())

    def test_requires_a_fresh_matching_response_from_every_worker(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            probes = root / smoke_ci.NAS_PROBES
            probes.mkdir()
            cases.generate(cases.ROOT / "families.json", root / "selection", "smoke")
            smoke_ci.write_nas_challenge(root)
            with self.assertRaises(FileExistsError):
                smoke_ci.write_nas_challenge(root)
            counts = smoke_ci.nas_probe_slots(root)
            slots = sorted(counts)
            self.assertEqual(len(slots), 9)
            for group, rank in slots[:-1]:
                smoke_ci.record_nas_probe(root, group, rank, counts[group, rank])
            group, rank = slots[-1]
            with self.assertRaisesRegex(ValueError, "missing"):
                smoke_ci.verify_nas_probes(root)
            with self.assertRaisesRegex(ValueError, "Unexpected.*worker rank"):
                smoke_ci.record_nas_probe(root, group, 2, 8)
            smoke_ci.record_nas_probe(root, group, rank, counts[group, rank])
            smoke_ci.verify_nas_probes(root)
            with self.assertRaises(FileExistsError):
                smoke_ci.record_nas_probe(root, group, rank, counts[group, rank])
            proof = probes / f"{group}-{rank}"
            cases.write_json(proof, {"challenge": "wrong", "devices": counts[group, rank]})
            with self.assertRaisesRegex(ValueError, "Wrong NAS challenge response"):
                smoke_ci.verify_nas_probes(root)
            proof.unlink()
            proof.symlink_to(root / smoke_ci.NAS_CHALLENGE)
            with self.assertRaisesRegex(ValueError, "Invalid NAS probe"):
                smoke_ci.verify_nas_probes(root)

    def test_full_probes_still_require_one_response_per_worker(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / smoke_ci.NAS_PROBES).mkdir()
            cases.generate(cases.ROOT / "families.json", root / "selection", "full")
            smoke_ci.write_nas_challenge(root)
            with self.assertRaisesRegex(ValueError, "full dataset"):
                smoke_ci.nas_probe_slots(root)
            slots = smoke_ci.nas_probe_slots(root, dataset="full")
            self.assertEqual(len(slots), 9)
            for group, rank in slots:
                visible = 8 if slots[group, rank] == 2 else slots[group, rank]
                smoke_ci.record_nas_probe(root, group, rank, visible, dataset="full")
            smoke_ci.verify_nas_probes(root, dataset="full")
