#!/usr/bin/env python3
"""Verify real Bazel -> leased TLS edge -> authenticated TLS central caching."""
import json
import pathlib
import re
import secrets
import shutil
import subprocess
import tempfile

from experiment import server
from run_build import instrumented_build


def main():
    project = pathlib.Path(__file__).resolve().parents[1]
    output = project / "out/integration"
    output.mkdir(parents=True, exist_ok=True)
    root = pathlib.Path(tempfile.mkdtemp(prefix="tls-bazel-", dir=output))
    print("TLS integration artifacts:", root, flush=True)
    cert, key, token = root / "cert.pem", root / "key.pem", root / "writer.token"
    token.write_text(secrets.token_hex(32)); token.chmod(0o600)
    subprocess.run(["openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256",
                    "-nodes", "-keyout", str(key), "-out", str(cert), "-days", "1", "-subj", "/CN=localhost",
                    "-addext", "subjectAltName=DNS:localhost,IP:127.0.0.1"], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    key.chmod(0o600)
    workspace = root / "workspace"
    shutil.copytree(project / "tests/fixture", workspace, ignore=shutil.ignore_patterns("bazel-*"))
    binary, admin = project / "build/dev/rbc_server", project / "build/dev/rbc_admin"
    tls = ["--tls-cert", cert, "--tls-key", key, "--write-token-file", token]
    description = {"repository": "tls-fixture", "targets": ["//:demo"], "platform": "linux-x86_64",
                   "toolchain": "native", "configuration": "fastbuild", "commit": "fixture", "prefetch": False}
    results = []
    with server(binary, root / "central", root / "central-log", *tls) as central:
        with server(binary, root / "edge", root / "edge-log", *tls, "--upstream", central,
                    "--upstream-ca", cert, "--upstream-token-file", token) as edge:
            for label in ("seed", "warm"):
                command = [str(project / ".deps/bazel-7.4.1"), "--batch", "--ignore_all_rc_files",
                    "--host_jvm_args=-XX:ActiveProcessorCount=4", f"--output_user_root={root / 'bazel-user'}",
                    f"--output_base={root / ('output-' + label)}", "build", "//:demo", "--enable_bzlmod=false",
                    "--jobs=2", "--stamp=0", "--color=no", "--curses=no", "--remote_download_outputs=all",
                    f"--repository_cache={project / 'out/bazel-repository-cache'}"]
                metrics = instrumented_build(admin, edge, description, command, workspace, root / label,
                                             tls_ca=cert, token_file=token)
                if not metrics["success"]:
                    raise RuntimeError((root / label / "build.log").read_text())
                log = (root / label / "build.log").read_text()
                metrics["remote_hits"] = sum(map(int, re.findall(r"(\d+) remote cache hit", log)))
                executable = root / ("output-" + label) / "execroot/rbc_fixture/bazel-out/k8-fastbuild/bin/demo"
                if subprocess.check_output([str(executable)], text=True).strip() != "42":
                    raise RuntimeError("wrong executable output")
                results.append(metrics)
            if results[0]["remote_hits"] or results[1]["remote_hits"] != 4:
                raise RuntimeError("TLS cache did not produce 0 then 4 remote hits")
    (root / "results.json").write_text(json.dumps(results, indent=2) + "\n")
    print("PASS: authenticated TLS on both hops, credential helper, 4 fresh-runner warm hits")


if __name__ == "__main__":
    main()
