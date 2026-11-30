#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright (c) 2026 T-Head (Shanghai) Semiconductor Co., Ltd. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail
umask 022
scripts=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)

fail() { printf '%s\n' "$*" >&2; exit 1; }

sdk_env() {
    # Vendor environment scripts need not be nounset-safe.
    set +u
    # shellcheck disable=SC1091
    source /usr/local/PPU_SDK/envsetup.sh
    set -u
    test -x "${PPU_SDK:?}/bin/hgcc"
}

ubuntu_packages() {
    local missing=() package
    for package in "$@"; do
        if [[ $(dpkg-query -W -f='${db:Status-Status}' "$package" 2>/dev/null) != installed ]]; then
            missing+=("$package")
        fi
    done
    if (( ${#missing[@]} )); then
        (
            # Limit the temporary source list and cleanup trap to this install.
            list_file=$(mktemp "${TMPDIR:-/tmp}/sailbandwidth-apt.XXXXXX") || exit $?
            trap 'rm -f -- "$list_file"' EXIT
            printf 'deb https://mirrors.aliyun.com/ubuntu noble main universe\ndeb https://mirrors.aliyun.com/ubuntu noble-updates main universe\ndeb https://mirrors.aliyun.com/ubuntu noble-security main universe\n' > "$list_file"
            opts=(-o "Dir::Etc::sourcelist=$list_file" -o Dir::Etc::sourceparts=-)
            apt-get "${opts[@]}" -o Acquire::Retries=3 update &&
                DEBIAN_FRONTEND=noninteractive apt-get "${opts[@]}" install -y --no-install-recommends "${missing[@]}"
        )
    fi
}

mpi_version() {
    dpkg-query -W -f='${Version}\n' openmpi-bin libopenmpi3t64
}

verify_worker_sdk() {
    local actual_sdk
    actual_sdk=$(python3 -S -B "$scripts/daily_handoff.py" sdk-identity "$PPU_SDK/release.yaml") || return
    [[ $actual_sdk == "${DAILY_BUILD_SDK:?}" ]] || fail 'The worker SDK differs from the daily build SDK'
}

verify_worker_mpi() {
    local installed expected
    installed=$(mpi_version) || fail 'The worker Open MPI package versions could not be read'
    expected=$(<"$1") || fail 'The expected Open MPI package versions could not be read'
    [[ -n $installed && $installed == "$expected" ]] || fail 'Open MPI package versions differ from the CPU build'
}

mpi_interface() {
    awk '$2 == "00000000" && $1 != "lo" {print $1; exit}' /proc/net/route
}

nas_run() {
    [[ ${SMOKE_KEY:?} =~ ^[0-9]+-[0-9]+$ ]] || fail 'Invalid nightly run key'
    local mount=${SMOKE_NAS_MOUNT:?} subdir=${SMOKE_NAS_SUBDIR:?} base resolved
    local prefix=${SMOKE_NAS_PREFIX:-sailbandwidth-smoke}
    [[ $prefix == sailbandwidth-smoke || $prefix == sailbandwidth-daily ]] || fail 'Invalid NAS run prefix'
    [[ $mount == /* && $mount != / && $mount != */ ]] || fail 'Invalid NAS mount path'
    [[ $subdir =~ ^[A-Za-z0-9_-]+(/[A-Za-z0-9_-]+)*$ ]] || fail 'Invalid NAS subdirectory'
    mountpoint -q -- "$mount" || fail 'Nightly NAS mount is not mounted'
    base="$mount/$subdir"
    resolved=$(cd -P -- "$base" 2>/dev/null && pwd -P) || fail 'Nightly NAS subdirectory is missing or inaccessible'
    [[ $resolved == "$base" ]] || fail 'Nightly NAS path must not contain symlink or noncanonical components'
    printf '%s/%s-%s\n' "$base" "$prefix" "$SMOKE_KEY"
}

setup_worker() {
    sdk_env
    verify_worker_sdk
    ulimit -l unlimited
    if [[ ${SMOKE_NODES:?} == 2 ]]; then
        bash "$scripts/install_hpn_sdk.sh"
        ubuntu_packages openmpi-bin
        verify_worker_mpi "$root/openmpi.version"
        test -d /dev/infiniband
    fi
    ppu-smi -L
    python3 -S -B "$scripts/smoke_ci.py" record-nas-probe "$root" \
        --dataset "${SMOKE_DATASET:-full}" --group="$group" --rank="$rank"
}

# Allow the helper functions to be exercised without a worker or an SDK.
if [[ ${BASH_SOURCE[0]} != "$0" ]]; then
    return 0
fi

# Keep worker filesystem/SDK diagnostics off the workflow console. If NAS is
# unavailable, the fixed error is the only safe public fallback.
worker_logs() {
    worker_phase=$1
    group=${SMOKE_GROUP:?}
    rank=${NODE_RANK:-${RANK:-0}}
    exec 3>&2
    trap 'rc=$?; if (( rc != 0 )); then printf "Worker %s failed; see the retained NAS diagnostics when available.\n" "$worker_phase" >&3; fi' EXIT
    exec 2>/dev/null
    [[ $group =~ ^[a-z0-9-]+$ && $rank =~ ^[0-9]+$ ]] || fail 'Invalid worker group or rank'
    root=$(nas_run)
    exec > "$root/logs/$group-$rank.$worker_phase.log" 2>&1
}

case ${1:-} in
    nas-run) nas_run ;;
    setup)
        worker_logs setup
        setup_worker
        ;;
    run)
        worker_logs run
        python3 -S -B "$scripts/smoke_ci.py" verify-nas-probes "$root" --dataset "${SMOKE_DATASET:-full}" --group="$group"
        sdk_env
        export PATH="/usr/bin:$PATH"
        ulimit -l unlimited
        args=()
        if [[ ${SMOKE_NODES:?} == 2 ]]; then
            test -s "${CLUSTER_HOSTS_FILE:?}"
            iface=$(mpi_interface)
            [[ -n $iface ]] || fail 'Cannot identify the default-route interface'
            export HWLOC_COMPONENTS=-gl
            args=(--hostfile "$CLUSTER_HOSTS_FILE" --mpi-interface "$iface")
        fi
        python3 -S -B "$scripts/run_cases.py" \
            --group "$root/selection/$group" \
            --cache "$root/cache/${SMOKE_BUILD_SHA:?}" --identity "$root/build.json" \
            --output "$root/results/$group" --work-root "$root/scratch" "${args[@]}"
        ;;
    *) fail 'Usage: smoke_ci.sh nas-run | setup | run' ;;
esac
