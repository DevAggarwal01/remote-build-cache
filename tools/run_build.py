#!/usr/bin/env python3
"""Run Bazel through a leased edge endpoint; save run metrics and heartbeat every 30s."""
import argparse
import json
import os
import pathlib
import re
import subprocess
import tempfile
import threading
import time
import uuid


def instrumented_build(admin, address, description, command, cwd, artifacts,
                       setup=None, tls_ca=None, token_file=None):
    artifacts = pathlib.Path(artifacts)
    artifacts.mkdir(parents=True, exist_ok=True)
    request = dict(description, run_id=str(uuid.uuid4()))
    request_path = artifacts / "begin.json"
    request_path.write_text(json.dumps(request, indent=2) + "\n")
    base = [str(admin), "--address", address]
    if tls_ca:
        base += ["--tls-ca", str(tls_ca)]
    if token_file:
        base += ["--token-file", str(token_file)]

    def control(*args):
        result = subprocess.run(base + list(args), check=True, capture_output=True, text=True, timeout=20)
        return json.loads(result.stdout)

    started = time.monotonic()
    begin = control("--begin", str(request_path))
    stop = threading.Event()
    heartbeat_errors = []

    def heartbeat():
        while not stop.wait(30):
            try:
                control("--heartbeat", request["run_id"])
            except (subprocess.SubprocessError, ValueError) as error:
                heartbeat_errors.append(str(error))

    worker = threading.Thread(target=heartbeat, daemon=True)
    worker.start()
    result = None
    elapsed = None
    try:
        if setup:
            subprocess.run(setup, cwd=cwd, check=True, timeout=600)
        # The listener port, not optional Bazel metadata, identifies the build.
        port = begin["cacheEndpoint"].rsplit(":", 1)[1]
        host = address.rsplit(":", 1)[0]
        cache = ("grpcs://" if tls_ca else "grpc://") + host + ":" + port
        build = list(command) + ["--remote_cache=" + cache, "--remote_instance_name=default"]
        if tls_ca:
            build += ["--tls_certificate=" + str(tls_ca)]
        environment = os.environ.copy()
        if token_file:
            build += ["--credential_helper=" + str(pathlib.Path(__file__).with_name("bazel_credential_helper.py"))]
            environment.update(RBC_TOKEN_FILE=str(pathlib.Path(token_file).resolve()), RBC_AUTHORITY=host + ":" + port)
        build_started = time.monotonic()
        with (artifacts / "build.log").open("w") as output:
            result = subprocess.run(build, cwd=cwd, env=environment, stdout=output, stderr=subprocess.STDOUT, timeout=1800)
        elapsed = time.monotonic() - build_started
    finally:
        stop.set(); worker.join(timeout=20)
        success = result is not None and result.returncode == 0 and not heartbeat_errors
        if (artifacts / "build.log").exists():
            success = success and not any(re.search(r"remote cache|remote caching|remote_cache", line, re.I) and
                                          re.search(r"error|failed", line, re.I)
                                          for line in (artifacts / "build.log").read_text().splitlines())
        metrics = control("--end", request["run_id"], "--success", str(success).lower())
        metrics.update(total_seconds=time.monotonic() - started, bazel_seconds=elapsed,
                       success=success, build_exit_code=result.returncode if result is not None else None,
                       heartbeat_errors=heartbeat_errors)
        (artifacts / "metrics.json").write_text(json.dumps(metrics, indent=2) + "\n")
    return metrics


def main():
    project = pathlib.Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--admin", type=pathlib.Path, default=project / "build/dev/rbc_admin")
    parser.add_argument("--address", default="127.0.0.1:9093")
    parser.add_argument("--description", type=pathlib.Path, required=True,
                        help="JSON containing repository, targets, platform, toolchain, configuration, commit, prefetch")
    parser.add_argument("--output-dir", type=pathlib.Path)
    parser.add_argument("--tls-ca", type=pathlib.Path)
    parser.add_argument("--token-file", type=pathlib.Path)
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    command = args.command[1:] if args.command[:1] == ["--"] else args.command
    if not command:
        parser.error("supply a Bazel build command after --")
    artifacts = args.output_dir or pathlib.Path(tempfile.mkdtemp(prefix="rbc-build-"))
    metrics = instrumented_build(args.admin.resolve(), args.address, json.loads(args.description.read_text()),
                                 command, pathlib.Path.cwd(), artifacts, tls_ca=args.tls_ca, token_file=args.token_file)
    print(json.dumps(metrics, indent=2))
    raise SystemExit(0 if metrics["success"] else 1)


if __name__ == "__main__":
    main()
