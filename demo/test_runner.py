import argparse
import contextlib
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import unittest
from unittest.mock import Mock, patch

import runner
from credential_admin import add as add_credentials, read_file, write_file


class LiveSnapshotTest(unittest.TestCase):
    def test_connection_refused_explains_target_port(self):
        with patch.object(runner.lease, "connect_and_auth", side_effect=ConnectionRefusedError):
            with self.assertRaisesRegex(RuntimeError, r"127\.0\.0\.1:17077.*LEASE_SERVER_PORT"):
                runner.read_live_snapshot(17077, 2000)

    def test_reads_real_server_with_read_only_identity(self):
        with runner.isolated_server() as (_server, port, environment, _certificate, _client):
            settings = {
                "DEMO_OBSERVER_CREDENTIALS": environment["LEASE_CREDENTIALS_FILE"],
                "LEASE_TLS_CA": environment["LEASE_TLS_CA"],
                "DEMO_OBSERVER_ID": "2000",
                "LEASE_SERVER_PORT": str(port),
            }
            with contextlib.closing(runner.lease.connect_and_auth(port, 41)) as owner:
                status, _lease_id, _expiry = runner.lease.acquire(owner, 41, 1, 0)
                self.assertEqual(status, runner.lease.OK)
                with patch.dict(os.environ, settings):
                    details = runner.live_snapshot()
                self.assertTrue(any("Charger 0: owner 41" in line for line in details))
                with patch.dict(os.environ, {**settings, "DEMO_OBSERVER_ID": "41"}):
                    with self.assertRaisesRegex(RuntimeError, "read-only observer"):
                        runner.live_snapshot()


class LiveCaptureTest(unittest.TestCase):
    def test_packet_summary_preserves_direction_and_unparsed_rows(self):
        summary = runner.parse_tcpdump_packets([
            "1234.567890 IP 127.0.0.1.44000 > 127.0.0.1.17077: tcp 52",
            "1234.567891 IP6 ::1.17077 > ::1.44000: tcp 0",
            "1234.567892 IP 127.0.0.1.17077 > 127.0.0.1.17077: tcp 7",
            "1234.567893 IP unsupported tcpdump format",
            "tcpdump: listening on lo",
        ], 17077)
        self.assertEqual((summary["packet_count"], summary["parsed_count"],
                          summary["unparsed_count"]), (4, 3, 1))
        self.assertEqual(summary["packets"][0],
                         ["1234.567890", "IP", "127.0.0.1.44000",
                          "127.0.0.1.17077", 52, "to_server"])
        self.assertEqual(summary["packets"][1][5], "from_server")
        self.assertEqual(summary["packets"][2][5], "unknown")

    def test_capture_requires_fleet_and_reports_real_tcpdump_output(self):
        robots = {101: (0, runner.lease.ROBOT_FLAG_CONNECTED)}
        packet = "1234.567890 IP 127.0.0.1.17077 > 127.0.0.1.45000: tcp 52\n"
        result = subprocess.CompletedProcess([], 0, stdout=packet, stderr="1 packet captured\n")
        with patch.dict(os.environ, {"DEMO_CAPTURE_MODE": "host"}), \
                patch.object(runner, "live_settings", return_value=(17077, 2000)), \
                patch.object(runner, "read_live_snapshot",
                             return_value=("TLSv1.3", 1, robots, {})), \
                patch.object(runner.subprocess, "run", return_value=result) as capture:
            evidence = {}
            details = runner.capture_live_traffic(evidence)
        capture.assert_called_once_with(
            ["sudo", "-n", "/usr/local/libexec/robot-lease-capture"],
            capture_output=True, text=True, timeout=10, check=False,
        )
        self.assertIn(packet, evidence["capture_log"])
        self.assertEqual(evidence["packet_summary"]["packet_count"], 1)
        self.assertTrue(any("Captured 1 packets" in item for item in details))

    def test_docker_capture_runs_inside_server_network_namespace(self):
        robots = {101: (0, runner.lease.ROBOT_FLAG_CONNECTED)}
        packet = "1234.567890 IP 127.0.0.1.17077 > 127.0.0.1.45000: tcp 52\n"
        result = subprocess.CompletedProcess([], 0, stdout=packet, stderr="")
        with patch.dict(os.environ, {"DEMO_CAPTURE_MODE": "docker"}), \
                patch.object(runner, "live_settings", return_value=(17077, 2000)), \
                patch.object(runner, "read_live_snapshot",
                             return_value=("TLSv1.3", 1, robots, {})), \
                patch.object(runner.subprocess, "run", return_value=result) as capture:
            runner.capture_live_traffic({})
        self.assertEqual(capture.call_args.args[0], [
            "docker", "compose", "-f", str(runner.ROOT / "docker" / "docker-compose.yml"),
            "exec", "-T", "--user", "0", "lease-server",
            "/usr/local/libexec/robot-lease-capture",
        ])

    def test_capture_rejects_wrong_port_no_fleet_and_capture_failure(self):
        with patch.object(runner, "live_settings", return_value=(7077, 2000)):
            with self.assertRaisesRegex(RuntimeError, "listens only on local TCP port"):
                runner.capture_live_traffic({})
        with patch.object(runner, "live_settings", return_value=(17077, 2000)), \
                patch.object(runner, "read_live_snapshot",
                             return_value=("TLSv1.3", 1, {}, {})), \
                patch.object(runner.subprocess, "run") as capture:
            with self.assertRaisesRegex(RuntimeError, "No fleet robot"):
                runner.capture_live_traffic({})
            capture.assert_not_called()
        result = subprocess.CompletedProcess([], 1, stdout="", stderr="permission denied")
        robots = {101: (0, runner.lease.ROBOT_FLAG_CONNECTED)}
        with patch.object(runner, "live_settings", return_value=(17077, 2000)), \
                patch.object(runner, "read_live_snapshot",
                             return_value=("TLSv1.3", 1, robots, {})), \
                patch.object(runner.subprocess, "run", return_value=result):
            evidence = {}
            with self.assertRaisesRegex(RuntimeError, "Packet capture failed"):
                runner.capture_live_traffic(evidence)
            self.assertIn("permission denied", evidence["capture_log"])
        empty = subprocess.CompletedProcess([], 0, stdout="", stderr="0 packets captured")
        with patch.object(runner, "live_settings", return_value=(17077, 2000)), \
                patch.object(runner, "read_live_snapshot",
                             return_value=("TLSv1.3", 1, robots, {})), \
                patch.object(runner.subprocess, "run", return_value=empty):
            with self.assertRaisesRegex(RuntimeError, "No TCP 17077 traffic was captured"):
                runner.capture_live_traffic({})


class DecryptedCaptureTest(unittest.TestCase):
    def test_native_capture_allows_fleet_to_start_during_capture(self):
        robots = {101: (0, runner.lease.ROBOT_FLAG_CONNECTED)}
        process = Mock(returncode=0, stdout=io.StringIO("READY\n"))
        process.communicate.return_value = (json.dumps({
            "ok": True, "streams": 1, "packet_count": 1, "packets": [],
            "capture_stats": "1 packet captured\n",
        }), "")
        process.poll.return_value = 0
        with patch.dict(os.environ, {"DEMO_CAPTURE_MODE": "host"}), \
                patch.object(runner, "live_settings", return_value=(17077, 2000)), \
                patch.object(runner, "read_live_snapshot",
                             side_effect=[("TLSv1.3", 0, {}, {}), ("TLSv1.3", 1, robots, {})]), \
                patch.object(runner.subprocess, "Popen", return_value=process), \
                patch.object(runner.select, "select", return_value=([process.stdout], [], [])):
            evidence = {}
            details = runner.capture_decrypted_fleet(evidence)
        self.assertIn("before capture: 0", details[0])
        self.assertIn("post-capture snapshot: 1", details[0])
        self.assertIn("1 packet captured", evidence["capture_log"])

    def test_refuses_to_restart_fleet_when_compose_port_differs(self):
        robots = {101: (0, runner.lease.ROBOT_FLAG_CONNECTED)}
        with patch.dict(os.environ, {"DEMO_CAPTURE_MODE": "docker"}), \
                patch.object(runner, "live_settings", return_value=(17077, 2000)), \
                patch.object(runner, "read_live_snapshot", return_value=("TLSv1.3", 1, robots, {})), \
                patch.object(runner, "run_command",
                             side_effect=["server-id", "fleet-id", "127.0.0.1:19000"]), \
                patch.object(runner.subprocess, "Popen") as start:
            with self.assertRaisesRegex(RuntimeError, "published port does not match the target"):
                runner.capture_decrypted_fleet({})
            start.assert_not_called()

    def test_attempts_to_restart_fleet_if_stopping_it_fails(self):
        robots = {101: (0, runner.lease.ROBOT_FLAG_CONNECTED)}
        responses = ["server-id", "fleet-id", "127.0.0.1:17077",
                     "container:server-id", "/run/lease-debug/tls.keys",
                     RuntimeError("stop failed"), ""]
        with patch.dict(os.environ, {"DEMO_CAPTURE_MODE": "docker"}), \
                patch.object(runner, "live_settings", return_value=(17077, 2000)), \
                patch.object(runner, "read_live_snapshot", return_value=("TLSv1.3", 1, robots, {})), \
                patch.object(runner, "run_command", side_effect=responses) as commands, \
                patch.object(runner.subprocess, "Popen") as start:
            with self.assertRaisesRegex(RuntimeError, "stop failed"):
                runner.capture_decrypted_fleet({})
            self.assertEqual(commands.call_args.args[0][-2:], ["start", "lease-rviz-fleet"])
            start.assert_not_called()


class LiveControlTest(unittest.TestCase):
    def test_only_own_lease_can_be_acquired_and_released(self):
        with runner.isolated_server() as (_server, port, environment, _certificate, _client):
            entries = read_file(environment["LEASE_CREDENTIALS_FILE"])
            control_file = Path(environment["LEASE_CREDENTIALS_FILE"]).parent / "demo-control.txt"
            write_file(control_file, [row for row in entries if row[0] == 512])
            settings = {
                "DEMO_OBSERVER_CREDENTIALS": environment["LEASE_CREDENTIALS_FILE"],
                "LEASE_TLS_CA": environment["LEASE_TLS_CA"],
                "DEMO_OBSERVER_ID": "2000",
                "DEMO_CONTROL_ID": "512",
                "DEMO_CONTROL_CREDENTIALS": str(control_file),
                "LEASE_SERVER_PORT": str(port),
            }
            with patch.dict(os.environ, settings):
                with contextlib.closing(runner.lease.connect_and_auth(port, 512)):
                    with self.assertRaisesRegex(RuntimeError, "online or already holds a lease"):
                        runner.live_control("acquire", 1, 20, None, {})
                deadline = time.monotonic() + 4
                while True:
                    _version, _total, robots, _resources = runner.read_live_snapshot(port, 2000)
                    if not robots.get(512) or not robots[512][1] & runner.lease.ROBOT_FLAG_CONNECTED:
                        break
                    if time.monotonic() >= deadline:
                        self.fail("Server did not observe the control client's disconnect")
                    time.sleep(0.05)
                with patch.dict(os.environ, {
                    "DEMO_CONTROL_CREDENTIALS": environment["LEASE_CREDENTIALS_FILE"],
                }):
                    with self.assertRaisesRegex(RuntimeError, "must contain only the specified"):
                        runner.live_control("acquire", 1, 20, None, {})
                with contextlib.closing(runner.lease.connect_and_auth(port, 41)) as owner:
                    self.assertEqual(runner.lease.acquire(owner, 41, 1, 0)[0], runner.lease.OK)
                    with self.assertRaisesRegex(RuntimeError, "limited to demo charger"):
                        runner.live_control("acquire", 1, 0, None, {})
                    for resource_type, index in ((1, 20), (2, 15)):
                        self.assertEqual(
                            runner.lease.acquire(owner, 41, resource_type, index)[0],
                            runner.lease.FORBIDDEN,
                        )
                        evidence = {}
                        runner.live_control("acquire", resource_type, index, None, evidence)
                        lease_id = int(evidence["lease_id"])
                        with self.assertRaisesRegex(RuntimeError, "No release request was sent"):
                            runner.live_control("release", resource_type, index, lease_id + 1, {})
                        release_evidence = {}
                        runner.live_control("release", resource_type, index, lease_id, release_evidence)
                        self.assertTrue(release_evidence["released"])
                    _version, _total, _robots, resources = runner.read_live_snapshot(port, 2000)
                    self.assertEqual(resources[(1, 0)][1], 41)
                    self.assertEqual(resources[(1, 20)][0], 0)
                    self.assertEqual(resources[(2, 15)][0], 0)


class LiveVerificationTest(unittest.TestCase):
    def test_existing_server_checks_use_reserved_resources(self):
        with runner.isolated_server() as (_server, port, environment, _certificate, _client):
            entries = read_file(environment["LEASE_CREDENTIALS_FILE"])
            test_file = Path(environment["LEASE_CREDENTIALS_FILE"]).parent / "demo-test.txt"
            write_file(test_file, [row for row in entries if 601 <= row[0] <= 700])
            settings = {
                "DEMO_CAPTURE_MODE": "host",
                "DEMO_TEST_CREDENTIALS": str(test_file),
                "DEMO_OBSERVER_CREDENTIALS": environment["LEASE_CREDENTIALS_FILE"],
                "LEASE_TLS_CA": environment["LEASE_TLS_CA"],
                "LEASE_AUDIT_LOG": environment["LEASE_AUDIT_LOG"],
                "DEMO_OBSERVER_ID": "2000",
                "LEASE_SERVER_PORT": str(port),
            }
            with patch.dict(os.environ, settings):
                result = subprocess.run(
                    [sys.executable, "-E", "-B", str(Path(runner.__file__)), "ipc"],
                    env=os.environ.copy(), capture_output=True, text=True, timeout=30, check=False,
                )
                self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
                response = json.loads(result.stdout)
                self.assertTrue(response["ok"])
                self.assertIn('"event":"auth.succeeded"', response["server_log"])
                self.assertTrue(any("def live_ipc" in source["text"]
                                    for source in response["source_code"]))
                self.assertTrue(any("handle_request" in source["text"]
                                    for source in response["source_code"]))
                self.assertLess(len(result.stdout), 65536)
                args = runner.live_test_settings()
                self.assertTrue(runner.live_ipc(*args))
                security = {}
                self.assertTrue(runner.live_security(*args, evidence=security))
                self.assertEqual(len(security["security_checks"]), 8)
                self.assertTrue(all(step["passed"] for step in security["security_checks"]))
                self.assertIn("status=3", security["security_checks"][4]["observed"])
                self.assertIn("status=7", security["security_checks"][-1]["observed"])
                self.assertTrue(runner.live_reliability(*args))
                self.assertTrue(runner.live_stress(*args))
                self.assertTrue(runner.live_lease(*args))
                _tls, _total, _robots, resources = runner.read_live_snapshot(port, 2000)
                self.assertEqual(resources[(1, 20)][0], 0)
                self.assertEqual(resources[(2, 15)][0], 0)

    def test_refuses_credentials_containing_fleet_id(self):
        with runner.isolated_server() as (_server, port, environment, _certificate, _client):
            settings = {
                "DEMO_TEST_CREDENTIALS": environment["LEASE_CREDENTIALS_FILE"],
                "DEMO_OBSERVER_CREDENTIALS": environment["LEASE_CREDENTIALS_FILE"],
                "LEASE_TLS_CA": environment["LEASE_TLS_CA"],
                "DEMO_OBSERVER_ID": "2000",
                "LEASE_SERVER_PORT": str(port),
            }
            with patch.dict(os.environ, settings):
                with self.assertRaisesRegex(RuntimeError, "may contain only robot credentials for IDs 601–700"):
                    runner.live_test_settings()

    def test_failed_security_step_keeps_actual_observation(self):
        evidence = {}
        with self.assertRaisesRegex(RuntimeError, "verification failed"):
            runner.security_check(evidence, "test", "operation", "expected",
                                  lambda: ("Actual status=7", False))
        self.assertFalse(evidence["security_checks"][0]["passed"])
        self.assertEqual(evidence["security_checks"][0]["observed"], "Actual status=7")
        def refused():
            raise ConnectionRefusedError("refused")
        with self.assertRaises(ConnectionRefusedError):
            runner.security_check(evidence, "connect", "operation", "expected", refused)
        self.assertIn("ConnectionRefusedError", evidence["security_checks"][1]["observed"])


class ShutdownTest(unittest.TestCase):
    def test_confirmation_scenario_recovers_even_when_stop_fails(self):
        for stop_succeeds in (True, False):
            with self.subTest(stop_succeeds=stop_succeeds), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                data = root / "data"
                data.mkdir()
                audit = data / "audit.jsonl"
                audit.touch()
                commands = []

                def fake_run(command, **_kwargs):
                    commands.append(command)
                    output = ""
                    code = 0
                    if "ps" in command:
                        output = "container-id\n"
                    elif "port" in command:
                        output = "127.0.0.1:17077\n"
                    elif "inspect" in command and "{{json .Mounts}}" in command:
                        output = json.dumps([{"Destination": "/var/lib/lease", "Source": str(data)}])
                    elif "inspect" in command:
                        output = json.dumps({"Running": False, "ExitCode": 0})
                    elif "stop" in command:
                        if stop_succeeds:
                            with audit.open("a", encoding="utf-8") as file:
                                file.write(json.dumps({"event": "server.stopped", "pid": 6}) + "\n")
                        else:
                            code = 1
                    return subprocess.CompletedProcess(command, code, stdout=output, stderr="")

                robots = {1: (0, runner.lease.ROBOT_FLAG_CONNECTED)}
                with patch.dict(os.environ, {"DEMO_CAPTURE_MODE": "docker", "LEASE_DOCKER_DIR": directory}), \
                        patch.object(runner, "live_settings", return_value=(17077, 2000)), \
                        patch.object(runner, "read_live_snapshot",
                                     return_value=("TLSv1.3", 1, robots, {})), \
                        patch.object(runner, "live_process_tree", return_value=(6, [])), \
                        patch.object(runner.subprocess, "run", side_effect=fake_run):
                    evidence = {}
                    if stop_succeeds:
                        self.assertTrue(runner.live_shutdown(evidence))
                        self.assertIn("server.stopped", evidence["server_log"])
                    else:
                        with self.assertRaisesRegex(RuntimeError, "Shutdown verification failed"):
                            runner.live_shutdown(evidence)
                self.assertTrue(any("up" in command for command in commands))
                self.assertTrue(any("restart" in command for command in commands))


class CredentialProvisioningTest(unittest.TestCase):
    def test_add_preserves_existing_keys_and_rejects_duplicate_ids(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "credentials.txt"
            original = [[1, 1, 1, 0, "ab" * 32]]
            write_file(path, original)
            add_credentials(argparse.Namespace(file=str(path), ids=[601, 602]))
            rows = read_file(path)
            self.assertIn(original[0], rows)
            self.assertEqual({row[0] for row in rows}, {1, 601, 602})
            with self.assertRaisesRegex(ValueError, "already exist"):
                add_credentials(argparse.Namespace(file=str(path), ids=[602, 603]))
            self.assertEqual(read_file(path), rows)

if __name__ == "__main__":
    unittest.main()
