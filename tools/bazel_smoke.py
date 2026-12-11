#!/usr/bin/env python3
"""Exercise a real Bazel client using isolated source, cache, and output directories."""

import argparse
import json
import pathlib
import re
import shutil
import subprocess
import tempfile
import time

from execution_observations import collect, indexed_actions


def main():
    project = pathlib.Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", type=pathlib.Path, default=project / "build/dev/rbc_server")
    parser.add_argument("--bazel", type=pathlib.Path, default=project / ".deps/bazel-7.4.1")
    parser.add_argument("--output-dir", type=pathlib.Path, default=project / "out/integration")
    args = parser.parse_args()
    args.output_dir.mkdir(parents=True, exist_ok=True)
    run = pathlib.Path(tempfile.mkdtemp(prefix="bazel-", dir=args.output_dir.resolve()))
    workspace = run / "workspace"
    shutil.copytree(project / "tests/fixture", workspace, ignore=shutil.ignore_patterns("bazel-*"))
    print(f"Integration artifacts: {run}", flush=True)
    log_path = run / "server.log"
    results = []
    with log_path.open("w") as server_log:
        server = subprocess.Popen(
            [str(args.server.resolve()), "--root", str(run / "cache"),
             "--listen", "127.0.0.1:0", "--budget-bytes", str(128 * 1024 * 1024)],
            stdout=server_log, stderr=subprocess.STDOUT,
        )
        try:
            port = None
            for _ in range(200):
                match = re.search(r"port=(\d+)", log_path.read_text())
                if match:
                    port = int(match.group(1))
                    break
                if server.poll() is not None:
                    raise RuntimeError(log_path.read_text())
                time.sleep(0.05)
            if port is None:
                raise RuntimeError("server did not become ready")
            for label in ("seed", "warm", "leaf-edit"):
                if label == "leaf-edit":
                    source = workspace / "alpha.cc"
                    source.write_text(source.read_text().replace("return 17;", "return 18;"))
                command = [
                    str(args.bazel.resolve()), "--batch", "--ignore_all_rc_files",
                    "--host_jvm_args=-XX:ActiveProcessorCount=4",
                    f"--output_user_root={run / 'bazel-user'}",
                    f"--output_base={run / ('output-' + label)}",
                    "build", "//:demo", "--enable_bzlmod=false", "--jobs=2",
                    "--color=no", "--curses=no", "--stamp=0",
                    f"--repository_cache={run / 'repository-cache'}",
                    f"--remote_cache=grpc://127.0.0.1:{port}",
                    "--remote_instance_name=default", "--remote_upload_local_results=true",
                    "--remote_download_outputs=all",
                    f"--execution_log_json_file={run / (label + '-execution.json')}",
                ]
                start = time.monotonic()
                completed = subprocess.run(command, cwd=workspace, text=True,
                                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=240)
                elapsed = time.monotonic() - start
                (run / (label + ".log")).write_text(completed.stdout)
                if completed.returncode:
                    raise RuntimeError(f"{label} build failed:\n{completed.stdout}")
                if any(re.search(r"remote cache|remote caching|remote_cache", line, re.IGNORECASE)
                       and re.search(r"error|failed", line, re.IGNORECASE)
                       for line in completed.stdout.splitlines()):
                    raise RuntimeError(f"{label} had a remote-cache error:\n{completed.stdout}")
                hits = sum(int(n) for n in re.findall(r"(\d+) remote cache hit", completed.stdout))
                executable = run / ("output-" + label) / "execroot/rbc_fixture/bazel-out/k8-fastbuild/bin/demo"
                if not executable.exists():
                    candidates = list((run / ("output-" + label) / "execroot/rbc_fixture/bazel-out").glob("*/bin/demo"))
                    if len(candidates) != 1:
                        raise RuntimeError("cannot locate fixture executable")
                    executable = candidates[0]
                actual = subprocess.check_output([str(executable)], text=True).strip()
                expected = "43" if label == "leaf-edit" else "42"
                if actual != expected:
                    raise RuntimeError(f"{label}: output {actual!r} != {expected!r}")
                result = {"run": label, "elapsed_seconds": elapsed, "remote_hits": hits, "output": actual}
                results.append(result)
                print(json.dumps(result), flush=True)
            if results[1]["remote_hits"] < 3:
                raise RuntimeError("fresh warm runner did not reuse expected compile/link actions")
            if not 0 < results[2]["remote_hits"] < results[1]["remote_hits"]:
                raise RuntimeError("leaf edit did not preserve some hits while invalidating changed work")
        finally:
            server.terminate()
            try:
                server.wait(timeout=10)
            except subprocess.TimeoutExpired:
                server.kill()
                server.wait()
    available = indexed_actions(run / "cache/index.sqlite")
    for result in results:
        label = result["run"]
        with (run / (label + "-execution.json")).open() as source:
            timing = collect(source, f"{run.name}:{label}", available)
        (run / (label + "-observations.json")).write_text(json.dumps(timing, indent=2) + "\n")
        result["timed_local_actions"] = timing["joined_actions"]
        result["timing_action_coverage"] = timing["action_count_coverage"]
        if label == "seed" and (timing["joined_actions"] != 4 or timing["action_count_coverage"] != 1):
            raise RuntimeError("seed action timings did not join uniquely to all four uploaded actions")
        if label == "warm" and timing["observations"]:
            raise RuntimeError("cache-hit timings were incorrectly classified as local execution costs")
    (run / "results.json").write_text(json.dumps(results, indent=2) + "\n")
    print("PASS: fresh runners shared outputs and the leaf edit preserved unaffected hits.")


if __name__ == "__main__":
    main()
