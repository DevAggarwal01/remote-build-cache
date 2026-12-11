#!/usr/bin/env python3
"""Paired, randomized, snapshot-restored LRU/cost × prefetch experiment on a Bazel workspace.

Uses the existing native toolchain and local network. WAN emulation is an external
deployment concern, not something this script silently changes on the host.
"""
import argparse
from contextlib import contextmanager
import hashlib
import json
import os
import pathlib
import platform
import random
import re
import shutil
import sqlite3
import statistics
import subprocess
import tempfile
import time
import sys

from execution_observations import collect, indexed_actions
from run_build import instrumented_build

PROFILES = {"local": (0, 12500000), "slow": (50, 12500000), "fast": (1, 125000000)}


@contextmanager
def link(address, artifacts, profile):
    if profile == "local":
        yield address
        return
    artifacts.mkdir(parents=True, exist_ok=True)
    path = artifacts / "link.log"
    rtt, rate = PROFILES[profile]
    with path.open("w") as log:
        process = subprocess.Popen([sys.executable, str(pathlib.Path(__file__).with_name("link_proxy.py")),
            "--upstream-port", address.rsplit(":", 1)[1], "--rtt-ms", str(rtt),
            "--bytes-per-second", str(rate)], stdout=log, stderr=subprocess.STDOUT)
        try:
            for _ in range(200):
                match = re.search(r"port=(\d+)", path.read_text())
                if match:
                    break
                if process.poll() is not None:
                    raise RuntimeError(path.read_text())
                time.sleep(.05)
            else:
                raise RuntimeError("link proxy startup timed out")
            yield "127.0.0.1:" + match[1]
        finally:
            process.terminate()
            process.wait(timeout=10)


@contextmanager
def server(binary, root, artifacts, *flags):
    artifacts.mkdir(parents=True, exist_ok=True)
    path = artifacts / "server.log"
    with path.open("w") as log:
        process = subprocess.Popen([str(binary), "--root", str(root), "--listen", "127.0.0.1:0",
                                    "--free-space-floor-bytes", "0", *map(str, flags)],
                                   stdout=log, stderr=subprocess.STDOUT)
        try:
            for _ in range(200):
                match = re.search(r"port=(\d+)", path.read_text())
                if match:
                    break
                if process.poll() is not None:
                    raise RuntimeError(path.read_text())
                time.sleep(.05)
            else:
                raise RuntimeError("cache startup timed out")
            yield "127.0.0.1:" + match[1]
        finally:
            process.terminate()
            try:
                process.wait(timeout=15)
            except subprocess.TimeoutExpired:
                process.kill(); process.wait()


def summary(values):
    ordered = sorted(values)
    quartiles = statistics.quantiles(ordered, n=4, method="inclusive") if len(ordered) > 1 else ordered * 3
    return {"n": len(values), "median_seconds": statistics.median(values),
            "q1_seconds": quartiles[0], "q3_seconds": quartiles[2]}


def main():
    project = pathlib.Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--workspace", type=pathlib.Path, default=project / "tests/fixture")
    parser.add_argument("--target", action="append", default=[])
    parser.add_argument("--bazel-arg", action="append", default=[])
    parser.add_argument("--label", default="fixture")
    parser.add_argument("--network-profile", choices=PROFILES, default="local")
    parser.add_argument("--server", type=pathlib.Path, default=project / "build/dev/rbc_server")
    parser.add_argument("--admin", type=pathlib.Path, default=project / "build/dev/rbc_admin")
    parser.add_argument("--bazel", type=pathlib.Path, default=project / ".deps/bazel-7.4.1")
    parser.add_argument("--trials", type=int, default=10)
    parser.add_argument("--budget-fraction", action="append", type=float)
    parser.add_argument("--random-seed", type=int, default=20261209)
    parser.add_argument("--output-dir", type=pathlib.Path, default=project / "out/experiments")
    args = parser.parse_args()
    if args.output_dir.resolve().is_relative_to(args.workspace.resolve()):
        parser.error("--output-dir must be outside the source workspace (avoid recursive self-copy)")
    if not any((args.workspace / name).is_file() for name in ("WORKSPACE", "WORKSPACE.bazel", "MODULE.bazel")):
        parser.error("--workspace must be a Bazel workspace root")
    if args.trials < 1:
        parser.error("trials must be positive")
    fractions = args.budget_fraction or [.25, .5, 1.0]
    if any(not 0 < value <= 1 for value in fractions):
        parser.error("budget fractions must be in (0,1]")
    targets = args.target or ["//:demo"]
    args.output_dir.mkdir(parents=True, exist_ok=True)
    root = pathlib.Path(tempfile.mkdtemp(prefix=args.label + "-", dir=args.output_dir.resolve()))
    print("Experiment artifacts:", root, flush=True)
    # Freeze executables as well as data: a developer rebuilding the project
    # during a long experiment must not change the implementation between pairs.
    for name in ("server", "admin"):
        source = getattr(args, name).resolve()
        before = source.stat()
        if not os.access(source, os.X_OK):
            raise RuntimeError("finish the build before starting an experiment: " + str(source))
        destination = root / ("rbc_" + name)
        shutil.copy2(source, destination)
        after = source.stat()
        if (before.st_size, before.st_mtime_ns) != (after.st_size, after.st_mtime_ns):
            raise RuntimeError("binary changed while snapshotting; finish the build and retry")
        setattr(args, name, destination)
    workspace = root / "workspace"
    shutil.copytree(args.workspace.resolve(), workspace, ignore=shutil.ignore_patterns("bazel-*", ".git"))
    digest = hashlib.sha256()
    for path in sorted(workspace.rglob("*")):
        if path.is_file():
            digest.update(str(path.relative_to(workspace)).encode()); digest.update(b"\0"); digest.update(path.read_bytes())
    common = [str(args.bazel.resolve()), "--batch", "--ignore_all_rc_files",
              "--host_jvm_args=-XX:ActiveProcessorCount=4", f"--output_user_root={root / 'bazel-user'}"]

    def command(label):
        return common + [f"--output_base={root / ('output-' + label)}", "build", *targets,
            "--enable_bzlmod=false", "--jobs=2", "--stamp=0", "--color=no", "--curses=no",
            "--remote_upload_local_results=true", "--remote_download_outputs=all",
            f"--repository_cache={project / 'out/bazel-repository-cache'}",
            f"--execution_log_json_file={root / (label + '-execution.json')}", *args.bazel_arg]

    description = {"repository": args.label + ":" + str(args.workspace.resolve()), "targets": targets,
        "platform": platform.platform(), "toolchain": "native:" + subprocess.check_output(["c++", "--version"], text=True).splitlines()[0],
        "configuration": json.dumps(args.bazel_arg), "commit": digest.hexdigest(), "prefetch": False}
    snapshot = root / "central-snapshot"
    trace_snapshot = root / "trace-snapshot"
    with server(args.server.resolve(), snapshot, root / "seed-server", "--budget-bytes", 1024**3,
                "--accept-observations", "true") as central:
        seed = command("seed") + ["--remote_cache=grpc://" + central, "--remote_instance_name=default"]
        with (root / "seed.log").open("w") as log:
            subprocess.run(seed, cwd=workspace, check=True, stdout=log, stderr=subprocess.STDOUT, timeout=1800)
        with (root / "seed-execution.json").open() as source:
            timing = collect(source, root.name + ":seed", indexed_actions(snapshot / "index.sqlite"))
        report = root / "seed-observations.json"; report.write_text(json.dumps(timing, indent=2) + "\n")
        imported = subprocess.check_output([str(args.admin.resolve()), "--address", central, "--observations", str(report)], text=True)
        (root / "ingestion.log").write_text(imported)
        with server(args.server.resolve(), trace_snapshot, root / "training-edge", "--budget-bytes", 1024**3,
                    "--upstream", central) as edge:
            training = instrumented_build(args.admin.resolve(), edge, description, command("training"),
                                          workspace, root / "training")
            if not training["success"]:
                raise RuntimeError("trace training failed")
    # Both processes are stopped before copying SQLite. Retain traces, not warm
    # payloads: every measured edge starts empty with the same prior-run knowledge.
    with sqlite3.connect(trace_snapshot / "index.sqlite") as db:
        db.execute("DELETE FROM blobs")
    paths = list((snapshot / "blobs").rglob("*"))
    footprint = sum(path.stat().st_size for path in paths if path.is_file())
    max_blob = max((path.stat().st_size for path in paths if path.is_file()), default=0)
    with args.server.open("rb") as binary:
        server_hash = hashlib.file_digest(binary, "sha256").hexdigest()
    manifest = {"schema_version": 1, "workspace_sha256": digest.hexdigest(), "server_sha256": server_hash, "description": description,
        "random_seed": args.random_seed, "trials": args.trials, "reference_bytes": footprint,
        "largest_blob_bytes": max_blob, "network": {"profile": args.network_profile,
            "emulator": "none" if args.network_profile == "local" else "userspace TCP byte-stream delay/rate proxy",
            "rtt_ms": PROFILES[args.network_profile][0], "bytes_per_second_per_direction": PROFILES[args.network_profile][1]},
        "page_cache": "warm/uncontrolled; order randomized",
        "timing_action_coverage": timing["action_count_coverage"], "timing_seconds_coverage": timing["timed_seconds_coverage"],
        "costs": "seed only, frozen during measured runs", "records": [], "skipped_budgets": []}
    rng = random.Random(args.random_seed)
    for fraction in fractions:
        budget = max(1, int(footprint * fraction))
        if budget < max_blob:
            manifest["skipped_budgets"].append({"fraction": fraction, "budget": budget,
                "reason": "largest indivisible artifact exceeds payload budget"})
            continue
        for trial in range(args.trials):
            configurations = [("lru", False), ("cost", False), ("lru", True), ("cost", True)]
            rng.shuffle(configurations)
            for policy, prefetch in configurations:
                label = f"f{fraction}-t{trial}-{policy}-p{int(prefetch)}"
                case = root / label
                central_root, edge_root = case / "central", case / "edge"
                shutil.copytree(snapshot, central_root); shutil.copytree(trace_snapshot, edge_root)
                with server(args.server.resolve(), central_root, case / "central-log",
                            "--budget-bytes", budget, "--eviction", policy) as central:
                    with link(central, case / "link", args.network_profile) as upstream:
                        with server(args.server.resolve(), edge_root, case / "edge-log", "--budget-bytes", max(footprint, 1024),
                                    "--upstream", upstream, "--upstream-bytes-per-second", PROFILES[args.network_profile][1]) as edge:
                            metrics = instrumented_build(args.admin.resolve(), edge, dict(description, prefetch=prefetch),
                                                         command(label), workspace, case / "run")
                log = (case / "run/build.log").read_text()
                metrics.update(policy=policy, prefetch=prefetch, trial=trial, fraction=fraction,
                    budget_bytes=budget, remote_hits=sum(map(int, re.findall(r"(\d+) remote cache hit", log))),
                    cache_error=any(re.search(r"remote cache|remote caching|remote_cache", line, re.I) and
                                    re.search(r"error|failed", line, re.I) for line in log.splitlines()))
                manifest["records"].append(metrics)
                print(json.dumps({key: metrics[key] for key in ("policy", "prefetch", "trial", "fraction", "success", "total_seconds")}), flush=True)
                (root / "results.json").write_text(json.dumps(manifest, indent=2) + "\n")
    summaries = {}
    paired = {}
    for fraction in fractions:
        for prefetch in (False, True):
            records = [item for item in manifest["records"] if item["fraction"] == fraction and
                       item["prefetch"] == prefetch and item["success"] and not item["cache_error"]]
            for policy in ("lru", "cost"):
                values = [item["total_seconds"] for item in records if item["policy"] == policy]
                if values:
                    summaries[f"{fraction}:{policy}:prefetch={prefetch}"] = summary(values)
            differences = []
            for trial in range(args.trials):
                pair = {item["policy"]: item for item in records if item["trial"] == trial}
                if len(pair) == 2:
                    differences.append(pair["cost"]["total_seconds"] - pair["lru"]["total_seconds"])
            if differences:
                paired[f"{fraction}:prefetch={prefetch}:cost-minus-lru"] = summary(differences)
    manifest.update(summary=summaries, paired_differences=paired)
    manifest["outcomes"] = {"total_runs": len(manifest["records"]),
        "cache_healthy_runs": sum(item["success"] and not item["cache_error"] for item in manifest["records"]),
        "cache_error_runs": sum(item["cache_error"] for item in manifest["records"])}
    (root / "results.json").write_text(json.dumps(manifest, indent=2) + "\n")
    (root / "report.md").write_text("# Cache experiment\n\n"
        "Local snapshot-restored comparison. Negative paired cost-minus-LRU values favor cost-aware eviction. "
        "These results do not establish WAN performance or generalize beyond this workload.\n\n"
        "```json\n" + json.dumps({"summary": summaries, "paired_differences": paired,
                                    "outcomes": manifest["outcomes"],
                                    "skipped_budgets": manifest["skipped_budgets"]}, indent=2) + "\n```\n")
    print("Report:", root / "report.md", flush=True)


if __name__ == "__main__":
    main()
