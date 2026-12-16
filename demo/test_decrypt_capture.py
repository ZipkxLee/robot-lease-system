import contextlib
import json
import os
from pathlib import Path
import secrets
import signal
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import time
import unittest
import zlib

import decrypt_capture
import runner


def packet(opcode, flags, request_id, payload=b""):
    header = struct.pack("!4sBBHII", b"LSE1", 1, opcode, flags, request_id, len(payload))
    return header + struct.pack("!I", zlib.crc32(header + payload) & 0xFFFFFFFF) + payload


def row(frame, direction, data, stream=1):
    source, destination, port = (("127.0.0.1", "127.0.0.1", "40000") if direction == "client"
                                 else ("127.0.0.1", "127.0.0.1", "17077"))
    return "\t".join((str(frame), "123.456", str(stream), source, destination,
                      "", "", port, data.hex()))


class DecodeCaptureTest(unittest.TestCase):
    def test_follow_stream_respects_reported_node_order(self):
        connections = {"4": ["1", "123", "4", "127.0.0.1", "127.0.0.1",
                             "", "", "40000"]}
        client = packet(1, 0, 1, struct.pack("!II", 101, 1) + b"n" * 32)
        server = packet(1, 1, 2, struct.pack("!I", 0) + b"p" * 32)
        output = ("Filter: tcp.stream eq 4\n"
                  "Node 0: 127.0.0.1:17077\nNode 1: 127.0.0.1:40000\n"
                  f"\t{client.hex()}\n{server.hex()}\n")
        result = decrypt_capture.decode_packets(decrypt_capture.follow_rows(output, connections))
        self.assertEqual(result["streams"], 1)
        self.assertEqual([p["direction"] for p in result["packets"]], ["client", "server"])

    def test_only_authenticated_fleet_streams_are_shown_and_auth_is_redacted(self):
        private_proof = b"private-proof-not-for-browser-123"
        request = packet(1, 0, 1, struct.pack("!II", 101, 1) + b"n" * 32)
        accept = packet(1, 1, 2, struct.pack("!I", 0) + private_proof[:32])
        heartbeat = packet(6, 0, 3)
        evidence = decrypt_capture.decode_packets([
            row(10, "client", request[:12]), row(11, "client", request[12:]),
            row(12, "server", accept), row(13, "client", heartbeat),
            row(14, "client", packet(1, 0, 1, struct.pack("!II", 601, 1) + b"n" * 32), 2),
            row(15, "server", accept, 2),
            row(16, "client", request, 3),
            row(17, "server", packet(1, 1, 2, struct.pack("!I", 3)), 3),
        ])
        self.assertEqual(evidence["streams"], 1)
        self.assertEqual(evidence["packet_count"], 3)
        self.assertTrue(all(item["robot_id"] == 101 for item in evidence["packets"]))
        self.assertTrue(all(item["crc_valid"] for item in evidence["packets"]))
        self.assertEqual(evidence["packets"][0]["payload"], "Authentication content redacted")
        self.assertNotIn(private_proof[:32].hex(), json.dumps(evidence))
        self.assertEqual(evidence["packets"][-1]["opcode"], 6)

    def test_malformed_stream_is_not_presented_as_fleet_evidence(self):
        request = packet(1, 0, 1, struct.pack("!II", 101, 1) + b"n" * 32)
        accept = packet(1, 1, 2, struct.pack("!I", 0))
        result = decrypt_capture.decode_packets([
            row(1, "client", request), row(2, "server", accept),
            row(3, "client", b"not a valid LSv1 message"),
        ])
        self.assertEqual(result["streams"], 0)
        self.assertEqual(result["packets"], [])


@unittest.skipUnless(os.environ.get("LEASE_CAPTURE_INTEGRATION") == "1",
                     "requires isolated root container with tcpdump and tshark")
class DecryptCaptureIntegrationTest(unittest.TestCase):
    def test_real_tls_handshake_capture_and_redaction(self):
        self.assertEqual(os.geteuid(), 0)
        server_path = os.environ["LEASE_TEST_SERVER"]
        debug = Path("/run/lease-debug")
        uid, gid = debug.stat().st_uid, debug.stat().st_gid
        self.assertNotEqual(uid, 0)
        with tempfile.TemporaryDirectory(prefix="lease-capture-test-") as name:
            root = Path(name)
            os.chown(root, uid, gid)
            cert, key = root / "server.crt", root / "server.key"
            credentials, audit = root / "credentials.txt", root / "audit.jsonl"
            subprocess.run(
                ["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
                 "-keyout", str(key), "-out", str(cert), "-subj", "/CN=127.0.0.1",
                 "-addext", "subjectAltName=IP:127.0.0.1"],
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=True,
            )
            secret = secrets.token_bytes(32)
            runner.lease.write_credentials(str(credentials),
                                           [(robot, 1, 1, 0, secret) for robot in range(1, 202)] +
                                           [(4294967294, 1, 2, 0, secret)])
            audit.touch(mode=0o600)
            for path in (cert, key, credentials, audit):
                os.chown(path, uid, gid)
            key.chmod(0o600)
            environment = {
                **os.environ, "LEASE_BIND": "127.0.0.1",
                "LEASE_CREDENTIALS_FILE": str(credentials), "LEASE_AUDIT_LOG": str(audit),
                "LEASE_TLS_CERT": str(cert), "LEASE_TLS_KEY": str(key),
                "LEASE_DEMO_KEYLOG": str(debug / "tls.keys"),
            }

            def drop():
                os.setgroups([])
                os.setgid(gid)
                os.setuid(uid)

            server = subprocess.Popen([server_path, "17077"], env=environment,
                                      stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True,
                                      preexec_fn=drop)
            capture = None
            fleet = None
            fleet_log = None
            try:
                deadline = time.monotonic() + 10
                while True:
                    if server.poll() is not None:
                        self.fail("test Server failed to start: " + server.stderr.read())
                    try:
                        with socket.create_connection(("127.0.0.1", 17077), timeout=0.2):
                            break
                    except OSError:
                        if time.monotonic() >= deadline:
                            raise
                        time.sleep(0.1)
                capture = subprocess.Popen(
                    [sys.executable, "-I", str(Path(decrypt_capture.__file__))],
                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                )
                self.assertEqual(capture.stdout.readline().strip(), "READY")
                runner.lease.TLS_CONTEXT = ssl.create_default_context(cafile=str(cert))
                runner.lease.CREDENTIALS[201] = (1, secret, 1)
                with contextlib.closing(runner.lease.connect_and_auth(17077, 201)) as connection:
                    response = runner.lease.command(connection, runner.lease.HEARTBEAT, 3)
                    self.assertEqual(struct.unpack("!I", response)[0], 0)
                if os.environ.get("LEASE_CAPTURE_FLEET") == "1":
                    fleet_log = (root / "fleet.log").open("w+")
                    fleet = subprocess.Popen(
                        ["/bin/bash", "-c",
                         "source /opt/ros/jazzy/setup.bash && "
                         "source /workspace/ros2_ws/install/setup.bash && "
                         "exec ros2 launch lease_rviz lease_rviz_fleet.launch.py "
                         "robot_count:=100 launch_rviz:=False"],
                        env={**environment, "LEASE_TLS_CA": str(cert),
                             "HOME": str(root), "ROS_LOG_DIR": str(root / "ros-log")},
                        preexec_fn=drop, stdout=fleet_log, stderr=subprocess.STDOUT,
                        start_new_session=True,
                    )
                else:
                    client = Path(server_path).with_name("lease_client")
                    client_result = subprocess.run(
                        [str(client), "--host", "127.0.0.1", "--port", "17077",
                         "--threads", "100", "--iterations", "1"],
                        env={**environment, "LEASE_TLS_CA": str(cert)}, preexec_fn=drop,
                        capture_output=True, text=True, timeout=40,
                    )
                    self.assertEqual(client_result.returncode, 0, client_result.stderr)
                output, error = capture.communicate(timeout=50)
                self.assertEqual(capture.returncode, 0, output + error)
                result = json.loads(output)
                self.assertTrue(result["ok"])
                if fleet_log is not None:
                    fleet_log.flush()
                    fleet_log.seek(0)
                    extra = fleet_log.read()[-3000:]
                else:
                    extra = ""
                self.assertGreaterEqual(result["streams"], 2,
                                        f"{result.get('diagnostics')} {extra}")
                self.assertTrue(any(item["opcode"] == 6 for item in result["packets"]))
                self.assertTrue(any(item["robot_id"] != 201 and item["opcode"] != 1
                                    for item in result["packets"]))
                self.assertNotIn(secret.hex(), output)
                self.assertFalse((debug / "tls.keys").exists())
                self.assertEqual(list(debug.glob("capture-*.pcap")), [])
            finally:
                if fleet is not None and fleet.poll() is None:
                    os.killpg(fleet.pid, signal.SIGTERM)
                    fleet.wait(timeout=10)
                if fleet_log is not None:
                    fleet_log.close()
                if capture is not None and capture.poll() is None:
                    capture.terminate()
                    capture.wait(timeout=10)
                if server.poll() is None:
                    server.send_signal(signal.SIGINT)
                    server.wait(timeout=10)
                server.stderr.close()


if __name__ == "__main__":
    unittest.main()
