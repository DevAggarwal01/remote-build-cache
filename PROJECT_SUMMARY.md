# Remote Build Cache — Project Summary

Consolidated on December 9, 2026. This document summarizes the project's motivation, original plan, implemented architecture, engineering decisions, recorded verification, performance results, and unfinished work. It is written to be understandable without prior distributed-systems experience.

## 1. Executive summary

This is a C++20 remote build cache for Bazel. It allows different build machines to reuse previously compiled outputs instead of repeating the same compilation. A central server stores results under a fixed storage budget. An optional edge server, located near a build runner, keeps local copies of files and downloads likely future requests in advance.

The distinguishing idea is **rebuild-cost-aware eviction**: when storage fills up, prefer retaining results that are expensive to reproduce and likely to be reused, rather than choosing solely by recency.

The central cache, cost-aware policy, edge cache, prewarming, run tracking, authentication, recovery, and experiment tooling are implemented. Recorded verification includes 44 passing CTest entries, storage sanitizer checks, real Bazel integration, and 200 measured benchmark builds.

However, the broader performance investigation is not finished. The current measurements **do not demonstrate that cost-aware eviction reliably outperforms LRU**. Container runtime validation is also blocked by Docker daemon permissions. A working implementation, passing correctness checks, and a proven performance advantage are three different achievements; only the first two have substantial evidence so far.

## 2. Context and motivation

Continuous integration, or CI, automatically builds and tests source code after changes. Different CI machines often compile the same code with the same tools. Without a shared cache, they repeat work unnecessarily.

A remote cache changes that workflow:

1. The first runner compiles a source file and uploads its result.
2. Another runner asks whether the same result already exists.
3. If it does, the runner downloads the output instead of compiling again.

Storage is limited, so the cache cannot retain every historical output forever. It needs an eviction policy: a rule for choosing what to remove. A conventional baseline is **least recently used**, or LRU, which removes eligible results that have gone longest without use.

Recency does not capture rebuild cost. Two equally sized results may take milliseconds and minutes to reproduce. Retaining the expensive result could save more work, but only if it is requested again and downloading it is worthwhile.

The primary research question is:

> Under the same storage budget, can rebuild-cost-aware retention reduce actual build completion time compared with dependency-aware LRU?

The secondary question is whether trace-based edge prewarming reduces foreground download delays, and whether that benefit survives its bandwidth, storage, and prediction costs.

More cache hits are not automatically a better outcome. The main outcome is elapsed build time, together with correctness, resource use, transfer overhead, and failure behavior.

## 3. Essential concepts

| Term | Meaning in this project |
| --- | --- |
| Action | One build operation, such as compiling a source file or linking an executable. |
| Artifact | A file produced by an action, such as an object file or executable. |
| Digest | A SHA-256 hash plus declared byte size identifying an action or file. |
| Blob | A sequence of stored bytes. |
| Content-addressed storage, or CAS | A store that identifies files by their contents rather than their original filenames. Identical bytes can share one stored blob. |
| Action cache | A mapping from an action digest to a result description listing the output blobs. |
| Hit / miss | A usable cached result exists / Bazel must execute the action locally. |
| Eviction | Removing cached results or files to reclaim capacity. |
| Edge cache | A nearby proxy that serves local blob copies and forwards authoritative operations to central. |
| Prewarming / prefetching | Downloading likely-needed blobs before the build requests them. |
| Atomic / durable | A change becomes visible as a whole / an acknowledged change survives a process restart under the storage system's persistence guarantees. |
| Idempotent retry | Repeating a request does not incorrectly apply its effect twice. |

The action cache and CAS are different:

```text
Action digest  ->  Result description  ->  Output blob digests
Blob digest    ->  Actual file bytes
```

An action result is useful only if its required files remain available. Returning a result description while deleting its files would be like providing a library catalog entry for a missing book.

This is distributed-systems work because independent processes communicate over a network, retry requests, and can stop between operations. It does not imply that the project implements a replicated database or a multi-node storage cluster.

## 4. Scope and original plan

The plan deliberately prioritized a correct central cache and a credible eviction comparison before adding the edge extension.

| Stage | Intended outcome | Current position |
| --- | --- | --- |
| 1. Bazel compatibility | Fresh runners share outputs; a leaf edit preserves unaffected hits. | Implemented and verified with real Bazel builds. |
| 2. Safe bounded storage | Budget enforcement, complete dependency tracking, reader protection, and crash recovery. | Implemented with automated correctness and recovery coverage. |
| 3. Cost-aware eviction | Reliable execution-cost observations and different victim choices from LRU under controlled conditions. | Policy, timing ingestion, fallback, and controlled storage tests are implemented; broad end-to-end superiority is unproven. |
| 4. Edge and prewarming | Verified local reads, demand traces, bounded background work, and foreground promotion. | Implemented; coalescing, cancellation, promotion, and useful prefetched-byte consumption are verified. Full leaf-edit waste evaluation remains incomplete. |
| 5. Joint experiments | Compare both features across workloads, budgets, network conditions, and revision histories. | Initial reproducible comparisons are complete; the full research matrix is not. |

The initial deployment is one central server and one edge server. Explicit non-goals are replication, clustering, consensus, remote execution workers, multiple mutually untrusted tenants, and machine-learning-based prediction. Cache misses are compiled by Bazel on the runner, not by these servers.

## 5. Architecture

```text
                         CI/build wrapper
                         |             |
                 run lifecycle     timing reports
                         |             |
Bazel runner <------> Edge cache <------> Central cache
                         |                    |
                  Local blob files     Blob files + SQLite
                  and SQLite index     dependency/policy index
```

Bazel can also connect directly to central when the edge is not needed. Each build uses one cache endpoint.

### Central cache

Central is authoritative for action results and uploaded blobs. It implements the standard Bazel remote-cache services: capabilities, action lookup/update, CAS existence and batch operations, directory traversal, and resumable ByteStream transfers.

It maintains a complete dependency index for action outputs, including output files, separately stored logs, and supported directory metadata/file encodings. It rejects publication of incomplete results and returns a miss when required dependencies are absent.

### Edge cache

The edge forwards action lookups and writes to central; it does not create an independently authoritative action cache. It retains verified CAS blobs under its own budget, serves resident files locally, and fills misses from central.

Multiple requests for the same digest share a fill rather than downloading duplicate copies. A fill is stored and verified completely before cached bytes are served. This simplifies integrity checking and sharing between prefetch and foreground requests, but adds latency on a large cold miss.

If a foreground fill cannot reserve local capacity, it may bypass edge storage and proxy central's bytes. In bypass mode the runner verifies the downloaded digest; the edge does not record the stream as a verified resident blob. Background fills do not bypass.

### Build wrapper and control API

The Python wrapper uses the C++ administrative client and a small project-specific gRPC control API:

- `BeginRun`: starts an identified build session and returns its cache endpoint.
- `HeartbeatRun`: renews the session lease.
- `EndRun`: finalizes metrics and records success/failure.
- `SubmitObservations`: submits uniquely identified local execution timings to central during seeding.

The edge creates a separate listener on an OS-allocated port for each instrumented run. Requests can therefore be attributed without relying on optional Bazel metadata. One instrumented run is admitted per edge. Heartbeats are sent every 30 seconds; a run is abandoned after two minutes without renewal.

Run identity and active metrics live in memory. Raw timing provenance and run summaries are saved in experiment JSON. Upstream per-run header propagation is not currently implemented; experiments isolate the central process and collect its counters instead.

## 6. Storage, consistency, and recovery

### Data representation

One process owns a cache directory, protected by an exclusive process lock. There is one namespace, `default`, one digest algorithm, SHA-256, and uncompressed transfers. Unknown instances are rejected.

Blob files are placed under a digest-derived path, sharded by the first two hash characters. Resource names are validated before constructing paths. Uploads use server-generated staging filenames, and file opens avoid following symlinks.

SQLite contains:

| Table | Responsibility |
| --- | --- |
| `blobs` | Availability/deletion state, access/protection information, and prefetch provenance. |
| `action_results` | Serialized results, recency, reuse estimates, execution-cost estimates, and grace periods. |
| `action_blobs` | Distinct action-to-blob dependency links, indexed in both directions. |
| `observations` | Unique timing IDs linked to actions, preventing duplicate smoothing on retries. |
| `traces` | Bounded retention of the last successful demand trace per configuration key. |

Digest keys encode hash and size within the fixed instance. Schema migrations are transactional through version 4; unknown newer schemas are rejected.

### Upload publication

An upload reserves its entire declared size, streams into staging while computing SHA-256, verifies both hash and size, synchronizes the file, and atomically renames it into the blob store on the same filesystem. Metadata is published after the file is durable. Duplicate uploads converge on one stored blob.

A completed upload may remain valid if its acknowledgment is lost. Cancellation is not a promise to roll back already committed data. Unfinished sessions can resume at the accepted offset while their process/session survives; incomplete sessions do not survive restart.

### Safe eviction and reads

Central evicts action results with awareness of their dependency sets. A shared blob cannot be reclaimed while a retained result still references it. Active readers hold file descriptors and pins that prevent eviction of their bytes. A usable action hit grants a 60-second grace period for follow-up downloads.

New uploads receive five minutes of protection until a committed result references them. When protection, pins, and reservations leave insufficient reclaimable capacity, writes are rejected instead of silently deleting promised files.

Deletion first records a durable deleting state, then removes/synchronizes the file and completes metadata removal. Startup finishes interrupted deletions, removes abandoned staging and unindexed files, and invalidates results with missing or malformed files. Temporary protection windows are cleared after restart because the associated old connections have ended. A reduced configured budget is enforced before serving, or startup fails if it cannot be met safely.

The offline scrub additionally rehashes stored files to detect same-size corruption. It removes corrupt blobs and invalidates dependent results; it does not reconstruct lost bytes. Bazel must rebuild those entries.

### Concurrency decision

A single coordinator serializes SQLite coordination and final publication/deletion, including associated filesystem synchronization. Streaming and hashing occur outside that lock. This is intentionally conservative: correctness is easier to establish, but lock contention and throughput limitations must be measured before claiming scalability.

Local Linux storage is assumed. The central server is a single point of availability, and losing its disk loses cached results. This is acceptable for the project because source and toolchains can reproduce outputs; it is not a high-availability design.

## 7. Eviction policies and execution-cost collection

### Baseline: dependency-aware LRU

Reclaim eligible unreferenced blobs first. If more space is needed, remove the oldest eligible action results and then reclaim blobs whose last reference disappeared. Both policies use the same pins, protections, and dependency-safety rules.

### Proposed policy: expected work retained per reclaimable byte

Execution duration is obtained from successful local Bazel execution-log records, joined directly to action-cache digests. Cache hits, remote executions, invalid timings, and ambiguous repeated actions are excluded. The collector reports timing coverage rather than guessing missing costs from filenames.

The first observation initializes an action's execution estimate. Later observations use:

```text
estimated_seconds = 0.8 * previous_estimate + 0.2 * observed_seconds
```

Reuse is estimated with a recent-hit score that decays with a 24-hour half-life:

```text
decayed_hits = stored_hits * 2 ** (-elapsed_seconds / 86400)
on a usable hit: stored_hits = decayed_hits + 1
action_value = (0.25 + decayed_hits) * estimated_seconds
group_score = sum(action_values) / actual_reclaimable_bytes
```

The reuse weight is a heuristic, not a calibrated probability. A hit validates availability but does not prove the runner consumed every output.

Under pressure, examine the 128 oldest eligible actions. Evaluate each individually and every oldest-first prefix as a group. Count each distinct reclaimable blob once, excluding bytes still referenced outside the group, pinned, or protected. Choose the lowest score, with evaluation order favoring older groups on exact ties.

For example, deleting one of two results sharing a 10 MiB file frees zero bytes; deleting both may free 10 MiB. Scoring the first result as if it alone freed the file would be incorrect.

Groups with unknown execution costs or zero reclaimable bytes are excluded from cost scoring. If no usable group is found, or the dependency scan exceeds its 100,000-link work bound, fall back to LRU. This is a bounded heuristic, not a globally optimal solver. Counters expose policy evaluations, fallbacks, time spent evaluating, and action evictions.

Timing ingestion is writer-authorized and idempotent by observation ID. It is disabled by default. Experiments enable it only during unmeasured seeding, then restart with estimates frozen so measured builds cannot learn from future observations. LRU remains the default CLI policy; `--eviction cost` enables the proposed policy.

## 8. Trace-based prewarming

The edge records distinct successfully requested blobs in first-request order, including edge hits but excluding prefetch requests themselves. It retains the last successful trace for a matching repository, sorted target set, platform, toolchain, and configuration. The commit is recorded but deliberately excluded from the grouping key so a previous revision can help predict the next one.

The predictor is a simple trace-reuse heuristic, not machine learning. Changed outputs still have different digests; prediction cannot override content identity.

At run start, the edge skips resident blobs and considers early trace entries subject to these limits:

- At most two concurrent background fills.
- At most 10% of the edge payload budget admitted for prefetch per run.
- Combined background pacing of 20% of the configured upstream bandwidth.
- Eight foreground read slots, separate from the background workers.

Each background transfer is paced at 10% of the configured link rate. Application buffering means this is not a hard on-wire quality-of-service guarantee. Foreground demand promotes a matching active fill and removes its background pacing; new background scheduling pauses while foreground reads are active.

Unused prefetched blobs are reclaimed before ordinary LRU orphans. Metrics distinguish background transfer bytes, foreground upstream bytes, edge hits, bypasses, coalescing, and prefetched data used now, used later, still resident unused, or evicted unused. Inline action-result bytes are forwarded and are not CAS-read trace entries.

The wrapper does not add an artificial warming wait. Prefetch must overlap normal startup/build work to be useful. Failed or abandoned runs do not replace the last successful trace.

## 9. Technology stack and why it was chosen

| Area | Technology | Reason |
| --- | --- | --- |
| Server language | C++20 | Direct control of file descriptors, memory, streaming, ownership, and concurrency. |
| Reference platform/compiler | Linux x86-64 and Clang | Supports the filesystem/process primitives used for durability and sanitizer-based development. |
| Server build | CMake 3.25+ and Ninja | Builds the service and generates protocol code independently of the Bazel workload being measured. |
| Dependency management | vcpkg manifest with pinned baseline | Records reproducible C++ dependency selection without requiring global library installation. |
| Network RPC | gRPC | Standard Bazel-compatible typed calls and streaming transfers. |
| Message definitions | Protocol Buffers and `protoc` | Generates code from pinned Remote Execution API/Google API definitions plus the custom control protocol. |
| Hashing/TLS | OpenSSL | SHA-256 through EVP and the selected gRPC build's TLS backend. Hash integrity and transport security serve different purposes. |
| Metadata | SQLite, WAL mode, transactions | Durable indexes and atomic metadata updates without operating a separate database service. |
| Blob storage | Ordinary local Linux files | Supports streaming, atomic same-filesystem rename, and explicit synchronization. |
| Build client | Bazel 7.4.1 | Runs real C++ actions and speaks the standard remote-cache protocol. |
| Automation/analysis | Python 3 | Build orchestration, timing extraction, credential helper, link emulation, and reports. |
| Tests | GoogleTest, CTest, Python unittest | Storage/protocol/integration regressions and tooling tests. |
| Diagnostics | AddressSanitizer, UndefinedBehaviorSanitizer, ThreadSanitizer | Memory/undefined-behavior and concurrency checks, with the verified scope stated below. |
| Deployment/CI definitions | Docker, Compose, GitHub Actions | Describes repeatable deployment and CI; runtime/hosted execution is not yet fully validated. |

`dependencies.lock.json` pins vcpkg at `f986b05c3624773d2af153059733ef0e3c01c91b`, Remote Execution API sources at `78a9395b6530ba67127ad349a904b0a992c258f3`, and Google API sources at `c31bac38215dc34b131713523d34a96299a1baff`. It also pins Bazel 7.4.1 and its executable checksum. `vcpkg.json` declares gRPC, Protobuf, OpenSSL, SQLite, and GoogleTest.

CLI flags and Compose YAML are the server configuration interface. JSON stores run descriptions and experiment data; a second server JSON configuration parser was deliberately not added.

## 10. Resource limits and security

Important defaults and bounds include:

| Resource | Default/bound |
| --- | --- |
| Payload budget | 1 GiB per store; central and edge have separate budgets. |
| Physical free-space check | 512 MiB floor during upload admission. |
| Concurrent staging | 20% of payload budget; one larger upload may proceed alone. |
| Central heavy handlers / incomplete upload sessions | 32 / 64. |
| Stream chunk / batch payload | 256 KiB / 4 MiB. |
| Serialized action result | At most 4 MiB. |
| Action records / dependency links | 100,000 / 2,000,000. |
| SQLite metadata | Main database capped below 1 GiB, with a 64 MiB checkpoint/journal allowance. |
| Action-hit grace / pre-result upload protection | 60 seconds / five minutes. |
| Stream no-progress timeout / disconnected upload expiry | 120 seconds / ten minutes. |

The WAL allowance is not a hard filesystem quota. Payload budgeting does not bound all filesystem overhead. Shared deployments needing a strict total-disk limit must add an external quota and appropriate operational monitoring.

Plaintext is limited to unauthenticated loopback development. Shared access requires TLS and role tokens; an edge's upstream connection must also be secured outside the permitted local mode. Readers can fetch data; writers can upload and control runs. Role tokens must be distinct and contain at least 32 non-whitespace characters. Rotation currently requires restart.

The Bazel credential helper reads a private token file and only discloses it to the exact leased TLS authority, avoiding literal bearer tokens in child command-line arguments.

Writers remain trusted. A matching digest proves file identity, not that an honest compiler produced the claimed action result. Mutually untrusted projects should use separate deployments. Certificate issuance, expiration monitoring, firewalls, secret distribution, backup protection, and bounded log retention are operational responsibilities, not automatically solved by TLS.

## 11. Implementation map

| Location | Main responsibility |
| --- | --- |
| `src/storage/store.h`, `store.cc` | CAS files, SQLite, reservations, readers/uploads, recovery, eviction, timing estimates, traces, scrub. |
| `src/protocol/services.*` | Standard Bazel remote-cache RPCs and resumable upload sessions. |
| `src/protocol/edge.*` | Forwarding, local reads, verified/coalesced fills, bypass, pacing/promotion hooks. |
| `src/protocol/runs.*` | Per-run listeners, leases, trace collection, background workers, run metrics. |
| `src/protocol/control.h` | Observation validation, authorization, idempotent ingestion, estimate freezing. |
| `src/protocol/access.h`, `transport.h`, `progress.h` | Roles, credentials/transport setup, and streaming progress cancellation. |
| `src/central/main.cc` | `rbc_server` CLI, central/edge mode selection, startup and shutdown. |
| `src/central/admin.cc` | `rbc_admin` control client. |
| `proto/rbc/control.proto`, `cmake/Protocols.cmake` | Custom API and protocol generation. |
| `tests/` | Storage, protocol, edge, Python regressions, and the small C++ fixture. |
| `tools/` | Bootstrap, real Bazel demos, observation collector, run wrapper, experiments, link proxy, credentials, and workload fetcher. |
| `Dockerfile`, `compose.yaml`, `.github/workflows/ci.yml` | Deployment and CI definitions. |

The same `rbc_server` executable runs central or edge mode; `--upstream` selects the latter.

## 12. Testing and recorded verification

The recorded development suite passes **44 CTest entries**: 42 C++ cases, one Python suite containing nine tests, and one real-process TLS/authorization check. This is an aggregated test-entry count, not 44 individual Python/C++ assertions.

Coverage includes upload validation/resumption, duplicate uploads, atomic result replacement, complete dependencies, shared blobs, budget changes, reader pins, grace windows, process ownership, crash boundaries, startup reconciliation, corruption scrubbing, cost selection/fallback, timing authorization/freezing, edge reads/bypass/coalescing, foreground promotion, prefetch cancellation, run endpoints, and TLS trust/role rejection.

All 26 storage cases and the Python suite pass in the address/undefined-behavior sanitizer build. The two storage concurrency cases pass ThreadSanitizer. These results do not establish that the entire gRPC dependency stack has been tested under ThreadSanitizer or that every possible race/failure is covered.

Real Bazel fixture results:

| Build | Remote hits | Executable output |
| --- | ---: | ---: |
| Seed, empty central cache | 0 | 42 |
| Warm, fresh Bazel output base | 4 | 42 |
| One leaf source edited, fresh output base | 2 | 43 |

All four seed timings and both locally executed leaf-edit timings join to actual cached action digests. The all-hit build produces no local-cost observations. The authenticated TLS edge-to-central demo separately verifies 0 then 4 hits and output 42.

Compose syntax validation passes. Docker image/container execution is not verified because this session cannot access the daemon socket and noninteractive sudo requires a password. The GitHub-hosted workflow is checked in but has not been executed from this session.

These are previously recorded results consolidated for this document; creating the summary does not itself constitute a new full test run.

## 13. Experimental method

The runner compares four configurations:

| Arm | Central policy | Edge prewarming |
| --- | --- | --- |
| A | Dependency-aware LRU | Off |
| B | Cost-aware | Off |
| C | Dependency-aware LRU | On |
| D | Cost-aware | On |

Keeping the edge enabled in all four avoids confusing edge deployment with prewarming. B versus A examines eviction, C versus A examines prewarming, and D versus B examines prewarming with cost-aware retention.

Experiments use frozen executable copies, recorded source/binary identities, unmeasured seed timings and trace training, quiesced SQLite/cache snapshots, equivalent restored starting states, fresh Bazel output bases, fixed build settings, and randomized arm order with a recorded seed. Measured edges start with trace knowledge but no indexed resident payloads.

End-to-end timing starts before `BeginRun` and ends after `EndRun`; Bazel-only time is saved separately. There is no artificial prewarming pause. Costs are frozen during measurement. Reports retain raw logs, cache errors, coverage, medians, interquartile ranges (the middle half of observations), and paired within-trial differences. Ten trials do not support a stable p95 claim.

The footprint reference is distinct CAS bytes from the baseline build. Default fractions are 25%, 50%, and 100%, with explicit overrides. A budget smaller than the largest indivisible artifact is reported as ineligible instead of silently increased.

Fast and slow profiles use a loopback-only userspace byte-stream proxy:

- Fast: 1 ms round-trip delay and 1 Gbit/s per direction.
- Slow: 50 ms round-trip delay and 100 Mbit/s per direction.

Receive and delivery are separate tasks so delay can be pipelined; each direction shares a bandwidth schedule across connections. This emulates byte-stream delay/rate, not real WAN packet loss or congestion behavior, and does not modify host networking.

The two public C++ workloads are pinned GoogleTest v1.15.2 (`b514bdc898e2951020cbdca1304b75f5950d1f59`) and Abseil 20240722.0 (`4447c7562e3bc702ade25105912dce503f0c4010`).

## 14. Results

There are **200 measured builds**, excluding unmeasured preparation:

| Experiment | Measured builds | Cache-healthy | Cache-capacity/error outcomes |
| --- | ---: | ---: | ---: |
| Fixture, full budget, local | 40 | 40 | 0 |
| GoogleTest, 75% and full budgets, local | 80 | 40 | 40 |
| Abseil, full budget, emulated fast link | 40 | 40 | 0 |
| GoogleTest, full budget, emulated slow link | 40 | 40 | 0 |
| Total | 200 | 160 | 40 |

Each budget/profile comparison has ten trials per arm. Baseline timing joins achieved 100% coverage in these datasets.

Full-budget median end-to-end seconds:

| Workload / link | A: LRU | B: Cost | C: LRU + prefetch | D: Cost + prefetch |
| --- | ---: | ---: | ---: | ---: |
| Fixture / local | 3.765 | 3.746 | 3.707 | 3.661 |
| GoogleTest / local | 4.210 | 4.154 | 4.231 | 4.081 |
| Abseil / emulated fast | 5.089 | 5.060 | 4.941 | 4.916 |
| GoogleTest / emulated slow | 5.961 | 5.981 | 5.684 | 5.682 |

One slow-link prewarming run fetched and then served **1,008,094 prefetched bytes**, demonstrating actual use rather than merely scheduling predictions.

All 40 GoogleTest runs at 75% budget recorded cache-upload capacity errors. They remain in raw records and are excluded from the clean performance summary. A successful compiler exit is not the same as a cache-healthy trial; newer records preserve `build_exit_code` separately.

Reports and raw logs are under `out/experiments/`, including:

- [Fixture report](out/experiments/fixture-k4oxhvwa/report.md).
- [GoogleTest local report](out/experiments/googletest-wrpo0_no/report.md).
- [Abseil fast-link report](out/experiments/abseil-fast-3z_h2zk2/report.md).
- [GoogleTest slow-link report](out/experiments/googletest-slow-wlpy73r7/report.md).

`out/` is ignored by version control. These links refer to retained local artifacts, not guaranteed files in a fresh checkout; use the experiment commands to regenerate results.

## 15. Analysis: what the evidence supports

### Supported conclusions

The implementation interoperates with real Bazel, preserves unaffected hits after a source edit, and has substantial tested storage/recovery behavior. Both TLS hops and role checks work in native integration. Timing records can be joined by exact action identity. Controlled storage tests verify cost-based victim selection and shared-blob handling. The edge can consume prefetched data, coalesce fills, prioritize demand, and cancel background work.

### Conclusions not established

The full-budget working sets fit, so eviction need not occur. Small timing differences between A and B therefore do not demonstrate that the eviction algorithm is better. The constrained-budget runs encountered admission errors, so they cannot be presented as a clean cost-aware speedup.

Prewarming's observed consumption and lower medians in some cases are encouraging, but they are not a general performance guarantee. The repositories do not both have a balanced fast/slow measurement grid. Cross-repository timing differences cannot be attributed solely to network conditions.

### Why smaller budgets caused errors

An action hit protects promised output files while the runner downloads them. Active readers and staged uploads also hold capacity. At 75% of the working-set footprint, these protections can leave too little safely reclaimable space for new outputs. Admission then fails rather than deleting protected files. Bazel may still complete locally while warning that cache uploads failed.

This is a real design tradeoff, not a result to discard. A credible evaluation must distinguish safe capacity rejection, broken reads, local compilation fallback, and useful cache reuse.

### Other measurement limitations

The historical baseline is one revision per repository. OS page cache, background CPU contention, and scheduling were not fully isolated; randomization helps but does not remove those effects. Measurements used debug server binaries unless otherwise specified. Different source/binary runs must not be pooled as one controlled experiment.

Rebuild duration alone may also be an imperfect proxy for wall-clock benefit: parallel actions, the build's critical path, download costs, and metadata/locking overhead can change which retained result matters most. A more expensive cached action is not automatically the most valuable next hit.

## 16. Unfinished work and next priorities

The implementation and initial validation are substantial, but the original broad evaluation is not complete. The unfinished research benchmark matrix is the grid of workload × storage budget × network profile × source-revision sequence × policy/prewarming setting.

1. Evaluate both real repositories under both fast and slow profiles at multiple eligible budgets, with the same policy arms and repeated trials.
2. Replay multiple revisions so old and new action results genuinely compete for storage; measure leaf-edit prefetch waste as part of that workload, not just the separate correctness smoke test.
3. Investigate constrained-budget admission/protection behavior while preserving read safety, and report cache errors/fallback costs explicitly.
4. Add a direct-central measurement arm to quantify the edge's independent overhead.
5. Evaluate representative release builds with better-controlled CPU/page-cache conditions, and report policy overhead alongside timing coverage and useful/wasted transfer bytes.
6. Validate the Docker image and running Compose deployment once daemon access is available; execute the hosted CI workflow in its actual environment.
7. Before shared production use, establish PKI, secret rotation, network/firewall policy for run ports, hard storage quotas, logging/monitoring, and backup/recovery procedures. Measure contention before adding more complex locking or claiming scale.

Container access is an external blocker. The broader experiment matrix is unfinished experimental work, not something blocked entirely by Docker. No claim of production certification or a completed research paper is made.

## 17. Build, run, and reproduce

### Build and verify

```bash
bash tools/bootstrap.sh
cmake --preset dev
cmake --build --preset dev
ctest --preset dev
python3 tools/bazel_smoke.py
python3 tools/tls_bazel_smoke.py
```

The first dependency build requires network access, disk space, and time. Dependencies remain local to the project, apart from vcpkg's normal binary-cache behavior. `core` presets provide a storage-only system-library route; `release` presets select an optimized server build. Separate sanitizer builds are required for the corresponding diagnostics.

### Start central and edge in separate terminals

```bash
./build/dev/rbc_server --root out/central --listen 127.0.0.1:9092 --eviction cost
./build/dev/rbc_server --root out/edge --listen 127.0.0.1:9093 --upstream 127.0.0.1:9092
```

For ordinary noninstrumented use, point Bazel at the edge with `--remote_cache=grpc://127.0.0.1:9093 --remote_instance_name=default`. The bootstrap provides `.deps/bazel-7.4.1`. Local plaintext examples are not shared-network deployment instructions.

### Run an instrumented build

Supply a JSON description with repository, targets, platform, toolchain, configuration, commit, and prefetch fields, then run from the workload workspace:

```bash
python3 /absolute/path/to/remote_build_cache/tools/run_build.py \
  --address 127.0.0.1:9093 --description run.json --output-dir /absolute/path/to/run-artifacts -- \
  /absolute/path/to/bazel build //:app --remote_download_outputs=all
```

See [deployment](docs/deployment.md) for the JSON example, TLS flags, credential helper, and container instructions.

### Reproduce an experiment

```bash
bash tools/fetch_workloads.sh
python3 tools/experiment.py --workspace .deps/workloads/googletest \
  --target //:gtest --label googletest-slow --trials 10 \
  --budget-fraction 1 --network-profile slow
```

The output directory must be outside the source workspace to avoid recursive copying. Preserve the generated manifests, observations, execution logs, build/server logs, and reports.

Stop servers using Ctrl+C or SIGTERM; they drain for up to five seconds. For backups, stop the owner and copy the complete directory rather than copying a live SQLite/file-tree pair. Offline corruption checking is available through `rbc_server --root PATH --scrub`.

## 18. Conclusion and reference documents

This is a working remote-cache engineering project with substantial correctness, recovery, protocol, security, and experiment infrastructure. Its strongest demonstrated contribution is a safe, instrumented implementation that makes the retention and prewarming ideas testable on real builds.

The central performance claim remains an open question. The honest conclusion is not “cost-aware eviction is faster,” but “the system works, useful prewarming is observable, capacity tradeoffs are exposed, and further controlled experiments are needed to determine where the proposed policy helps or loses.” A well-explained negative or conditional result would still be valuable.

For more detail:

- [README and quick start](README.md).
- [Original implementation plan](remote-build-cache-implementation-plan.md).
- [Detailed, beginner-friendly architecture and decisions](remote-build-cache-project-design.md).
- [Current implementation status](docs/implementation-status.md).
- [Deployment, security, and maintenance](docs/deployment.md).
- [Experiment method, results, and limitations](docs/experiments.md).
- [Dependency/source pins](dependencies.lock.json) and [C++ dependency manifest](vcpkg.json).
