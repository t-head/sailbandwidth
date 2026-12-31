# SPDX-FileCopyrightText: Copyright (c) 2026 T-Head (Shanghai) Semiconductor Co., Ltd. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Validate nightly selections, worker readiness and result totals."""

import argparse
import ctypes
import json
import os
from pathlib import Path
import re
import secrets

from cases import SELECTORS, load_group, load_manifest, read_json
from report import RECORDED


SMOKE_GROUPS = {("810e-eic", 1, 16): [4], ("m890p-cx8", 1, 8): [3, 2],
                ("m890p-cx8", 2, 8): [1, 1], ("m890p-cx8", 2, 2): [1]}
FULL_GROUPS = {("810e-eic", 1, 16): [37], ("m890p-cx8", 1, 8): [11, 46],
               ("m890p-cx8", 2, 8): [10, 11], ("m890p-cx8", 2, 2): [3]}
DATASET_GROUPS = {"smoke": SMOKE_GROUPS, "full": FULL_GROUPS}
SMOKE_CLUSTER_MINUTES = 90
FULL_CLUSTER_MINUTES = 24 * 60
JOB_HEADROOM_MINUTES = 25
NAS_CHALLENGE = "nas-challenge"
NAS_PROBES = "nas-probes"


def selection_matrix(selection, dataset):
    manifest = load_manifest(selection)
    if manifest["dataset"] != dataset:
        raise ValueError(f"Expected the {dataset} dataset, not the {manifest['dataset']} dataset")
    resources = {}
    rows = []
    for item in manifest["groups"]:
        group, _, cases = load_group(selection / item["id"])
        spec = (group["platform"], group["nodes"], group["cards_per_node"])
        platform, nodes, _ = spec
        if (spec not in DATASET_GROUPS[dataset] or
                group["node_selector"] != SELECTORS[platform] or
                group["rack_policy"] != ("same" if nodes == 2 else "")):
            raise ValueError(f"Unexpected {dataset} allocation or rack policy")
        resources.setdefault(spec, []).append(len(cases))
        budget = FULL_CLUSTER_MINUTES if dataset == "full" else SMOKE_CLUSTER_MINUTES
        rows.append(dict(group, cluster_timeout_minutes=budget, job_timeout_minutes=budget + JOB_HEADROOM_MINUTES))
    if resources != DATASET_GROUPS[dataset]:
        raise ValueError(f"Wrong {dataset} coverage: {resources}")
    return {"include": rows}


def smoke_matrix(selection):
    return selection_matrix(selection, "smoke")


def nas_probe_slots(root, *, dataset="smoke"):
    return {(group["id"], rank): group["cards_per_node"]
            for group in selection_matrix(root / "selection", dataset)["include"]
            for rank in range(group["nodes"])}


def write_nas_challenge(root):
    with (root / NAS_CHALLENGE).open("x", encoding="ascii") as handle:
        handle.write(secrets.token_hex(16))


def read_nas_challenge(root):
    with (root / NAS_CHALLENGE).open(encoding="ascii") as handle:
        token = handle.read(33)
    if not re.fullmatch(r"[0-9a-f]{32}", token):
        raise ValueError("Invalid NAS challenge")
    return token


def runtime_device_count():
    # Use the same driver API as the release binary, not the host-wide SMI list.
    runtime = ctypes.CDLL("libhg_wrapper.so")
    init, count = runtime.hgInit, runtime.hgDeviceGetCount
    init.argtypes = [ctypes.c_uint]
    init.restype = ctypes.c_int
    count.argtypes = [ctypes.POINTER(ctypes.c_int)]
    count.restype = ctypes.c_int
    devices = ctypes.c_int()
    if init(0) != 0 or count(ctypes.byref(devices)) != 0 or devices.value < 1:
        raise ValueError("Could not query the runtime-visible PPU count")
    return devices.value


def record_nas_probe(root, group, rank, devices, *, dataset="smoke"):
    expected = nas_probe_slots(root, dataset=dataset).get((group, rank))
    if expected is None:
        raise ValueError(f"Unexpected {dataset} NAS probe group or worker rank")
    if type(devices) is not int or devices < expected:
        raise ValueError(f"Worker runtime sees {devices} PPUs; expected at least {expected}")
    payload = {"challenge": read_nas_challenge(root), "devices": devices}
    with (root / NAS_PROBES / f"{group}-{rank}").open("x", encoding="ascii") as handle:
        json.dump(payload, handle)


def verify_nas_probes(root, only_group=None, *, dataset="smoke"):
    token = read_nas_challenge(root)
    slots = nas_probe_slots(root, dataset=dataset)
    allowed = {f"{group}-{rank}" for group, rank in slots}
    expected = {f"{group}-{rank}": cards for (group, rank), cards in slots.items()
                if only_group is None or group == only_group}
    if not expected:
        raise ValueError("No expected NAS probe slots for the selected group")
    actual = {entry.name: entry for entry in (root / NAS_PROBES).iterdir()}
    missing, unknown = expected.keys() - actual.keys(), actual.keys() - allowed
    if missing or unknown:
        raise ValueError(f"Wrong NAS probes: missing={sorted(missing)}, unexpected={sorted(unknown)}")
    for name, cards in sorted(expected.items()):
        entry = actual[name]
        if entry.is_symlink() or not entry.is_file():
            raise ValueError(f"Invalid NAS probe for {name}")
        payload = read_json(entry)
        if (not isinstance(payload, dict) or set(payload) != {"challenge", "devices"} or
                payload["challenge"] != token or
                type(payload["devices"]) is not int or payload["devices"] < cards):
            raise ValueError(f"Wrong NAS challenge response or PPU inventory for {name}")


def public_summary(summary, *, dataset="smoke"):
    """Publish only platform counters, not raw logs, case details or paths."""
    platforms = summary["platforms"]
    expected = {}
    for (platform, _, _), counts in DATASET_GROUPS[dataset].items():
        expected[platform] = expected.get(platform, 0) + sum(counts)
    if summary["dataset"] != dataset or set(platforms) != set(expected):
        raise ValueError(f"Expected complete {dataset} platform totals")
    allowed_statuses = RECORDED | {"MISSING", "INVALID_RESULT"}
    for platform, counters in platforms.items():
        if (not counters.keys() <= allowed_statuses or
                any(type(count) is not int or count <= 0 for count in counters.values()) or
                sum(counters.values()) != expected[platform]):
            raise ValueError(f"Invalid {dataset} status totals")
    return {"dataset": dataset, "platforms": platforms,
            "unexpected_result_count": len(summary["unexpected_results"])}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("matrix", "public-summary",
                                           "write-nas-challenge", "record-nas-probe", "verify-nas-probes"))
    parser.add_argument("path", type=Path)
    parser.add_argument("--dataset", choices=DATASET_GROUPS, default="smoke")
    parser.add_argument("--group")
    parser.add_argument("--rank", type=int)
    args = parser.parse_args()
    if args.action == "matrix":
        matrix = selection_matrix(args.path, args.dataset)
        print("matrix=" + json.dumps(matrix, separators=(",", ":")))
    elif args.action == "public-summary":
        print(json.dumps(public_summary(read_json(args.path), dataset=args.dataset), indent=2))
    else:
        try:
            if args.action == "write-nas-challenge":
                write_nas_challenge(args.path)
            elif args.action == "record-nas-probe":
                slots = nas_probe_slots(args.path, dataset=args.dataset)
                if (args.group, args.rank) not in slots:
                    raise ValueError("Unexpected NAS probe group or worker rank")
                _, shared_env, _ = load_group(args.path / "selection" / args.group)
                os.environ.update(shared_env)
                record_nas_probe(args.path, args.group, args.rank, runtime_device_count(), dataset=args.dataset)
            else:
                verify_nas_probes(args.path, args.group, dataset=args.dataset)
        except ValueError as exc:
            raise SystemExit(str(exc)) from None
        except OSError as exc:
            raise SystemExit(f"{args.dataset} NAS {args.action} failed: {exc}") from None


if __name__ == "__main__":
    main()
