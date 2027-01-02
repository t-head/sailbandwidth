# sailbandwidth

sailbandwidth is a bandwidth and latency benchmark for Zhenwu PPU devices (Zhenwu 610, Zhenwu 610E,
Zhenwu 810, Zhenwu 810E, Zhenwu M890, etc.). It measures data
movement across host–device and device–device links through optimized Copy Engine (CE) and Streaming
Multiprocessor (SM) testcases, and adds enhanced debugging and fault-diagnosis capabilities, serving
both as a performance baseline and as an interconnect diagnostic.

For more information on sailbandwidth usage, please refer to the
[sailbandwidth documentation](https://developer.t-head.cn/docs_center/doc_detail/index.html?k=bo2ok07hwc).

## Overview

sailbandwidth organizes measurements around the following transfer patterns:

| Pattern | Description |
|---|---|
| H2D / D2H | Host to device and device to host transfers |
| D2D | Device to device transfers between peer PPUs |
| Host-to-all / all-to-host | One host driving, or being driven by, all devices in parallel |
| All-to-one / one-to-all | All peers transferring with one device at once (N:1), or one device with all peers at once (1:N) |
| Latency | Pointer-chase (SM) latency for host–device and device–device access, and CE peer-copy latency for device–device access |

H2D, D2H and D2D measure one pair at a time by default. Multinode CE/SM D2D tests can
overlap independent pairs with the [concurrent pair schedule](#concurrent-pair-schedule).
The all-to-one and one-to-all patterns instead run their copies concurrently and report the
aggregate bandwidth at the device under test, which exposes link contention.

Each bandwidth pattern is available over two copy paths:

- **Copy Engine (CE)**, also called DMA copy — transfers driven by the PPU DMA engine without
  occupying SM compute resources. This is the preferred path for bulk data movement on supported
  PPU systems.
- **Streaming Multiprocessor (SM)**, also called kernel copy — transfers performed by a copy kernel
  running on the PPU SMs. This is used for pointer-chase latency measurements; `device_to_device_latency_ce` uses the CE path.

Device-to-device transfers may be unidirectional or bidirectional, and read- or write-initiated.

## Requirements

- T-Head SAIL SDK. Download the SDK from the
  [T-Head Developer Center](https://developer.t-head.cn/download/index.html). After installation,
  enter the SDK installation directory and run `source envsetup.sh` to configure the build
  environment.
- CMake 3.20 or above (3.24 or newer recommended).
- C++17 compiler is required by argparse.
- Open MPI (multinode builds only).

## Build

Build the single-node executable:

```
./build.sh
```

The executable is produced at `build/sailbandwidth`.

### Common build options

The following are commonly used build options. For the complete list, see [`build.sh`](build.sh).

- `--use_mpi` — build the multinode version. MPI is required; `multinode` testcases are registered
  only when the executable runs with more than one MPI process.
- `--ppu_archs <archs>` — comma-separated target PPU architectures, such as `ppu_10,ppu_15`.
  The default is `all-ppu`, covering all real PPU architectures supported by the active toolchain.
  Restricting this to the architecture of the target machine shortens the build.
- `--rebuild` — remove the `build` directory and configure from scratch. Required when switching
  between single-node and multinode builds, as the previous CMake cache is otherwise reused.
- `--verbose` — print the full compiler command lines, for diagnosing build failures.

## Testcases

Testcase names follow the pattern `<transfer>_<ce|sm>`: the `_ce` suffix selects the copy-engine
path and `_sm` the kernel path. The single exception is `device_local_copy`, which has no suffix
and always uses the copy-engine path. Bidirectional variants add `bidirectional`, and
device-to-device transfers distinguish `read` from `write`. Use `-l` for the full list on your build.

Copy Engine (CE):

| Testcase | Description |
|---|---|
| `host_to_device_memcpy_ce`, `device_to_host_memcpy_ce` | Host ↔ device, unidirectional |
| `host_to_device_bidirectional_memcpy_ce`, `device_to_host_bidirectional_memcpy_ce` | Host ↔ device, bidirectional |
| `device_to_device_memcpy_read_ce`, `device_to_device_memcpy_write_ce` | Device ↔ device, unidirectional read / write |
| `device_to_device_bidirectional_memcpy_read_ce`, `..._write_ce` | Device ↔ device, bidirectional read / write |
| `all_to_host_memcpy_ce`, `host_to_all_memcpy_ce` (+ `bidirectional`) | All devices ↔ host, in parallel |
| `all_to_one_write_ce`, `all_to_one_read_ce` | All peers transfer with one device simultaneously; the aggregate bandwidth at that device is reported |
| `one_to_all_write_ce`, `one_to_all_read_ce` | One device transfers with all peers simultaneously; the aggregate bandwidth at that device is reported |
| `device_local_copy` | Copy between two buffers local to the same device |
| `device_to_device_latency_ce` | Unidirectional CE peer-copy latency for device → device access (16-byte payload, default 100 copies per sample) |

Streaming Multiprocessor (SM): the SM counterparts of the host–device and peer-to-peer CE testcases above, plus the following device-local and latency testcases:

| Testcase | Description |
|---|---|
| `device_local_copy_sm` | SM copy between two buffers on the same PPU |
| `device_local_read_sm` | SM read bandwidth from local device memory |
| `device_local_write_sm` | SM write bandwidth to local device memory |
| `host_device_latency_sm` | Pointer-chase latency for device access to host memory |
| `device_to_device_latency_sm` | Pointer-chase latency for device ↔ device access |

SM latency testcases use a pointer-chase kernel over a fixed 2 MiB buffer, and CE latency testcases (`device_to_device_latency_ce`, `multinode_device_to_device_latency_ce`) measure unidirectional 16-byte DMA copies (default 100 copies per sample); `--bufferSize` is ignored for latency testcases.

## Usage

The following sections describe how to select and run the testcases listed above, and the options
that control their behavior.

```
./build/sailbandwidth [options]
```

Run all testcases, a specific one by name or index, or a group by prefix:

```
./build/sailbandwidth                                     # run all testcases
./build/sailbandwidth -l                                  # list available testcases
./build/sailbandwidth -t device_to_device_memcpy_read_ce  # run one testcase
mpirun -np 2 ./build/sailbandwidth -p multinode           # run all testcases with a prefix
mpirun -np 2 ./build/sailbandwidth -l                     # MPI build: list testcases, including multinode
```

Failed tests and invalid selectors return a nonzero exit status. Waived tests alone return zero.

### General options

The following are commonly used runtime options. Run `./build/sailbandwidth -h` for all public
options; additional advanced options are defined in
[`src/sailbandwidth.cpp`](src/sailbandwidth.cpp).

| Option | Default | Description |
|---|---|---|
| `-h, --help` | – | Show the help message |
| `--version` | – | Print sailbandwidth release version, HGGC build driver API version, and HGGC SDK version |
| `-b, --bufferSize <MiB>` | 512 | Copy buffer size in MiB |
| `-l, --list` | – | List available testcases |
| `-t, --testcase <id>` | – | Run specific testcase(s), by name or index |
| `-p, --testcasePrefixes <prefix>` | – | Run testcases matching a prefix |
| `-v, --verbose` | off | Verbose output |
| `-s, --skipVerification` | off | Skip data verification, including preparation checks in multinode pair tests |
| `-d, --disableAffinity` | off | Disable automatic CPU affinity control |
| `-i, --testSamples <n>` | 3 | Benchmark iterations per testcase |
| `-m, --useMean` | off | Report the mean instead of the median |
| `-H, --useHugePages` | off | Request Transparent Huge Pages for host transfer buffers |
| `-P, --targetNumPairs <n>` | -1 | [Select how many rank pairs to test](#pair-sampling-for-multinode-tests) |
| `--maxConcurrentPairs <N>` | -1 | [Limit how many rank pairs run at once](#concurrent-pair-schedule) |
| `-F, --format <format>` | text | Output format: text, json, or perf |
| `--pair <UUID0> <UUID1>` | – | Select two PPUs by UUID for pairwise device-to-device tests; bind the two ranks in MPI mode |

To run a specific testcase:

```
./build/sailbandwidth -t device_to_device_memcpy_write_ce
```

Example output (`device_to_device_memcpy_write_ce`, bandwidth in GB/s; the diagonal is `N/A`):

```text
Running device_to_device_memcpy_write_ce.
memcpy CE PPU(row) <- PPU(column) bandwidth (GB/s)
           0         1         2         3         4         5         6         7
 0       N/A    384.13    384.16    384.14    384.27    384.27    384.27    384.26
 1    384.13       N/A    384.15    384.16    384.26    384.26    384.27    384.26
 2    384.15    384.14       N/A    384.14    384.27    384.27    384.27    384.27
 3    384.16    384.18    384.17       N/A    384.30    384.29    384.29    384.29
 4    384.25    384.26    384.26    384.26       N/A    384.40    384.40    384.40
 5    384.23    384.25    384.26    384.25    384.39       N/A    384.39    384.40
 6    384.24    384.25    384.27    384.26    384.39    384.40       N/A    384.40
 7    384.25    384.25    384.27    384.26    384.39    384.40    384.39       N/A

SUM device_to_device_memcpy_write_ce 21519.00

COEFFICIENT_OF_VARIATION device_to_device_memcpy_write_ce 0.00
```

The coefficient of variation (CV) describes run-to-run variation; lower values indicate more
stable measurements.

The figures above were measured on a Zhenwu M890 system and are provided for reference only; actual
results depend on the machine configuration, the link topology and the SAIL SDK version. The `SUM`
line is the sum of the matrix elements; because each pair is measured one at a time, it does not
represent the machine's simultaneous aggregate throughput.

### PPU tuning options

The following are the most commonly used options controlling PPU-specific copy behavior:

| Option | Default | Description |
|---|---|---|
| `--nBlocks <n>` | -1 (auto) | Block count for the SM bulk-copy kernel |
| `--nThreads <n>` | -1 (auto) | Threads per block. Explicit SM bulk copies require a multiple of 32 within the device limits |
| `--displayUR` | off | Print bandwidth utilization-ratio matrices for D2D testcases |
| `--enableSplitSizeReadOptimize` | on | Split CE read commands across ICN links in single-node and multinode device-to-device tests (including bidirectional), `all_to_one_read_ce`, and `one_to_all_read_ce` |

Set both dimensions to customize SM copies. If either is `-1`, both are chosen automatically.

### Data verification and fault injection

By default, each sample verifies the final buffer contents after its copy iterations.
Use `--skipVerification` to disable verification. A mismatch report identifies the affected transfer —
including each endpoint's host, rank and PCI BDF and the first bad offset — and, when both endpoints
are locally readable, distinguishes whether the observed mismatch was already present in the source
or appeared during the transfer. Multinode CE/SM pair tests report the failing stage, write a
dump per affected endpoint and mark the remaining tests `Skipped`. Other tests write a dump
and abort on a mismatch.

The check fills the source buffer with the pattern the destination should end up with, and pre-fills
the destination with a different marker. Afterwards a word still holding the marker is consistent
with never having been written, and a word holding neither was corrupted.

When the reporting process can independently read both the original source and the verified
destination — meaning both are owned locally, have readable mappings, and are distinct buffers — the
report compares the source content with the transfer result (read and write testcases report the same
fault the same way):

| `source` | `transfer` | What happened | Where to look |
|---|---|---|---|
| OK | BAD | The source was intact and the data arrived wrong | The link between the endpoints, or the destination memory |
| OK | NOT-WR | The destination retained its prefill marker | Consistent with an unwritten destination; inspect the transfer path and destination memory |
| BAD | OK | The source memory already held the wrong value and it was moved faithfully | The source endpoint; the link is not implicated by this evidence |
| BAD | BAD | The source is wrong and the destination differs from it as well | Both endpoints |

When the original source cannot be read independently — for example, because it is also the verified
buffer in a split-warp copy, has no local mapping, or is owned by another process — the report drops
the source/transfer split and shows only the top-level comparison of the received value (`actual`)
against the expected value. Multinode pair reports identify the first failing verification stage
and the endpoint where the mismatch was observed.

`flipped bits ever` is the union of the wrong bits over all bad values, `always` their intersection,
so they tell you whether the failures share a bit position — not how often that bit fails. Read them
together with `bad values`: a permanently stuck data line would corrupt about half of all words, so a
handful out of millions means marginal rather than stuck. With one or two bad values `ever == always`
carries no information. These are diagnostic hints, not proof; the inference depends on the data
pattern and the fault model.

The following environment variables assist link fault diagnosis:

| Variable | Description |
|---|---|
| `SAILBW_VERIFY=<srcId>,<dstId>[;<srcId>,<dstId>...]` | Inject post-copy faults on matching directions, e.g. `'0,1;2,3'`. Use device IDs locally or MPI ranks with `mpirun -x SAILBW_VERIFY`. One trailing `;` is allowed. Malformed lists fail at startup. |
| `SAILBW_DUMP_PATH=<dir>` | Directory for the human-readable dump of mismatching values. The dump is written on every verification failure whether or not this is set; it defaults to the current directory. Each rank writes to its own node, so point this at a shared directory to collect all dumps. |
| `SAILBW_DUMP_SIZE=<N\|ALL>` | Number of bad values to dump (default 100; `ALL` dumps every mismatch). |

```
SAILBW_DUMP_PATH=/tmp SAILBW_DUMP_SIZE=ALL SAILBW_VERIFY=0,1 \
    ./build/sailbandwidth -t device_to_device_memcpy_read_sm -v
```

## Multinode benchmarks

Build the multinode version:

```
./build.sh --use_mpi
```

Multinode runs require MPI and a configured PTG-IMEX service with the corresponding channels created.
Multinode testcases carry the `multinode` prefix and cover device-to-device transfers (read/write,
unidirectional/bidirectional, over both CE and SM), device-to-device latency over SM and CE
(`multinode_device_to_device_latency_sm`, `multinode_device_to_device_latency_ce`), as well as all-to-one and all-from-one
aggregation over SM.

Run on a single node for local testing:

```
mpirun -n 4 ./build/sailbandwidth -p multinode
```

Run across a cluster, one process per device:

```
mpirun -np 8 -npernode 4 --hostfile <path/to/host.cfg> ./build/sailbandwidth -p multinode
```

Example output from two Zhenwu M890 nodes with eight PPUs per node (16 MPI processes):

```text
Running multinode_device_to_device_memcpy_write_ce.
Data flow: row -> column
memcpy CE PPU(row) <- PPU(column) bandwidth (GB/s)
           0         1         2         3         4         5         6         7         8         9        10        11        12        13        14        15
 0       N/A    384.14    384.19    384.17    384.29    384.29    384.30    384.29    384.16    384.15    384.16    384.16    384.16    384.14    384.15    384.16
 1    384.15       N/A    384.17    384.19    384.29    384.28    384.29    384.28    384.16    384.16    384.15    384.16    384.15    384.15    384.16    384.16
 2    384.17    384.16       N/A    384.17    384.29    384.29    384.29    384.28    384.16    384.16    384.16    384.15    384.16    384.14    384.17    384.16
 3    384.16    384.16    384.17       N/A    384.29    384.29    384.30    384.28    384.16    384.16    384.16    384.15    384.16    384.14    384.16    384.16
 4    384.24    384.25    384.26    384.26       N/A    384.39    384.40    384.39    384.24    384.24    384.25    384.23    384.25    384.24    384.25    384.25
 5    384.27    384.28    384.28    384.28    384.42       N/A    384.42    384.42    384.28    384.27    384.28    384.27    384.28    384.26    384.28    384.27
 6    384.28    384.27    384.29    384.28    384.43    384.42       N/A    384.42    384.28    384.28    384.28    384.27    384.28    384.26    384.28    384.28
 7    384.27    384.28    384.29    384.29    384.42    384.42    384.43       N/A    384.28    384.28    384.27    384.27    384.28    384.26    384.28    384.28
 8    384.12    384.12    384.13    384.13    384.26    384.24    384.26    384.25       N/A    384.12    384.14    384.12    384.14    384.11    384.14    384.13
 9    384.15    384.16    384.16    384.16    384.29    384.28    384.29    384.27    384.16       N/A    384.16    384.18    384.17    384.16    384.17    384.18
10    384.13    384.13    384.13    384.13    384.27    384.25    384.27    384.26    384.13    384.12       N/A    384.13    384.14    384.12    384.13    384.13
11    384.15    384.15    384.16    384.17    384.29    384.27    384.29    384.29    384.15    384.18    384.16       N/A    384.17    384.16    384.16    384.17
12    384.15    384.15    384.16    384.16    384.29    384.28    384.28    384.28    384.15    384.17    384.16    384.16       N/A    384.16    384.18    384.18
13    384.14    384.15    384.15    384.15    384.29    384.27    384.29    384.27    384.16    384.16    384.15    384.15    384.16       N/A    384.16    384.19
14    384.14    384.15    384.16    384.15    384.29    384.28    384.29    384.28    384.16    384.16    384.16    384.16    384.18    384.16       N/A    384.18
15    384.14    384.15    384.16    384.16    384.29    384.27    384.28    384.28    384.15    384.16    384.16    384.16    384.17    384.17    384.16       N/A

SUM multinode_device_to_device_memcpy_write_ce 92211.75

COEFFICIENT_OF_VARIATION multinode_device_to_device_memcpy_write_ce 0.00
```

The matrix row and column indices are MPI process ranks; each process controls one PPU. As in the
single-node example, `SUM` is the sum of the matrix elements, not simultaneous aggregate throughput.

### Pair Sampling for Multinode Tests

For large multinode systems, testing all possible PPU pairs can be time-consuming and resource-intensive. sailbandwidth provides a sampling option to reduce test time while maintaining good coverage of the PPU topology.

Use `-P, --targetNumPairs` to limit the number of rank pairs tested in multinode device-to-device pair tests:

| Value | Behavior |
|---|---|
| `-1` (default) | Test all N × (N − 1) directed pairs for N ranks |
| `0` | Skip sequential pair transfers. Concurrent pair tests require a nonempty selection |
| `<N>` | Test N pairs; N must not exceed the total number of pairs |

For example, to run a multinode bandwidth test on a system with 2 nodes and 8 PPUs per node (16 PPUs total), selecting 8 PPU pairs, use the following command:

```
mpirun -np 16 -npernode 8 --hostfile <path/to/host.cfg> ./build/sailbandwidth -p multinode --targetNumPairs 8
```

Sampling aims to cover as many PPUs as possible. Untested matrix entries are `N/A`.

**Sampling algorithm**

When `targetNumPairs` is positive and smaller than the total number of pairs, sampling proceeds in two phases:

1. **PPU coverage**: Visit PPUs in shuffled order and select pairs containing uncovered PPUs until all PPUs are covered or the requested pair count is reached.
2. **Random filling**: Fill any remaining slots with randomly selected pairs that have not already been selected.

Coverage is best-effort, not guaranteed. For example, selecting 8 pairs among 16 PPUs does not necessarily cover every PPU.

**Examples**

```bash
# Test all pairs (default/full coverage) on a 4-node, 8-PPU/node system (32 ranks)
mpirun -np 32 -npernode 8 --hostfile <path/to/host.cfg> ./build/sailbandwidth -p multinode --targetNumPairs -1

# Test 20 carefully selected pairs
mpirun -np 32 -npernode 8 --hostfile <path/to/host.cfg> ./build/sailbandwidth -p multinode --targetNumPairs 20

# For a 4-node, 8-PPU/node system: 992 total pairs available (32×31)
# Using --targetNumPairs 100 will test ~10% of pairs while covering all PPUs
```

**Note**: The `--targetNumPairs` parameter only affects multinode device-to-device tests.

## Pairwise PPU Testing

The `--pair` option restricts device-to-device tests to a single, explicitly specified pair of PPUs identified by their UUIDs. This is useful for isolating and measuring a specific link without running the full all-pairs sweep.

### Finding PPU UUIDs

A PPU UUID reported by `ppu-smi -L` has the form `GPU-xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx`. The full UUID is required. For `--pair`, both `GPU-` and `PPU-` prefixes are accepted; the prefix can also be omitted. Matching is case-insensitive.

On a single node, `ppu-smi -L` lists every PPU with its UUID:

```
$ ppu-smi -L
PPU 0: ZW-XXX (UUID: GPU-<uuid-0>)
PPU 1: ZW-XXX (UUID: GPU-<uuid-1>)
...
```

Across multiple nodes, use `mpirun` with your hostfile to query all nodes at once:

```
# One process per node — lists all visible PPUs on each node (e.g. 2 nodes = -n 2)
mpirun --hostfile your_host_file.cfg \
    --map-by ppr:1:node -n 2 \
    ppu-smi -L
```

### Single-node pairwise test

For a single-node run, `--pair` applies to:

- `device_to_device_memcpy_*`
- `device_to_device_bidirectional_memcpy_*`
- `device_to_device_latency_sm`
- `device_to_device_latency_ce`

Pass both UUIDs directly. The matrix output will show only the row/column entries for those two devices; all other pairs are skipped.

```bash
./build/sailbandwidth -t device_to_device_memcpy_write_ce --pair <GPU-UUID-0> <GPU-UUID-1>
```

Example output (`device_to_device_memcpy_write_ce`, bandwidth in GB/s; only entries for the selected device pair contain results,
and all other entries are `N/A`):

```
Running device_to_device_memcpy_write_ce.
memcpy CE PPU(row) <- PPU(column) bandwidth (GB/s)
           0         1         2         3         4         5         6         7
 0       N/A    384.12       N/A       N/A       N/A       N/A       N/A       N/A
 1    384.13       N/A       N/A       N/A       N/A       N/A       N/A       N/A
 2       N/A       N/A       N/A       N/A       N/A       N/A       N/A       N/A
 3       N/A       N/A       N/A       N/A       N/A       N/A       N/A       N/A
 4       N/A       N/A       N/A       N/A       N/A       N/A       N/A       N/A
 5       N/A       N/A       N/A       N/A       N/A       N/A       N/A       N/A
 6       N/A       N/A       N/A       N/A       N/A       N/A       N/A       N/A
 7       N/A       N/A       N/A       N/A       N/A       N/A       N/A       N/A

SUM device_to_device_memcpy_write_ce 768.25

COEFFICIENT_OF_VARIATION device_to_device_memcpy_write_ce 0.00
```

### Multinode pairwise test

For a multi-node run, `--pair` applies to:

- `multinode_device_to_device_memcpy_*`
- `multinode_device_to_device_bidirectional_memcpy_*`
- `multinode_device_to_device_latency_sm`
- `multinode_device_to_device_latency_ce`

For multinode tests, run with exactly 2 MPI ranks (one per PPU). Each rank's UUID must be the PPU that rank will use. A hostfile pointing to the two nodes of interest must already be configured for MPI.

```bash
mpirun -np 2 -npernode 1 --hostfile <path/to/host.cfg> ./build/sailbandwidth -t multinode_device_to_device_memcpy_write_ce \
    --pair <GPU-UUID-0> <GPU-UUID-1>
```

Example output (`multinode_device_to_device_memcpy_write_ce`, bandwidth in GB/s; rows and columns represent MPI ranks 0 and 1, each using one selected PPU, and all other entries are `N/A`):

```
Running multinode_device_to_device_memcpy_write_ce.
Data flow: row -> column
memcpy CE PPU(row) <- PPU(column) bandwidth (GB/s)
           0         1
 0       N/A    384.11
 1    384.12       N/A

SUM multinode_device_to_device_memcpy_write_ce 768.24

COEFFICIENT_OF_VARIATION multinode_device_to_device_memcpy_write_ce 0.00
```

## Concurrent Pair Schedule

Use `--maxConcurrentPairs` for multinode CE/SM D2D bandwidth, `multinode_device_to_device_latency_sm`,
and `multinode_device_to_device_latency_ce`
tests on independent links in one ICN domain. Use one rank per PPU and pass the same arguments to
all ranks. Concurrent bandwidth runs require fabric handles and mapped host memory.

```bash
# Scan all pairs on two nodes with eight PPUs each.
mpirun -np 16 -npernode 8 --hostfile host.cfg ./build/sailbandwidth \
  -p multinode_device_to_device_memcpy multinode_device_to_device_bidirectional_memcpy \
  --maxConcurrentPairs 0 -F json > results.json

# Sample 20 pairs, at most four at a time.
mpirun -np 16 -npernode 8 --hostfile host.cfg ./build/sailbandwidth \
  -t multinode_device_to_device_memcpy_read_ce -P 20 --maxConcurrentPairs 4
```

| `--maxConcurrentPairs` | Behavior |
|---|---|
| `-1` or omitted | Run pairs sequentially. |
| `0` | Run as many independent pairs as possible, up to 8 on 16 ranks. |
| Positive `N` | Requires at least two MPI ranks. Run at most `N` pairs at once, up to `floor(ranks / 2)`. |

Each batch (phase) uses a rank at most once. A bidirectional pair counts once.
Use `1` to run the phase schedule one pair at a time. Use `-P` to limit the total
number of pairs. In sequential mode, omitting `-P` preserves rank order and `-P -1` shuffles it.

Read the `Data flow` line in text or `matrix_layout[].data_flow` in JSON.
Text parsers using fixed line offsets should allow for the extra line.

| Matrix | Data flow | Cell `[3][12]` |
|---|---|---|
| Read, Read1, Write2 | Column → row | 12 → 3 |
| Write, Write1, Read2 | Row → column | 3 → 12 |
| Total | Sum of both directions | 12 → 3 plus 3 → 12 |

Add `-v` for phase details in text or JSON (`phase_diagnostics`). On a verification failure,
rank 0 reports the affected transfers, marks remaining tests `Skipped` and exits nonzero.

## Copyright

sailbandwidth is derived from NVIDIA nvbandwidth.

Copyright © 2022-2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.

Modifications Copyright © 2025-2026 T-Head (Shanghai) Semiconductor Co., Ltd. All rights reserved.

sailbandwidth is licensed under the Apache License, Version 2.0. See [LICENSE](LICENSE) and
[Licenses.txt](Licenses.txt) for license and third-party notice details.
