import importlib.util
import os
from pathlib import Path
import re
import socket
import ssl
import struct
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

with tempfile.TemporaryDirectory(prefix="lease-queue-test-") as directory:
    directory = Path(directory)
    credentials = directory / "credentials.txt"
    certificate = directory / "server.crt"
    key = directory / "server.key"
    subprocess.run(
        [sys.executable, str(root / "part1_server_common/tools/credential_admin.py"),
         "generate", "--output", str(credentials), "--ids", "1-101"],
        check=True, stdout=subprocess.DEVNULL,
    )
    subprocess.run(
        ["openssl", "req", "-x509", "-newkey", "rsa:2048", "-sha256",
         "-nodes", "-days", "1", "-keyout", str(key), "-out", str(certificate),
         "-subj", "/CN=localhost",
         "-addext", "subjectAltName=DNS:localhost,IP:127.0.0.1"],
        check=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
    )
    key.chmod(0o600)
    for line in credentials.read_text(encoding="ascii").splitlines():
        if not line or line.startswith("#"):
            continue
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
    holders = []
    observer = None
    fleet = None
    log_path = directory / "fleet.log"
    with (directory / "server.log").open("w+") as server_log, \
            log_path.open("w+") as fleet_log:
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

            for index in range(20):
                connection = protocol.connect_and_auth(port, index + 1)
                status, lease_id, _ = protocol.acquire(
                    connection, index + 1, 1, index, ttl=30, request_id=3
                )
                if status != protocol.OK:
                    raise AssertionError(f"could not hold charger {index}")
                holders.append((connection, lease_id))

            def renew_holders():
                for connection, lease_id in holders:
                    reply = protocol.command(
                        connection, protocol.RENEW_LEASE, 4,
                        struct.pack("!QH", lease_id, 30),
                    )
                    if struct.unpack("!I", reply[:4])[0] != protocol.OK:
                        raise AssertionError("test lease renewal failed")
                if observer is not None:
                    protocol.snapshot(observer, 4)

            observer = protocol.connect_and_auth(port, 0xFFFFFFFE)
            fleet = subprocess.Popen(
                [simulator, "--ros-args", "-p", f"port:={port}",
                 "-p", "robot_count:=1", "-p", "first_robot_id:=101"],
                env=env, stdout=fleet_log, stderr=subprocess.STDOUT,
            )
            deadline = time.monotonic() + 40
            next_renewal = 0
            charger_index = None
            while time.monotonic() < deadline:
                if fleet.poll() is not None:
                    raise RuntimeError("fleet simulator exited unexpectedly")
                match = re.search(
                    r"robot 101 entered charger (\d+) waiting zone",
                    log_path.read_text(encoding="utf-8"),
                )
                if match:
                    charger_index = int(match.group(1))
                    break
                if time.monotonic() >= next_renewal:
                    renew_holders()
                    next_renewal = time.monotonic() + 1
                time.sleep(0.2)
            if charger_index is None:
                raise AssertionError("robot did not enter a local waiting zone")
            if charger_index not in (0, 10):
                raise AssertionError("robot chose a charger outside its service zone")

            renew_holders()
            time.sleep(1)
            _, robots, _ = protocol.snapshot(observer, 5)
            before = robots[101]
            for _ in range(4):
                renew_holders()
                time.sleep(1)
                _, robots, _ = protocol.snapshot(observer, 6)
            after = robots[101]
            if before[0] != after[0] or before[4:6] != after[4:6]:
                raise AssertionError("waiting robot moved or lost battery")

            connection, lease_id = holders[charger_index]
            reply = protocol.command(
                connection, protocol.RELEASE_LEASE, 5, struct.pack("!Q", lease_id)
            )
            if struct.unpack("!I", reply[:4])[0] != protocol.OK:
                raise AssertionError("test lease release failed")
            deadline = time.monotonic() + 5
            while time.monotonic() < deadline:
                _, _, resources = protocol.snapshot(observer, 7)
                if resources[(1, charger_index)][:2] == (1, 101):
                    break
                time.sleep(0.1)
            else:
                raise AssertionError("waiting robot did not promptly acquire released charger")
        except Exception:
            fleet_log.flush()
            server_log.flush()
            print(log_path.read_text(encoding="utf-8"), file=sys.stderr)
            print((directory / "server.log").read_text(encoding="utf-8"), file=sys.stderr)
            raise
        finally:
            if fleet is not None and fleet.poll() is None:
                fleet.terminate()
                fleet.wait(timeout=10)
            if observer is not None:
                observer.close()
            for connection, _ in holders:
                connection.close()
            server.terminate()
            server.wait(timeout=10)
