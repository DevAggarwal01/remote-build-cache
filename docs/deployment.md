# Running the cache

## Local development

Start the central cache and an edge cache in two terminals:

```bash
./build/dev/rbc_server --root out/central --listen 127.0.0.1:9092 --eviction cost
./build/dev/rbc_server --root out/edge --listen 127.0.0.1:9093 --upstream 127.0.0.1:9092
```

This plaintext mode is intentionally restricted to unauthenticated loopback. It is
for a single trusted machine, not a shared production network. Bind failures and
invalid security configurations stop startup. Each cache directory has one owner.

## TLS and roles

TLS encrypts the connection and lets the runner verify the server's identity.
Role tokens decide what an authenticated runner may do. A reader can fetch data;
a writer can also upload results and control instrumented builds. Writers are
trusted: digest verification proves file identity, not that an action result was
produced by an honest compiler. Separate untrusted projects into separate cache
deployments; the current service deliberately has one instance, `default`.

Supply `--tls-cert`, `--tls-key`, and at least one of `--read-token-file` or
`--write-token-file`. Tokens must contain at least 32 non-whitespace characters;
generate random tokens, keep files private, and use distinct role tokens. Never
put keys/tokens in Git, logs, screenshots, or shared command history. Rotation
currently requires restarting the process. TLS does not automatically configure
firewalls, certificate issuance, expiration monitoring, secret distribution, or
backup encryption; those remain deployment responsibilities.

For a short-lived local TLS demo:

```bash
bash tools/generate_demo_credentials.sh
./build/dev/rbc_server --root out/central-tls --listen 127.0.0.1:9092 \
  --tls-cert out/credentials/cert.pem --tls-key out/credentials/key.pem \
  --read-token-file out/credentials/reader.token --write-token-file out/credentials/writer.token
```

For an edge's central connection, also supply `--upstream-ca` and
`--upstream-token-file`. Upstream plaintext is restricted to unauthenticated
loopback. Use certificates issued for the actual DNS names in non-demo deployments.

Bazel uses `grpcs://`, `--tls_certificate=CA_FILE`, and an authorization header or
credential helper. `run_build.py` uses the included executable credential helper;
the child environment contains a token-file path, not the token. The helper only
discloses credentials to the exact leased TLS authority. Do not substitute a literal
`--remote_header=authorization=Bearer ...` on shared hosts: that exposes the token
in the child process arguments. The credential helper must remain executable.

## Instrumented builds

Use `tools/run_build.py` with a JSON description containing repository, targets,
platform, toolchain, configuration, commit, and prefetch. Example:

```json
{
  "repository": "my-project",
  "targets": ["//:app"],
  "platform": "linux-x86_64",
  "toolchain": "clang-18",
  "configuration": "debug",
  "commit": "your-commit-id",
  "prefetch": true
}
```

```bash
python3 tools/run_build.py --address 127.0.0.1:9093 \
  --description run.json --output-dir out/my-run -- \
  /absolute/path/to/bazel build //:app --remote_download_outputs=all
```

The wrapper begins the run, immediately starts the build (no artificial warming
wait), sends heartbeats every 30 seconds, and ends the run. Each run gets a
separate cache listener, so its requests can be attributed without relying on
Bazel attaching optional metadata. Only one instrumented run is admitted per edge.
The lease expires after two minutes without a heartbeat. A failed/abandoned run
does not overwrite the last successful trace. The trace group deliberately omits
the commit, but includes the other configuration fields and sorted targets.

At most two background fills consume a combined configured 20% upstream rate and
admit at most 10% of the edge budget per run. Configure the actual provisioned
link rate with `--upstream-bytes-per-second` (default 12,500,000 = 100 Mbit/s).
Pacing happens at application chunk boundaries; transport buffering means it is
not a substitute for operating-system link QoS. Foreground requests promote an
active matching prefetch and remove its background pacing. There are eight
foreground read slots. Full-cache foreground reads may bypass the edge; background
fills do not bypass. Unused prefetched blobs are reclaimed before ordinary LRU
orphans. Metrics distinguish bytes fetched, used in this run, used later, and
unused/evicted. Inline action-result bytes are forwarded and are not CAS-read trace
entries. No trace predicts changed outputs: every retrieved blob still has to
match the requested digest.

The configured bind host also applies to run listeners. For remote runners,
arrange firewall access to these ephemeral ports or deploy the edge beside the
runner; do not expose a broad port range without an explicit network-security plan.

## Containers

`Dockerfile` and `compose.yaml` describe a Linux-host-networked TLS demo. First
generate credentials, then run:

```bash
RBC_UID=$(id -u) RBC_GID=$(id -g) docker compose up --build
```

The containers run without capabilities, with a read-only root filesystem and
separate writable cache mounts. Host networking is deliberate so per-run ports
are reachable. These are deployment definitions, not a claim of a tested container
image: this session cannot access the installed Docker daemon's socket, and
noninteractive sudo requires a password. Compose syntax validation passes. Native process/TLS tests
are the verified path. Pin approved Ubuntu image digests and package mirrors for
an independently reproducible production image; the current Ubuntu tag is mutable.

## Maintenance and recovery

Stop a server with SIGTERM or Ctrl+C. It drains for up to five seconds. Do not copy
a live SQLite database/file tree as a backup: stop the process, copy the complete
directory, then restart. Recovery cleans up incomplete staging, interrupted
publication/deletion, and missing files before accepting requests. A smaller
configured budget is enforced at startup using the selected eviction policy.

An offline scrub additionally detects same-size corruption:

```bash
./build/dev/rbc_server --root out/central --scrub
```

Scrubbing deletes corrupt blobs and invalidates results that reference them. Those
cache entries are not recoverable from this cache; Bazel rebuilds them. Keep an
independent backup if cache retention matters. Do not run scrub against a live
owner; the directory lock refuses that operation. Scrub is intentionally explicit
because hashing all stored bytes can be expensive.

Payload budgeting includes upload reservations. Concurrent staging is limited to
20% of that budget; one larger upload may proceed alone. Metadata admits at most
100,000 actions and 2,000,000 dependency links, with 4 MiB per result. SQLite's main
database is capped below 1 GiB with a 64 MiB checkpoint/journal allowance. The WAL
allowance is a checkpoint target, not a strict filesystem quota: use an external
filesystem/container quota when a hard total-disk limit is required. Physical free
space has a separate 512 MiB default floor. Central heavy handlers are limited to
32, incomplete upload sessions to 64, and streams are cancelled after 120 seconds
without progress. Disconnected upload sessions expire after ten minutes.

Logging is limited to startup/shutdown counters and errors; there is no per-request
log file. Configure bounded retention in your process supervisor/container runtime.
CLI flags and checked-in Compose configuration are the configuration interface;
a second JSON configuration parser is not needed for this version.
