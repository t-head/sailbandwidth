# SPDX-FileCopyrightText: Copyright (c) 2026 T-Head (Shanghai) Semiconductor Co., Ltd. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Bind the daily release tarball to its actual producer and runtime versions."""

import argparse
from pathlib import Path
import re

from build_cache import IDENTITY, PACKAGE, checked_identity, digest, identity, seal
from cases import read_json, write_json


HANDOFF = "daily.json"
RELEASE_PACKAGE = "sailbandwidth_hggcrt13_ubuntu2404"
SDK = re.compile(r"[0-9]+\.[0-9]+\.[0-9]+-[0-9A-Za-z]+\Z")
RUN_NUMBER = re.compile(r"[1-9][0-9]*\Z")
MPI_PACKAGE_VERSION = re.compile(r"4\.[0-9][0-9A-Za-z.~:+-]*\Z")


def sdk_identity(path):
    versions = re.findall(r"^\s*version:\s*([^\s#]+)", path.read_text(encoding="utf-8"), re.MULTILINE)
    if len(versions) != 1:
        raise ValueError("Expected one SDK release version")
    version = versions[0].strip("'\"").removeprefix("v").replace("+", "-")
    if not SDK.fullmatch(version):
        raise ValueError("Expected SDK version and build hash")
    return version


def validate(data, run_id, attempt):
    if (not isinstance(data, dict) or set(data) != {"run_id", "attempt", "release_package", "build", "openmpi"} or
            not RUN_NUMBER.fullmatch(run_id) or not RUN_NUMBER.fullmatch(attempt) or
            data["run_id"] != run_id or data["attempt"] != attempt or data["release_package"] != RELEASE_PACKAGE):
        raise ValueError("Daily handoff does not match the selected producer run, attempt or package")
    build = checked_identity(data["build"])
    if build["package"] != PACKAGE or not SDK.fullmatch(build["sdk"]):
        raise ValueError("Invalid daily build package or SDK identity")
    versions = data["openmpi"]
    if (not isinstance(versions, list) or len(versions) != 2 or
            not all(isinstance(version, str) and MPI_PACKAGE_VERSION.fullmatch(version) for version in versions)):
        raise ValueError("Expected both build-time Open MPI 4 package versions")
    return build


def create(archive, revision, sdk_release, mpi_versions, sdk_name, run_id, attempt):
    version = sdk_identity(sdk_release)
    if sdk_name != f"ppu_hggcrt3_ubuntu2404-{version}.run":
        raise ValueError("The actual build SDK does not match the selected release installer")
    data = {"run_id": run_id, "attempt": attempt, "release_package": RELEASE_PACKAGE,
            "build": seal(archive, revision, PACKAGE, version),
            "openmpi": mpi_versions.read_text(encoding="ascii").splitlines()}
    validate(data, run_id, attempt)
    return data


def restore(archive, metadata, run_id, attempt, output):
    data = read_json(metadata)
    build = validate(data, run_id, attempt)
    if digest(archive) != build["sha256"]:
        raise ValueError("Downloaded release tarball does not match the producer SHA-256")
    write_json(output / IDENTITY, build)
    (output / "openmpi.version").write_text("\n".join(data["openmpi"]) + "\n", encoding="ascii")
    return build


def verify_staged(directory, run_id, attempt):
    build = validate(read_json(directory / HANDOFF), run_id, attempt)
    if identity(directory / IDENTITY) != build:
        raise ValueError("Staged build identity does not match the producer handoff")
    return build


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="action", required=True)
    producer = commands.add_parser("create")
    consumer = commands.add_parser("restore")
    staged = commands.add_parser("verify-staged")
    runtime = commands.add_parser("sdk-identity")
    for command in (producer, consumer, staged):
        command.add_argument("--run-id", required=True)
        command.add_argument("--attempt", required=True)
    for command in (producer, consumer):
        command.add_argument("--archive", type=Path, required=True)
        command.add_argument("--output", type=Path, required=True)
    producer.add_argument("--revision", required=True)
    producer.add_argument("--sdk-release", type=Path, required=True)
    producer.add_argument("--mpi-versions", type=Path, required=True)
    producer.add_argument("--sdk-name", required=True)
    consumer.add_argument("--metadata", type=Path, required=True)
    staged.add_argument("directory", type=Path)
    runtime.add_argument("release_file", type=Path)
    args = parser.parse_args()
    if args.action == "create":
        write_json(args.output, create(args.archive, args.revision, args.sdk_release, args.mpi_versions,
                                      args.sdk_name, args.run_id, args.attempt))
    elif args.action == "sdk-identity":
        print(sdk_identity(args.release_file))
    else:
        if args.action == "restore":
            build = restore(args.archive, args.metadata, args.run_id, args.attempt, args.output)
        else:
            build = verify_staged(args.directory, args.run_id, args.attempt)
        print(f"{build['revision']} {build['sha256']} {build['sdk']}")


if __name__ == "__main__":
    main()
