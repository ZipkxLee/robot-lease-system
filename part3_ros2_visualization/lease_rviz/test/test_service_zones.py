import importlib.util
import os
from pathlib import Path
import re
import socket
import ssl
import subprocess
import sys
import tempfile
import time


root = Path(__file__).resolve().parents[3]
spec = importlib.util.spec_from_file_location(
    "lease_integration", root / "part1_server_common" / "tests" / "integration.py"
)
protocol = importlib.util.module_from_spec(spec)
spec.loader.exec_module(protocol)
simulator = sys.argv[1]
edges = (-30, -23, -17, -11, -5, 1, 7, 13, 19, 25, 30)

with tempfile.TemporaryDirectory(prefix="lease-zones-test-") as name:
    directory = Path(name)
    credentials = directory / "credentials.txt"
    certificate = directory / "server.crt"
    key = directory / "server.key"
    subprocess.run(
        [sys.executable, str(root / "part1_server_common/tools/credential_admin.py"),
         "generate", "--output", str(credentials), "--ids", "101-200"],
        check=True, stdout=subprocess.DEVNULL,
    )
    subprocess.run(
        ["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
         "-keyout", str(key), "-out", str(certificate), "-subj", "/CN=localhost",
         "-addext", "subjectAltName=DNS:localhost,IP:127.0.0.1"],
        check=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
    )
    key.chmod(0o600)
    for line in credentials.read_text(encoding="ascii").splitlines():
        if line and not line.startswith("#"):
            robot_id, key_id, permissions, _, secret = line.split()
            protocol.CREDENTIALS[int(robot_id)] = (
                int(key_id), bytes.fromhex(secret), int(permissions)
            )
    protocol.TLS_CONTEXT = ssl.create_default_context(cafile=str(certificate))
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    env = os.environ.copy()
    env.update(
        LEASE_CREDENTIALS_FILE=str(credentials),
        LEASE_TLS_CERT=str(certificate),
        LEASE_TLS_KEY=str(key),
        LEASE_TLS_CA=str(certificate),
        LEASE_AUDIT_LOG=str(directory / "audit.jsonl"),
        ROS_DOMAIN_ID=str(100 + os.getpid() % 100),
        ROS_LOG_DIR=str(directory / "ros-log"),
    )
    observer = None
    fleet = None
    with (directory / "server.log").open("w+") as server_log, \
            (directory / "fleet.log").open("w+") as fleet_log:
        server = subprocess.Popen(
            [str(root / "build/lease_server"), str(port)],
            env=env, stdout=server_log, stderr=subprocess.STDOUT,
        )
        try:
            for _ in range(100):
                if server.poll() is not None:
                    raise RuntimeError("test server exited before listening")
                try:
                    with socket.create_connection(("127.0.0.1", port), timeout=0.1):
                        break
                except OSError:
                    time.sleep(0.1)
            else:
                raise RuntimeError("test server did not start")

            observer = protocol.connect_and_auth(port, 0xFFFFFFFE)
            fleet = subprocess.Popen(
                [simulator, "--ros-args", "-p", f"port:={port}"],
                env=env, stdout=fleet_log, stderr=subprocess.STDOUT,
            )
            start = time.monotonic()
            deadline = start + 75
            connected_together = False
            observed_positions = set()
            deliveries = set()
            charger_events = set()
            while time.monotonic() < deadline:
                if fleet.poll() is not None:
                    raise RuntimeError("fleet simulator exited unexpectedly")
                _, robots, _ = protocol.snapshot(observer, 5)
                connected = 0
                for robot_id in range(101, 201):
                    if robot_id not in robots:
                        continue
                    robot = robots[robot_id]
                    zone = (robot_id - 101) % 10
                    connected += bool(robot[1] & protocol.ROBOT_FLAG_CONNECTED)
                    if robot[4:6] != (0.0, 0.0):
                        observed_positions.add(robot_id)
                        if not edges[zone] + 0.30 - 1e-5 <= robot[4] <= \
                                edges[zone + 1] - 0.30 + 1e-5:
                            raise AssertionError(f"robot {robot_id} left zone {zone + 1}")
                    if robot[1] & protocol.ROBOT_FLAG_LEASE_ACTIVE and robot[2] == 1:
                        if robot[3] not in (zone, zone + 10):
                            raise AssertionError(f"robot {robot_id} used a foreign charger")
                connected_together |= connected == 100
                fleet_log.flush()
                log = (directory / "fleet.log").read_text(encoding="utf-8")
                for robot_id, table, zone_number in re.findall(
                        r"robot (\d+) delivering to table (\d+) in zone (\d+)", log):
                    zone = (int(robot_id) - 101) % 10
                    table_x = -26 + (int(table) % 14) * 4
                    if int(zone_number) != zone + 1 or not (
                            edges[zone] < table_x < edges[zone + 1]):
                        raise AssertionError("robot delivered to a foreign table")
                    deliveries.add(zone)
                for robot_id, charger in re.findall(
                        r"robot (\d+) acquired charger (\d+) lease", log):
                    zone = (int(robot_id) - 101) % 10
                    if int(charger) not in (zone, zone + 10):
                        raise AssertionError("robot acquired a foreign charger")
                    charger_events.add((int(robot_id), int(charger)))
                if (time.monotonic() - start >= 30 and connected_together and
                        len(observed_positions) == 100 and
                        len(deliveries) == 10 and charger_events):
                    break
                time.sleep(0.5)
            if not connected_together or len(observed_positions) != 100:
                raise AssertionError("100 robots did not connect and report positions")
            if len(deliveries) != 10 or not charger_events:
                raise AssertionError(
                    f"missing delivery or charging activity: zones={sorted(deliveries)}"
                )
            if "blocked by service zone boundary" in log or "blocked by map obstacle" in log:
                errors = [line for line in log.splitlines()
                          if "blocked by service zone boundary" in line or
                          "blocked by map obstacle" in line]
                raise AssertionError("fleet planned an invalid movement: " + repr(errors))
            print("100 robots connected; all 10 zones delivered; charger assignments valid")
        except Exception:
            fleet_log.flush()
            server_log.flush()
            print(Path(fleet_log.name).read_text(encoding="utf-8")[-10000:], file=sys.stderr)
            print(Path(server_log.name).read_text(encoding="utf-8")[-3000:], file=sys.stderr)
            raise
        finally:
            if fleet is not None and fleet.poll() is None:
                fleet.terminate()
                fleet.wait(timeout=15)
            if observer is not None:
                observer.close()
            server.terminate()
            server.wait(timeout=10)
