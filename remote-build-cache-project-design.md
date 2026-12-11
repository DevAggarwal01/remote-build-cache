# Remote build cache: project plan and architecture

This document is the detailed design for the project. It expands the [original implementation plan](remote-build-cache-implementation-plan.md), makes the outstanding architectural decisions, and explains the reasoning without assuming experience with distributed systems.

The decisions below are the implementation baseline. Numbers labeled as defaults are initial configuration values, not measured conclusions. Change them through explicit configuration and record them in benchmark results.

For the current implementation, verified commands, and remaining experimental limitations, see
[implementation status](docs/implementation-status.md), [deployment](docs/deployment.md), and
[experiment results](docs/experiments.md). The full research matrix described here is broader
than the local measurements; implementation completeness is not evidence of a speedup.

## 1. What we are building, and why

We will build a C++20 service that lets different Bazel build machines reuse each other's build outputs. We will then investigate whether retaining outputs according to their rebuild cost makes builds faster than retaining the most recently used outputs.

Imagine two CI machines building the same source code. Without a shared cache, both compile the same files. With this system, the first machine uploads its outputs. The second can download them instead of compiling again. CI means continuous integration: machines automatically build and test code after changes.

The main project question is:

> With the same storage limit, can a cache that understands rebuild cost reduce actual build time compared with a cache that uses recency alone?

The main deliverable is a working central cache, safe storage and eviction, two interchangeable eviction policies, and reproducible experiments. An edge cache with predictive downloads is a second-stage extension. A complete central system with credible measurements is a successful project even before that extension is finished.

We will not assume the proposed policy wins. A useful result explains where it helps, where it loses, and why. Simply demonstrating more cache hits is insufficient if builds do not finish sooner.

## 2. Concepts you need first

### Actions, artifacts, and cache hits

Bazel splits a build into **actions**. Compiling one source file into an object file is one action; linking object files into an executable is another. An **artifact** is a file produced by an action.

A **cache hit** means a usable result already exists. A **miss** means Bazel must execute the action locally. This project caches results; the cache servers do not compile code on behalf of the runners.

### Digests and content-addressed storage

A **digest** identifies data using a cryptographic hash and its byte size. We use SHA-256. If file contents change, the hash is overwhelmingly likely to change as well.

A **content-addressed store**, or CAS, stores file bytes under their digest rather than their original filename. Two actions producing the same bytes can share one stored blob. A **blob** is just a stored sequence of bytes, such as an object file or serialized directory description.

Bazel also calculates an **action digest** from its action description and referenced inputs. The server treats that digest as a key; it does not independently reconstruct the compilation command to check it.

There are therefore two separate maps:

```text
Action cache: action digest -> result description
Blob store:   blob digest   -> actual bytes
```

The result description lists outputs and their blob digests. Returning that description without retaining its files would be like handing someone a library catalog entry for a missing book.

This distinction follows Bazel's [remote caching model](https://bazel.build/remote/caching).

### Why this involves distributed systems

The runner, edge, and central server are separate processes communicating over a network. A request can fail after the receiver has already performed it, a caller can retry, and a process can stop between two storage operations.

For example, the server may finish storing a file but lose the connection before acknowledging it. The runner will not know whether storage succeeded. Our upload handling must make retries safe.

**Atomic** means an operation becomes visible as a whole rather than partially. **Durable** means an acknowledged change survives a process restart, assuming the disk and operating system honor their persistence guarantees. A database **transaction** groups metadata changes so they either commit together or do not commit.

## 3. Architecture and scope

```mermaid
flowchart LR
    Wrapper[CI wrapper] -->|run control and measurements| Central[Central cache]
    Wrapper -->|start and finish run| Edge[Edge cache: extension]
    Bazel[Bazel runner] -->|initial stages| Central
    Bazel -->|with extension enabled| Edge
    Edge -->|lookups, writes, missing blobs| Central
    Central --> Files[Central blob files]
    Central --> DB[Central SQLite metadata]
    Edge --> EdgeFiles[Edge blob files and local index]
```

The two arrows out of Bazel show alternative configurations. Each build uses one cache endpoint.

| Component | Decision and reason |
| --- | --- |
| Runner | Executes cache misses locally. Use a fresh Bazel output base for each measured build so local outputs do not hide remote-cache behavior. |
| Central cache | One process owns one local storage directory and one SQLite database. It is the authoritative shared cache. |
| Edge cache | One process near the runner caches blob reads. It forwards action lookups and writes to central. It does not keep an independent action cache. |
| CI wrapper | Starts run sessions, launches Bazel, collects logs, submits action timings, and saves benchmark reports. |
| Transport | gRPC and Protocol Buffers: typed network requests and generated C++ client/server code. Use Bazel's standard cache protocol rather than inventing a replacement. |
| Implementation | C++20, CMake, gRPC, Protobuf, OpenSSL SHA-256, SQLite, and Linux containers. |

Start with one instance named `default`, one digest algorithm, and uncompressed transfers. An instance is a namespace: it prevents one logical cache from accidentally sharing keys with another. Unknown instance names are rejected rather than silently creating new namespaces.

Use local Linux filesystems with working atomic rename and file/directory synchronization. Do not put the database or blob directory on a network filesystem. Acquire an exclusive process lock at startup; a second process may not open the same cache directory.

We will not add clustering, replication, remote execution workers, multiple tenants, or machine learning during the main implementation. Those would substantially increase the failure cases without answering the central project question.

The central server is a single point of availability. Losing its disk loses cached data; the original source and toolchain remain sufficient to rebuild outputs. This is an acceptable tradeoff for the project.

### Tech stack

The stack is the set of languages, libraries, and tools used to build and run the project. The server, build workload, and experiment tools have different jobs, so they do not all need the same language or build system.

| Area | Choice | What it does and why we chose it |
| --- | --- | --- |
| Cache servers | C++20 | Implements central storage, eviction, and the edge proxy. It provides direct control over memory, file handles, and concurrency, which are central to the project's engineering goals. |
| Compiler and platform | Clang on Linux | The reference development and benchmark environment. Linux provides the filesystem operations and network controls the design relies on. Use a separate sanitizer build to check concurrency and memory errors. |
| Server build | CMake with Ninja | CMake describes how to compile the server and generate protocol code; Ninja executes those build steps. This keeps server development separate from the Bazel workloads being measured. |
| C++ dependencies | vcpkg manifest mode | Installs libraries from a checked-in dependency manifest with a pinned registry baseline. Commit the manifest and baseline so another developer resolves the same dependency versions. |
| Network communication | gRPC | Carries requests between Bazel, edge, and central. It supports streamed transfers so large files do not need to fit in memory. |
| Message definitions | Protocol Buffers and `protoc` | Describe request and response fields and generate matching client/server code. Use pinned Remote Execution API and ByteStream definitions for Bazel compatibility, plus a small custom control API for the wrapper. |
| Hashing and transport security | OpenSSL | Calculates SHA-256 through its EVP interface and provides the selected gRPC build's TLS backend. Hashing checks file identity; TLS protects network communication. They solve different problems. |
| Metadata database | SQLite | Stores action results, dependencies, and policy statistics. It runs inside the server process, avoiding another database service while still providing transactions and indexes. |
| Artifact storage | Local Linux filesystem | Stores blobs as ordinary files. Use a Docker volume backed by local ext4 or XFS for the reference deployment; staging and final blob files share a filesystem so publication can use atomic rename. |
| Build client and workloads | Bazel | Splits example C++ projects into actions, executes misses, and talks to the cache using its normal protocol. Bazel builds the test workloads; CMake builds our server. |
| CI wrapper and experiment scripts | Python 3 | Launches builds, calls the generated gRPC control client, parses logs, manages experiment runs, and calculates reports. C++ remains responsible for the server's request and storage paths. |
| Configuration and result files | CLI flags, checked-in Compose YAML, and JSON | CLI flags configure native processes; Compose records deployment settings. JSON stores run descriptions and experiment manifests/results. Avoid a second server configuration parser or a separate configuration service for this version. |
| Automated C++ tests | GoogleTest with CTest | GoogleTest expresses storage, protocol-validation, and policy checks. CTest runs the suites through the CMake build. Python integration tests launch real servers and Bazel processes for end-to-end behavior. |
| Runtime diagnostics | AddressSanitizer, UndefinedBehaviorSanitizer, and ThreadSanitizer | Detect memory misuse, undefined behavior, and data races. Run AddressSanitizer/UndefinedBehaviorSanitizer separately from ThreadSanitizer; benchmark optimized builds without these tools because they change performance. |
| Code checks | clang-format and clang-tidy | Keep C++ formatting consistent and catch selected static-analysis issues. Pin their versions with the compiler image. |
| Local deployment | Docker Engine and Docker Compose | Package the toolchain and launch central, edge, and runners with explicit networks and volumes. Compose is enough for this deployment; a cluster orchestrator would add little to the experiment. |
| Controlled network | Linux `tc` with `netem` and traffic shaping | Introduces configured latency and bandwidth limits between edge and central. Apply it only inside the dedicated experiment network namespace; this step requires network-administration privileges there. |
| Reports and figures | Python statistics tools and Matplotlib | Produces build-time summaries and standalone charts from saved measurements. Raw records remain available so a graph can be checked or regenerated. |

Use structured logs and per-run metric exports first. A monitoring dashboard is not required to complete the project. Keep operational logs bounded as described in the disk-budget section, and write benchmark datasets to a separate experiment-output directory so they do not consume cache capacity.

Pin the compiler/container image, vcpkg baseline and overrides, Python package versions, Bazel release, and protocol revisions during Stage 0. Install C++ libraries through the manifest rather than mixing arbitrary system and downloaded copies. Check that the resolved gRPC build uses the intended OpenSSL backend. Use the same optimized server binaries and dependency versions for all compared policies.

## 4. What happens during a build

### A hit

1. Bazel asks for the action result using the action digest.
2. Central checks that the result and all required output blobs are available.
3. Central protects those blobs from eviction for a short grace period and returns the result.
4. Bazel asks for the output bytes. With an edge, resident bytes come from its local disk; missing bytes come from central.
5. Bazel continues with the dependent actions.

The grace period exists because getting the result and downloading the files are separate network operations. Without it, eviction could remove the files in between.

### A miss

1. Central returns a normal cache miss.
2. Bazel runs the action on the runner.
3. Bazel uploads the output blobs, followed by the result that references them.
4. Central verifies the blobs and publishes a complete result.
5. Another runner can reuse it.

The server enforces the dependency check even if a client sends requests out of order. A result referencing missing data is rejected; the server never assumes the uploads will eventually arrive.

## 5. Protocol compatibility decisions

Implement capabilities, action-cache reads and updates, CAS existence checks and batch reads/writes, and ByteStream reads, writes, and upload-status queries. Include `GetTree` for directory traversal. Do not implement remote execution endpoints.

The protocol contract is the pinned [Remote Execution API](https://github.com/bazelbuild/remote-apis/blob/main/build/bazel/remote/execution/v2/remote_execution.proto) and [ByteStream API](https://github.com/googleapis/googleapis/blob/master/google/bytestream/bytestream.proto). Advertise only supported features. Batch operations return individual item statuses where the API requires them.

At project setup, select a stable Bazel release that passes a small compatibility fixture and freeze its exact version, the protocol commits, dependency versions, and container image digests in a checked-in dependency manifest. After that, upgrades are explicit changes with compatibility tests. The selected release's observed behavior supplements the protocol; it does not replace the protocol contract.

Handle read offsets and limits. Support resumable ByteStream uploads within the running server process. A disconnected upload remains private staging data for up to ten minutes; status queries report its accepted offset. Only one writer may append to a given upload session at a time. Retain the running SHA-256 context with that live session so resuming does not require hashing the accepted prefix again. After restart, unfinished sessions are discarded and status queries return `NOT_FOUND`, allowing a fresh upload. Completed blobs remain durable.

Cancellation is not rollback. An upload interrupted before finalization remains private staging data, but one that was verified and committed can remain available even if the caller lost the connection before receiving its acknowledgment. The client can query its status or safely upload the same digest again.

Normalize incoming inline output bytes and inline logs into verified CAS blobs and store canonical result metadata. Honor requested inline fields on reads within the advertised message limits. Return a resource-limit error rather than constructing an oversized response.

For directory outputs, support both `Tree`-based and root-`Directory`-based encodings in the pinned API. For a `Tree`, retain the Tree blob and referenced file blobs; its embedded directories do not need separate CAS copies unless another field references them separately. For a root directory digest, recursively retain the separately stored directory messages and file blobs. Validate names and symlink fields according to the protocol, but never extract output paths on the cache server. Bound traversal to 100,000 entries and 64 MiB of parsed directory metadata per result; reject larger results explicitly.

Do not require input trees, Action messages, or Command messages merely to serve cached outputs. Retain them only when a supported result field actually requires them. A remote cache must not accidentally impose the input-upload requirements of a remote execution service.

## 6. Storage layout, metadata, and ownership

Store large bytes as files and searchable metadata in SQLite. Storing all artifact bytes in database rows would couple large transfers to database maintenance and complicate bounded streaming.

Example layout:

```text
cache/
  cache.lock
  index.sqlite
  blobs/default/sha256/ab/<full-hash>-<size>
  staging/<server-generated-upload-id>
```

The `ab` directory is the first two hash characters and spreads files across directories. Parse and validate protocol resource names first. Construct paths from validated fields; never append an arbitrary client string to a filesystem path. Staging names are server-generated, and symlinks are not followed when opening cache files.

Use these SQLite tables. The deployment has one fixed instance, `default`; within
its database, a digest key encodes hash and declared size as `hash-size`.

| Table | Purpose |
| --- | --- |
| `blobs` | Digest key, state, last access, upload/read protection deadlines, and originating prefetch run. |
| `action_results` | Serialized result, last usable hit, reuse score, execution-cost estimate, and grace deadline. |
| `action_blobs` | One row for each distinct blob required by an action result; index both lookup directions. |
| `observations` | Unique timing-observation IDs linked to actions, preventing repeated smoothing on retries. |
| `traces` | Last successful serialized demand trace per configuration key, with bounded retention. |

Active run identity/configuration/metrics live in memory. The wrapper records
summary metrics and raw action/timing provenance in experiment JSON rather than
duplicating those records in `runs` and `run_actions` tables.

Active readers, active upload sessions, reserved capacity, and per-digest coordination are in memory. They disappear on restart because the associated network operations also end. Persist availability and deletion state, because those affect recovery.

Enable SQLite foreign keys, write-ahead logging, and full synchronization for durable metadata commits. Write-ahead logging means SQLite records changes in a journal before folding them into the database. Keep transactions short; do not stream files, hash bytes, or traverse directories while holding a database write transaction.

## 7. Concurrency: choosing simplicity where mistakes are costly

Use a single **storage coordinator** per process: a mutex protecting metadata state changes and capacity reservations. A mutex allows only one thread at a time into a protected section. A bounded worker pool handles network transfers and filesystem work outside that section.

The coordinator serializes publication, action-result commits, read-pin acquisition, and victim selection. SQLite transactions make the persistent portion atomic. This sacrifices some potential metadata throughput in exchange for a design whose correctness is easier to verify. Measure contention before introducing more locks.

Each digest also has an operation mutex for filesystem publication and deletion. If an operation needs both locks, acquire the digest mutex first and the coordinator second. No code may acquire a digest mutex while holding the coordinator. Operations needing several digest locks acquire them in sorted digest order.

Implementation note: the initial server uses an even simpler version of this rule: the coordinator also covers the final rename, unlink, and directory synchronization. It therefore serializes publication and deletion across all digests without separate digest mutexes. Streaming and hashing remain outside the lock. This preserves the safety rules but may limit throughput. Introduce the per-digest split only after measuring coordinator contention; the first implementation's tests and benchmark results must identify which locking scheme they use.

Directory traversal pins each metadata blob while reading it, then parses the bytes without holding the coordinator. After collecting the complete dependency set, validate every dependency again and commit the result while holding the coordinator. If eviction removed a dependency during traversal, reject the update instead of publishing an incomplete result. This keeps traversal from pinning an arbitrarily large graph for its whole duration, at the cost of occasionally rejecting an update under pressure. A temporary pin set covering the full traversal is a later optimization if measured rejection rates justify it.

### Blob lifecycle

```mermaid
stateDiagram-v2
    [*] --> Staging: reserve capacity and accept bytes
    Staging --> Available: verify, sync, rename, sync directory, index
    Staging --> Absent: invalid, expired, or abandoned
    Available --> Deleting: no surviving references or protections
    Deleting --> Absent: unlink, sync directory, remove metadata
    Absent --> Staging: a later upload
```

`Staging` describes an upload session, not a completed CAS entry. Only `Available` blobs can satisfy a lookup. An already available digest can have duplicate uploads in progress; those sessions do not create another completed entry.

### Publication

1. Reserve capacity for the declared blob size before accepting its bytes.
2. Write a temporary file while checking the size and SHA-256 hash.
3. Synchronize the temporary file to disk.
4. Under the digest mutex, check whether an available copy already exists. If so, discard the duplicate temporary file and release its reservation.
5. Otherwise rename the verified file into its final location on the same filesystem and synchronize the containing directory.
6. Commit its available metadata under the coordinator, converting the staging reservation into stored-byte accounting without charging twice.
7. Acknowledge completion only after these steps succeed.

If the process dies between rename and indexing, startup discovers an orphan file. That is recoverable; acknowledging a blob before its bytes are durable would be worse.

### Reads and deletion

A read briefly increments an in-memory pin count through the coordinator, then opens and streams the file without holding the coordinator. Eviction cannot select pinned blobs. Release the pin on completion, cancellation, or error.

**Decision: defer unlinking while any reader is active.** This is simpler than unlinking immediately and tracking disk space still held by open file descriptors. Pinned files remain charged to the budget. A 120-second no-progress timeout prevents a stalled reader from pinning storage indefinitely; progressing large reads may continue.

Eviction removes selected action results and dependency rows transactionally, marking newly reclaimable blobs `Deleting`. It then unlinks those files under their digest mutexes, syncs directories, and removes their metadata. A failed unlink remains charged and is retried. Uploads for the same digest wait for deletion to finish before publishing a new copy.

### Publishing and serving action results

Collect and pin the full dependency set, then commit the result and its dependency rows in one transaction. Replacing a result swaps its dependency rows atomically. Release temporary pins afterward. Unsupported or incomplete dependencies cause a rejected update, not a partial result.

On a lookup, check availability and extend all dependency grace deadlines to at least `now + 60 seconds` before returning a hit. An action is ineligible for eviction during that same window. Upload publication gives otherwise unreferenced blobs five minutes of protection so the action result has time to arrive.

These are bounded protections, not permanent reservations. A client waiting beyond the grace window may encounter a missing blob and must follow the pinned client's supported recovery behavior. Test that behavior explicitly; do not claim all delayed downloads are guaranteed.

## 8. Exactly what the disk budget means

Use a configurable **payload budget** for completed blob bytes plus full-size reservations for staging uploads. Reserving the full declared size prevents several simultaneous uploads from each believing the same free space is theirs.

For example, with a 10 GiB payload budget, 8 GiB of completed blobs and two 1 GiB upload reservations consume the entire budget, even if those uploads have only sent a few bytes so far.

Metadata, filesystem allocation overhead, and operational logs are outside that payload budget, but they are not unlimited. Reserve a separate 1 GiB metadata allowance per server, limit serialized action results to 4 MiB, cap action entries at 100,000 and dependency rows at 2,000,000, and rotate diagnostic logs at 100 MiB total. Monitor database plus journal size, checkpoint the journal, and reject metadata-growing writes when its allowance is exhausted. Avoid long database read transactions that prevent checkpoints.

Payload byte accounting is a logical bound, not an exact promise about filesystem blocks. Before every admission, also require at least 512 MiB of physical free space after the proposed reservation. Run on a dedicated volume with enough capacity for payload, metadata allowance, overhead, and this free-space floor. The OS may still report disk errors; handle them as failed writes without publishing partial data.

Admission decisions:

- A blob larger than the entire payload budget is rejected immediately with `RESOURCE_EXHAUSTED`; retry hints distinguish temporary pressure from a configured hard limit.
- Evict unreferenced, unprotected blobs first, then eligible action results according to the selected policy.
- Never evict referenced blobs independently of their action results, or protected/pinned blobs to admit a write.
- If capacity still cannot be reserved, reject the write with `RESOURCE_EXHAUSTED`. For temporary pressure include retry information; the wrapper does not retry a known oversized blob indefinitely.
- Limit active streams to 32 and staging reservations to 20% of the payload budget, with one upload allowed up to the whole payload budget when no other staging reservation exists. An oversized reservation may temporarily exclude other uploads.
- Use bounded 256 KiB stream buffers. Cap each batch request and response payload at 4 MiB and advertise protocol limits accordingly. Never buffer a whole large artifact in RAM.

These limits may reduce hit rate under pressure. That is preferable to running out of memory or filling the filesystem.

## 9. Eviction policy: baseline and proposed improvement

**Eviction** means intentionally removing cached data to make room. LRU means least recently used: remove the oldest eligible action first. Initially, order never-hit actions by publication time. Both policies use the same dependency safety rules and grace periods.

### Measuring execution cost

The wrapper records local execution durations from Bazel's execution log/profile. Collect cost observations during unmeasured seed runs before comparing policies.

For the pinned Bazel 7.4.1 client, join observations by run ID and the action-cache digest included in its execution log. The [pinned log schema](https://github.com/bazelbuild/bazel/blob/7.4.1/src/main/protobuf/spawn.proto) identifies this digest and distinguishes subprocess execution time from queue and transfer time. The initial fixture confirms that all four local compile/link records match actual central action-cache keys. This direct identity is preferable to guessing from output filenames.

Use only successful executions by known local runners, excluding remote and disk cache hits. Reject repeated records for the same action within a run as ambiguous rather than arbitrarily choosing a duration. Preserve raw logs and join evidence. A future client that omits action digests may use a separately validated, unique output-path signature as a fallback; the first collector does not guess when the digest is missing.

Use the log's `executionWallTime`, excluding queue wait and downloads. The first valid duration initializes the estimate. Subsequent observations use:

```text
estimated_seconds = 0.8 * previous_estimate + 0.2 * observed_seconds
```

This smoothing reduces the influence of a single noisy run. Durations belong to the exact action digest; changing inputs usually produces a new digest. Seed each evaluated action's cost from information available before its measured reuse, never from a future build. The main experiment freezes cost estimates after seeding; online cost learning is a separate experiment.

Report timing coverage both by action count and by observed local execution time. If the join is unreliable, fix it before using cost-aware results as evidence.

### Estimating reuse

Use a decayed hit score with a 24-hour half-life:

```text
decayed_hits = stored_hits * 2 ** (-elapsed_seconds / 86400)
on a usable lookup: stored_hits = decayed_hits + 1
reuse_weight = 0.25 + decayed_hits
value = reuse_weight * estimated_seconds
```

The 0.25 gives a newly admitted action some value. The reuse weight is a heuristic, not a calibrated probability or literal prediction of future hit count. A usable lookup means the result's dependencies passed validation; it does not prove the client consumed every output.

### Choosing victims

Inspect the 128 oldest eligible actions. Evaluate individual actions and all prefixes of that ordered list. A prefix means the oldest action, then the oldest two, then the oldest three, and so on.

For each candidate group:

```text
reclaimable_bytes = sizes of distinct blobs with no references outside the group
                    and no active pins or protections
score = sum(action values in the group) / reclaimable_bytes
```

Ignore groups reclaiming zero bytes. Choose the lowest score, break ties by oldest action, remove the group, and repeat until the required reservation fits. This is a bounded heuristic, not a globally optimal solver.

If any action in a group lacks a valid execution estimate, exclude that group from cost scoring. If no group can be scored, use LRU. If the bounded window contains no reclaimable group, extend ordinary LRU removal beyond it until space is reclaimed or eligible actions are exhausted. Record fallback frequency and zero-byte removals. Dependency rows indexed by blob let us calculate which references survive outside each group.

Example: actions A and B both reference the same 50 MiB blob. Removing A alone frees zero bytes. Removing both can free 50 MiB. Count that blob once and sum both actions' lost value.

### Why saved execution time is not the final result

Build actions run in parallel. Avoiding ten seconds of compilation may save little wall-clock time if another action is still running. An action on the **critical path**, the chain that determines when the whole build can finish, can matter much more.

Large outputs also take time to download. Our first policy deliberately uses execution cost as a simple approximation. Measure actual build time, transfer bytes, and local action time separately. Investigate disagreements using build profiles. Critical-path weighting and transfer-cost adjustment are possible later experiments, not unproven features of version one.

## 10. Edge cache and prewarming extension

The edge is a read-through blob cache: read locally when possible; otherwise fetch from central and retain a verified copy. It forwards action lookups and uploads to central. Forwarded uploads succeed only when central acknowledges them; the edge does not pretend an upstream failure was a successful write.

Keep action results authoritative at central. Otherwise, edge and central would need an additional policy for coordinating stale results with deleted dependencies.

### Fill behavior

Use one in-flight upstream fill per digest. If two readers need the same missing file, both wait for that fill rather than downloading twice. Waiting readers have independent cancellation; one disappearing reader does not cancel a fill still needed by another.

**Decision: store and verify a whole fill before serving its bytes.** This adds latency for a large edge miss, but lets every consumer receive validated data and simplifies sharing a prefetch with live demand. Stream-through forwarding is deferred until measurements justify the extra complexity.

If edge space cannot be reserved, bypass local storage and proxy the requested bytes from central. In bypass mode, the runner retains responsibility for verifying the downloaded digest; the edge never records that stream as a verified resident blob. Count bypasses separately. This prevents an edge capacity problem from making an otherwise available central blob unreachable.

### Traces and prediction

A trace lists the distinct blobs actually requested by Bazel, including edge hits, in first-request order. Prefetch requests themselves never enter the demand trace. Trace keys contain repository identity, sorted targets, platform, toolchain fingerprint, and normalized build flags. The source commit is recorded but excluded from the key so yesterday's trace can help after a small edit.

Keep the last successful trace per key. The wrapper starts prewarming during normal runner setup, without adding a deliberate wait before Bazel. Skip resident blobs and attempt early trace entries first.

Default prefetch limits are two concurrent fills, 20% of the configured upstream bandwidth, and total bytes per run no greater than 10% of the edge payload budget. Reserve eight additional foreground fill slots. The implementation gives each background transfer 10% of the configured link rate and paces application chunks against elapsed transfer time. Two such transfers stay within the configured combined share without maintaining a separate token-bucket scheduler. Transport buffering means this is not a hard on-wire QoS guarantee; use operating-system shaping for controlled WAN experiments.

When demand needs a queued digest, promote it. When demand joins an active prefetch, remove background throttling for that transfer. The same transfer continues, so the bytes are not fetched again. Stop scheduling background work when foreground requests are queued.

Unused prefetched blobs are the first eviction victims. A foreground request promotes a prefetched blob into ordinary edge LRU. Edge eviction is by blob, because the edge does not own action-result dependency sets.

Measure prefetched bytes consumed during their originating run, consumed later, evicted unused, and still unused at run end separately. A run ending does not prove its remaining prefetched bytes will never be useful.

## 11. CI wrapper and run attribution

Use a small project-specific gRPC control service alongside the standard cache API. Bind it to a private interface in the demo. Keep it separate from Bazel's protocol so unmodified Bazel remains usable.

| Control call | Behavior |
| --- | --- |
| `BeginRun` | Takes run ID, repository, targets, configuration fingerprint, and commit. Returns a run-specific cache endpoint. Starts edge prewarming if enabled. |
| `HeartbeatRun` | Renews the run session every 30 seconds. |
| `SubmitObservations` | Sends uniquely identified execution observations to central; duplicate IDs are ignored rather than smoothed twice. |
| `EndRun` | Records success/failure, stops background work, and finalizes metrics. Only a successful run replaces the reusable trace. |

Run IDs are UUIDs. The edge creates a dedicated cache listener on an OS-allocated
ephemeral port. The listener binds requests to that run without optional Bazel
metadata. The edge permits one active instrumented run; a second distinct
`BeginRun` receives `RESOURCE_EXHAUSTED`. A retry of an active run returns its
existing endpoint. Central exposes timing ingestion, not its own build-run
listeners. The experiment isolates each central process and captures its final
counters; it does not currently propagate per-run headers upstream. Timing identity
comes directly from the action digest in the execution log.

An ordinary noninstrumented endpoint remains available. Benchmarks allocate fresh
processes, ports and directories and do not send unrelated traffic to those
processes. Operational isolation, rather than a second endpoint-admission gate,
is the current way to keep unrelated clients out of measurements.

The wrapper launches Bazel with the returned endpoint, records output/exit status,
and ends the run. Experiment seeding separately collects and submits observations
before freezing estimates. If heartbeats stop for two minutes, abandon the run,
close its listener, and cancel background work. Completed verified blobs remain
reusable, but an abandoned run does not replace the successful trace.

At `EndRun`, cancel background work that has no live demand and stop admitting new requests for that run. Existing foreground requests drain up to their deadlines before releasing the session. Multiple simultaneous builds require a later design extension and are not silently supported by sharing one trace.

## 12. Failures, restarts, and security

| Situation | Chosen behavior |
| --- | --- |
| Invalid resource name, offset, size, or hash | Return the protocol-appropriate error; never publish invalid bytes. A bad finalized upload loses its staging file. |
| Cache entry absent | Return a normal miss (`NOT_FOUND` for an action lookup), not a server outage. |
| Central unavailable | Edge forwards an availability error for central-dependent operations. It can still serve resident blob reads, but cannot resolve new action lookups offline. |
| Edge disk full | Background fills fail without bypass; foreground reads may bypass local storage. Forward writes to central. |
| Central full | Evict eligible data; otherwise reject new writes. Existing available reads continue. |
| Dependency disappears unexpectedly | Invalidate affected results and return misses on subsequent lookups; record an integrity incident. An already-running read may fail. |
| Process stops | Network operations fail. Recover disk state before accepting new traffic. |
| Prefetch digest missing upstream | Count a prediction miss and continue. Do not fail the build. |
| Build fails or is canceled | Stop its prefetch work, preserve verified cache contents, and retain the previous successful trace. |

The default benchmark treats unexpected cache/network errors as failed trials, not as ordinary cache misses. For practical CI, the wrapper may offer one explicit fallback mode: rerun the build without remote caching after infrastructure failure. Record both attempts in end-to-end time; never hide fallback cost. Correctness of the source build remains Bazel's responsibility.

### Startup recovery

Before exposing a healthy endpoint:

1. Acquire the exclusive directory lock and open/check the database.
2. Discard incomplete staging files; unfinished uploads must restart.
3. Finish `Deleting` records and account for failed deletions.
4. Remove orphan final files that have no available metadata row. A previously acknowledged blob must already have had its metadata committed; this primarily cleans interrupted publications.
5. Mark missing indexed blobs unavailable and invalidate dependent results.
6. Recompute byte accounting from disk and database state. Expire run sessions and temporary protections, because their clients have lost their connections.

Do not rehash the entire cache on every startup. Verify blobs on upload and edge fill, check existence and size during reconciliation, and provide an explicit integrity-scrub command that rehashes stored files. Corruption found during a scrub invalidates dependent results and removes the bad blob under the normal deletion rules. Hash verification cannot establish that an authorized writer supplied the correct result for an action; writers must be trusted.

Plaintext transport is allowed only on unauthenticated loopback for local development. Shared deployment requires TLS and authenticated access, with separate read and write permissions. Bearer tokens travel only over TLS. Run-specific ports are attribution, not authentication. Never log credentials or blob contents.

## 13. Implementation stages and acceptance criteria

### Stage 0: establish compatibility and a useful experiment

Create the pinned build environment, a multi-library C++ fixture, and a log parser. Run seed builds to examine action costs, artifact sizes, and reuse across edits. Select two real C++ workloads with different output/cost distributions and freeze their commit sequences before policy comparison. If timing joins or workload reuse are inadequate, resolve that now.

**Complete when:** the environment is reproducible, timing joins are validated on the fixture, and the chosen workloads create measurable storage pressure without changing the workload to favor the proposed policy.

### Stage 1: a correct central cache

Implement the protocol adapter, streaming verified blob store, SQLite action cache, run binding, and capacity admission. Add the coordinator and lifecycle rules immediately; do not bolt concurrency safety on after the policy exists.

**Complete when:** two clean Bazel output bases share outputs, a leaf edit preserves unaffected hits, duplicate and resumed uploads work, and unfinished or incorrectly hashed uploads never become readable as completed blobs.

### Stage 2: safe LRU and restart recovery

Implement dependency traversal, reference-aware LRU, pins, grace periods, metadata limits, and startup reconciliation. Build deterministic failure injection points around sync, rename, transaction commit, and unlink.

**Complete when:** tests demonstrate shared-blob preservation, delayed reads within grace, rejection under protected-capacity exhaustion, cancellation cleanup, and recovery at every injected crash boundary. Compare deterministic fixture outputs with a clean uncached build. Run concurrency scenarios under ThreadSanitizer where supported.

### Stage 3: cost policy and central-cache evaluation

Implement timing submission, smoothing, decayed reuse, bounded group scoring, LRU fallback, and decision logs. Retain the same executable with a policy configuration switch to isolate the policy change.

**Complete when:** the shared-blob fixture produces explainable different choices, both real workloads have reproducible comparisons across budgets, and the report includes conoverhead, timing coverage, and losing cases. This completes the main project.

### Stage 4: edge and prewarming

Reuse verified blob storage, implement coalesced read-through fills, traces, run control, scheduling limits, and useful/wasted-byte accounting.

**Complete when:** one demand and prefetch for the same digest share one fill, live demand outranks background work, central absence does not turn into fabricated hits, and a source edit demonstrates prediction waste without corrupting outputs.

### Stage 5: combined experiments and demonstration

Run the original four combinations: LRU/off, cost/off, LRU/on, cost/on. Keep the edge enabled in all four so only the selected factors change. Add direct-central measurements to quantify edge overhead separately.

**Complete when:** one documented command reproduces the fixture experiment and generates a report; real-workload commands, snapshots, logs, versions, and limitations are supplied. Include one interrupted transfer and one process restart in the final correctness demonstration.

## 14. Benchmark rules and what we will report

Use the project's own LRU as the primary controlled baseline. Add a pinned existing server such as [bazel-remote](https://github.com/buchgr/bazel-remote) as an external reference for integration and throughput. Its storage and eviction semantics differ, so do not claim a pure policy comparison from that result.

For each workload, define a reference footprint as the distinct CAS bytes from the frozen seed/commit sequence. Evaluate payload budgets at 25%, 50%, and 100% of that footprint. Include cold, repeated, leaf-edit, and competing-commit scenarios. Define the seed actions, available timing observations, trace inputs, and logical time schedule in the experiment manifest.

Restore equivalent logical state before paired trials. Take snapshots only after quiescing requests and closing the database cleanly, or use SQLite's backup facilities; never copy a live database file alone. Use a benchmark clock for reuse decay and protection deadlines so restoring a snapshot does not accidentally expire one policy's protections but not another's. Production uses normal clock handling; this controlled clock is for repeatable experiments.

Use ten paired trials per main configuration, randomize configuration order, and report median, interquartile range, and paired differences. Do not report p95 from ten trials. Freeze machine resources, build parallelism, container images, and network conditions. Keep OS page-cache handling consistent and state whether these caches are warm; a fresh Bazel output base alone does not imply cold operating-system caches.

For edge experiments use a slow-link profile of 50 ms round-trip latency and 100 Mbit/s, and a fast-link profile of 1 ms and 1 Gbit/s. These are controlled scenarios, not claims about every CI network. Record actual observed throughput and shaping configuration.

Primary time runs from `BeginRun` through setup and build completion, so prewarming is not credited with free time outside the measurement. Also report Bazel-only time and setup time separately. Never add an artificial prefetch wait.

Report:

- End-to-end and Bazel-only elapsed time.
- Local execution time and action count, usable action hits, and timing coverage.
- Foreground upstream bytes, all upstream bytes including prefetch, edge hit bytes, and bypasses.
- Prefetch bytes used in the originating run, used later, evicted unused, and still unused.
- Bytes reclaimed, group sizes, LRU fallbacks, and eviction/coordinator latency.
- Peak memory, CPU usage, staging reservations, payload usage, metadata usage, and rejected writes.
- Correctness failures, interrupted operations, abandoned runs, and fallback builds.

No minimum speedup is a completion requirement. A successful report establishes correctness and a reproducible explanation of the measured outcomes. The strongest final presentation connects a specific eviction or prefetch decision to a changed build timeline, including cases where saved work did not reduce completion time.

## 15. Suggested code organization

```text
src/
  protocol/       Standard Bazel RPC adapters and validation
  storage/        Verified files, reservations, pins, and recovery
  metadata/       SQLite schema and transactions
  policy/         LRU and cost-aware victim selection
  central/        Central server composition
  edge/           Read-through fills, traces, and prefetch scheduler
  control/        Run sessions and observation ingestion
tools/
  ci_wrapper/     Launches builds and collects observations
  benchmark/      Snapshots, network scenarios, and reports
tests/
  fixture/        Small Bazel C++ project
  integration/    Real-client and failure-injection scenarios
docs/            Experiment manifests and measured results
```

Keep policy selection separate from storage safety. A policy proposes victims; the coordinator revalidates their eligibility before applying them. Neither policy is allowed to bypass pins, references, or durability rules. This boundary lets us change the experiment without rewriting the part that protects the data.
