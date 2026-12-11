# Experiments and what they mean

## Verified correctness

The pinned development build passes **44 CTest entries**: 42 C++ cases, one Python
suite containing nine tests, and a real-process TLS/authorization check. The
storage-only sanitizer build passes 26 storage cases and the Python suite under
AddressSanitizer/UndefinedBehaviorSanitizer. The two storage concurrency cases pass
ThreadSanitizer. Sanitizer results apply to storage; the gRPC dependency stack has
not been fully rebuilt and tested under ThreadSanitizer.

Real Bazel 7.4.1 checks:

- Central seed/warm/leaf-edit builds: **0/4/2** remote hits and executable outputs
  **42/42/43**. All four seed action timings join to cached action digests.
- Authenticated TLS on Bazel → edge → central: **0/4** seed/warm hits and output
  **42**. The scoped credential helper keeps role tokens out of child argv.
- Actual byte-stream proxy testing verifies bounded rate behavior, pipelined
  latency scheduling, and byte-for-byte payload identity.

Commands:

```bash
cmake --preset dev
cmake --build --preset dev
ctest --preset dev
python3 tools/bazel_smoke.py
python3 tools/tls_bazel_smoke.py
```

## Reproduce the performance experiments

```bash
bash tools/fetch_workloads.sh
python3 tools/experiment.py --trials 10 --budget-fraction 1 --label fixture
python3 tools/experiment.py --workspace .deps/workloads/googletest \
  --target //:gtest --label googletest --trials 10 \
  --budget-fraction 0.75 --budget-fraction 1
python3 tools/experiment.py --workspace .deps/workloads/abseil \
  --target //absl/strings:str_format --label abseil-fast --trials 10 \
  --budget-fraction 1 --network-profile fast
python3 tools/experiment.py --workspace .deps/workloads/googletest \
  --target //:gtest --label googletest-slow --trials 10 \
  --budget-fraction 1 --network-profile slow
```

The workload fetcher checks immutable source revisions and refuses to overwrite
different or modified checkouts:

- GoogleTest: `b514bdc898e2951020cbdca1304b75f5950d1f59` (v1.15.2).
- Abseil: `4447c7562e3bc702ade25105912dce503f0c4010` (20240722.0).

Use `--bazel-arg=FLAG` to record additional Bazel configuration and repeat `--target`
for multiple targets. Use a clean Bazel workspace. The output directory must be
outside the source workspace so copying inputs cannot recursively copy the
experiment into itself.

Every invocation creates a unique directory under `out/experiments/`. Preserve
`results.json`, `report.md`, seed observation reports, configuration/run JSON,
execution logs, and server/build logs. The runner freezes server/admin executables,
records the server hash and workspace fingerprint, trains costs and a trace before
measurement, stops processes before snapshotting SQLite, and restores equivalent
state before each configuration. All four arms keep the edge enabled. The edge
starts with prior trace knowledge but no indexed resident payloads. Each measured
build uses a fresh Bazel output base, so local build-state reuse cannot masquerade
as remote-cache reuse. Trials randomize configuration order with a recorded seed.

The four arms are LRU/no prefetch, cost/no prefetch, LRU/prefetch, and cost/prefetch.
Timing starts before `BeginRun` and ends after `EndRun`; Bazel-only time is also
saved. No deliberate prefetch wait is inserted. Cost estimates are frozen during
measurement. The reference footprint is the distinct CAS bytes in the unmeasured
baseline build, not an assumed universal project size. Default fractions are
25%, 50%, and 100%; explicit fractions override them. Budgets smaller than the
largest indivisible artifact are reported as ineligible rather than silently
changed.

`fast` uses **1 ms RTT / 1 Gbit/s** and `slow` uses **50 ms RTT / 100 Mbit/s** through
a loopback-only userspace byte-stream proxy. Separate receive/delivery tasks allow
latency to be pipelined, and each direction shares a rate schedule across
connections. The proxy does not change host routes, interfaces, firewall rules,
or kernel traffic control. It approximates link delay and throughput, not packet
loss, congestion-control behavior, or a real WAN. Edge prefetch pacing uses the
same provisioned-rate value.

## Completed local measurements

The first fixture comparison ran ten trials per arm, **40 builds total**, with all
builds cache-healthy. The GoogleTest local comparison ran ten trials per arm at
two budgets, **80 builds total**. All 40 full-budget runs were cache-healthy; all
40 runs at 75% budget recorded cache-upload capacity errors and are excluded from
the clean-result summary, not removed from raw data. Timing coverage was 100%
for both baseline datasets.

The Abseil fast-link and GoogleTest slow-link comparisons each completed another
40 builds, ten per arm, with no cache errors and 100% baseline timing coverage.
In total these four invocations record **200 builds: 160 cache-healthy and 40
capacity-limited**.

Full-budget median end-to-end times, in seconds:

| Workload / link | LRU | Cost | LRU + prefetch | Cost + prefetch |
| --- | ---: | ---: | ---: | ---: |
| Fixture / local | 3.765 | 3.746 | 3.707 | 3.661 |
| GoogleTest / local | 4.210 | 4.154 | 4.231 | 4.081 |
| Abseil / emulated fast | 5.089 | 5.060 | 4.941 | 4.916 |
| GoogleTest / emulated slow | 5.961 | 5.981 | 5.684 | 5.682 |

These small differences do **not** establish a cost-policy improvement: the full
working set fits, so eviction need not run. The JSON reports include IQRs and
within-trial paired differences. The IQR is the middle half of observations; it
shows spread without pretending ten trials support a stable tail-latency estimate.
Negative cost-minus-LRU paired differences favor cost, but noise and exclusions
must be examined before interpreting them.

Prewarming was actually consumed, not just scheduled: an example slow-link run
fetched and then served **1,008,094 prefetched bytes** from the edge. These initial
full-budget runs show that the prewarming mechanism can overlap useful transfers
with build startup. They do not isolate every source of timing variation or prove
a general speedup. Fast and slow results here are not a balanced two-profile
matrix for both repositories, so do not attribute cross-repository differences
solely to network speed.

The constrained-budget outcome is important. A hit protects its promised files
for delayed download; new uploads also require reserved space. If these safe
windows cover too much of a smaller cache, admission fails instead of deleting
promised bytes. Bazel can still finish by compiling locally, while warning that
some uploads were rejected. `success` in the runner means a cache-healthy build,
not just a zero compiler exit code. Rejected runs remain visible and must not be
turned into a clean speedup claim. Newer records also preserve `build_exit_code`
to distinguish these outcomes directly.

Raw completed local reports:

- [Fixture](../out/experiments/fixture-k4oxhvwa/report.md).
- [GoogleTest](../out/experiments/googletest-wrpo0_no/report.md).
- [Abseil, emulated fast link](../out/experiments/abseil-fast-3z_h2zk2/report.md).
- [GoogleTest, emulated slow link](../out/experiments/googletest-slow-wlpy73r7/report.md).

## Limits on conclusions

This is a reproducible engineering experiment runner, not a completed publication.
The current historical baseline is one revision per repository; multi-commit
competition and a direct-central overhead arm remain additional experimental
work. The smoke test covers a leaf edit separately. OS page cache, CPU contention,
and host scheduling are not isolated; order randomization helps but does not
eliminate these effects. Reported times come from debug server binaries unless a
release binary is explicitly supplied. Results from different runs/binaries or
repositories must not be pooled as if they were one controlled trial.

Container runtime verification is blocked by Docker daemon permissions. Compose
syntax passes validation; the native processes and both TLS hops are tested.
GitHub-hosted CI has a checked-in workflow but has not been run from this session.
