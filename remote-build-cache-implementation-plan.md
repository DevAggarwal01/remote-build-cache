# Remote Build Cache Implementation Plan

For the beginner-friendly explanation, concrete architecture decisions, configuration defaults, and detailed acceptance criteria, see [the project design](remote-build-cache-project-design.md). That document is the implementation baseline where this outline leaves choices open; it prioritizes the central cache and its eviction experiments before the edge extension.

Build a C++20 gRPC cache for real Bazel builds. A central cache shares build results across CI runners and prioritizes results that save the most local build work. An edge cache near the runners uses recent build traces to fetch likely artifacts before Bazel requests them.

The first deployment uses one central server and one edge proxy. Run the demo with fresh Bazel runners and a controlled network link between the edge and central server. That gives both policies a measurable job and keeps deployment manageable.

## Architecture

```mermaid
flowchart LR
    CI["Bazel runners"] --> Edge["Edge gRPC proxy"]
    Edge --> Central["Central gRPC cache"]
    Edge --> Disk["Edge blob store"]
    Central --> Store["Central CAS and SQLite index"]
    Runner["CI run wrapper"] --> Edge
```

| Component | Responsibility |
| --- | --- |
| Bazel runners | Compute action digests, execute misses locally, and upload outputs and action results. |
| Edge proxy | Forward action-cache RPCs and writes, serve verified local CAS blobs, and fetch missing blobs from the central cache. |
| Central cache | Store action results and content-addressed blobs, enforce a byte budget, and control eviction. |
| CI run wrapper | Send the build configuration and run ID to the edge, trigger prewarming, and collect per-run metrics. |

Use C++20, CMake, gRPC, Protobuf, OpenSSL for SHA-256, SQLite for the central index, and Linux containers for the demo. Pin a Bazel release and a revision of the Remote Execution API protos. Use one cache instance and SHA-256 initially. Development traffic can stay on the private demo network. For shared CI, use authenticated writers and enable TLS at the endpoint.

## Milestone 1 — Get two real Bazel builds sharing artifacts

1. Generate gRPC stubs from the pinned protos. Implement `GetCapabilities`, `GetActionResult`, `UpdateActionResult`, CAS existence and batch operations, and ByteStream reads and writes. Start with uncompressed transfers. Trace the pinned Bazel client early to confirm its RPCs, capability negotiation, inline fields, and retry behavior.
2. Key CAS entries by instance and digest, including the declared byte size. Stream uploads to temporary files while computing SHA-256. Verify the hash and size, sync the file, and publish it atomically on the same filesystem. Coordinate publication per digest so duplicate uploads yield one stored file. Validate resource names before deriving paths.
3. Store serialized action results in SQLite. Use short transactions for metadata. Keep streaming, large file reads, and hashing outside the write transaction. Bound concurrent streams and staging bytes so retries and large artifacts fit within the server's disk and memory limits.
4. Add a small fixture with multiple independent C++ libraries and a link target. Seed the cache with one fresh runner and build from a second fresh output base using the same source, platform, and toolchain. Change one leaf source file and repeat.

**Done when** Bazel uses the server through its normal gRPC entry point, the second runner reuses artifacts, and the one-file edit preserves hits for unaffected actions. An unfinished or incorrectly hashed upload never appears as a completed blob. A verified, committed upload may remain available if its acknowledgment was lost during cancellation.

## Milestone 2 — Enforce the disk budget without breaking hits

Use a dependency index to represent a complete cached result. Track output-file digests, separately stored logs, and any directory metadata and file blobs needed to retrieve output directories. Cover the directory encodings used by the pinned client. Add these tables.

| Table | Fields that drive the design |
| --- | --- |
| `blobs` | Digest, size, state, last access, and grace deadline |
| `action_results` | Action digest, serialized result, last hit, reuse statistics, and optional observed execution cost |
| `action_blobs` | Unique pairs of action and blob digests, with a reverse index on blob digest |

- **Publish results.** Collect the unique dependencies and verify availability before committing the result and its dependency rows together. Serialize this check with eviction. Account for any action or command metadata expected by the pinned protocol and client. On replacement, swap the old and new dependency rows in the same transaction.
- **Serve results.** Return a miss when required blobs are absent. On a hit, extend a short grace period for the referenced blobs so Bazel can issue its follow-up reads. Open the file under the blob's coordination lock and hold the descriptor for the stream. Account for an unlinked file until its active reads close.
- **Evict by action recency for the baseline.** Reclaim old unreferenced blobs first. If more space is needed, remove the least recently used eligible action results and reclaim blobs whose last reference disappears. Protect recently uploaded blobs during the interval before their result arrives. If protected files and staged uploads exhaust the available budget, reject new writes with a retryable capacity response as appropriate to the RPC.
- **Recover across restarts.** Publish and sync blob files before indexing them. Mark a blob as deleting before unlinking, serialize deletion with republishing the same digest, and reconcile pending deletions, abandoned uploads, and orphan files on startup. Treat an action with a missing dependency as a miss.

**Done when** eviction preserves blobs shared by surviving actions, an action-cache hit followed by delayed reads survives an eviction sweep within the configured grace period, and restart tests cover interruption before publication and during deletion.

## Milestone 3 — Add rebuild-cost-aware eviction

The policy should keep actions that are both expensive to rebuild and likely to be reused. Estimate their value as **expected future hits × observed local execution time**. Compare the value lost by eviction with the bytes the candidate would actually free. A 50 MB blob referenced by two retained actions yields zero reclaimed bytes when only one of those actions is removed.

1. **Collect costs.** Use the benchmark harness to capture local action durations from Bazel execution logs or profiles. For the pinned Bazel 7.4.1 client, use the execution log's action-cache digest and run ID to join durations to uploaded results; the initial fixture validates all four action-digest matches. Use a unique output-path join only as a separately validated fallback for a client that lacks these digests. Record local subprocess execution duration, exclude cache hits, and use a smoothed estimate across runs. Use a recency-based fallback for actions with missing or ambiguous timings, and report timing coverage.
2. **Estimate reuse.** Start with a decayed recent hit count and a small default estimate for newly admitted actions. Count completed action-cache lookups that referenced available blobs. Keep the estimator fixed across benchmark runs.
3. **Choose victims under pressure.** Inspect a bounded set of the least recently used eligible actions. For candidates that free space, evict the one with the lowest estimated build work saved per reclaimed byte. When all candidates share their blobs, evaluate prefixes of the LRU candidates as groups, count each reclaimable blob once, and fall back to LRU if the bounded scan finds no candidate that reclaims space. Keep the LRU policy switch for comparison.
4. **Instrument decisions.** Record the estimated saved work, reclaimed bytes, selected policy, and duration of each eviction pass. Use actual run times to judge the policy.

**Done when** a fixture with cheap compile steps and slow code-generation or link steps demonstrates that the policies choose different victims under the same disk budget. Include a shared-blob case where removing one action alone frees no data.

## Milestone 4 — Add the edge cache and trace-based prewarming

Build a read-through CAS proxy. Forward action lookups and cache writes to the central server, and reuse the validated blob storage code at the edge. Serve both streamed and batch reads from the edge when possible. Keep the edge byte budget separate from the central budget.

1. **Record demand.** For each CI build, record digests and byte sizes actually requested by Bazel, including edge hits, in first-request order. Key the last successful trace by repository, target set, platform, and configuration so it can be reused after a source edit. Start with one active traced build per edge. Before enabling concurrent builds on a shared edge, verify reliable per-run attribution through client request metadata or an explicit runner-to-edge binding.
2. **Prefetch at CI start.** Have the CI wrapper tell the edge which build is starting while the runner sets up its checkout and toolchain. Read the most recent matching trace, skip resident blobs, and queue the earliest likely requests within configurable byte and concurrency limits. A missing upstream digest is a prefetch miss and has no effect on build execution.
3. **Protect foreground traffic.** Limit prefetch bandwidth and keep transfer slots available for live reads. Coalesce concurrent fill requests by digest. If a live request needs a queued prefetch, move it to the foreground. If the transfer has already started, share it and give it foreground priority. Publish fills only after size and digest verification.
4. **Account for wasted prefetches.** Tag prefetched blobs until Bazel requests them, then promote them into ordinary edge LRU. Evict unused prefetched blobs first. Track bytes requested by Bazel, bytes fetched from upstream, prefetch bytes served to builds, and prefetch bytes evicted unused.

**Done when** a repeated build consumes prefetched blobs over a controlled slow upstream link, a one-file edit can produce measurable prefetch waste, and overlapping demand and prefetch for one digest cause one upstream fill.

## Milestone 5 — Benchmark both features together

Use a real Bazel C++ repository for the end-to-end demo and the fixture for controlled experiments. Include repeated builds, builds after a leaf edit, and builds where several commits compete for central storage. Use a controlled link between edge and central to vary latency and throughput. Include one fast-link run to see whether prewarming overhead matters when transfers are cheap.

| Run | Central eviction | Edge prewarming |
| --- | --- | --- |
| A | Action-level LRU | Off |
| B | Rebuild-cost-aware | Off |
| C | Action-level LRU | On |
| D | Rebuild-cost-aware | On |

For every configuration, restore equivalent initial cache state and replay the same seed builds, trace inputs, and commit sequence. Leave the edge enabled in all four runs. Fix both storage budgets, network settings, and build parallelism. Use fresh Bazel output bases for measured builds. Report checkout or setup time if prefetch runs during setup, and avoid adding an artificial prefetch wait to the measured build. Run multiple trials and report median build time and spread. Report p95 only with enough repeated runs to make it meaningful.

Track end-to-end build time as the primary metric, with local action time and count, usable action hits, foreground upstream bytes, total upstream bytes including prefetch, useful prefetch bytes, and eviction outcomes. Compare B with A for the eviction policy, C with A for prewarming, and D with B to see whether prewarming still helps once the central cache retains more expensive results. For correctness, compare deterministic fixture outputs against a clean uncached build and run a final demo with one process restart and one interrupted transfer.

## References

- [Bazel remote caching documentation](https://bazel.build/remote/caching)
- [Remote Execution API v2 protocol](https://github.com/bazelbuild/remote-apis/blob/main/build/bazel/remote/execution/v2/remote_execution.proto)
