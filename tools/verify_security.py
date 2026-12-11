#!/usr/bin/env python3
"""Verify real TLS certificate validation and role authentication on loopback."""
import argparse
import json
import pathlib
import re
import secrets
import subprocess
import tempfile
import time


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", type=pathlib.Path, required=True)
    parser.add_argument("--admin", type=pathlib.Path, required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="rbc-security-") as temporary:
        root = pathlib.Path(temporary)
        cert, key = root / "cert.pem", root / "key.pem"
        subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
                        "-keyout", str(key), "-out", str(cert), "-days", "1", "-subj", "/CN=localhost",
                        "-addext", "subjectAltName=DNS:localhost,IP:127.0.0.1"],
                       check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        for role in ("reader", "writer", "invalid"):
            path = root / role
            path.write_text(secrets.token_hex(32) + "\n")
            path.chmod(0o600)
        report = root / "observations.json"
        report.write_text(json.dumps({"observations": []}))
        log = root / "server.log"
        with log.open("w") as output:
            server = subprocess.Popen([str(args.server), "--root", str(root / "cache"),
                "--listen", "127.0.0.1:0", "--tls-cert", str(cert), "--tls-key", str(key),
                "--read-token-file", str(root / "reader"), "--write-token-file", str(root / "writer"),
                "--accept-observations", "true"], stdout=output, stderr=subprocess.STDOUT)
            try:
                for _ in range(200):
                    found = re.search(r"port=(\d+)", log.read_text())
                    if found:
                        break
                    if server.poll() is not None:
                        raise RuntimeError(log.read_text())
                    time.sleep(.05)
                else:
                    raise RuntimeError("TLS server did not start")
                command = [str(args.admin), "--address", "127.0.0.1:" + found[1],
                           "--tls-ca", str(cert), "--observations", str(report)]
                for role, expected in ((None, "bearer token required"), ("reader", "writer role required"),
                                       ("invalid", "invalid bearer token"), ("writer", None)):
                    result = subprocess.run(command + (["--token-file", str(root / role)] if role else []),
                                            capture_output=True, text=True, timeout=15)
                    if expected is None:
                        if result.returncode or "accepted=0" not in result.stdout:
                            raise RuntimeError("TLS writer request failed: " + result.stderr)
                    elif not result.returncode or expected not in result.stderr:
                        raise RuntimeError(f"role {role}: unexpected authentication result: {result.stderr}")
                wrong_ca = root / "wrong-ca.pem"
                subprocess.run(["openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256",
                                "-nodes", "-keyout", str(root / "wrong-key.pem"), "-out", str(wrong_ca),
                                "-days", "1", "-subj", "/CN=wrong-ca"], check=True,
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                untrusted = command.copy(); untrusted[4] = str(wrong_ca)
                untrusted += ["--token-file", str(root / "writer")]
                result = subprocess.run(untrusted, capture_output=True, text=True, timeout=15)
                if not result.returncode:
                    raise RuntimeError("untrusted TLS certificate unexpectedly accepted")
            finally:
                server.terminate()
                try:
                    server.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    server.kill(); server.wait()
        rejected = subprocess.run([str(args.server), "--listen", "0.0.0.0:9092", "--root", str(root / "unsafe")],
                                  capture_output=True, text=True, timeout=10)
        if not rejected.returncode or "plaintext is allowed only on loopback" not in rejected.stderr:
            raise RuntimeError("unsafe external plaintext listener was not rejected")
    print("PASS: TLS transport, writer authorization, anonymous/read-only rejection, safe bind defaults")


if __name__ == "__main__":
    main()
