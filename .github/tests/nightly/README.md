# SailBandwidth nightly test toolkit

`families.json` is a reviewed, generated snapshot of the source test families.
Refresh it from the source definitions rather than editing it by hand. The
snapshot records its source revision and preserves benchmark arguments, including
samples and ICN options. It does not contain Runner internals or upload settings.
Generated execution groups and CSVs are run artifacts, not maintained inputs.

| Allocation | Full | Smoke |
| --- | ---: | ---: |
| M890P CX8, 1 node × 8 PPUs, functional | 11 | 3 |
| M890P CX8, 1 node × 8 PPUs, performance | 46 | 2 |
| M890P CX8, same-rack 2 nodes × 8 PPUs, functional | 10 | 1 |
| M890P CX8, same-rack 2 nodes × 8 PPUs, performance | 11 | 1 |
| M890P CX8, same-rack 2 nodes × 2 PPUs, functional | 3 | 1 |
| 810E, 1 node × 16 PPUs | 37 | 4 |

Every row is a separate cluster allocation. Functional and performance Cases
never share an execution group or its machines, including when they request the
same single-node or two-node resource profile.

810E single-node coverage needs a compatibility check on the EIC pool: it is a
board-level candidate adapted from a different source NIC topology, not validated
NIC parity. SNIC, other board types, and cross-rack workloads are out of scope.
The 16-PPU EIC device-to-device SM latency Case has at least 1200 seconds for
its serial sweep of up to 240 directed pairs. Six 810E host-to-all or all-to-host
copy Cases also get at least 1200 seconds after exhausting the 300-second limit
in the full hardware run: unidirectional CE and SM in both directions, and
bidirectional CE in both directions. The two bidirectional SM Cases retain their
300-second limit. The overrides leave the source snapshot and arguments intact.
The two-node full selection also includes four functional Cases that run the
`multinode` prefix with verification and `maxConcurrentPairs` set to 0, 1, 2,
or 4. Their functional completion is checked without claiming the fixed
single-operation performance-matrix coverage.
The single-node family also covers huge-page allocation and output formats.
The two-node family adds pair sampling, cache control and
the multinode SM latency operation. Three NP4 Cases use four MPI ranks across
two nodes to validate text, JSON and perf output. JSON and text results retain
the measured matrix and check its complete coverage. The version-only CLI query
is deliberately excluded because it has no performance measurements.

## Manual fulltest

A manual fulltest uses an explicit producer build instead of widening the
scheduled `workflow_run` trigger. First build the desired branch and retain the
Ubuntu 24.04 / HGGCRT 13 handoff:

```sh
gh workflow run build-artifactory-ppu.yml --ref <branch> \
  -f os_versions='["ubuntu2404"]' -f hggcrt_versions='["13"]'
```

After that producer Run succeeds, start the daily workflow on the same branch
with its Run ID, artifact-owning Attempt and full head SHA:

```sh
gh workflow run sailbandwidth-daily-test.yml --ref <branch> \
  -f producer_run_id=<run-id> -f producer_run_attempt=<attempt> \
  -f producer_head_sha=<full-sha>
```

The daily staging job verifies the producer through the GitHub Run API and
checks the immutable handoff and release archive before allocating PPUs. A
manual build alone never starts a fulltest.

## Local validation

From the repository root, using Python 3.10 or newer:

```sh
python3 -S -B -m unittest discover -s .github/tests/nightly -v
python3 -S -B .github/tests/nightly/cases.py --dataset smoke --output "$RUN_DIR/selection"
```

The tooling is standard-library-only except optional Excel reporting
(`XlsxWriter==3.2.9` on the report runner). A separate CPU preparation job fetches the
pinned pure-Python wheel, and the report job rechecks its SHA-256 before import.
No pip, virtual environment, or package registry access is needed on the report
runner. No benchmark execution dependency is added. The unit tests exercise real local subprocesses with fixture binaries;
they do not validate the Sail SDK, hardware or MPI transport.

## Full validation budget

The scheduler always generates the `full` selection. `smoke` is available for
local fixture tests. Both selections use the same three allocation profiles,
split into six independent execution groups.

| Allocation | Cluster timeout | Controller job timeout |
| --- | ---: | ---: |
| M890P CX8, 1 node × 8 PPUs | 1440 min | 1465 min |
| M890P CX8, same-rack 2 nodes × 8 PPUs | 1440 min | 1465 min |
| M890P CX8, same-rack 2 nodes × 2 PPUs | 1440 min | 1465 min |
| 810E EIC, 1 node × 16 PPUs | 1440 min | 1465 min |

Each full allocation has a 24-hour cluster deadline shared by scheduling,
setup and benchmark execution. The controller job allows 25 extra minutes
for steps outside that deadline. Smoke keeps its 90- and 115-minute limits,
and full jobs keep their existing per-Case limits. The longer full budget does not raise any per-Case timeout or change the production
nightly schedule.

## Nightly build handoff

`build_artifactory` retains its 19:00 UTC+8 schedule and release publishing.
After a successful scheduled run on `main`, `sailbandwidth-daily-test.yml`
uses its Ubuntu 24.04 / HGGCRT 13 tarball directly; it does not compile or
modify the release package. Pushes, manual builds, and failed schedules do not
start tests. The test workflow has independent concurrency, so the next build
cannot cancel a test waiting for resources. The GitHub concurrency queue
retains up to 100 pending runs without overlapping daily allocations.

The Ubuntu 24.04 / HGGCRT 13 build emits a separate per-attempt handoff with
its actual checkout revision, archive SHA-256, SDK build identity, and Open
MPI package versions. Release publishing is independent of the extra metadata:
missing or invalid handoff prevents hardware allocation, not publishing.
The test workflow verifies the producer run and attempt, the archive digest,
and the built revision's ancestry before staging. It checks out that exact
revision for selection, execution, and reporting. The pinned worker image must
have the matching SDK; both MPI workers must also match the producer Open MPI
packages. A mismatch fails worker setup before running any benchmark.

Configure these **Actions secrets**, not Actions variables, so GitHub masks their
values in step preambles: `SAILBANDWIDTH_NAS_CONTROLLER_MOUNT` and
`SAILBANDWIDTH_NAS_WORKER_MOUNT`. The mounts must refer to the same storage. The
workflow stores run data below their fixed `github/comm` subdirectory, which
must already exist, and the CPU staging runner must be able to create a run directory. The NAS root is isolated by the test workflow run ID
and attempt. Use **Re-run all jobs** to recover either workflow, not **Re-run
failed jobs**. In particular, if a different release row failed, re-running only
failed producer jobs might leave the successful Ubuntu 24.04 / HGGCRT 13 row
untouched. Its previous-attempt handoff is not accepted, so the consumer fails
before allocating any PPUs. The reporter
checks the per-worker NAS and runtime PPU proofs and reconciles results to
the verified build, selected Case keys and required measurement cells. Logs, per-Case results, CSVs and two Excel reports stay on NAS;
GitHub receives only status totals (90-day requested retention) and the verified
reporting dependency (7 days). The existing release artifact retention is
unchanged. The reporter deletes only the current run's build cache after all
allocations and reconciliation succeed. If a run fails, is cancelled, or
cannot clean up, the next successful staging after the cache is seven days old
reclaims it. The serialized daily workflow only sweeps numeric run directories
carrying its repository ownership marker, never other repositories sharing the
NAS parent; results, logs and reports are not affected. If daily staging is
stopped, NAS operators can apply the same cache-only policy after active runs
have ended.

Each group runs its Cases serially, with groups requesting hardware in parallel.
The M890P double-node group stays in one rack and uses the scheduler's hostfile
in master launch mode. Setup verifies the pinned HPN SDK SHA-256 before running
the installer on either worker. A different `HPN_SDK_URL` requires a matching
`HPN_SDK_SHA256`; an explicit empty URL uses the image SDK. Open MPI
starts remote daemons with `HWLOC_COMPONENTS=-gl`. An execution error that
leaves cleanup unconfirmed blocks remaining Cases even on one node. An MPI
timeout or launcher failure also blocks the remainder of that group. Report failure
is distinct from release build status and is not a PR check-in gate.

The M890P default-test Vpipe Case keeps its 1200-second timeout. Its known TMA
capability skips must all be present exactly once and are retained by name and
reason in a passing Case's details. The benchmark must also exit successfully
with a pass marker and the complete non-TMA metrics. An explicit TMA test or any other Case-level waiver still does not
count as passing.

Worker and controller failure details stay in NAS logs when the mount is
available. Public failure messages do not print filesystem paths. An unreadable
log or result invalidates the affected Case or group without discarding the
remaining platform reports.
