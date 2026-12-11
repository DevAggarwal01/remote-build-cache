# Implementation status

The working project is a central Bazel cache plus an optional nearby edge cache.
The central cache decides which complete build results to retain. The edge keeps
verified copies of files and predicts which ones the next build might request.
Neither server compiles code: a cache miss sends work back to Bazel's compiler.

## Implemented

- Bazel-compatible gRPC capabilities, action cache, content-addressed storage,
  directory traversal, batch operations, and resumable ByteStream transfers.
- Streaming SHA-256 verification, whole-upload reservations, atomic publication,
  synchronized files/directories, SQLite transactions and recovery, process ownership,
  reader pins, delayed-download grace, shared-output dependency tracking, and scrub.
- Dependency-aware LRU and a bounded cost-aware policy: 128 eligible actions,
  individual/prefix groups, actual reclaimable unique bytes, smoothed local execution
  costs, decayed reuse, exclusion of unknown costs, and safe LRU fallback.
- Exact action-digest timing joins from the pinned Bazel logs; writer-authorized,
  idempotent observation ingestion; estimates frozen by default during evaluation.
- TLS on both hops, authenticated read/write roles, secret files, scoped Bazel
  credential helper, loopback-only plaintext, quotas, staging limits and timeouts.
- Verified whole-file edge fills, foreground capacity bypass, same-digest coalescing,
  local blob LRU, and unused-prefetch-first reclamation.
- Dedicated per-run listeners, UUIDs, one run at a time, heartbeats/expiry,
  last-successful traces grouped without commit, two bounded background fills,
  pacing, foreground promotion, cancellation, and prefetch provenance accounting.
- Build wrapper, native integration demos, paired snapshot-restored experiment
  runner, two pinned public C++ workloads, deployment definitions and CI workflow.

## Deliberate implementation decisions

Use one coordinator for SQLite and publication/deletion rather than splitting
locks before contention is measured. Hashing and network transfer run outside it.
Use CLI flags/Compose rather than maintaining a second JSON configuration parser.
Use bounded chunk pacing rather than a general background scheduler. Keep each
run's demand trace in memory, persist only the last successful trace in SQLite,
and retain raw timing provenance in experiment JSON. There is no need for a
second `run_actions` database table that duplicates those records.

The database schema is migrated transactionally through version 4. Newer unknown
versions are rejected. Starting with a smaller payload budget performs safe
eviction before accepting requests; an impossible budget fails startup.

## Verification and boundaries

All 44 CTest entries pass (42 C++ cases, nine Python tests in one suite, and one
real-process TLS/authorization check). The suite covers storage crash boundaries, resumable protocol behavior,
shared-file eviction, cost fallback, budget changes, corruption, permissions,
observation freezing, edge fills/bypass/coalescing, prefetch promotion/cancellation,
run listeners, and real TLS trust rejection. Python tests cover log parsing,
statistical summaries and credential scoping.

The real Bazel demo verifies seed/warm/leaf-edit hits of **0/4/2**, outputs
**42/42/43**, and exact timing joins. The two-hop authenticated TLS demo verifies
**0/4** seed/warm hits and output **42**. Sanitizer results and experiment details
are recorded in [experiments](experiments.md).

This is not a claim of production certification or a completed research paper.
Docker runtime verification is blocked by daemon permissions; Compose syntax is
validated, but the image and GitHub-hosted CI workflow have not been executed here.
Initial fast/slow byte-stream-emulated measurements supplement local loopback
results; they are not real-WAN measurements. A multi-commit real-repository replay
and a direct-central overhead arm remain experimental extensions, not hidden
completed results. See the exact scope and outcomes in [experiments](experiments.md).
See [deployment](deployment.md) for PKI, firewall, secret rotation and hard filesystem
quota responsibilities before using a shared deployment.
