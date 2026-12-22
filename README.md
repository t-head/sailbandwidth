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
| Latency | Pointer-chase latency for host–device and device–device access |

H2D, D2H and D2D measure one pair at a time by default. Multinode CE/SM D2D tests can
overlap independent pairs with the [concurrent pair schedule](#concurrent-pair-schedule).
The all-to-one and one-to-all patterns instead run their copies concurrently and report the
aggregate bandwidth at the device under test, which exposes link contention.

Each bandwidth pattern is available over two copy paths:

- **Copy Engine (CE)**, also called DMA copy — transfers driven by the PPU DMA engine without
  occupying SM compute resources. This is the preferred path for bulk data movement on supported
  PPU systems.
- **Streaming Multiprocessor (SM)**, also called kernel copy — transfers performed by a copy kernel
  running on the PPU SMs. This is also the path used for latency measurements.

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

Streaming Multiprocessor (SM): the SM counterparts of the host–device and peer-to-peer CE testcases above, plus the following device-local and latency testcases:

| Testcase | Description |
|---|---|
| `device_local_copy_sm` | SM copy between two buffers on the same PPU |
| `device_local_read_sm` | SM read bandwidth from local device memory |
| `device_local_write_sm` | SM write bandwidth to local device memory |
| `host_device_latency_sm` | Pointer-chase latency for device access to host memory |
| `device_to_device_latency_sm` | Pointer-chase latency for device ↔ device access |

Latency testcases use a pointer-chase kernel over a fixed 2 MiB buffer; `--bufferSize` is ignored.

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

### Single- and two-PPU diagnostics

Use an explicit name, numeric ID or a prefix starting with `debug`. These cases are excluded
from the default suite. Existing benchmark indices are unchanged. Diagnostic IDs are reserved
separately and are identical in the single-process and MPI builds. Prefer names for automation.

| Name pattern (replace the suffix with `ce` or `sm`) | Physical resources | IDs |
|---|---|---|
| `debug_single_ppu_all_to_one_{read,write}_{ce,sm}` | One visible PPU, local copies only | 10000, 10001, 10004, 10005 |
| `debug_single_ppu_one_to_all_{read,write}_{ce,sm}` | One visible PPU, local copies only | 10002, 10003, 10006, 10007 |
| `debug_two_ppu_all_to_one_{read,write}_{ce,sm}` | Two peer-accessible PPUs | 10100, 10101, 10104, 10105 |
| `debug_two_ppu_one_to_all_{read,write}_{ce,sm}` | Two peer-accessible PPUs | 10102, 10103, 10106, 10107 |
| `debug_two_ppu_link_scan_ce` | One CE peer read per requested link, link by initiator | 10200 |
| `debug_two_ppu_link_spread_ce` | Concurrent peer reads with vpipe hints spread across each die | 10201 |

These are **single-process** diagnostics. For two PPUs, expose exactly two devices or select
two visible devices with `--pair`. Link cases require compatible VM, dual-die, vpipe and runtime
support. A link hint is a request. Validate the actual path with hardware counters.

```sh
HGGC_VISIBLE_DEVICES=0 ./build/sailbandwidth -t debug_single_ppu_all_to_one_write_sm --simulateCards 8 -b 64
HGGC_VISIBLE_DEVICES=0,1 ./build/sailbandwidth -t debug_two_ppu_all_to_one_read_ce --simulateCards 4 -b 64
HGGC_VISIBLE_DEVICES=0,1 ./build/sailbandwidth -p debug_two_ppu_link_ --srcDevices 0
```

`--simulateCards 2|4|8` (default 8) models **one center group at a time**, with 1, 3 or 7 logical
peers. Alternatively, `--congestionStreams N` requests 1–32 peer lanes. A lane has a source and
destination of `-b` MiB each. CE reads follow the real aggregate split policy, so seven lanes can
become 28 independent copy descriptors. Each descriptor gets a separate pattern and buffers.
The result is aggregate GB/s over a common interval. Verification is staged unless skipped.

| Group | Initiator | Payload in a read | Payload in a write |
|---|---|---|---|
| `all_to_one` | Logical peers | Center to peers | Peers to center |
| `one_to_all` | Center | Peers to center | Center to peers |

In the simulation matrix the row identifies the **center**, the column the other physical
device. A single-PPU run has only one local cell. Two-PPU runs alternate the center unless
filtered. For a single group with center 0, use `--dstDevices 0` for `all_to_one` and
`--srcDevices 0` for `one_to_all`. The same selectors apply to real aggregate cases.

Matching logical bytes, order and split counts does not reproduce independent peer engines,
physical links, switching contention or the wall time of a full sweep. With one PPU, both
roles share the same device and there is no ICN traffic. With two PPUs, all logical peers
share one physical peer. Some logical layouts collapse to identical physical copies.
Compare actual split counts and adjusted byte counts before treating the offered workloads
as comparable. Use `-v` to see the effective payload and checkpoint counts.

At 512 MiB per lane, seven lanes require 7 GiB of payload memory locally or 3.5 GiB per
physical endpoint in the peer layout. VM auxiliary backing, alignment and the runtime need
additional memory. Preflight estimates cannot reserve memory. Failures identify the zero-based
lane and split. Fault injection by endpoint matches all lanes on that direction.

### Diagnostic controls

| Option | Scope |
|---|---|
| `--warmupCount N` | Warmup repetitions per sample (default 4). Zero omits warmup and its check. |
| `--stressTest N` | Repeat the suite (default 1), clearing the performance cache between rounds. Zero runs until failure in text mode with explicit tests and verification. No repeated perf output. |
| `--srcDevices 0,1` / `--dstDevices 2,3` | Single-process D2D and aggregate initiator / peer ordinals, including simulations. Reads reverse the payload direction. Mutually exclusive with `--pair`. |
| `--dieId N` | Use -1 for both dies, 0 or 1 for one die. Select one die on supported SM 89 copy paths or steer a peer CE stream to its ring. |
| `--cuMask 0x...` | Explicit nonzero SM dispatch mask on the supported layout (bits 0–19 and 32–51). Do not combine with die selection. |
| `--ldCachePolicy` / `--stCachePolicy` | Local load / store policy for bulk SM copies, default `volatile`. Use the applicable local side for a peer transfer. |
| `--rmtCachePolicy` / `--routeMode` | Bulk SM peer-side cache and routing policy (defaults `volatile` and `pa`). See `--help` for valid values. |

Use die, CU and cache controls on explicitly selected single-process copy tests. Do not combine
them with incompatible paths such as a peer route on a local copy. Hardware policy hints may
change throughput. Keep the complete settings when comparing runs.

### PPU tuning options

The following are the most commonly used options controlling PPU-specific copy behavior:

| Option | Default | Description |
|---|---|---|
| `--nBlocks <n>` | -1 (auto) | Block count for the SM bulk-copy kernel |
| `--nThreads <n>` | -1 (auto) | Threads per block. Explicit SM bulk copies require a multiple of 32 within the device limits |
| `--displayUR` | off | Print bandwidth utilization-ratio matrices for D2D testcases |
| `--enableSplitSizeReadOptimize` | on | Split CE read commands across ICN links in single-node and multinode device-to-device tests (including bidirectional), `all_to_one_read_ce`, and `one_to_all_read_ce` |

Set both dimensions to customize SM copies. If either is `-1`, both are chosen automatically.

### Optional stage checks

Select `--verifyStages` for additional checkpoints in regular tests. Simulation cases use them automatically. It is incompatible with `--skipVerification`.
It adds work outside the timing interval and can change cache state and total runtime. Use the
same mode for comparisons. Ordinary copies retain post-copy verification by default.

| Path | Additional observations |
|---|---|
| CE/SM copies, including host transfers, local copies, bidirectional and aggregate transfers | Check prepared endpoints, verify warmup, check the reset before timing, and check both endpoints after the timed copies. Split-warp preparation accounts for the cleared half of each buffer. |
| Multinode SM aggregates | Check each buffer on its owner, including a central rank with no execution stream. All ranks finish the checkpoint together. Rank 0 reports failures before the job terminates. |
| Multinode CE/SM pairs | Already use staged verification by default. No extra checks are inserted. |
| Device-local SM read or write | Check the indexed read input or the write destination marker before timing. Retain the native timed-read mask and final-write pattern checks. |
| SM pointer chasing | Check the chain layout before and after the probe. This cannot verify every timed load. |

For example, run `./build/sailbandwidth -t all_to_one_read_ce --verifyStages -v` to see copy checkpoints. A failure identifies
the first failing checkpoint. Preparation itself may access a peer. The stage does not identify
the physical cause. A cached result does not perform another transfer. Capability filters still apply.

### Data verification and fault injection

By default, each sample verifies the final buffer contents after its copy iterations.
Use `--skipVerification` to disable verification. A mismatch report identifies the affected transfer —
including each endpoint's host, rank and PCI BDF — and names the buffer checked. Multinode CE/SM
pair tests report the first failing stage (preparation, warmup, destination reinitialization or
post-copy), write a dump per affected endpoint and mark the remaining tests `Skipped`. Other
tests abort on a mismatch and write a dump if the host re-read confirms it.

The check fills the source buffer with the pattern the destination should end up with, and pre-fills
the destination with a different marker. Afterwards a word still holding the marker is consistent
with never having been written, and a word holding neither was corrupted.

For ordinary copies without `--verifyStages`, `post-copy only (preparation not checked)` means
there was no earlier check of the prepared data. If both buffers are independently readable, the
report compares their contents **at readback**. This cannot establish when a value changed.
Device buffers are now initialized, reset and checked on the owning device, and dump readback
uses its own context. Host buffers are initialized and checked on the CPU. This changes background
traffic relative to earlier releases. Measured peer copies still use the selected read/write context.

| `source` | `transfer` | What happened | Where to look |
|---|---|---|---|
| OK | BAD | Only the destination differs from the expected value | The transfer path or destination memory |
| OK | NOT-WR | The destination retained its prefill marker | Consistent with an unwritten destination; inspect the transfer path and destination memory |
| BAD | OK | Both endpoints contain the same unexpected value | Preparation path, source storage and readback |
| BAD | BAD | The endpoints contain different unexpected values | Both endpoints and the transfer path |

When the original source cannot be read independently — for example, because it is also the verified
buffer in a split-warp copy, has no local mapping, or is owned by another process — the report drops
the source/transfer split and shows only the top-level comparison of the received value (`actual`)
against the expected value. Multinode pair reports identify the first failing verification stage
and the endpoint where the mismatch was observed. A generated local read result contains
per-thread match masks. Its offsets and bit counts describe the masks, not source addresses,
individual read iterations or physical lanes.

`flipped bits ever` is the union of the wrong bits over all bad values, `always` their intersection,
so they tell you whether the failures share a bit position — not how often that bit fails. Read them
together with `bad values`: a permanently stuck data line would corrupt about half of all words, so a
handful out of millions means marginal rather than stuck. With one or two bad values `ever == always`
carries no information. These are diagnostic hints, not proof; the inference depends on the data
pattern and the fault model.

When the host re-read confirms a mismatch, the report and dump include the first word and byte
offset, expected and actual words, their XOR and nonzero counts for bits 0 through 31. Each count
is the number of mismatching words with that bit set in the XOR across the entire checked buffer,
independent of the number of rows shown. For a split transfer the word and byte offsets are local
to that buffer; multinode pair reports also give the logical word offset. If the re-read is clean,
the original check still fails but no first mismatch or counts are invented. These additional
failure fields preserve the ordinary payload columns. Split-warp copies overwrite both buffers,
so their dumps omit the former src_content, source and transfer columns. Treat missing columns
as unavailable evidence, not a successful source check.

The following environment variables assist link fault diagnosis:

| Variable | Description |
|---|---|
| `SAILBW_VERIFY=<srcId>,<dstId>[;<srcId>,<dstId>...]` | Inject post-copy faults on matching directions, e.g. `'0,1;2,3'`. Use device IDs locally or MPI ranks with `mpirun -x SAILBW_VERIFY`. One trailing `;` is allowed. Malformed lists fail at startup. |
| `SAILBW_DUMP_PATH=<dir>` | Directory for the human-readable dump of mismatching values. This setting changes the location of diagnostic dumps; it defaults to the current directory. Each rank writes to its own node, so point this at a shared directory to collect all dumps. |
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
unidirectional/bidirectional, over both CE and SM) as well as all-to-one and all-from-one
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

Use `--maxConcurrentPairs` for multinode CE/SM D2D tests on independent links in one ICN domain.
Use one rank per PPU and pass the same arguments to all ranks. Concurrent runs require
fabric handles and mapped host memory.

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
