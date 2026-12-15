import concurrent.futures
import hashlib
import hmac
import os
import secrets
import signal
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zlib

MAGIC = 0x4C534531
AUTH = 1
REQUEST_LEASE = 2
RENEW_LEASE = 3
RELEASE_LEASE = 4
STATUS = 5
HEARTBEAT = 6
GET_SYSINFO = 7
OK = 0
BUSY = 1
INVALID = 2
UNAUTHENTICATED = 3
FORBIDDEN = 7
ROBOT_FLAG_LEASE_ACTIVE = 1
ROBOT_FLAG_CONNECTED = 2
ROBOT_FLAG_MANUAL_OFF = 4
ROBOT_FLAG_DEPLETED = 8
CREDENTIALS = {}
TLS_CONTEXT = None


def _client_proof(robot_id, key_id, client_nonce, server_nonce, secret):
    message = (
        b"LSv1 HMAC client auth v1"
        + struct.pack("!II", robot_id, key_id)
        + client_nonce
        + server_nonce
    )
    return hmac.new(secret, message, hashlib.sha256).digest()


def _server_proof(robot_id, key_id, client_nonce, server_nonce, secret):
    message = (
        b"LSv1 HMAC server auth v1"
        + struct.pack("!II", robot_id, key_id)
        + client_nonce
        + server_nonce
    )
    return hmac.new(secret, message, hashlib.sha256).digest()


def begin_auth(connection, robot_id, key_id=1):
    client_nonce = secrets.token_bytes(32)
    send_packet(connection, AUTH, 1, struct.pack("!II", robot_id, key_id) + client_nonce)
    response = receive_packet(connection, AUTH, 1)
    if len(response) != 36 or struct.unpack("!I", response[:4])[0] != OK:
        raise AssertionError("server did not return an authentication challenge")
    return client_nonce, response[4:]


def finish_auth(connection, robot_id, key_id, client_nonce, server_nonce,
                secret, request_id=2, proof=None):
    proof = proof or _client_proof(
        robot_id, key_id, client_nonce, server_nonce, secret
    )
    send_packet(
        connection, AUTH, request_id,
        struct.pack("!II", robot_id, key_id) + proof
    )
    response = receive_packet(connection, AUTH, request_id)
    status = struct.unpack("!I", response[:4])[0]
    if status == OK:
        if len(response) != 36 or not hmac.compare_digest(
            response[4:],
            _server_proof(robot_id, key_id, client_nonce, server_nonce, secret),
        ):
            raise AssertionError("server authentication proof did not verify")
    return status


def recv_exact(connection, length):
    data = bytearray()
    while len(data) < length:
        part = connection.recv(length - len(data))
        if not part:
            raise RuntimeError("server closed the connection early")
        data.extend(part)
    return bytes(data)


def send_packet(connection, opcode, request_id, payload=b""):
    header = struct.pack("!IBBHII", MAGIC, 1, opcode, 0, request_id, len(payload))
    checksum = zlib.crc32(header + payload) & 0xFFFFFFFF
    connection.sendall(header + struct.pack("!I", checksum) + payload)


def receive_packet(connection, expected_opcode, expected_id):
    header = recv_exact(connection, 20)
    magic, version, opcode, flags, request_id, length, checksum = struct.unpack(
        "!IBBHIII", header
    )
    if magic != MAGIC or version != 1 or length > 32768:
        raise AssertionError("invalid server packet header")
    payload = recv_exact(connection, length)
    if zlib.crc32(header[:16] + payload) & 0xFFFFFFFF != checksum:
        raise AssertionError("server packet CRC mismatch")
    if opcode != expected_opcode or request_id != expected_id or flags & 1 == 0:
        raise AssertionError("unexpected server response identity")
    return payload


def tls_connect(port):
    if TLS_CONTEXT is None:
        raise RuntimeError("integration TLS client context is not initialized")
    connection = socket.create_connection(("127.0.0.1", port), timeout=4)
    return TLS_CONTEXT.wrap_socket(connection, server_hostname="127.0.0.1")


def connect_and_auth(port, robot_id):
    connection = tls_connect(port)
    connection.settimeout(4)
    key_id, secret, _permissions = CREDENTIALS[robot_id]
    client_nonce, server_nonce = begin_auth(connection, robot_id, key_id)
    if finish_auth(connection, robot_id, key_id, client_nonce, server_nonce,
                   secret) != OK:
        connection.close()
        raise AssertionError("authentication failed")
    return connection


def exercise_bad_crc(port):
    connection = tls_connect(port)
    connection.settimeout(4)
    payload = struct.pack("!II", 900, 1) + secrets.token_bytes(32)
    header = struct.pack("!IBBHII", MAGIC, 1, AUTH, 0, 1, len(payload))
    checksum = zlib.crc32(header + payload) & 0xFFFFFFFF
    connection.sendall(header + struct.pack("!I", checksum ^ 1) + payload)
    assert connection.recv(1) == b"", "server accepted a bad CRC packet"
    connection.close()

    denied = tls_connect(port)
    denied.settimeout(4)
    client_nonce, server_nonce = begin_auth(denied, 900, 1)
    status = finish_auth(denied, 900, 1, client_nonce, server_nonce,
                         bytes(32))
    assert status == UNAUTHENTICATED
    denied.close()


def exercise_tls_requirements(port, ca_file):
    plaintext = socket.create_connection(("127.0.0.1", port), timeout=4)
    plaintext.settimeout(4)
    send_packet(
        plaintext, AUTH, 1,
        struct.pack("!II", 900, 1) + secrets.token_bytes(32)
    )
    try:
        response = plaintext.recv(4)
    except (ConnectionResetError, socket.timeout):
        response = b""
    assert response != struct.pack("!I", MAGIC), \
        "server accepted plaintext LSv1 traffic"
    plaintext.close()

    legacy_context = ssl.create_default_context(
        cafile=ca_file
    )
    legacy_context.minimum_version = ssl.TLSVersion.TLSv1_2
    legacy_context.maximum_version = ssl.TLSVersion.TLSv1_2
    raw = socket.create_connection(("127.0.0.1", port), timeout=4)
    try:
        legacy_context.wrap_socket(raw, server_hostname="127.0.0.1")
    except ssl.SSLError:
        raw.close()
    else:
        raise AssertionError("server accepted TLS below version 1.3")


def exercise_replay_rejection(port):
    identity = 3000
    key_id, secret, _ = CREDENTIALS[identity]
    first = tls_connect(port)
    first.settimeout(4)
    first_client_nonce, first_server_nonce = begin_auth(first, identity, key_id)
    replay = _client_proof(identity, key_id, first_client_nonce,
                           first_server_nonce, secret)
    assert finish_auth(first, identity, key_id, first_client_nonce,
                       first_server_nonce, secret) == OK
    first.close()

    second = tls_connect(port)
    second.settimeout(4)
    client_nonce, server_nonce = begin_auth(second, identity, key_id)
    assert not hmac.compare_digest(first_server_nonce, server_nonce)
    status = finish_auth(second, identity, key_id, client_nonce, server_nonce,
                         secret, proof=replay)
    assert status == UNAUTHENTICATED
    second.close()


def command(connection, opcode, request_id, payload=b""):
    send_packet(connection, opcode, request_id, payload)
    return receive_packet(connection, opcode, request_id)


def acquire(connection, robot_id, resource_type, index, ttl=5, request_id=2):
    response = command(
        connection, REQUEST_LEASE, request_id,
        struct.pack("!BBH", resource_type, index, ttl)
    )
    status, lease_id, expiry = struct.unpack("!IQQ", response)
    return status, lease_id, expiry


def snapshot(connection, request_id=2):
    response = command(connection, GET_SYSINFO, request_id)
    status, robot_count, resource_count, total_requests = struct.unpack(
        "!IIIQ", response[:20]
    )
    if resource_count != 37:
        raise AssertionError(
            f"server reported {resource_count} resources; expected 37 "
            "(rebuild and restart Server and ROS components)"
        )
    if status != OK or robot_count > 512:
        raise AssertionError("invalid GET_SYSINFO response counts")
    expected = 20 + robot_count * 32 + resource_count * 16
    if expected != len(response):
        raise AssertionError("GET_SYSINFO record length mismatch")
    cursor = 20
    robots = {}
    for _ in range(robot_count):
        robot_id = struct.unpack("!I", response[cursor:cursor + 4])[0]
        battery = response[cursor + 4]
        active = response[cursor + 5]
        resource_type = response[cursor + 6]
        resource_index = response[cursor + 7]
        x, y = struct.unpack("!ff", response[cursor + 8:cursor + 16])
        lease_id, expiry = struct.unpack("!QQ", response[cursor + 16:cursor + 32])
        robots[robot_id] = (battery, active, resource_type, resource_index, x, y,
                            lease_id, expiry)
        cursor += 32
    resources = {}
    for _ in range(resource_count):
        resource_type, index, occupied, _reserved = struct.unpack(
            "!BBBB", response[cursor:cursor + 4]
        )
        owner = struct.unpack("!I", response[cursor + 4:cursor + 8])[0]
        remaining = struct.unpack("!Q", response[cursor + 8:cursor + 16])[0]
        resources[(resource_type, index)] = (occupied, owner, remaining)
        cursor += 16
    return total_requests, robots, resources


def exercise_basic_flow(port):
    client = connect_and_auth(port, 41)
    other = connect_and_auth(port, 42)
    observer = connect_and_auth(port, 2000)
    try:
        status, lease_id, expiry = acquire(client, 41, 1, 0)
        assert status == OK and lease_id != 0
        assert acquire(other, 42, 1, 0)[0] == BUSY
        assert acquire(client, 41, 2, 0)[0] == BUSY

        status_payload = struct.pack("!IBB2xff", 41, 63, 1, 1.25, -2.5)
        assert struct.unpack("!I", command(client, STATUS, 3, status_payload))[0] == OK

        assert struct.unpack(
            "!I", command(client, GET_SYSINFO, 4)
        )[0] == FORBIDDEN
        total, robots, resources = snapshot(observer, 2)
        assert total >= 6
        assert set(resources) == {
            (resource_type, index)
            for resource_type, count in ((1, 21), (2, 16))
            for index in range(count)
        }
        assert robots[41][0:6] == (63, 7, 1, 0, 1.25, -2.5)
        assert robots[41][1] == (
            ROBOT_FLAG_LEASE_ACTIVE | ROBOT_FLAG_CONNECTED |
            ROBOT_FLAG_MANUAL_OFF
        )
        assert robots[41][6] == lease_id
        assert resources[(1, 0)][0:2] == (1, 41)

        depleted_status = struct.pack("!IBB2xff", 41, 0, 2, 1.25, -2.5)
        assert struct.unpack(
            "!I", command(client, STATUS, 5, depleted_status)
        )[0] == OK
        _, robots, _ = snapshot(observer, 3)
        assert robots[41][0] == 0
        assert robots[41][1] & ROBOT_FLAG_DEPLETED

        restored_status = struct.pack("!IB3xff", 41, 63, 1.25, -2.5)
        assert struct.unpack(
            "!I", command(client, STATUS, 7, restored_status)
        )[0] == OK

        renewed = command(client, RENEW_LEASE, 8, struct.pack("!QH", lease_id, 5))
        renewal_status, renewed_expiry = struct.unpack("!IQ", renewed)
        assert renewal_status == OK and renewed_expiry > expiry
        released = command(client, RELEASE_LEASE, 9, struct.pack("!Q", lease_id))
        assert struct.unpack("!I", released)[0] == OK
        other_status, other_lease_id, _ = acquire(
            other, 42, 1, 0, request_id=3
        )
        assert other_status == OK
        assert struct.unpack("!I", command(
            other, RELEASE_LEASE, 4, struct.pack("!Q", other_lease_id)
        ))[0] == OK
        last_charger_status, last_charger_id, _ = acquire(
            other, 42, 1, 9, request_id=5
        )
        assert last_charger_status == OK and last_charger_id != 0
        assert struct.unpack("!I", command(
            other, RELEASE_LEASE, 6, struct.pack("!Q", last_charger_id)
        ))[0] == OK
        last_charger_status, last_charger_id, _ = acquire(
            other, 42, 1, 19, request_id=7
        )
        assert last_charger_status == OK and last_charger_id != 0
        assert struct.unpack("!I", command(
            other, RELEASE_LEASE, 8, struct.pack("!Q", last_charger_id)
        ))[0] == OK
        assert acquire(other, 42, 1, 21, request_id=9)[0] == INVALID
        assert acquire(other, 42, 2, 16, request_id=10)[0] == INVALID
        last_corridor_status, last_corridor_id, _ = acquire(
            other, 42, 2, 14, request_id=11
        )
        assert last_corridor_status == OK and last_corridor_id != 0
        assert struct.unpack("!I", command(
            other, RELEASE_LEASE, 12, struct.pack("!Q", last_corridor_id)
        ))[0] == OK
    finally:
        client.close()
        other.close()
        observer.close()


def exercise_permissions(port):
    robot = connect_and_auth(port, 41)
    observer = connect_and_auth(port, 2000)
    try:
        assert struct.unpack(
            "!I", command(robot, GET_SYSINFO, 3)
        )[0] == FORBIDDEN
        denied = command(
            observer, REQUEST_LEASE, 3, struct.pack("!BBH", 1, 0, 5)
        )
        assert struct.unpack("!I", denied)[0] == FORBIDDEN
    finally:
        robot.close()
        observer.close()


def exercise_demo_resources(port):
    demo = connect_and_auth(port, 512)
    robot = connect_and_auth(port, 41)
    observer = connect_and_auth(port, 2000)
    try:
        for resource_type, index in ((1, 20), (2, 15)):
            assert acquire(robot, 41, resource_type, index)[0] == FORBIDDEN
            status, lease_id, expiry = acquire(demo, 512, resource_type, index, ttl=20)
            assert status == OK and lease_id != 0
            _, robots, resources = snapshot(observer)
            assert resources[(resource_type, index)][:2] == (1, 512)
            assert robots[512][2:4] == (resource_type, index)
            assert robots[512][6] == lease_id
            renewal = command(demo, RENEW_LEASE, 4, struct.pack("!QH", lease_id, 30))
            renewal_status, renewed_expiry = struct.unpack("!IQ", renewal)
            assert renewal_status == OK and renewed_expiry > expiry
            assert struct.unpack("!I", command(
                demo, RELEASE_LEASE, 5, struct.pack("!Q", lease_id)
            ))[0] == OK
            _, _, resources = snapshot(observer)
            assert resources[(resource_type, index)][0] == 0
    finally:
        demo.close()
        robot.close()
        observer.close()

    clients = [connect_and_auth(port, robot_id) for robot_id in range(601, 607)]
    acquired = []
    try:
        assert acquire(clients[0], 601, 1, 0, request_id=3)[0] == FORBIDDEN
        assert acquire(clients[0], 601, 2, 0, request_id=4)[0] == FORBIDDEN
        for offset, connection in enumerate(clients[:5]):
            status, lease_id, _ = acquire(connection, 601 + offset, 2, 15, ttl=20, request_id=5)
            assert status == OK and lease_id
            acquired.append((connection, lease_id))
        assert acquire(clients[5], 606, 2, 15, request_id=3)[0] == BUSY
    finally:
        for connection, lease_id in acquired:
            assert struct.unpack("!I", command(
                connection, RELEASE_LEASE, 6, struct.pack("!Q", lease_id)
            ))[0] == OK
        for connection in clients:
            connection.close()


def exercise_ttl(port):
    owner = connect_and_auth(port, 51)
    contender = connect_and_auth(port, 52)
    try:
        status, _, _ = acquire(owner, 51, 1, 19, ttl=2)
        assert status == OK
        time.sleep(2.2)
        assert acquire(contender, 52, 1, 19)[0] == OK
    finally:
        owner.close()
        contender.close()


def exercise_concurrent_exclusion(port):
    barrier = threading.Barrier(100)

    def contend(robot_id):
        connection = connect_and_auth(port, robot_id)
        try:
            barrier.wait(timeout=10)
            return acquire(connection, robot_id, 1, 7)[0]
        finally:
            connection.close()

    with concurrent.futures.ThreadPoolExecutor(max_workers=100) as executor:
        results = list(executor.map(contend, range(1000, 1100)))
    assert results.count(OK) == 1, f"expected one lease winner, got {results.count(OK)}"
    assert results.count(BUSY) == 99, f"expected 99 BUSY replies, got {results.count(BUSY)}"


def exercise_corridor_capacity(port):
    clients = [connect_and_auth(port, robot_id) for robot_id in range(401, 407)]
    observer = connect_and_auth(port, 2000)
    lease_ids = []
    try:
        for index, connection in enumerate(clients[:5]):
            status, lease_id, _ = acquire(
                connection, 401 + index, 2, 2, ttl=3 if index == 0 else 30
            )
            assert status == OK and lease_id not in lease_ids
            lease_ids.append(lease_id)
        assert acquire(clients[5], 406, 2, 2)[0] == BUSY
        assert acquire(clients[1], 402, 2, 2)[1] == lease_ids[1]
        assert acquire(clients[1], 402, 1, 1)[0] == BUSY
        assert struct.unpack(
            "!I", command(clients[1], RELEASE_LEASE, 3,
                          struct.pack("!Q", lease_ids[0]))
        )[0] != OK
        status, expiry = struct.unpack(
            "!IQ", command(clients[1], RENEW_LEASE, 4,
                           struct.pack("!QH", lease_ids[1], 30))
        )
        assert status == OK and expiry > 0
        _, robots, resources = snapshot(observer)
        assert resources[(2, 2)][:2] == (1, 401)
        for index, robot_id in enumerate(range(401, 406)):
            assert robots[robot_id][1] & ROBOT_FLAG_LEASE_ACTIVE
            assert robots[robot_id][2:4] == (2, 2)
            assert robots[robot_id][6] == lease_ids[index]
            assert robots[robot_id][7] > 0
        assert struct.unpack(
            "!I", command(clients[2], RELEASE_LEASE, 3,
                          struct.pack("!Q", lease_ids[2]))
        )[0] == OK
        status, replacement, _ = acquire(clients[5], 406, 2, 2, ttl=30)
        assert status == OK and replacement not in lease_ids
        assert acquire(clients[2], 403, 2, 2)[0] == BUSY
        time.sleep(3.2)
        status, after_expiry, _ = acquire(clients[2], 403, 2, 2, ttl=30)
        assert status == OK
        _, robots, _ = snapshot(observer)
        assert not robots[401][1] & ROBOT_FLAG_LEASE_ACTIVE
        for robot_id in (402, 403, 404, 405, 406):
            assert robots[robot_id][1] & ROBOT_FLAG_LEASE_ACTIVE
        for connection, lease_id in zip(
                clients[1:], (lease_ids[1], after_expiry, lease_ids[3],
                              lease_ids[4], replacement)):
            assert struct.unpack(
                "!I", command(connection, RELEASE_LEASE, 5,
                              struct.pack("!Q", lease_id))
            )[0] == OK
    finally:
        observer.close()
        for connection in clients:
            connection.close()


def exercise_concurrent_corridor_capacity(port):
    start = threading.Barrier(100)
    acquired = threading.Barrier(100)

    def contend(robot_id):
        connection = connect_and_auth(port, robot_id)
        try:
            start.wait(timeout=10)
            status, lease_id, _ = acquire(connection, robot_id, 2, 3, ttl=30)
            acquired.wait(timeout=10)
            if status == OK:
                reply = command(connection, RELEASE_LEASE, 3,
                                struct.pack("!Q", lease_id))
                assert struct.unpack("!I", reply)[0] == OK
            return status
        finally:
            connection.close()

    with concurrent.futures.ThreadPoolExecutor(max_workers=100) as executor:
        results = list(executor.map(contend, range(501, 601)))
    assert results.count(OK) == 5, f"expected 5 winners, got {results.count(OK)}"
    assert results.count(BUSY) == 95, f"expected 95 BUSY replies, got {results.count(BUSY)}"


def exercise_all_corridors(port):
    clients = []
    observer = None
    contender = None
    try:
        def occupy(slot):
            corridor, position = slot
            robot_id = 701 + corridor * 5 + position
            connection = connect_and_auth(port, robot_id)
            try:
                status, lease_id, _ = acquire(connection, robot_id, 2, corridor, ttl=30)
                assert status == OK
                clients.append((connection, lease_id))
            except Exception:
                connection.close()
                raise

        with concurrent.futures.ThreadPoolExecutor(max_workers=75) as executor:
            list(executor.map(
                occupy, ((corridor, position) for corridor in range(15)
                         for position in range(5))
            ))
        observer = connect_and_auth(port, 2000)
        contender = connect_and_auth(port, 776)
        for corridor in range(15):
            assert acquire(contender, 776, 2, corridor)[0] == BUSY
        _, robots, _ = snapshot(observer)
        for corridor in range(15):
            assert sum(1 for robot in robots.values()
                       if robot[1] & ROBOT_FLAG_LEASE_ACTIVE
                       and robot[2:4] == (2, corridor)) == 5
        for connection, lease_id in clients:
            assert struct.unpack(
                "!I", command(connection, RELEASE_LEASE, 3,
                              struct.pack("!Q", lease_id))
            )[0] == OK
    finally:
        if observer is not None:
            observer.close()
        if contender is not None:
            contender.close()
        for connection, _ in clients:
            connection.close()


def write_credentials(path, rows):
    temporary_path = path + ".tmp"
    with open(temporary_path, "w", encoding="ascii") as credential_file:
        credential_file.write(
            "# robot_id key_id permissions valid_until_epoch secret_hex\n"
        )
        for row in sorted(rows, key=lambda item: (item[0], item[1])):
            credential_file.write(
                "{} {} {} {} {}\n".format(
                    row[0], row[1], row[2], row[3], row[4].hex()
                )
            )
    os.chmod(temporary_path, 0o600)
    os.replace(temporary_path, path)


def wait_for_reload(server, audit_path, previous_count):
    server.send_signal(signal.SIGHUP)
    deadline = time.monotonic() + 8
    while time.monotonic() < deadline:
        try:
            with open(audit_path, encoding="utf-8") as audit_file:
                reload_count = audit_file.read().count('"event":"credentials.reloaded"')
            if reload_count > previous_count:
                return reload_count
        except FileNotFoundError:
            pass
        time.sleep(0.05)
    raise RuntimeError("server did not reload credentials after SIGHUP")


def exercise_key_rotation(server, port, credentials_path, audit_path, rows):
    old_connection = connect_and_auth(port, 3000)
    old_key_id, old_secret, permissions = CREDENTIALS[3000]
    new_secret = secrets.token_bytes(32)
    grace_deadline = int(time.time()) + 60
    updated_rows = [
        row for row in rows if row[0] != 3000
    ]
    updated_rows.extend(
        [
            (3000, old_key_id, permissions, grace_deadline, old_secret),
            (3000, old_key_id + 1, permissions, 0, new_secret),
        ]
    )
    with open(audit_path, encoding="utf-8") as audit_file:
        reload_count = audit_file.read().count('"event":"credentials.reloaded"')
    write_credentials(credentials_path, updated_rows)
    reload_count = wait_for_reload(server, audit_path, reload_count)
    CREDENTIALS[3000] = (old_key_id + 1, new_secret, permissions)

    assert struct.unpack(
        "!I", command(old_connection, HEARTBEAT, 3)
    )[0] == OK
    updated_rows = [
        row for row in updated_rows
        if not (row[0] == 3000 and row[1] == old_key_id)
    ]
    write_credentials(credentials_path, updated_rows)
    wait_for_reload(server, audit_path, reload_count)
    revoked = command(old_connection, HEARTBEAT, 4)
    assert struct.unpack("!I", revoked)[0] == UNAUTHENTICATED
    old_connection.close()
    replacement = connect_and_auth(port, 3000)
    replacement.close()
    return updated_rows


def main():
    if len(sys.argv) != 3:
        raise SystemExit("usage: integration.py /path/to/lease_server /path/to/lease_client")
    probe = socket.socket()
    probe.bind(("127.0.0.1", 0))
    port = probe.getsockname()[1]
    probe.close()
    global CREDENTIALS, TLS_CONTEXT
    ids = set(range(1, 1101))
    ids.add(3000)
    ids.add(2000)
    rows = []
    for robot_id in sorted(ids):
        permissions = 2 if robot_id == 2000 else 1
        secret = secrets.token_bytes(32)
        CREDENTIALS[robot_id] = (1, secret, permissions)
        rows.append((robot_id, 1, permissions, 0, secret))

    with tempfile.TemporaryDirectory(prefix="lease-hmac-test-") as directory:
        credentials_path = os.path.join(directory, "credentials.txt")
        audit_path = os.path.join(directory, "audit.jsonl")
        certificate_path = os.path.join(directory, "server.crt")
        private_key_path = os.path.join(directory, "server.key")
        write_credentials(credentials_path, rows)
        open(audit_path, "w", encoding="utf-8").close()
        os.chmod(audit_path, 0o600)
        certificate = subprocess.run(
            [
                "openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
                "-days", "1", "-keyout", private_key_path, "-out",
                certificate_path, "-subj", "/CN=127.0.0.1", "-addext",
                "subjectAltName=IP:127.0.0.1,DNS:localhost",
            ],
            capture_output=True,
            text=True,
            timeout=10,
        )
        if certificate.returncode != 0:
            raise RuntimeError("could not create test TLS certificate:\n" +
                               certificate.stdout + certificate.stderr)
        os.chmod(private_key_path, 0o600)
        TLS_CONTEXT = ssl.create_default_context(cafile=certificate_path)
        environment = os.environ.copy()
        environment["LEASE_CREDENTIALS_FILE"] = credentials_path
        environment["LEASE_AUDIT_LOG"] = audit_path
        environment["LEASE_TLS_CERT"] = certificate_path
        environment["LEASE_TLS_KEY"] = private_key_path
        environment["LEASE_TLS_CA"] = certificate_path
        missing_environment = environment.copy()
        missing_environment.pop("LEASE_CREDENTIALS_FILE", None)
        missing = subprocess.run(
            [sys.argv[1], str(port)], env=missing_environment,
            capture_output=True, text=True, timeout=4
        )
        assert missing.returncode == 2, "server started without credentials"
        server = subprocess.Popen(
            [sys.argv[1], str(port)], env=environment,
            stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True
        )
        try:
            deadline = time.monotonic() + 8
            while time.monotonic() < deadline:
                if server.poll() is not None:
                    raise RuntimeError(
                        "lease_server exited during startup: " + server.stderr.read()
                    )
                try:
                    with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                        break
                except OSError:
                    time.sleep(0.05)
            else:
                raise RuntimeError("lease_server failed to listen before timeout")

            exercise_basic_flow(port)
            exercise_permissions(port)
            exercise_demo_resources(port)
            exercise_ttl(port)
            exercise_bad_crc(port)
            exercise_tls_requirements(port, certificate_path)
            exercise_replay_rejection(port)
            rows = exercise_key_rotation(
                server, port, credentials_path, audit_path, rows
            )
            exercise_concurrent_exclusion(port)
            exercise_corridor_capacity(port)
            exercise_concurrent_corridor_capacity(port)
            exercise_all_corridors(port)
            benchmark = subprocess.run(
                [sys.argv[2], "--host", "127.0.0.1", "--port", str(port),
                 "--threads", "100", "--iterations", "2"],
                env=environment, capture_output=True, text=True, timeout=30
            )
            if benchmark.returncode != 0:
                raise RuntimeError(
                    "100-thread C client failed:\n"
                    + benchmark.stdout + benchmark.stderr
                )
            if "completed=200 failed=0" not in benchmark.stdout:
                raise AssertionError(
                    "100-thread stress output did not report all cycles as complete"
                )
            observer = connect_and_auth(port, 2000)
            try:
                _, robots, _ = snapshot(observer)
                missing = set(range(1, 101)) - set(robots)
                if missing:
                    raise AssertionError(
                        "100-thread stress snapshot is missing robot records: "
                        + str(sorted(missing))
                    )
            finally:
                observer.close()
            print(
                "integration: TLS 1.3 only, plaintext rejection, HMAC mutual authentication, replay rejection, "
                "permissions, key rotation/revocation, audit, lease policy, "
                "TTL, concurrency and C client stress passed"
            )
        finally:
            if server.poll() is None:
                server.send_signal(signal.SIGINT)
                try:
                    server.wait(timeout=8)
                except subprocess.TimeoutExpired:
                    server.kill()
                    server.wait()
                    raise RuntimeError("lease_server failed graceful shutdown")
            if server.returncode not in (0, -signal.SIGINT):
                raise RuntimeError(
                    "lease_server exited unexpectedly: " + server.stderr.read()
                )
        with open(audit_path, encoding="utf-8") as audit_file:
            audit_log = audit_file.read()
        assert '"event":"auth.failed"' in audit_log
        assert '"event":"auth.revoked"' in audit_log
        assert '"event":"authorization.denied"' in audit_log
        assert '"event":"credentials.reloaded"' in audit_log
        for _robot_id, _key_id, _permissions, _expiry, secret in rows:
            assert secret.hex() not in audit_log, "audit log contains secret material"


if __name__ == "__main__":
    main()
