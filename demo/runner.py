#!/usr/bin/env python3
"""Run demonstrations against the configured live lease server."""

import argparse
import concurrent.futures
import contextlib
import inspect
import json
import os
from pathlib import Path
import re
import secrets
import select
import shlex
import signal
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "part1_server_common" / "tests"))
sys.path.insert(0, str(ROOT / "part1_server_common" / "tools"))
import integration as lease  # noqa: E402
from credential_admin import read_file  # noqa: E402


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def handle_termination(_signum, _frame):
    raise SystemExit("test interrupted")


def trace(message):
    print(f"[demo] {message}", file=sys.stderr, flush=True)


def run_step(label, function, *args):
    trace(f"Starting: {label}")
    try:
        result = function(*args)
    except Exception as error:
        trace(f"Failed: {label} ({type(error).__name__}: {error})")
        raise
    trace(f"Passed: {label}")
    return result


@contextlib.contextmanager
def isolated_server(evidence=None):
    server_path = ROOT / "build" / "lease_server"
    client_path = ROOT / "build" / "lease_client"
    require(server_path.is_file() and client_path.is_file(),
            "build/lease_server or build/lease_client was not found. Run make first.")

    lease.CREDENTIALS.clear()
    rows = []
    for robot_id in list(range(1, 1101)) + [2000, 3000, 4294967294]:
        permissions = 2 if robot_id in (2000, 4294967294) else 1
        secret = secrets.token_bytes(32)
        lease.CREDENTIALS[robot_id] = (1, secret, permissions)
        rows.append((robot_id, 1, permissions, 0, secret))

    with tempfile.TemporaryDirectory(prefix="lease-demo-") as directory:
        directory = Path(directory)
        credentials = directory / "credentials.txt"
        certificate = directory / "server.crt"
        private_key = directory / "server.key"
        audit = directory / "audit.jsonl"
        lease.write_credentials(str(credentials), rows)
        audit.touch(mode=0o600)
        result = subprocess.run(
            ["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
             "-days", "1", "-keyout", str(private_key), "-out", str(certificate),
             "-subj", "/CN=127.0.0.1",
             "-addext", "subjectAltName=IP:127.0.0.1,DNS:localhost"],
            capture_output=True, text=True, timeout=15, check=False,
        )
        require(result.returncode == 0,
                "Failed to generate temporary TLS certificate: " + result.stderr[-1000:])
        private_key.chmod(0o600)
        lease.TLS_CONTEXT = ssl.create_default_context(cafile=str(certificate))
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            port = probe.getsockname()[1]
        environment = os.environ.copy()
        environment.update({
            "LEASE_BIND": "127.0.0.1",
            "LEASE_CREDENTIALS_FILE": str(credentials),
            "LEASE_AUDIT_LOG": str(audit),
            "LEASE_TLS_CERT": str(certificate),
            "LEASE_TLS_KEY": str(private_key),
            "LEASE_TLS_CA": str(certificate),
            "LEASE_LOG_LEVEL": "info",
        })
        with (directory / "server.log").open("w+", encoding="utf-8") as server_log:
            server = subprocess.Popen(
                [str(server_path), str(port)], env=environment,
                stdout=server_log, stderr=subprocess.STDOUT,
            )
            try:
                deadline = time.monotonic() + 8
                while time.monotonic() < deadline:
                    if server.poll() is not None:
                        server_log.flush()
                        server_log.seek(0)
                        raise RuntimeError("Isolated server failed to start: " + server_log.read()[-2000:])
                    try:
                        with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                            break
                    except OSError:
                        time.sleep(0.05)
                else:
                    raise RuntimeError("Timed out starting the isolated server.")
                trace(f"Isolated server started: pid={server.pid}, port={port}")
                yield server, port, environment, certificate, client_path
            finally:
                try:
                    if server.poll() is None:
                        trace(f"Sending SIGINT to isolated server pid={server.pid}")
                        server.send_signal(signal.SIGINT)
                        try:
                            server.wait(timeout=8)
                        except subprocess.TimeoutExpired:
                            server.kill()
                            server.wait()
                            raise RuntimeError("The isolated server did not shut down cleanly before the timeout.")
                    require(server.returncode == 0,
                            f"Isolated server exited with code {server.returncode}, not a normal shutdown.")
                    require('"event":"server.stopped"' in audit.read_text(encoding="utf-8"),
                            "Audit log is missing server.stopped; clean shutdown could not be confirmed.")
                    trace(f"Isolated server stopped: exit={server.returncode}; audit event server.stopped confirmed")
                finally:
                    server_log.flush()
                    server_log.seek(0)
                    if evidence is not None:
                        log = server_log.read()
                        evidence["server_log"] = (
                            "[Server log too long; showing the last 32768 characters]\n" if len(log) > 32768 else ""
                        ) + log[-32768:]


def ipc_demo(server, port, _environment, _certificate, _client_path):
    with contextlib.ExitStack() as stack:
        owner = stack.enter_context(contextlib.closing(lease.connect_and_auth(port, 41)))
        contender = stack.enter_context(contextlib.closing(lease.connect_and_auth(port, 42)))
        observer = stack.enter_context(contextlib.closing(lease.connect_and_auth(port, 2000)))
        children_path = Path(f"/proc/{server.pid}/task/{server.pid}/children")
        children = children_path.read_text(encoding="ascii").split()
        require(len(children) >= 3, "Fewer than three independent server worker processes were observed.")
        status, lease_id, _ = lease.acquire(owner, 41, 1, 0)
        trace(f"REQUEST_LEASE robot=41 resource=charger:0 status={status} lease_id={lease_id}")
        require(status == lease.OK and lease_id != 0, "The first client could not acquire a lease.")
        total, _robots, resources = lease.snapshot(observer)
        trace(f"GET_SYSINFO charger:0 occupied={resources[(1, 0)][0]} owner={resources[(1, 0)][1]} total_requests={total}")
        require(resources[(1, 0)][:2] == (1, 41),
                "A snapshot from another connection did not show the first client's lease.")
        contender_status = lease.acquire(contender, 42, 1, 0)[0]
        trace(f"REQUEST_LEASE robot=42 resource=charger:0 status={contender_status} (BUSY={lease.BUSY})")
        require(contender_status == lease.BUSY,
                "The second client was not rejected by the exclusivity policy.")
        released = lease.command(owner, lease.RELEASE_LEASE, 3, struct.pack("!Q", lease_id))
        release_status = struct.unpack("!I", released)[0]
        trace(f"RELEASE_LEASE robot=41 status={release_status}")
        require(release_status == lease.OK, "Failed to release the lease.")
        retry_status = lease.acquire(contender, 42, 1, 0, request_id=3)[0]
        trace(f"REQUEST_LEASE robot=42 retry status={retry_status} (OK={lease.OK})")
        require(retry_status == lease.OK,
                "The second client could not acquire the lease after release.")
        return [
            f"Master PID: {server.pid}; observed {len(children)} child processes, PIDs: {', '.join(children)}.",
            "Client 41 acquired charger 0; a worker snapshot from another connection read owner=41.",
            "Concurrent acquisition by client 42 returned BUSY; retry after release returned OK.",
            f"Shared snapshot request count: {total}; cross-process visibility and exclusivity behaved as expected.",
        ]


def lease_demo(_server, port, _environment, _certificate, _client_path):
    run_step("100-way charger contention: expected 1 OK / 99 BUSY", lease.exercise_concurrent_exclusion, port)
    run_step("Reclamation after two-second TTL", lease.exercise_ttl, port)
    run_step("Channel capacity, release, and TTL", lease.exercise_corridor_capacity, port)
    run_step("100-way channel contention: expected 5 OK / 95 BUSY", lease.exercise_concurrent_corridor_capacity, port)
    return [
        "100 connections contended for one charger: 1 OK, 99 BUSY.",
        "TTL was 2 seconds; after waiting 2.2 seconds, another client acquired the expired resource.",
        "Channel capacity is 5: the sixth client received BUSY; the resource became available after release or expiration.",
        "100 connections contended for one channel: 5 OK, 95 BUSY.",
    ]


def security_demo(_server, port, _environment, certificate, _client_path):
    with contextlib.closing(lease.tls_connect(port)) as connection:
        version = connection.version()
    trace(f"TLS handshake negotiated version: {version}")
    require(version == "TLSv1.3", f"TLS version is not 1.3: {version}")
    with contextlib.closing(socket.create_connection(("127.0.0.1", port), timeout=4)) as raw:
        raw.settimeout(4)
        lease.send_packet(raw, lease.AUTH, 1, struct.pack("!II", 900, 1) + secrets.token_bytes(32))
        try:
            response = raw.recv(1)
        except ConnectionResetError:
            response = b""
        require(response == b"", "The plaintext connection was not closed.")
    trace("Plaintext LSv1 connection was closed")
    run_step("TLS 1.3 enforcement", lease.exercise_tls_requirements, port, str(certificate))
    run_step("Invalid CRC and HMAC", lease.exercise_bad_crc, port)
    run_step("Replay of an old HMAC proof", lease.exercise_replay_rejection, port)
    run_step("Observer and robot permissions", lease.exercise_permissions, port)
    return [
        f"Successful connection negotiated {version}; plaintext LSv1 and TLS 1.2 were rejected.",
        "The invalid-CRC packet was disconnected; the invalid HMAC proof failed authentication.",
        "Replaying an old HMAC proof across connections was rejected.",
        "Robot and read-only observer permission restrictions behaved as expected.",
        "These negative tests ran against an isolated server; they did not decrypt existing fleet traffic.",
    ]


def reliability_demo(_server, port, _environment, _certificate, _client_path):
    with contextlib.closing(lease.connect_and_auth(port, 41)) as first:
        reply = lease.command(first, lease.HEARTBEAT, 3)
        status = struct.unpack("!I", reply)[0]
        trace(f"First HEARTBEAT robot=41 status={status}")
        require(status == lease.OK, "First Heartbeat failed.")
    with contextlib.closing(lease.connect_and_auth(port, 41)) as reconnected:
        reply = lease.command(reconnected, lease.HEARTBEAT, 3)
        status = struct.unpack("!I", reply)[0]
        trace(f"HEARTBEAT after reauthentication robot=41 status={status}")
        require(status == lease.OK, "Heartbeat failed after reconnect.")
    run_step("Reclamation after two-second TTL", lease.exercise_ttl, port)
    return [
        "Initial connection and Heartbeat: OK; after disconnecting, the same identity reauthenticated and Heartbeat returned OK.",
        "Another client acquired the resource after the lease TTL expired.",
        "This test verifies successful reconnection; it does not claim to test automatic fleet reconnection.",
    ]


def stress_demo(_server, port, environment, _certificate, client_path):
    trace(f"Starting C client: {client_path} --host 127.0.0.1 --port {port} --threads 100 --iterations 2")
    result = subprocess.run(
        [str(client_path), "--host", "127.0.0.1", "--port", str(port),
         "--threads", "100", "--iterations", "2"],
        env=environment, capture_output=True, text=True, timeout=50, check=False,
    )
    trace(f"C client exit code: {result.returncode}")
    if result.stdout:
        print("[C Client stdout]\n" + result.stdout, file=sys.stderr, end="", flush=True)
    if result.stderr:
        print("[C Client stderr]\n" + result.stderr, file=sys.stderr, end="", flush=True)
    require(result.returncode == 0, "C stress-test client failed:\n" + result.stderr[-2000:])
    require(re.search(r"\bthreads=100\b", result.stdout) is not None,
            "C stress-test output did not report 100 threads.")
    require(re.search(r"\bcompleted=200 failed=0\b", result.stdout) is not None,
            "C stress test did not complete all 200 iterations:\n" + result.stdout[-2000:])
    with contextlib.closing(lease.connect_and_auth(port, 2000)) as observer:
        _total, robots, _resources = lease.snapshot(observer)
    require(set(range(1, 101)).issubset(robots), "Snapshot is missing robot records for stress-test clients.")
    return [
        "Real C/pthread stress-test client: 100 threads, 2 iterations each.",
        *result.stdout.strip().splitlines(),
        "Server snapshot contains robot records for all 100 stress-test clients.",
    ]


def architecture_demo(_server, port, _environment, _certificate, client_path):
    libraries = []
    for executable in (ROOT / "build" / "lease_server", client_path):
        result = subprocess.run(
            ["ldd", str(executable)], capture_output=True, text=True, timeout=10, check=False,
        )
        trace(f"Running ldd: {executable}; exit code={result.returncode}")
        if result.stdout:
            print("[ldd stdout]\n" + result.stdout, file=sys.stderr, end="", flush=True)
        if result.stderr:
            print("[ldd stderr]\n" + result.stderr, file=sys.stderr, end="", flush=True)
        require(result.returncode == 0, f"ldd could not inspect {executable.name}.")
        matches = [line for line in result.stdout.splitlines()
                   if "liblease_common.so" in line and "=>" in line]
        require(len(matches) == 1 and "not found" not in matches[0],
                f"{executable.name} did not load the liblease_common shared library.")
        location = matches[0].split("=>", 1)[1].rsplit(" (0x", 1)[0].strip()
        libraries.append(Path(location).resolve(strict=True))
    require(libraries[0] == libraries[1], "Server and client resolved different shared libraries.")

    with contextlib.ExitStack() as stack:
        left, right = socket.socketpair()
        stack.callback(left.close)
        stack.callback(right.close)
        lease.send_packet(left, lease.HEARTBEAT, 123)
        header = lease.recv_exact(right, 20)
    magic, version, opcode, flags, request_id, length, checksum = struct.unpack("!IBBHIII", header)
    require((magic, version, opcode, flags, request_id, length) ==
            (lease.MAGIC, 1, lease.HEARTBEAT, 0, 123, 0),
            "LSv1 Heartbeat example header fields are incorrect.")
    require(checksum == lease.zlib.crc32(header[:16]) & 0xFFFFFFFF, "LSv1 header CRC is incorrect.")
    trace(f"LSv1 Heartbeat 20-byte header generated by the test tool (hex): {header.hex(' ')}")
    with contextlib.closing(lease.connect_and_auth(port, 41)) as connection:
        reply = lease.command(connection, lease.HEARTBEAT, 123)
        status = struct.unpack("!I", reply)[0]
    trace(f"Live server HEARTBEAT response status={status}")
    require(status == lease.OK, "Server did not respond successfully to LSv1 Heartbeat.")
    run_step("Live server rejects invalid CRC", lease.exercise_bad_crc, port)
    return [
        f"ldd resolved the same shared library for the server and C client: {libraries[0]}.",
        f"LSv1 Heartbeat header generated by the test tool (20 bytes; not a network packet capture): {header.hex(' ')}.",
        "Header Magic, Version, OpCode, Request ID, length, and CRC checks passed.",
        f"Heartbeat after TLS/HMAC authentication on the live server returned status={status}; invalid CRC was rejected.",
    ]


def live_settings():
    credentials = os.environ.get(
        "DEMO_OBSERVER_CREDENTIALS",
        str(Path.home() / ".local" / "share" / "robot-lease" / "rviz.txt"),
    )
    ca_file = os.environ.get(
        "LEASE_TLS_CA",
        str(Path.home() / ".local" / "share" / "robot-lease" / "ca.crt"),
    )
    robot_id = int(os.environ.get("DEMO_OBSERVER_ID", "4294967294"))
    port = int(os.environ.get("LEASE_SERVER_PORT", "17077"))
    require(1 <= port <= 65535, "LEASE_SERVER_PORT must be between 1 and 65535.")
    lease.TLS_CONTEXT = ssl.create_default_context(cafile=ca_file)
    lease.TLS_CONTEXT.minimum_version = ssl.TLSVersion.TLSv1_3
    load_identity(credentials, robot_id, 2)
    return port, robot_id


def load_identity(path, robot_id, permission, exclusive=False):
    rows = read_file(path)
    if exclusive:
        require(all(row[0] == robot_id for row in rows),
                "The control credential file must contain only the specified demo robot ID.")
    now = int(time.time())
    entries = [
        row for row in rows
        if row[0] == robot_id and row[2] == permission and (row[3] == 0 or row[3] >= now)
    ]
    label = "read-only observer" if permission == 2 else "demo robot"
    require(bool(entries), f"No valid {label} credential found. Check the ID, permissions, and file.")
    entry = max(entries, key=lambda row: row[1])
    lease.CREDENTIALS[robot_id] = (entry[1], bytes.fromhex(entry[4]), entry[2])


def live_test_settings():
    port, observer_id = live_settings()
    mode = os.environ.get("DEMO_CAPTURE_MODE", "host")
    require(mode in ("host", "docker"), "DEMO_CAPTURE_MODE supports only host or docker.")
    if mode == "docker":
        command = ["docker", "compose", "-f", str(ROOT / "docker" / "docker-compose.yml"),
                   "port", "lease-server", "17077"]
        result = subprocess.run(command, capture_output=True, text=True, timeout=10, check=False)
        expected = f"127.0.0.1:{port}"
        require(result.returncode == 0 and result.stdout.strip() == expected,
                f"Target {expected} does not match the Compose server published port: {result.stdout.strip()} {result.stderr.strip()}")
        trace(f"Confirmed Compose server published port: {result.stdout.strip()}")
    credential_path = os.environ.get(
        "DEMO_TEST_CREDENTIALS",
        str(Path.home() / ".local/share/robot-lease/demo-test.txt"),
    )
    rows = read_file(credential_path)
    test_ids = set(range(601, 701))
    require(all(row[0] in test_ids and row[2] == 1 for row in rows),
            "The test credential file may contain only robot credentials for IDs 601–700.")
    now = int(time.time())
    for robot_id in sorted(test_ids):
        entries = [row for row in rows if row[0] == robot_id and
                   (row[3] == 0 or row[3] >= now)]
        require(bool(entries), f"Test credentials are missing a valid entry for ID {robot_id}.")
        entry = max(entries, key=lambda row: row[1])
        lease.CREDENTIALS[robot_id] = (entry[1], bytes.fromhex(entry[4]), entry[2])
    _tls, _total, robots, resources = read_live_snapshot(port, observer_id)
    busy = [robot_id for robot_id in test_ids if robot_id in robots and
            robots[robot_id][1] & (lease.ROBOT_FLAG_CONNECTED | lease.ROBOT_FLAG_LEASE_ACTIVE)]
    require(not busy, f"Demo test IDs are online or hold leases: {busy}; tests were not run.")
    require(not resources[(1, 20)][0] and not resources[(2, 15)][0],
            "A demo resource is already leased; tests were not run. Release it or wait for it to expire.")
    trace(f"Target server: 127.0.0.1:{port}; dedicated test IDs 601–700 and demo resources checked")
    return port, observer_id, credential_path


def release_test_lease(connection, lease_id, request_id):
    reply = lease.command(connection, lease.RELEASE_LEASE, request_id, struct.pack("!Q", lease_id))
    status = struct.unpack("!I", reply)[0]
    require(status == lease.OK, f"Failed to release test lease {lease_id}, status={status}; wait for the TTL.")


def live_process_tree():
    command = ["ps", "-eo", "pid=,ppid=,comm="]
    if os.environ.get("DEMO_CAPTURE_MODE", "host") == "docker":
        command = ["docker", "compose", "-f", str(ROOT / "docker" / "docker-compose.yml"),
                   "exec", "-T", "lease-server", *command]
    trace(f"Reading server processes: {shlex.join(command)}")
    result = subprocess.run(command, capture_output=True, text=True, timeout=10, check=False)
    require(result.returncode == 0, f"Unable to read server processes: {result.stderr[-1000:]}")
    processes = []
    for line in result.stdout.splitlines():
        fields = line.split()
        if len(fields) == 3 and fields[2] == "lease_server":
            processes.append((int(fields[0]), int(fields[1])))
    pids = {pid for pid, _ppid in processes}
    masters = [pid for pid, ppid in processes if ppid not in pids]
    require(len(masters) == 1, "Could not uniquely identify the lease_server master process in the target environment.")
    children = [pid for pid, ppid in processes if ppid == masters[0]]
    trace(f"Server master PID={masters[0]}; worker PIDs={children}")
    return masters[0], children


def audit_command(script, *args):
    command = ["python3", "-c", script, *map(str, args)]
    if os.environ.get("DEMO_CAPTURE_MODE", "host") == "docker":
        command = ["docker", "compose", "-f", str(ROOT / "docker" / "docker-compose.yml"),
                   "exec", "-T", "lease-server", *command]
    trace(f"Reading server audit log: {shlex.join(command)}")
    result = subprocess.run(command, capture_output=True, text=True, timeout=10, check=False)
    require(result.returncode == 0, f"Unable to read server audit log: {result.stderr[-1000:]}")
    return result.stdout


def audit_cursor():
    script = ("import json,os; s=os.stat(os.environ['LEASE_AUDIT_LOG']); "
              "print(json.dumps([s.st_ino,s.st_size]))")
    return json.loads(audit_command(script))


def audit_since(cursor, observer_id):
    script = (
        "import json,os,sys\n"
        "p=os.environ['LEASE_AUDIT_LOG']\n"
        "with open(p, encoding='utf-8') as f:\n"
        " s=os.fstat(f.fileno())\n"
        " if s.st_ino != int(sys.argv[1]) or s.st_size < int(sys.argv[2]):"
        " raise RuntimeError('audit log rotated or truncated')\n"
        " f.seek(int(sys.argv[2]))\n"
        " for line in f:\n"
        "  row=json.loads(line)\n"
        "  if 601 <= row['robot_id'] <= 700 or row['robot_id'] == int(sys.argv[3]):"
        " print(line, end='')\n"
    )
    return audit_command(script, cursor[0], cursor[1], observer_id)


def live_ipc(port, observer_id, _credential_path):
    cursor = audit_cursor()
    with contextlib.ExitStack() as stack:
        owner = stack.enter_context(contextlib.closing(lease.connect_and_auth(port, 601)))
        contender = stack.enter_context(contextlib.closing(lease.connect_and_auth(port, 602)))
        observer = stack.enter_context(contextlib.closing(lease.connect_and_auth(port, observer_id)))
        master, children = live_process_tree()
        records = [json.loads(line) for line in audit_since(cursor, observer_id).splitlines()]
        authenticated = {
            robot_id: {row["pid"] for row in records if row["event"] == "auth.succeeded" and
                       row["robot_id"] == robot_id and row["pid"] in children}
            for robot_id in (601, 602)
        }
        require(all(authenticated.values()),
                f"Could not identify each connection's worker from the server audit log: {authenticated}.")
        worker_pids = {next(iter(authenticated[robot_id])) for robot_id in (601, 602)}
        require(len(worker_pids) == 2, f"The audit log did not show two independent workers: {sorted(worker_pids)}.")
        trace(f"Server audit worker PIDs for test IDs 601 and 602: {sorted(worker_pids)}")
        status, lease_id, _ = lease.acquire(owner, 601, 1, 20, ttl=20, request_id=3)
        trace(f"REQUEST_LEASE id=601 charger=20 status={status} lease_id={lease_id}")
        require(status == lease.OK and lease_id, f"Failed to acquire demo lease: status={status}.")
        try:
            _total, _robots, resources = lease.snapshot(observer, 3)
            require(resources[(1, 20)][:2] == (1, 601), "The cross-connection snapshot did not show the demo lease.")
            status2 = lease.acquire(contender, 602, 1, 20, ttl=20, request_id=3)[0]
            trace(f"GET_SYSINFO owner={resources[(1, 20)][1]}；contender status={status2}")
            require(status2 == lease.BUSY, f"Contender did not receive BUSY: status={status2}.")
        finally:
            release_test_lease(owner, lease_id, 4)
        status3, retry_id, _ = lease.acquire(contender, 602, 1, 20, ttl=20, request_id=4)
        trace(f"RELEASE then REQUEST_LEASE id=602 status={status3} lease_id={retry_id}")
        require(status3 == lease.OK and retry_id, f"Retry after release failed: status={status3}.")
        release_test_lease(contender, retry_id, 5)
    return [
        f"Existing server master PID={master}; audit records confirm that IDs 601 and 602 were handled by different workers {sorted(worker_pids)}.",
        "Test ID 601 acquired demo charger 20; another connection's snapshot confirmed the owner, and ID 602 received BUSY.",
        "After release, ID 602 successfully acquired and released the demo lease.",
    ]


def live_contention(port, resource_type, index, expected):
    start = threading.Barrier(100)
    completed = threading.Barrier(100)

    def contend(robot_id):
        with contextlib.closing(lease.connect_and_auth(port, robot_id)) as connection:
            lease_id = 0
            try:
                start.wait(timeout=20)
                status, lease_id, _ = lease.acquire(connection, robot_id, resource_type, index,
                                                    ttl=30, request_id=3)
                completed.wait(timeout=20)
                return status
            finally:
                if lease_id:
                    release_test_lease(connection, lease_id, 4)

    with concurrent.futures.ThreadPoolExecutor(max_workers=100) as executor:
        results = list(executor.map(contend, range(601, 701)))
    ok, busy = results.count(lease.OK), results.count(lease.BUSY)
    trace(f"100-way contention type={resource_type} index={index} OK={ok} BUSY={busy}")
    require(ok == expected and busy == 100 - expected,
            f"Unexpected contention result: OK={ok}, BUSY={busy}; expected {expected}/{100 - expected}.")
    return ok, busy


def live_ttl(port):
    with contextlib.ExitStack() as stack:
        owner = stack.enter_context(contextlib.closing(lease.connect_and_auth(port, 601)))
        contender = stack.enter_context(contextlib.closing(lease.connect_and_auth(port, 602)))
        status, first_id, _ = lease.acquire(owner, 601, 1, 20, ttl=2, request_id=3)
        require(status == lease.OK and first_id, f"TTL test acquisition failed: status={status}.")
        time.sleep(2.2)
        status, second_id, _ = lease.acquire(contender, 602, 1, 20, ttl=20, request_id=3)
        trace(f"TTL=2s: id=601 lease={first_id}; id=602 status={status} lease={second_id}")
        require(status == lease.OK and second_id, f"Reacquisition after TTL expiration failed: status={status}.")
        release_test_lease(contender, second_id, 4)


def live_lease(port, _observer_id, _credential_path):
    live_contention(port, 1, 20, 1)
    live_ttl(port)
    live_contention(port, 2, 15, 5)
    return ["Existing server demo charger: 100-way contention, 1 OK / 99 BUSY.",
            "After the 2-second TTL expired, another test identity acquired and released the resource.",
            "Existing server demo channel: 100-way contention, 5 OK / 95 BUSY."]


def security_check(evidence, label, operation, expected, function):
    step = {"label": label, "operation": operation, "expected": expected,
            "observed": "No response received yet", "passed": False}
    evidence.setdefault("security_checks", []).append(step)
    try:
        step["observed"], step["passed"] = function()
    except Exception as error:
        step["observed"] = f"{type(error).__name__}: {error}"
        trace(f"{label} failed: {step['observed']}")
        raise
    trace(f"{label}：{step['observed']}")
    require(step["passed"], f"{label} verification failed: {step['observed']}")


def live_security(port, observer_id, _credential_path, evidence=None):
    if evidence is None:
        evidence = {}
    ca_file = os.environ.get("LEASE_TLS_CA", str(Path.home() / ".local/share/robot-lease/ca.crt"))

    def tls13():
        with contextlib.closing(lease.tls_connect(port)) as connection:
            version, cipher = connection.version(), connection.cipher()
        return f"Negotiated version={version}; cipher={cipher[0] if cipher else 'unavailable'}", version == "TLSv1.3"

    def plaintext():
        with contextlib.closing(socket.create_connection(("127.0.0.1", port), timeout=4)) as raw:
            raw.settimeout(4)
            lease.send_packet(raw, lease.AUTH, 1, struct.pack("!II", 601, 1) + secrets.token_bytes(32))
            try:
                response = raw.recv(1)
            except ConnectionResetError:
                return "Connection reset by peer", True
        return f"recv returned {len(response)} byte(s); {'EOF' if not response else 'data received'}", response == b""

    def tls12():
        legacy = ssl.create_default_context(cafile=ca_file)
        legacy.minimum_version = ssl.TLSVersion.TLSv1_2
        legacy.maximum_version = ssl.TLSVersion.TLSv1_2
        with contextlib.closing(socket.create_connection(("127.0.0.1", port), timeout=4)) as raw:
            try:
                with legacy.wrap_socket(raw, server_hostname="127.0.0.1") as connection:
                    return f"Handshake succeeded; negotiated version={connection.version()}", False
            except ssl.SSLError as error:
                reason = error.reason or type(error).__name__
                return f"Handshake failed: {reason}", reason == "TLSV1_ALERT_PROTOCOL_VERSION"

    def bad_crc():
        with contextlib.closing(lease.tls_connect(port)) as connection:
            payload = struct.pack("!II", 601, 1) + secrets.token_bytes(32)
            header = struct.pack("!IBBHII", lease.MAGIC, 1, lease.AUTH, 0, 1, len(payload))
            checksum = lease.zlib.crc32(header + payload) & 0xFFFFFFFF
            connection.sendall(header + struct.pack("!I", checksum ^ 1) + payload)
            try:
                response = connection.recv(1)
            except ConnectionResetError:
                return f"Expected CRC=0x{checksum:08x}; sent=0x{checksum ^ 1:08x}; connection reset", True
        return (f"Expected CRC=0x{checksum:08x}; sent=0x{checksum ^ 1:08x}; "
                f"recv returned {len(response)} byte(s){' (EOF)' if not response else ''}", response == b"")

    key_id, secret, _ = lease.CREDENTIALS[601]

    def bad_hmac():
        with contextlib.closing(lease.tls_connect(port)) as connection:
            client_nonce, server_nonce = lease.begin_auth(connection, 601, key_id)
            status = lease.finish_auth(connection, 601, key_id, client_nonce, server_nonce, bytes(32))
        return f"Server AUTH status={status} (UNAUTHENTICATED={lease.UNAUTHENTICATED})", status == lease.UNAUTHENTICATED

    def replay_hmac():
        with contextlib.closing(lease.tls_connect(port)) as first:
            first_client_nonce, first_server_nonce = lease.begin_auth(first, 601, key_id)
            replay = lease._client_proof(601, key_id, first_client_nonce, first_server_nonce, secret)
            first_status = lease.finish_auth(first, 601, key_id, first_client_nonce, first_server_nonce, secret)
        if first_status != lease.OK:
            return f"Initial AUTH status={first_status} (expected OK={lease.OK}); replay not attempted", False
        with contextlib.closing(lease.tls_connect(port)) as second:
            client_nonce, server_nonce = lease.begin_auth(second, 601, key_id)
            status = lease.finish_auth(second, 601, key_id, client_nonce, server_nonce, secret, proof=replay)
        fresh = (client_nonce, server_nonce) != (first_client_nonce, first_server_nonce)
        return (f"Initial status={first_status}; new challenge={'different' if fresh else 'same'}; "
                f"replay status={status} (UNAUTHENTICATED={lease.UNAUTHENTICATED})",
                fresh and status == lease.UNAUTHENTICATED)

    def robot_permission():
        with contextlib.closing(lease.connect_and_auth(port, 601)) as robot:
            status = struct.unpack("!I", lease.command(robot, lease.GET_SYSINFO, 3))[0]
        return f"Server GET_SYSINFO status={status} (FORBIDDEN={lease.FORBIDDEN})", status == lease.FORBIDDEN

    def observer_permission():
        with contextlib.closing(lease.connect_and_auth(port, observer_id)) as observer:
            reply = lease.command(observer, lease.REQUEST_LEASE, 3, struct.pack("!BBH", 1, 20, 5))
            status = struct.unpack("!I", reply[:4])[0]
        return f"Server REQUEST_LEASE status={status} (FORBIDDEN={lease.FORBIDDEN})", status == lease.FORBIDDEN

    for label, operation, expected, function in [
        ("TLS 1.3", "Connect to the existing server using the trusted CA", "Negotiate TLSv1.3", tls13),
        ("Plaintext LSv1", "Send AUTH over a connection without TLS", "Server closes or resets the connection", plaintext),
        ("TLS 1.2", "Restrict the client handshake to TLS 1.2", "Receive protocol_version alert", tls12),
        ("Invalid CRC", "Send an AUTH packet with an invalid checksum", "Server closes or resets the connection", bad_crc),
        ("Invalid HMAC", "Attempt authentication for ID 601 with an all-zero proof", "AUTH returns UNAUTHENTICATED", bad_hmac),
        ("Cross-connection replay", "Authenticate successfully, then replay the old proof with a new challenge", "Initial OK; replay UNAUTHENTICATED", replay_hmac),
        ("Robot permissions", "ID 601 sends GET_SYSINFO", "Response is FORBIDDEN", robot_permission),
        ("Observer permissions", "Read-only observer sends REQUEST_LEASE for a demo resource", "Response is FORBIDDEN", observer_permission),
    ]:
        security_check(evidence, label, operation, expected, function)
    return ["Existing server: TLS 1.3 passed; plaintext and TLS 1.2 were rejected.",
            "Existing server rejected invalid CRC, invalid HMAC, and cross-connection replay.",
            "Robots cannot read snapshots, and read-only observers cannot acquire leases."]


def live_reliability(port, _observer_id, _credential_path):
    for attempt in (1, 2):
        with contextlib.closing(lease.connect_and_auth(port, 601)) as connection:
            status = struct.unpack("!I", lease.command(connection, lease.HEARTBEAT, 3))[0]
            trace(f"Connection attempt {attempt} HEARTBEAT status={status}")
            require(status == lease.OK, f"Heartbeat attempt {attempt} failed: {status}.")
    live_ttl(port)
    return ["The test client reauthenticated after disconnecting from the existing server; both Heartbeats succeeded.",
            "Another test identity acquired the demo lease after TTL expiration; this does not verify automatic fleet reconnection."]


def live_stress(port, observer_id, credential_path):
    environment = os.environ.copy()
    environment["LEASE_CREDENTIALS_FILE"] = credential_path
    environment.setdefault("LEASE_TLS_CA", str(Path.home() / ".local/share/robot-lease/ca.crt"))
    command = [str(ROOT / "build" / "lease_client"), "--host", "127.0.0.1", "--port", str(port),
               "--threads", "100", "--iterations", "2", "--demo-resources"]
    trace(f"Running C stress test: {shlex.join(command)}")
    result = subprocess.run(command, env=environment, capture_output=True, text=True, timeout=60, check=False)
    if result.stdout:
        print("[C Client stdout]\n" + result.stdout, file=sys.stderr, end="", flush=True)
    if result.stderr:
        print("[C Client stderr]\n" + result.stderr, file=sys.stderr, end="", flush=True)
    require(result.returncode == 0 and re.search(r"\bcompleted=200 failed=0\b", result.stdout),
            f"Stress test against the existing server failed: exit={result.returncode}.")
    _tls, _total, robots, _resources = read_live_snapshot(port, observer_id)
    require(set(range(601, 701)).issubset(robots), "Server snapshot is missing stress-test identities.")
    return ["Existing server: C pthread stress test with 100 threads, 2 iterations each; demo resources only.",
            *result.stdout.strip().splitlines(), "Server snapshot includes all 100 dedicated test IDs."]


def live_architecture(port, _observer_id, _credential_path):
    with contextlib.closing(lease.connect_and_auth(port, 601)) as connection:
        status = struct.unpack("!I", lease.command(connection, lease.HEARTBEAT, 123))[0]
    trace(f"Existing server HEARTBEAT status={status}")
    require(status == lease.OK, "Existing server did not respond successfully to LSv1 Heartbeat.")
    client = ROOT / "build" / "lease_client"
    commands = [["ldd", str(client)]]
    if os.environ.get("DEMO_CAPTURE_MODE", "host") == "docker":
        commands.append(["docker", "compose", "-f", str(ROOT / "docker" / "docker-compose.yml"),
                         "exec", "-T", "lease-server", "ldd", "/workspace/build/lease_server"])
    else:
        commands.append(["ldd", str(ROOT / "build" / "lease_server")])
    for command in commands:
        trace(f"Running {shlex.join(command)}")
        result = subprocess.run(command, capture_output=True, text=True, timeout=10, check=False)
        if result.stdout:
            print("[ldd stdout]\n" + result.stdout, file=sys.stderr, end="", flush=True)
        if result.stderr:
            print("[ldd stderr]\n" + result.stderr, file=sys.stderr, end="", flush=True)
        require(result.returncode == 0 and
                any("liblease_common.so" in line and "not found" not in line
                    for line in result.stdout.splitlines()), "Shared-library check failed.")
    return ["The existing server responded successfully to an LSv1 Heartbeat after TLS/HMAC authentication.",
            "The server and client ldd output both include the shared library; this does not assert that they are the same file.",
            "TLS packet payloads were not decrypted; packet capture alone cannot display LSv1 fields."]


def run_command(command, timeout=30):
    trace(f"Running: {shlex.join(command)}")
    result = subprocess.run(command, capture_output=True, text=True, timeout=timeout, check=False)
    if result.stdout:
        print(result.stdout, file=sys.stderr, end="", flush=True)
    if result.stderr:
        print(result.stderr, file=sys.stderr, end="", flush=True)
    require(result.returncode == 0, f"Command failed: exit={result.returncode}; {shlex.join(command)}")
    return result.stdout.strip()


def live_shutdown(evidence):
    require(os.environ.get("DEMO_CAPTURE_MODE") == "docker",
            "The shutdown test currently supports Docker Compose only; no signal was sent to a native server.")
    port, observer_id = live_settings()
    require(port == 17077, "The Docker shutdown test supports only Compose published port 17077.")
    _tls, _total, robots, _resources = read_live_snapshot(port, observer_id)
    connected = sum(1 for robot_id, robot in robots.items()
                    if 1 <= robot_id <= 500 and robot[1] & lease.ROBOT_FLAG_CONNECTED)
    require(connected > 0, "No fleet robots are connected; the shutdown test was not run.")
    compose = ["docker", "compose", "-f", str(ROOT / "docker" / "docker-compose.yml")]

    container_id = run_command([*compose, "ps", "-q", "lease-server"])
    require(bool(container_id) and "\n" not in container_id, "Could not uniquely identify the Compose server container.")
    require(run_command([*compose, "port", "lease-server", "17077"]) == f"127.0.0.1:{port}",
            "The Compose server's published port does not match the target; the shutdown test was not run.")
    master, _children = live_process_tree()
    mounts = json.loads(run_command(["docker", "inspect", "--format", "{{json .Mounts}}", container_id]))
    directory = Path(os.environ.get("LEASE_DOCKER_DIR", ".")).resolve() / "data"
    require(any(mount["Destination"] == "/var/lib/lease" and
                Path(mount["Source"]).resolve() == directory for mount in mounts),
            "The server audit directory does not match LEASE_DOCKER_DIR; the shutdown test was not run.")
    audit_path = directory / "audit.jsonl"
    with audit_path.open("r", encoding="utf-8") as audit:
        audit.seek(0, os.SEEK_END)
        offset = audit.tell()
    failure = None
    stopped_event = None
    try:
        run_command([*compose, "stop", "-t", "20", "lease-server"], timeout=30)
        state = json.loads(run_command(["docker", "inspect", "--format", "{{json .State}}", container_id]))
        require(not state["Running"] and state["ExitCode"] == 0,
                f"Server did not exit cleanly: running={state['Running']} exit={state['ExitCode']}.")
        with audit_path.open("r", encoding="utf-8") as audit:
            audit.seek(offset)
            for line in audit:
                record = json.loads(line)
                if record.get("event") == "server.stopped" and record.get("pid") == master:
                    stopped_event = line.rstrip()
        require(stopped_event is not None, "Could not find this server's server.stopped audit event.")
        evidence["server_log"] = stopped_event
    except (OSError, RuntimeError, ValueError, subprocess.TimeoutExpired) as error:
        failure = f"Shutdown verification failed: {type(error).__name__}: {error}"
    finally:
        try:
            run_command([*compose, "up", "-d", "--no-deps", "lease-server"], timeout=30)
            run_command([*compose, "restart", "-t", "20", "lease-rviz-fleet"], timeout=30)
            deadline = time.monotonic() + 40
            last_error = "Fleet has not recovered yet"
            while time.monotonic() < deadline:
                try:
                    _tls, _total, current, _resources = read_live_snapshot(port, observer_id)
                    recovered = sum(1 for robot_id, robot in current.items()
                                    if 1 <= robot_id <= 500 and robot[1] & lease.ROBOT_FLAG_CONNECTED)
                    if recovered >= connected:
                        break
                    last_error = f"Fleet recovered {recovered}/{connected}"
                except (OSError, RuntimeError, ssl.SSLError) as error:
                    last_error = str(error)
                time.sleep(1)
            else:
                raise RuntimeError(f"Recovery timed out: {last_error}")
        except (OSError, RuntimeError, ValueError, subprocess.TimeoutExpired) as error:
            recovery_error = f"Service recovery failed: {type(error).__name__}: {error}"
            failure = f"{failure}; {recovery_error}" if failure else recovery_error
    require(failure is None, failure)
    return [f"The same Compose server container shut down cleanly; this run's server.stopped audit event was found.",
            f"Server and fleet restarted; connected robots recovered to {recovered}/{connected}.",
            "Restarting clears existing leases; the restarted server is a new process in the same deployment."]


LIVE_SCENARIOS = {
    "ipc": live_ipc,
    "lease": live_lease,
    "security": live_security,
    "reliability": live_reliability,
    "stress": live_stress,
    "architecture": live_architecture,
}


def code_evidence(scenario):
    functions = {
        "live": [live_snapshot, read_live_snapshot],
        "control-acquire": [live_control],
        "control-release": [live_control],
        "ipc": [live_test_settings, live_ipc],
        "lease": [live_test_settings, live_lease, live_contention, live_ttl],
        "security": [capture_live_traffic, live_test_settings, security_check, live_security],
        "reliability": [live_test_settings, live_reliability, live_ttl],
        "stress": [live_test_settings, live_stress],
        "architecture": [capture_live_traffic, live_test_settings, live_architecture],
        "decrypt": [capture_decrypted_fleet],
        "shutdown": [live_shutdown],
    }
    shared = {
        "live": [lease.connect_and_auth, lease.snapshot],
        "control-acquire": [lease.connect_and_auth, lease.acquire, lease.snapshot],
        "control-release": [lease.connect_and_auth, lease.command],
        "ipc": [lease.connect_and_auth, lease.acquire, lease.snapshot, lease.command],
        "lease": [lease.connect_and_auth, lease.acquire, lease.command],
        "security": [lease.tls_connect, lease.begin_auth,
                     lease.finish_auth, lease._client_proof, lease.send_packet],
        "reliability": [lease.connect_and_auth, lease.command, lease.acquire],
        "stress": [],
        "architecture": [lease.connect_and_auth, lease.command],
        "decrypt": [],
        "shutdown": [],
    }
    sources = [{"label": "Python test flow and called functions (workspace source)",
                "text": "\n\n".join(inspect.getsource(function)
                                    for function in [*functions[scenario], *shared[scenario]])}]
    names = {
        "live": ["handle_sysinfo"],
        "control-acquire": ["handle_request"],
        "control-release": ["handle_lease_update"],
        "ipc": ["handle_request", "handle_lease_update"],
        "lease": ["handle_request", "handle_lease_update", "expire_leases_locked"],
        "security": ["handle_auth", "serve_client"],
        "reliability": ["handle_request", "expire_leases_locked"],
        "stress": ["handle_request", "handle_lease_update"],
        "architecture": ["serve_client"],
        "decrypt": ["serve_client"],
        "shutdown": ["on_signal"],
    }[scenario]
    source_path = "part1_server_common/src/server/server.c"
    if os.environ.get("DEMO_CAPTURE_MODE", "host") == "docker":
        command = ["docker", "compose", "-f", str(ROOT / "docker" / "docker-compose.yml"),
                   "exec", "-T", "lease-server", "cat", f"/workspace/{source_path}"]
        result = subprocess.run(command, capture_output=True, text=True, timeout=10, check=False)
        if result.returncode != 0:
            sources.append({"label": "Failed to read server C source",
                            "text": "$ " + shlex.join(command) + "\n" + result.stderr})
            return sources
        server_source = result.stdout
        label = "C source in server container (not verified to exactly match the executable)"
    else:
        server_source = (ROOT / source_path).read_text(encoding="utf-8")
        label = "Workspace server C source (not verified to exactly match the executable)"
    snippets = []
    for name in names:
        match = re.search(r"(?ms)^static [^\n]*\b" + re.escape(name) +
                          r"\([^\n]*\n?.*?^}", server_source)
        require(match is not None, f"Could not find {name} in server source.")
        snippets.append(match.group())
    sources.append({"label": label, "text": "\n\n".join(snippets)})
    if scenario == "decrypt":
        if os.environ.get("DEMO_CAPTURE_MODE", "host") == "docker":
            command = ["docker", "compose", "-f", str(ROOT / "docker" / "docker-compose.yml"),
                       "exec", "-T", "lease-server", "cat",
                       "/usr/local/libexec/robot-lease-decrypt",
                       "/workspace/part1_server_common/src/common/tls.c"]
            result = subprocess.run(command, capture_output=True, text=True, timeout=10, check=False)
            sources.append({"label": "Container decryption capture and TLS source (not verified to exactly match the executable)",
                            "text": result.stdout if result.returncode == 0 else
                            "$ " + shlex.join(command) + "\n" + result.stderr})
        else:
            sources.append({"label": "Workspace decryption capture and TLS source (not verified to exactly match the executable)",
                            "text": (ROOT / "demo/decrypt_capture.py").read_text(encoding="utf-8") +
                                    "\n\n" + (ROOT / "part1_server_common/src/common/tls.c").read_text(encoding="utf-8")})
    if scenario in ("security", "architecture"):
        if os.environ.get("DEMO_CAPTURE_MODE", "host") == "docker":
            command = ["docker", "compose", "-f", str(ROOT / "docker" / "docker-compose.yml"),
                       "exec", "-T", "lease-server", "cat",
                       "/workspace/part1_server_common/src/common/protocol.c",
                       "/usr/local/libexec/robot-lease-capture"]
            result = subprocess.run(command, capture_output=True, text=True, timeout=10, check=False)
            if result.returncode == 0:
                sources.append({"label": "Protocol C source and capture script in the server container (not verified to exactly match the executable)",
                                "text": result.stdout})
            else:
                sources.append({"label": "Failed to read protocol source and capture script",
                                "text": "$ " + shlex.join(command) + "\n" + result.stderr})
        else:
            sources.append({"label": "Workspace protocol C source and capture script (not verified to exactly match the executable)",
                            "text": (ROOT / "part1_server_common/src/common/protocol.c").read_text(encoding="utf-8") +
                                    "\n\n" + (ROOT / "demo/capture-fleet.sh").read_text(encoding="utf-8")})
    if scenario == "stress":
        sources.append({"label": "Workspace C stress-test client source (not verified to exactly match the executable)",
                        "text": (ROOT / "part2_stress_client/src/client/client.c").read_text(encoding="utf-8")})
    return sources


def read_live_snapshot(port, observer_id):
    try:
        with contextlib.closing(lease.connect_and_auth(port, observer_id)) as observer:
            tls_version = observer.version()
            total, robots, resources = lease.snapshot(observer, 3)
    except ConnectionRefusedError as error:
        raise RuntimeError(
            f"Unable to connect to lease server at 127.0.0.1:{port}. Start the server first "
            "and set LEASE_SERVER_PORT to the same port used by the server and RViz."
        ) from error
    return tls_version, total, robots, resources


def live_snapshot():
    port, robot_id = live_settings()
    tls_version, total, robots, resources = read_live_snapshot(port, robot_id)
    trace(f"GET_SYSINFO 127.0.0.1:{port} TLS={tls_version} robots={len(robots)} resources={len(resources)} requests={total}")
    occupied = sum(1 for resource in resources.values() if resource[0])
    connected = sum(1 for robot in robots.values() if robot[1] & lease.ROBOT_FLAG_CONNECTED)
    details = [
        f"127.0.0.1:{port}; TLS: {tls_version}; observer ID: {robot_id}.",
        f"Total requests: {total}; robot records: {len(robots)}; currently connected: {connected}.",
        f"Resources: {len(resources)}; resources with at least one lease: {occupied}.",
        "Read-only queries do not acquire or release leases; connection counts, request counts, and audit records may still increase.",
    ]
    for (resource_type, index), (is_occupied, owner, remaining) in sorted(resources.items()):
        if is_occupied:
            name = "Charger" if resource_type == 1 else "Channel"
            if (resource_type, index) in ((1, 20), (2, 15)):
                name = "Demo " + name
            details.append(f"{name} {index}: owner {owner}, representative lease remaining {remaining} ms.")
    if occupied:
        details.append("A channel may have multiple owners; the channel owner and duration above represent only one lease.")
    return details


def parse_tcpdump_packets(lines, port):
    rows = []
    packet_lines = [line for line in lines if re.match(r"^\d+\.\d+ IP6? ", line)]
    for line in packet_lines:
        match = re.match(r"^(\d+\.\d+) (IP6?) (\S+) > (\S+): tcp (\d+)(?:\s|$)", line)
        if not match:
            continue
        timestamp, protocol, source, destination, length = match.groups()
        source_port = source.rsplit(".", 1)[-1]
        destination_port = destination.rsplit(".", 1)[-1]
        if destination_port == str(port) and source_port != str(port):
            direction = "to_server"
        elif source_port == str(port) and destination_port != str(port):
            direction = "from_server"
        else:
            direction = "unknown"
        rows.append([timestamp, protocol, source, destination, int(length), direction])
    return {"packet_count": len(packet_lines), "parsed_count": len(rows),
            "unparsed_count": len(packet_lines) - len(rows),
            "fields": ["timestamp", "protocol", "source", "destination", "tcp_length", "direction"],
            "packets": rows}


def capture_live_traffic(evidence):
    port, observer_id = live_settings()
    require(port == 17077,
            "The packet-capture tool listens only on local TCP port 17077; set the server and LEASE_SERVER_PORT to 17077.")
    tls_version, _total, robots, _resources = read_live_snapshot(port, observer_id)
    connected = sum(1 for robot_id, robot in robots.items()
                    if 1 <= robot_id <= 500 and robot[1] & lease.ROBOT_FLAG_CONNECTED)
    require(connected > 0, "No fleet robot (ID 1–500) is connected in the snapshot; packet capture was not run.")
    mode = os.environ.get("DEMO_CAPTURE_MODE", "host")
    require(mode in ("host", "docker"), "DEMO_CAPTURE_MODE supports only host or docker.")
    if mode == "docker":
        command = ["docker", "compose", "-f", str(ROOT / "docker" / "docker-compose.yml"),
                   "exec", "-T", "--user", "0", "lease-server",
                   "/usr/local/libexec/robot-lease-capture"]
    else:
        command = ["sudo", "-n", "/usr/local/libexec/robot-lease-capture"]
    displayed_command = shlex.join(command)
    trace(f"Running packet capture: {displayed_command}")
    try:
        result = subprocess.run(command, capture_output=True, text=True, timeout=10, check=False)
    except FileNotFoundError as error:
        raise RuntimeError(f"Cannot find {command[0]}; configure the packet-capture tool as described in the documentation.") from error
    except subprocess.TimeoutExpired as error:
        raise RuntimeError("Packet capture timed out; verification could not be completed.") from error
    evidence["capture_log"] = (
        "$ " + displayed_command + "\n" +
        result.stdout + ("\n[Capture tool stderr]\n" + result.stderr if result.stderr else "")
    )
    require(result.returncode == 0,
            f"Packet capture failed (exit code {result.returncode}); check capture permissions and the raw output below.")
    summary = parse_tcpdump_packets(result.stdout.splitlines(), port)
    evidence["packet_summary"] = summary
    require(summary["packet_count"] > 0, "No TCP 17077 traffic was captured; verify that the fleet is running and the capture tool shares its network namespace.")
    return [
        f"Pre-capture snapshot: {connected} robots with IDs 1–500 connected; observer negotiated {tls_version}.",
        f"Captured {summary['packet_count']} packets on local TCP 17077; raw tcpdump output is shown below.",
        "Packets are filtered by port and cannot identify robot IDs on their own; the observer's TLS version does not verify each connection individually.",
        "TLS payloads were not decrypted; packet capture alone cannot verify LSv1 fields, CRC, or HMAC.",
    ]


def capture_decrypted_fleet(evidence):
    port, observer_id = live_settings()
    require(port == 17077, "Decryption capture requires TCP port 17077.")
    _tls, _total, robots, _resources = read_live_snapshot(port, observer_id)
    connected = sum(1 for robot_id, robot in robots.items()
                    if 1 <= robot_id <= 500 and robot[1] & lease.ROBOT_FLAG_CONNECTED)
    mode = os.environ.get("DEMO_CAPTURE_MODE", "host")
    require(mode in ("host", "docker"), "DEMO_CAPTURE_MODE supports only host or docker.")
    if mode == "docker":
        require(connected > 0, "No fleet robots are currently connected.")
    compose = ["docker", "compose", "-f", str(ROOT / "docker" / "docker-compose.yml")]
    if mode == "docker":
        server_id = run_command([*compose, "ps", "-q", "lease-server"], timeout=10)
        fleet_id = run_command([*compose, "ps", "-q", "lease-rviz-fleet"], timeout=10)
        require(bool(server_id) and "\n" not in server_id and bool(fleet_id) and "\n" not in fleet_id,
                "Could not uniquely identify the server and fleet containers; neither was restarted.")
        require(run_command([*compose, "port", "lease-server", "17077"], timeout=10) == f"127.0.0.1:{port}",
                "The Compose server's published port does not match the target; the fleet was not restarted.")
        network = run_command(["docker", "inspect", "--format", "{{.HostConfig.NetworkMode}}",
                               fleet_id], timeout=10)
        require(network == f"container:{server_id}",
                "The fleet is not using the target server's network namespace; it was not restarted.")
        configured = run_command([*compose, "exec", "-T", "lease-server", "printenv", "LEASE_DEMO_KEYLOG"],
                                 timeout=10)
        require(configured == "/run/lease-debug/tls.keys",
                "TLS decryption demo mode is not enabled on the current server; configure it as documented and redeploy.")
        command = [*compose, "exec", "-T", "--user", "0", "lease-server",
                   "/usr/local/libexec/robot-lease-decrypt"]
    else:
        command = ["sudo", "-n", "/usr/local/libexec/robot-lease-decrypt"]
    trace(f"Running decryption capture: {shlex.join(command)}")
    if mode == "host":
        trace("Start the native fleet manually within 30 seconds after capture begins; the server does not need to restart.")
    process = None
    fleet_needs_start = False
    try:
        if mode == "docker":
            fleet_needs_start = True
            trace("Stop the existing fleet before capture to prevent existing traffic from exhausting the capture limit.")
            run_command([*compose, "stop", "-t", "3", "lease-rviz-fleet"], timeout=20)
        process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        ready, _, _ = select.select([process.stdout], [], [], 10)
        require(bool(ready), "The decryption capture tool did not start before the timeout.")
        first = process.stdout.readline()
        if first.strip() != "READY":
            if not first:
                _stdout, stderr = process.communicate(timeout=5)
                raise RuntimeError(f"Failed to start decryption capture (exit code {process.returncode}): {stderr[-1000:] or 'no output'}")
            try:
                message = json.loads(first).get("error", first.strip())
            except json.JSONDecodeError:
                message = first.strip() or "no output"
            raise RuntimeError(f"Failed to start decryption capture: {message}")
        if mode == "docker":
            trace("Capture started; starting the existing fleet container to capture a new TLS handshake.")
            run_command([*compose, "start", "lease-rviz-fleet"], timeout=20)
            fleet_needs_start = False
        stdout, stderr = process.communicate(timeout=110)
        require(process.returncode == 0,
                f"Decryption capture failed (exit code {process.returncode}): {stdout[-2000:]} {stderr[-1000:]}")
        result = json.loads(stdout)
        require(result.get("ok") is True and result.get("streams", 0) > 0 and
                isinstance(result.get("packets"), list),
                "The decryption capture tool returned an incomplete result.")
        evidence["decrypted_summary"] = result
        evidence["capture_log"] = (
            "$ " + shlex.join(command) + "\n"
            "Captured a complete TLS handshake and decrypted it with tshark; the raw pcap and session keys are not sent to the website.\n"
            + result.get("capture_stats", "")
            + (stderr[-1000:] if stderr else "")
        )
    finally:
        if process is not None and process.poll() is None:
            process.terminate()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
        if fleet_needs_start:
            trace("Attempting to restore the fleet container.")
            run_command([*compose, "start", "lease-rviz-fleet"], timeout=20)
    deadline = time.monotonic() + 25
    while True:
        _tls, _total, current, _resources = read_live_snapshot(port, observer_id)
        recovered = sum(1 for robot_id, robot in current.items()
                        if 1 <= robot_id <= 500 and robot[1] & lease.ROBOT_FLAG_CONNECTED)
        if (recovered > 0 and recovered >= connected) or time.monotonic() >= deadline:
            break
        time.sleep(1)
    require(recovered > 0 and recovered >= connected,
            f"Decryption results were obtained, but the fleet has not fully recovered: {recovered}/{connected}. Check RViz and fleet services.")
    return [
        f"Fleet connections before capture: {connected}; connected in the post-capture snapshot: {recovered}.",
        f"Captured and decrypted {result['streams']} authenticated fleet connections, containing {result['packet_count']} LSv1 messages; displaying {len(result['packets'])}.",
        "CRC values shown are recomputed; AUTH success is based on the server response, not an independently recomputed HMAC.",
        "Authentication content is redacted; session keys and the complete raw capture are temporarily stored on a restricted in-memory filesystem and deleted after processing.",
    ]


def live_control(action, resource_type, index, lease_id, evidence):
    require((resource_type, index) in ((1, 20), (2, 15)),
            "Website-controlled operations are limited to demo charger 20 or demo channel 15.")
    port, observer_id = live_settings()
    control_id_text = os.environ.get("DEMO_CONTROL_ID")
    credentials = os.environ.get("DEMO_CONTROL_CREDENTIALS")
    require(bool(control_id_text) and bool(credentials),
            "Set a dedicated DEMO_CONTROL_ID and DEMO_CONTROL_CREDENTIALS first.")
    control_id = int(control_id_text)
    require(control_id == 512 and control_id != observer_id,
            "Only robot ID 512 may access demo-only resources.")
    load_identity(credentials, control_id, 1, exclusive=True)
    _tls, _total, robots, _resources = read_live_snapshot(port, observer_id)
    robot = robots.get(control_id)
    trace(f"GET_SYSINFO before operation: robot={control_id}, record={robot is not None}")

    if action == "acquire":
        require(not robot or not (robot[1] & (lease.ROBOT_FLAG_CONNECTED | lease.ROBOT_FLAG_LEASE_ACTIVE)),
                "The demo ID is online or already holds a lease; operation rejected. Use a dedicated, idle ID.")
        with contextlib.closing(lease.connect_and_auth(port, control_id)) as connection:
            status, new_lease_id, _expiry = lease.acquire(
                connection, control_id, resource_type, index, ttl=20, request_id=3)
            trace(f"REQUEST_LEASE robot={control_id} type={resource_type} index={index} ttl=20 status={status} lease_id={new_lease_id}")
            require(status == lease.OK and new_lease_id != 0,
                    f"Acquisition failed, server status={status} (1=BUSY); no existing lease was preempted.")
            evidence["lease_id"] = str(new_lease_id)
        _tls, _total, robots, _resources = read_live_snapshot(port, observer_id)
        robot = robots.get(control_id)
        require(bool(robot) and robot[1] & lease.ROBOT_FLAG_LEASE_ACTIVE and
                robot[2:4] == (resource_type, index) and robot[6] == new_lease_id,
                "The server reported a lease acquisition, but the subsequent snapshot did not confirm it; use the release button or wait for the TTL.")
        trace(f"GET_SYSINFO after operation: robot={control_id}, lease_id={robot[6]}")
        return [
            f"Existing server issued a lease: demo ID {control_id}, resource type {resource_type}, index {index}.",
            f"Lease ID {new_lease_id}; TTL 20 seconds; snapshot confirmed. Observe the corresponding resource in RViz.",
            "Unless released manually, an expired lease is reclaimed during the next lease operation or snapshot query.",
        ]

    require(lease_id is not None and 1 <= lease_id <= 0xFFFFFFFFFFFFFFFF, "A valid demo lease ID is required.")
    require(bool(robot) and robot[1] & lease.ROBOT_FLAG_LEASE_ACTIVE and
            robot[2:4] == (resource_type, index) and robot[6] == lease_id,
            "The snapshot does not contain this website's lease; it may have expired or changed state. No release request was sent.")
    with contextlib.closing(lease.connect_and_auth(port, control_id)) as connection:
        reply = lease.command(connection, lease.RELEASE_LEASE, 3, struct.pack("!Q", lease_id))
        require(len(reply) == 4, "The lease-release response has an invalid length.")
        status = struct.unpack("!I", reply)[0]
        trace(f"RELEASE_LEASE robot={control_id} lease_id={lease_id} status={status}")
        require(status == lease.OK, f"The server rejected the lease release, status={status}.")
        evidence["released"] = True
    return [
        f"Existing server released lease {lease_id} for demo ID {control_id}.",
        "Observe RViz; the marker may remain occupied if another robot immediately acquires the same resource.",
    ]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("scenario", choices=[*LIVE_SCENARIOS, "live", "shutdown", "decrypt", "control-acquire", "control-release"])
    parser.add_argument("--resource-type", type=int)
    parser.add_argument("--resource-index", type=int)
    parser.add_argument("--lease-id", type=int)
    args = parser.parse_args()
    signal.signal(signal.SIGTERM, handle_termination)
    start = time.monotonic()
    evidence = {}
    trace(f"scenario={args.scenario}")
    try:
        try:
            evidence["source_code"] = code_evidence(args.scenario)
        except (OSError, RuntimeError, subprocess.TimeoutExpired) as error:
            evidence["source_code"] = [{"label": "Failed to read source code", "text": str(error)}]
        require(__debug__, "Do not run verification with Python optimization enabled; existing test assertions would be disabled.")
        if args.scenario == "live":
            details = live_snapshot()
        elif args.scenario == "shutdown":
            details = live_shutdown(evidence)
        elif args.scenario == "decrypt":
            details = capture_decrypted_fleet(evidence)
        elif args.scenario.startswith("control-"):
            require(args.resource_type is not None and args.resource_index is not None,
                    "Resource type or index is missing.")
            details = live_control(args.scenario.removeprefix("control-"),
                                   args.resource_type, args.resource_index,
                                   args.lease_id, evidence)
        else:
            captured = capture_live_traffic(evidence) if args.scenario in ("security", "architecture") else []
            settings = live_test_settings()
            cursor = audit_cursor()
            try:
                if args.scenario == "security":
                    details = live_security(*settings, evidence=evidence)
                else:
                    details = LIVE_SCENARIOS[args.scenario](*settings)
            finally:
                audit = audit_since(cursor, settings[1])
                if args.scenario == "security":
                    fields = ("time", "event", "pid", "robot_id", "opcode", "status")
                    events = [json.loads(line) for line in audit.splitlines()]
                    evidence["audit_events"] = [
                        {field: event.get(field) for field in fields} for event in events[-30:]
                    ]
                    evidence["audit_event_count"] = len(events)
                evidence["server_log"] = (
                    "[Server audit records since this test began: test IDs 601–700 and the observer; "
                    "the observer may be shared with other processes]\n"
                ) + (
                    "[Audit log too long; showing the last 8192 characters]\n" if len(audit) > 8192 else ""
                ) + audit[-8192:]
            details = captured + details
        print(json.dumps({"ok": True, "scenario": args.scenario, "details": details, **evidence,
                          "server_log": evidence.get("server_log", ""),
                          "duration_ms": round((time.monotonic() - start) * 1000)},
                         ensure_ascii=False))
    except Exception as error:
        print(json.dumps({"ok": False, "scenario": args.scenario,
                          "error": f"{type(error).__name__}: {error}",
                          **evidence,
                          "server_log": evidence.get("server_log", ""),
                          "duration_ms": round((time.monotonic() - start) * 1000)},
                         ensure_ascii=False))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
