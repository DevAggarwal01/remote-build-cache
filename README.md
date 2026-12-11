# Remote build cache

A C++20 Bazel remote-cache project exploring eviction based on the build work an artifact saves. See the [project design](remote-build-cache-project-design.md) for the architecture and beginner-friendly explanations.

## Current implementation

The implementation provides a central gRPC cache: capabilities, action-result lookup/update, CAS existence and batch operations, directory traversal, and resumable ByteStream reads/writes. Blobs are SHA-256 verified, synced, and atomically published. SQLite records results and their complete output dependencies. Dependency-aware action LRU reclaims space without deleting blobs shared by surviving results. Active readers pin files, and action hits protect follow-up downloads for 60 seconds. Startup finishes interrupted deletions, removes abandoned uploads and unindexed files, and invalidates results with missing dependencies. One process owns a cache directory.

The central server now supports LRU or rebuild-cost-aware eviction, idempotent timing ingestion, frozen benchmark estimates, TLS and read/write roles, metadata quotas, stream no-progress cancellation, and offline corruption scrubbing. Edge mode adds verified read-through storage, coalesced fills, dedicated build-run listeners, leased run control, bounded trace-based prewarming, foreground promotion, and cancellation. Plaintext is restricted to unauthenticated loopback. Uploads can still be rejected when protected/pinned data prevents safe reclamation; this is reported rather than bypassing the safety rules.

See [deployment and security](docs/deployment.md), [implementation status](docs/implementation-status.md), and [experiments](docs/experiments.md). Docker/Compose and CI definitions are included; native execution is the verified deployment path. Full controlled-WAN research measurements are not claimed complete.

The coordinator currently serializes final file publication/deletion and their synchronization with metadata updates. Streaming and hashing run outside that lock. This conservative starting point prioritizes correctness; lock contention must be measured before drawing throughput conclusions.

## Build and test

Reference platform: Linux x86-64 with Clang, CMake 3.25+, Ninja, Git, curl, Python 3, and standard C/C++ build tools. First-time dependency builds require network access, several GiB of disk, and patience. The default two build jobs limit memory usage. Dependencies remain under `.deps/` and `build/`; vcpkg may also use its normal user-level binary cache. No system package installation is required by the bootstrap script.

```bash
bash tools/bootstrap.sh
cmake --preset dev
cmake --build --preset dev
ctest --preset dev
```

The checked-in dependency manifest and [source pins](dependencies.lock.json) select the C++ libraries, protocol definitions, and Bazel client. The bootstrap verifies the Bazel executable's SHA-256. A different existing dependency checkout is rejected rather than overwritten.

For a faster storage-only build using installed OpenSSL, SQLite, and GoogleTest development packages:

```bash
cmake --preset core
cmake --build --preset core
ctest --preset core
```

This second route tests storage without downloading gRPC and is not the pinned reference build. To check storage with memory/undefined-behavior diagnostics, add `-DRBC_SANITIZE=ON` to a separate CMake build directory.

## Run the central cache

```bash
./build/dev/rbc_server --root out/cache --listen 127.0.0.1:9092 --budget-bytes 1073741824
```

In a Bazel workspace, use the following flags. If Bazel is not on your `PATH`, the bootstrap's pinned executable is `.deps/bazel-7.4.1` under this project; substitute its absolute path for `bazel` below.

```bash
bazel build //:your_target \
  --remote_cache=grpc://127.0.0.1:9092 \
  --remote_instance_name=default \
  --remote_upload_local_results=true
```

Stop with Ctrl+C or SIGTERM. The server drains requests for up to five seconds and prints hit/miss, blob-transfer, and evicted-action counters. The cache directory persists across restarts. Do not modify it while the server runs. `--eviction off` disables automatic eviction for comparison or debugging.

Uploads reserve their full declared size against the payload budget. By default the server also preserves 512 MiB of physical free space. `--free-space-floor-bytes` changes that floor for isolated tests. At most 32 heavy cache handlers (streams, batches, and action-result reads/updates) and 64 incomplete upload sessions are admitted. Disconnected sessions expire after ten minutes; unfinished sessions do not survive server restart. Newly uploaded blobs have five minutes of protection until a result references them; committing that result ends their pre-result protection. Restart clears temporary grace/protection windows because existing connections have ended. The process must outlive its storage readers and uploads.

## Real Bazel integration check

```bash
python3 tools/bazel_smoke.py
```

The script launches a server on an allocated loopback port and builds the C++ fixture three times with separate Bazel output bases: seed, warm, and after editing one source file. It checks executable output, verifies cache reuse for unaffected actions, and verifies that all four seed action timings join directly to uploaded action digests. Source edits occur in an isolated copy. Logs and JSON measurements remain in `out/integration/` for inspection. Bazel may download its own toolchain support repositories on first use, so that initial run also needs network access.

`tools/execution_observations.py` extracts successful local subprocess durations from the pinned Bazel JSON logs. It excludes cache hits and remote executions, rejects ambiguous repeated actions, and optionally verifies membership in a read-only cache index. For example:

```bash
python3 tools/execution_observations.py \
  --input out/integration/YOUR_RUN/seed-execution.json \
  --run-id YOUR_RUN \
  --action-index out/integration/YOUR_RUN/cache/index.sqlite
```

Start the central server with `--accept-observations true` during an unmeasured seed phase, then submit the collector's JSON report with `rbc_admin --observations REPORT --address HOST:PORT`. Restart without that flag before measuring: observation updates are rejected by default. `--eviction cost` selects the cost-aware policy; the default remains `lru`. Python tooling tests run alongside the C++ tests through CTest.

The smoke check establishes compatibility, not a performance claim. `tools/experiment.py` implements randomized paired comparisons with quiesced snapshots, fresh output bases, frozen seed costs, raw logs, medians/IQRs, and explicit cache-error outcomes. See [experiment instructions and interpretation](docs/experiments.md).

## Verification

Run `ctest --preset dev` for storage, protocol, edge, run-control, Python, and real TLS/role checks. Storage also has separate address/undefined-behavior and concurrency-sanitizer builds. The [status document](docs/implementation-status.md) records the latest verified counts and limitations.

The real Bazel fixture produces zero remote hits while seeding, four hits from a fresh repeated build, and two hits after a leaf edit. The executable prints `42`, `42`, and `43`, respectively. All four seed timings and both local timings after the edit match cached action digests; the repeated build produces no local-cost observations.

`python3 tools/tls_bazel_smoke.py` additionally checks real Bazel through an authenticated TLS edge and authenticated TLS central cache, using the scoped credential helper. It verifies four fresh-runner warm hits and the executable's output.
