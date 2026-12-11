import io
import json
import os
import pathlib
import sys
import tempfile
import socket
import socketserver
import threading
import time
import unittest
from contextlib import redirect_stdout
from unittest.mock import patch

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1] / "tools"))
import bazel_credential_helper
from experiment import summary
import experiment
from link_proxy import Pacer


class ToolingTest(unittest.TestCase):
    def test_proxy_real_delay_and_bandwidth(self):
        class Echo(socketserver.BaseRequestHandler):
            def handle(self):
                while True:
                    chunk = self.request.recv(65536)
                    if not chunk:
                        return
                    self.request.sendall(chunk)
        with socketserver.ThreadingTCPServer(("127.0.0.1", 0), Echo) as server:
            thread = threading.Thread(target=server.serve_forever, kwargs={"poll_interval": .01}, daemon=True)
            thread.start()
            try:
                with tempfile.TemporaryDirectory() as temporary, patch.dict(experiment.PROFILES, test=(20, 128 * 1024)):
                    address = "127.0.0.1:" + str(server.server_address[1])
                    with experiment.link(address, pathlib.Path(temporary), "test") as proxy:
                        host, port = proxy.split(":")
                        with socket.create_connection((host, int(port)), timeout=8) as client:
                            payload = b"x" * (256 * 1024)
                            started = time.monotonic(); client.sendall(payload)
                            received = b""
                            while len(received) < len(payload):
                                chunk = client.recv(65536)
                                self.assertTrue(chunk)
                                received += chunk
                            self.assertEqual(received, payload)
                            self.assertGreater(time.monotonic() - started, 1.2)
            finally:
                server.shutdown(); thread.join(timeout=2)

    def test_proxy_pipelines_latency_and_serializes_shared_bandwidth(self):
        pacer = Pacer(1000)
        self.assertEqual(pacer.reserve(10, .025, 10, now=10), 10.025)
        # Another chunk shares the bandwidth schedule, not another RTT delay.
        self.assertAlmostEqual(pacer.reserve(10, .025, 10, now=10), 10.035)
        # After idle time, there is no stale scheduling delay.
        self.assertEqual(pacer.reserve(20, .025, 10, now=20), 20.025)

    def test_summary_is_median_and_inclusive_iqr(self):
        self.assertEqual(summary([1, 2, 3, 4]), {
            "n": 4, "median_seconds": 2.5, "q1_seconds": 1.75, "q3_seconds": 3.25})

    def test_helper_only_discloses_to_the_exact_tls_authority(self):
        with tempfile.TemporaryDirectory() as temporary:
            token = pathlib.Path(temporary) / "token"
            token.write_text("a" * 64)
            with patch.dict(os.environ, RBC_TOKEN_FILE=str(token), RBC_AUTHORITY="cache.example:443"):
                for uri, allowed in (("https://cache.example:443/path", True),
                                     ("https://attacker.example:443/path", False),
                                     ("http://cache.example:443/path", False),
                                     ("https://cache.example:444/path", False)):
                    output = io.StringIO()
                    with patch("sys.stdin", io.StringIO(json.dumps({"uri": uri}))), redirect_stdout(output):
                        bazel_credential_helper.main()
                    self.assertEqual("Bearer " + "a" * 64 in output.getvalue(), allowed)


if __name__ == "__main__":
    unittest.main()
