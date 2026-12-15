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
    trace(f"開始：{label}")
    try:
        result = function(*args)
    except Exception as error:
        trace(f"失敗：{label} ({type(error).__name__}: {error})")
        raise
    trace(f"通過：{label}")
    return result


@contextlib.contextmanager
def isolated_server(evidence=None):
    server_path = ROOT / "build" / "lease_server"
    client_path = ROOT / "build" / "lease_client"
    require(server_path.is_file() and client_path.is_file(),
            "找不到 build/lease_server 或 build/lease_client，請先執行 make。")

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
                "產生臨時 TLS 憑證失敗：" + result.stderr[-1000:])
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
                        raise RuntimeError("隔離 Server 啟動失敗：" + server_log.read()[-2000:])
                    try:
                        with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                            break
                    except OSError:
                        time.sleep(0.05)
                else:
                    raise RuntimeError("隔離 Server 啟動逾時。")
                trace(f"隔離 Server 已啟動：pid={server.pid}, port={port}")
                yield server, port, environment, certificate, client_path
            finally:
                try:
                    if server.poll() is None:
                        trace(f"對隔離 Server pid={server.pid} 發送 SIGINT")
                        server.send_signal(signal.SIGINT)
                        try:
                            server.wait(timeout=8)
                        except subprocess.TimeoutExpired:
                            server.kill()
                            server.wait()
                            raise RuntimeError("隔離 Server 無法在期限內正常結束。")
                    require(server.returncode == 0,
                            f"隔離 Server 結束碼為 {server.returncode}，並非正常關閉。")
                    require('"event":"server.stopped"' in audit.read_text(encoding="utf-8"),
                            "稽核紀錄缺少 server.stopped，無法確認正常關閉。")
                    trace(f"隔離 Server 已結束：exit={server.returncode}；稽核事件 server.stopped 已確認")
                finally:
                    server_log.flush()
                    server_log.seek(0)
                    if evidence is not None:
                        log = server_log.read()
                        evidence["server_log"] = (
                            "[Server 日誌過長，僅顯示最後 32768 字元]\n" if len(log) > 32768 else ""
                        ) + log[-32768:]


def ipc_demo(server, port, _environment, _certificate, _client_path):
    with contextlib.ExitStack() as stack:
        owner = stack.enter_context(contextlib.closing(lease.connect_and_auth(port, 41)))
        contender = stack.enter_context(contextlib.closing(lease.connect_and_auth(port, 42)))
        observer = stack.enter_context(contextlib.closing(lease.connect_and_auth(port, 2000)))
        children_path = Path(f"/proc/{server.pid}/task/{server.pid}/children")
        children = children_path.read_text(encoding="ascii").split()
        require(len(children) >= 3, "未觀察到三個獨立的 Server worker 行程。")
        status, lease_id, _ = lease.acquire(owner, 41, 1, 0)
        trace(f"REQUEST_LEASE robot=41 resource=charger:0 status={status} lease_id={lease_id}")
        require(status == lease.OK and lease_id != 0, "第一個 Client 無法取得租約。")
        total, _robots, resources = lease.snapshot(observer)
        trace(f"GET_SYSINFO charger:0 occupied={resources[(1, 0)][0]} owner={resources[(1, 0)][1]} total_requests={total}")
        require(resources[(1, 0)][:2] == (1, 41),
                "另一個連線的快照未看到第一個 Client 的租約。")
        contender_status = lease.acquire(contender, 42, 1, 0)[0]
        trace(f"REQUEST_LEASE robot=42 resource=charger:0 status={contender_status} (BUSY={lease.BUSY})")
        require(contender_status == lease.BUSY,
                "第二個 Client 未被互斥政策拒絕。")
        released = lease.command(owner, lease.RELEASE_LEASE, 3, struct.pack("!Q", lease_id))
        release_status = struct.unpack("!I", released)[0]
        trace(f"RELEASE_LEASE robot=41 status={release_status}")
        require(release_status == lease.OK, "租約釋放失敗。")
        retry_status = lease.acquire(contender, 42, 1, 0, request_id=3)[0]
        trace(f"REQUEST_LEASE robot=42 retry status={retry_status} (OK={lease.OK})")
        require(retry_status == lease.OK,
                "釋放後第二個 Client 無法取得租約。")
        return [
            f"Master PID：{server.pid}；觀察到 {len(children)} 個子行程，PID：{', '.join(children)}。",
            "Client 41 取得充電樁 0；另一個連線的 worker 快照讀到 owner=41。",
            "Client 42 同時取得結果：BUSY；釋放後重試結果：OK。",
            f"共享快照累計請求數：{total}；跨行程狀態可見與互斥皆符合預期。",
        ]


def lease_demo(_server, port, _environment, _certificate, _client_path):
    run_step("100 路充電樁競爭：預期 1 OK / 99 BUSY", lease.exercise_concurrent_exclusion, port)
    run_step("TTL 兩秒後回收", lease.exercise_ttl, port)
    run_step("通道容量、釋放及 TTL", lease.exercise_corridor_capacity, port)
    run_step("100 路通道競爭：預期 5 OK / 95 BUSY", lease.exercise_concurrent_corridor_capacity, port)
    return [
        "100 個連線競爭同一充電樁：1 個 OK、99 個 BUSY。",
        "TTL=2 秒，等待 2.2 秒後，另一個 Client 成功取得過期資源。",
        "通道容量為 5：第 6 個 Client 回傳 BUSY；釋放或到期後可重新取得。",
        "100 個連線競爭同一通道：5 個 OK、95 個 BUSY。",
    ]


def security_demo(_server, port, _environment, certificate, _client_path):
    with contextlib.closing(lease.tls_connect(port)) as connection:
        version = connection.version()
    trace(f"TLS 握手協商結果：{version}")
    require(version == "TLSv1.3", f"TLS 版本非 1.3：{version}")
    with contextlib.closing(socket.create_connection(("127.0.0.1", port), timeout=4)) as raw:
        raw.settimeout(4)
        lease.send_packet(raw, lease.AUTH, 1, struct.pack("!II", 900, 1) + secrets.token_bytes(32))
        try:
            response = raw.recv(1)
        except ConnectionResetError:
            response = b""
        require(response == b"", "明文連線未被關閉。")
    trace("明文 LSv1 連線已關閉")
    run_step("TLS 1.3 限制", lease.exercise_tls_requirements, port, str(certificate))
    run_step("錯誤 CRC 與錯誤 HMAC", lease.exercise_bad_crc, port)
    run_step("重放舊 HMAC proof", lease.exercise_replay_rejection, port)
    run_step("觀察者與機器人權限", lease.exercise_permissions, port)
    return [
        f"成功連線協商版本：{version}；明文 LSv1 與 TLS 1.2 均遭拒絕。",
        "錯誤 CRC 封包被中斷；錯誤 HMAC proof 驗證失敗。",
        "跨連線重放舊 HMAC proof 被拒絕。",
        "機器人與唯讀觀察者的權限限制均符合預期。",
        "上述負向測試來自隔離 Server，並非解密既有車隊封包。",
    ]


def reliability_demo(_server, port, _environment, _certificate, _client_path):
    with contextlib.closing(lease.connect_and_auth(port, 41)) as first:
        reply = lease.command(first, lease.HEARTBEAT, 3)
        status = struct.unpack("!I", reply)[0]
        trace(f"首次 HEARTBEAT robot=41 status={status}")
        require(status == lease.OK, "首次 Heartbeat 失敗。")
    with contextlib.closing(lease.connect_and_auth(port, 41)) as reconnected:
        reply = lease.command(reconnected, lease.HEARTBEAT, 3)
        status = struct.unpack("!I", reply)[0]
        trace(f"重新驗證後 HEARTBEAT robot=41 status={status}")
        require(status == lease.OK, "重新連線後 Heartbeat 失敗。")
    run_step("TTL 兩秒後回收", lease.exercise_ttl, port)
    return [
        "首次連線與 Heartbeat：OK；主動斷線後以同一身分重新驗證，Heartbeat：OK。",
        "租約 TTL 到期後由另一 Client 成功取得資源。",
        "此測試驗證重新連線可成功，並不宣稱已測試車隊自動重連。",
    ]


def stress_demo(_server, port, environment, _certificate, client_path):
    trace(f"啟動 C Client：{client_path} --host 127.0.0.1 --port {port} --threads 100 --iterations 2")
    result = subprocess.run(
        [str(client_path), "--host", "127.0.0.1", "--port", str(port),
         "--threads", "100", "--iterations", "2"],
        env=environment, capture_output=True, text=True, timeout=50, check=False,
    )
    trace(f"C Client 結束碼：{result.returncode}")
    if result.stdout:
        print("[C Client stdout]\n" + result.stdout, file=sys.stderr, end="", flush=True)
    if result.stderr:
        print("[C Client stderr]\n" + result.stderr, file=sys.stderr, end="", flush=True)
    require(result.returncode == 0, "C 壓測程式失敗：\n" + result.stderr[-2000:])
    require(re.search(r"\bthreads=100\b", result.stdout) is not None,
            "C 壓測結果未顯示 100 個執行緒。")
    require(re.search(r"\bcompleted=200 failed=0\b", result.stdout) is not None,
            "C 壓測未完成全部 200 個循環：\n" + result.stdout[-2000:])
    with contextlib.closing(lease.connect_and_auth(port, 2000)) as observer:
        _total, robots, _resources = lease.snapshot(observer)
    require(set(range(1, 101)).issubset(robots), "快照缺少壓測 Client 的機器人紀錄。")
    return [
        "真實 C/pthread 壓測 Client：100 個執行緒、各執行 2 次。",
        *result.stdout.strip().splitlines(),
        "Server 快照包含全部 100 個壓測 Client 的機器人紀錄。",
    ]


def architecture_demo(_server, port, _environment, _certificate, client_path):
    libraries = []
    for executable in (ROOT / "build" / "lease_server", client_path):
        result = subprocess.run(
            ["ldd", str(executable)], capture_output=True, text=True, timeout=10, check=False,
        )
        trace(f"執行 ldd：{executable}；結束碼={result.returncode}")
        if result.stdout:
            print("[ldd stdout]\n" + result.stdout, file=sys.stderr, end="", flush=True)
        if result.stderr:
            print("[ldd stderr]\n" + result.stderr, file=sys.stderr, end="", flush=True)
        require(result.returncode == 0, f"ldd 無法檢查 {executable.name}。")
        matches = [line for line in result.stdout.splitlines()
                   if "liblease_common.so" in line and "=>" in line]
        require(len(matches) == 1 and "not found" not in matches[0],
                f"{executable.name} 未載入 liblease_common 動態函式庫。")
        location = matches[0].split("=>", 1)[1].rsplit(" (0x", 1)[0].strip()
        libraries.append(Path(location).resolve(strict=True))
    require(libraries[0] == libraries[1], "Server 與 Client 解析出的共用函式庫不同。")

    with contextlib.ExitStack() as stack:
        left, right = socket.socketpair()
        stack.callback(left.close)
        stack.callback(right.close)
        lease.send_packet(left, lease.HEARTBEAT, 123)
        header = lease.recv_exact(right, 20)
    magic, version, opcode, flags, request_id, length, checksum = struct.unpack("!IBBHIII", header)
    require((magic, version, opcode, flags, request_id, length) ==
            (lease.MAGIC, 1, lease.HEARTBEAT, 0, 123, 0),
            "LSv1 Heartbeat 範例 Header 欄位不正確。")
    require(checksum == lease.zlib.crc32(header[:16]) & 0xFFFFFFFF, "LSv1 Header 的 CRC 不正確。")
    trace(f"測試工具產生的 LSv1 Heartbeat 20-byte Header（hex）：{header.hex(' ')}")
    with contextlib.closing(lease.connect_and_auth(port, 41)) as connection:
        reply = lease.command(connection, lease.HEARTBEAT, 123)
        status = struct.unpack("!I", reply)[0]
    trace(f"實際 Server HEARTBEAT 回覆 status={status}")
    require(status == lease.OK, "Server 未成功回應 LSv1 Heartbeat。")
    run_step("實際 Server 拒絕錯誤 CRC", lease.exercise_bad_crc, port)
    return [
        f"Server 與 C Client 的 ldd 均解析到同一份共用函式庫：{libraries[0]}。",
        f"測試工具產生的 LSv1 Heartbeat Header（20 bytes，非網路封包擷取）：{header.hex(' ')}。",
        "Header 的 Magic、Version、OpCode、Request ID、長度與 CRC 檢查通過。",
        f"真實 Server 的 TLS／HMAC 認證後 Heartbeat 回覆 status={status}；錯誤 CRC 被拒。",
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
    require(1 <= port <= 65535, "LEASE_SERVER_PORT 必須介於 1 和 65535。")
    lease.TLS_CONTEXT = ssl.create_default_context(cafile=ca_file)
    lease.TLS_CONTEXT.minimum_version = ssl.TLSVersion.TLSv1_3
    load_identity(credentials, robot_id, 2)
    return port, robot_id


def load_identity(path, robot_id, permission, exclusive=False):
    rows = read_file(path)
    if exclusive:
        require(all(row[0] == robot_id for row in rows),
                "操作憑證檔只能包含指定的展示機器人 ID。")
    now = int(time.time())
    entries = [
        row for row in rows
        if row[0] == robot_id and row[2] == permission and (row[3] == 0 or row[3] >= now)
    ]
    label = "純唯讀觀察者" if permission == 2 else "展示機器人"
    require(bool(entries), f"找不到有效的{label}憑證，請確認 ID、權限與檔案。")
    entry = max(entries, key=lambda row: row[1])
    lease.CREDENTIALS[robot_id] = (entry[1], bytes.fromhex(entry[4]), entry[2])


def live_test_settings():
    port, observer_id = live_settings()
    mode = os.environ.get("DEMO_CAPTURE_MODE", "host")
    require(mode in ("host", "docker"), "DEMO_CAPTURE_MODE 僅支援 host 或 docker。")
    if mode == "docker":
        command = ["docker", "compose", "-f", str(ROOT / "docker" / "docker-compose.yml"),
                   "port", "lease-server", "17077"]
        result = subprocess.run(command, capture_output=True, text=True, timeout=10, check=False)
        expected = f"127.0.0.1:{port}"
        require(result.returncode == 0 and result.stdout.strip() == expected,
                f"目標 {expected} 與 Compose Server 發布埠不符：{result.stdout.strip()} {result.stderr.strip()}")
        trace(f"Compose Server 發布埠確認：{result.stdout.strip()}")
    credential_path = os.environ.get(
        "DEMO_TEST_CREDENTIALS",
        str(Path.home() / ".local/share/robot-lease/demo-test.txt"),
    )
    rows = read_file(credential_path)
    test_ids = set(range(601, 701))
    require(all(row[0] in test_ids and row[2] == 1 for row in rows),
            "測試憑證檔只能包含 ID 601–700 的機器人憑證。")
    now = int(time.time())
    for robot_id in sorted(test_ids):
        entries = [row for row in rows if row[0] == robot_id and
                   (row[3] == 0 or row[3] >= now)]
        require(bool(entries), f"測試憑證缺少有效的 ID {robot_id}。")
        entry = max(entries, key=lambda row: row[1])
        lease.CREDENTIALS[robot_id] = (entry[1], bytes.fromhex(entry[4]), entry[2])
    _tls, _total, robots, resources = read_live_snapshot(port, observer_id)
    busy = [robot_id for robot_id in test_ids if robot_id in robots and
            robots[robot_id][1] & (lease.ROBOT_FLAG_CONNECTED | lease.ROBOT_FLAG_LEASE_ACTIVE)]
    require(not busy, f"展示測試 ID 正在線上或持有租約：{busy}；未執行測試。")
    require(not resources[(1, 20)][0] and not resources[(2, 15)][0],
            "展示資源已有租約，未執行測試；請先釋放或等待到期。")
    trace(f"目標 Server：127.0.0.1:{port}；專用測試 ID 601–700 與展示資源已檢查")
    return port, observer_id, credential_path


def release_test_lease(connection, lease_id, request_id):
    reply = lease.command(connection, lease.RELEASE_LEASE, request_id, struct.pack("!Q", lease_id))
    status = struct.unpack("!I", reply)[0]
    require(status == lease.OK, f"測試租約 {lease_id} 釋放失敗，status={status}；請等待 TTL。")


def live_process_tree():
    command = ["ps", "-eo", "pid=,ppid=,comm="]
    if os.environ.get("DEMO_CAPTURE_MODE", "host") == "docker":
        command = ["docker", "compose", "-f", str(ROOT / "docker" / "docker-compose.yml"),
                   "exec", "-T", "lease-server", *command]
    trace(f"讀取 Server 行程：{shlex.join(command)}")
    result = subprocess.run(command, capture_output=True, text=True, timeout=10, check=False)
    require(result.returncode == 0, f"無法讀取 Server 行程：{result.stderr[-1000:]}")
    processes = []
    for line in result.stdout.splitlines():
        fields = line.split()
        if len(fields) == 3 and fields[2] == "lease_server":
            processes.append((int(fields[0]), int(fields[1])))
    pids = {pid for pid, _ppid in processes}
    masters = [pid for pid, ppid in processes if ppid not in pids]
    require(len(masters) == 1, "無法唯一辨識目標環境中的 lease_server 主行程。")
    children = [pid for pid, ppid in processes if ppid == masters[0]]
    trace(f"Server master PID={masters[0]}；worker PID={children}")
    return masters[0], children


def audit_command(script, *args):
    command = ["python3", "-c", script, *map(str, args)]
    if os.environ.get("DEMO_CAPTURE_MODE", "host") == "docker":
        command = ["docker", "compose", "-f", str(ROOT / "docker" / "docker-compose.yml"),
                   "exec", "-T", "lease-server", *command]
    trace(f"讀取 Server 稽核紀錄：{shlex.join(command)}")
    result = subprocess.run(command, capture_output=True, text=True, timeout=10, check=False)
    require(result.returncode == 0, f"無法讀取 Server 稽核紀錄：{result.stderr[-1000:]}")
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
                f"無法從 Server 稽核紀錄確認各連線的 worker：{authenticated}。")
        worker_pids = {next(iter(authenticated[robot_id])) for robot_id in (601, 602)}
        require(len(worker_pids) == 2, f"稽核紀錄未顯示兩個獨立 worker：{sorted(worker_pids)}。")
        trace(f"測試 ID 601、602 的 Server 稽核 worker PID={sorted(worker_pids)}")
        status, lease_id, _ = lease.acquire(owner, 601, 1, 20, ttl=20, request_id=3)
        trace(f"REQUEST_LEASE id=601 charger=20 status={status} lease_id={lease_id}")
        require(status == lease.OK and lease_id, f"展示租約申請失敗：status={status}。")
        try:
            _total, _robots, resources = lease.snapshot(observer, 3)
            require(resources[(1, 20)][:2] == (1, 601), "跨連線快照未看到展示租約。")
            status2 = lease.acquire(contender, 602, 1, 20, ttl=20, request_id=3)[0]
            trace(f"GET_SYSINFO owner={resources[(1, 20)][1]}；contender status={status2}")
            require(status2 == lease.BUSY, f"競爭者結果非 BUSY：status={status2}。")
        finally:
            release_test_lease(owner, lease_id, 4)
        status3, retry_id, _ = lease.acquire(contender, 602, 1, 20, ttl=20, request_id=4)
        trace(f"RELEASE then REQUEST_LEASE id=602 status={status3} lease_id={retry_id}")
        require(status3 == lease.OK and retry_id, f"釋放後重試失敗：status={status3}。")
        release_test_lease(contender, retry_id, 5)
    return [
        f"既有 Server master PID={master}；稽核紀錄確認 ID 601 與 602 由不同 worker {sorted(worker_pids)} 處理。",
        "測試 ID 601 取得展示充電樁 20；另一連線快照確認持有者，ID 602 得到 BUSY。",
        "釋放後 ID 602 成功取得並釋放展示租約。",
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
    trace(f"100 路競爭 type={resource_type} index={index} OK={ok} BUSY={busy}")
    require(ok == expected and busy == 100 - expected,
            f"競爭結果錯誤：OK={ok}、BUSY={busy}；預期 {expected}/{100 - expected}。")
    return ok, busy


def live_ttl(port):
    with contextlib.ExitStack() as stack:
        owner = stack.enter_context(contextlib.closing(lease.connect_and_auth(port, 601)))
        contender = stack.enter_context(contextlib.closing(lease.connect_and_auth(port, 602)))
        status, first_id, _ = lease.acquire(owner, 601, 1, 20, ttl=2, request_id=3)
        require(status == lease.OK and first_id, f"TTL 測試申請失敗：status={status}。")
        time.sleep(2.2)
        status, second_id, _ = lease.acquire(contender, 602, 1, 20, ttl=20, request_id=3)
        trace(f"TTL=2s：id=601 lease={first_id}；id=602 status={status} lease={second_id}")
        require(status == lease.OK and second_id, f"TTL 到期後重新申請失敗：status={status}。")
        release_test_lease(contender, second_id, 4)


def live_lease(port, _observer_id, _credential_path):
    live_contention(port, 1, 20, 1)
    live_ttl(port)
    live_contention(port, 2, 15, 5)
    return ["既有 Server 展示充電樁：100 路競爭，1 OK／99 BUSY。",
            "TTL 2 秒到期後，另一個測試身分成功取得並釋放資源。",
            "既有 Server 展示通道：100 路競爭，5 OK／95 BUSY。"]


def security_check(evidence, label, operation, expected, function):
    step = {"label": label, "operation": operation, "expected": expected,
            "observed": "尚未取得回覆", "passed": False}
    evidence.setdefault("security_checks", []).append(step)
    try:
        step["observed"], step["passed"] = function()
    except Exception as error:
        step["observed"] = f"{type(error).__name__}: {error}"
        trace(f"{label} 執行失敗：{step['observed']}")
        raise
    trace(f"{label}：{step['observed']}")
    require(step["passed"], f"{label} 驗證失敗：{step['observed']}")


def live_security(port, observer_id, _credential_path, evidence=None):
    if evidence is None:
        evidence = {}
    ca_file = os.environ.get("LEASE_TLS_CA", str(Path.home() / ".local/share/robot-lease/ca.crt"))

    def tls13():
        with contextlib.closing(lease.tls_connect(port)) as connection:
            version, cipher = connection.version(), connection.cipher()
        return f"協商版本={version}；cipher={cipher[0] if cipher else '未取得'}", version == "TLSv1.3"

    def plaintext():
        with contextlib.closing(socket.create_connection(("127.0.0.1", port), timeout=4)) as raw:
            raw.settimeout(4)
            lease.send_packet(raw, lease.AUTH, 1, struct.pack("!II", 601, 1) + secrets.token_bytes(32))
            try:
                response = raw.recv(1)
            except ConnectionResetError:
                return "連線被對端重設", True
        return f"recv 回傳 {len(response)} byte(s)；{'EOF' if not response else '收到資料'}", response == b""

    def tls12():
        legacy = ssl.create_default_context(cafile=ca_file)
        legacy.minimum_version = ssl.TLSVersion.TLSv1_2
        legacy.maximum_version = ssl.TLSVersion.TLSv1_2
        with contextlib.closing(socket.create_connection(("127.0.0.1", port), timeout=4)) as raw:
            try:
                with legacy.wrap_socket(raw, server_hostname="127.0.0.1") as connection:
                    return f"握手成功，協商版本={connection.version()}", False
            except ssl.SSLError as error:
                reason = error.reason or type(error).__name__
                return f"握手失敗：{reason}", reason == "TLSV1_ALERT_PROTOCOL_VERSION"

    def bad_crc():
        with contextlib.closing(lease.tls_connect(port)) as connection:
            payload = struct.pack("!II", 601, 1) + secrets.token_bytes(32)
            header = struct.pack("!IBBHII", lease.MAGIC, 1, lease.AUTH, 0, 1, len(payload))
            checksum = lease.zlib.crc32(header + payload) & 0xFFFFFFFF
            connection.sendall(header + struct.pack("!I", checksum ^ 1) + payload)
            try:
                response = connection.recv(1)
            except ConnectionResetError:
                return f"正確 CRC=0x{checksum:08x}；送出=0x{checksum ^ 1:08x}；連線被重設", True
        return (f"正確 CRC=0x{checksum:08x}；送出=0x{checksum ^ 1:08x}；"
                f"recv 回傳 {len(response)} byte(s){'（EOF）' if not response else ''}", response == b"")

    key_id, secret, _ = lease.CREDENTIALS[601]

    def bad_hmac():
        with contextlib.closing(lease.tls_connect(port)) as connection:
            client_nonce, server_nonce = lease.begin_auth(connection, 601, key_id)
            status = lease.finish_auth(connection, 601, key_id, client_nonce, server_nonce, bytes(32))
        return f"Server AUTH status={status}（UNAUTHENTICATED={lease.UNAUTHENTICATED}）", status == lease.UNAUTHENTICATED

    def replay_hmac():
        with contextlib.closing(lease.tls_connect(port)) as first:
            first_client_nonce, first_server_nonce = lease.begin_auth(first, 601, key_id)
            replay = lease._client_proof(601, key_id, first_client_nonce, first_server_nonce, secret)
            first_status = lease.finish_auth(first, 601, key_id, first_client_nonce, first_server_nonce, secret)
        if first_status != lease.OK:
            return f"首次 AUTH status={first_status}（預期 OK={lease.OK}），未執行重放", False
        with contextlib.closing(lease.tls_connect(port)) as second:
            client_nonce, server_nonce = lease.begin_auth(second, 601, key_id)
            status = lease.finish_auth(second, 601, key_id, client_nonce, server_nonce, secret, proof=replay)
        fresh = (client_nonce, server_nonce) != (first_client_nonce, first_server_nonce)
        return (f"首次 status={first_status}；新挑戰={'不同' if fresh else '相同'}；"
                f"重放 status={status}（UNAUTHENTICATED={lease.UNAUTHENTICATED}）",
                fresh and status == lease.UNAUTHENTICATED)

    def robot_permission():
        with contextlib.closing(lease.connect_and_auth(port, 601)) as robot:
            status = struct.unpack("!I", lease.command(robot, lease.GET_SYSINFO, 3))[0]
        return f"Server GET_SYSINFO status={status}（FORBIDDEN={lease.FORBIDDEN}）", status == lease.FORBIDDEN

    def observer_permission():
        with contextlib.closing(lease.connect_and_auth(port, observer_id)) as observer:
            reply = lease.command(observer, lease.REQUEST_LEASE, 3, struct.pack("!BBH", 1, 20, 5))
            status = struct.unpack("!I", reply[:4])[0]
        return f"Server REQUEST_LEASE status={status}（FORBIDDEN={lease.FORBIDDEN}）", status == lease.FORBIDDEN

    for label, operation, expected, function in [
        ("TLS 1.3", "以受信任 CA 連線至既有 Server", "協商 TLSv1.3", tls13),
        ("明文 LSv1", "在未建立 TLS 的連線送出 AUTH", "Server 關閉或重設連線", plaintext),
        ("TLS 1.2", "限制 Client 只使用 TLS 1.2 握手", "收到 protocol_version alert", tls12),
        ("錯誤 CRC", "送出校驗值錯誤的 AUTH 封包", "Server 關閉或重設連線", bad_crc),
        ("錯誤 HMAC", "以全零 proof 嘗試 ID 601 認證", "AUTH 回覆 UNAUTHENTICATED", bad_hmac),
        ("跨連線重放", "先正確認證，再於新挑戰重送舊 proof", "首次 OK；重放 UNAUTHENTICATED", replay_hmac),
        ("機器人權限", "ID 601 發送 GET_SYSINFO", "回覆 FORBIDDEN", robot_permission),
        ("觀察者權限", "唯讀觀察者對展示資源發送 REQUEST_LEASE", "回覆 FORBIDDEN", observer_permission),
    ]:
        security_check(evidence, label, operation, expected, function)
    return ["既有 Server：TLS 1.3 通過，明文與 TLS 1.2 遭拒絕。",
            "既有 Server 拒絕錯誤 CRC、錯誤 HMAC 與跨連線重放。",
            "機器人不能讀取快照，唯讀觀察者不能申請租約。"]


def live_reliability(port, _observer_id, _credential_path):
    for attempt in (1, 2):
        with contextlib.closing(lease.connect_and_auth(port, 601)) as connection:
            status = struct.unpack("!I", lease.command(connection, lease.HEARTBEAT, 3))[0]
            trace(f"第 {attempt} 次連線 HEARTBEAT status={status}")
            require(status == lease.OK, f"第 {attempt} 次 Heartbeat 失敗：{status}。")
    live_ttl(port)
    return ["既有 Server 的測試 Client 斷線後重新驗證，兩次 Heartbeat 均成功。",
            "展示租約 TTL 到期後由另一測試身分取得；不代表已測試車隊自動重連。"]


def live_stress(port, observer_id, credential_path):
    environment = os.environ.copy()
    environment["LEASE_CREDENTIALS_FILE"] = credential_path
    environment.setdefault("LEASE_TLS_CA", str(Path.home() / ".local/share/robot-lease/ca.crt"))
    command = [str(ROOT / "build" / "lease_client"), "--host", "127.0.0.1", "--port", str(port),
               "--threads", "100", "--iterations", "2", "--demo-resources"]
    trace(f"執行 C 壓測：{shlex.join(command)}")
    result = subprocess.run(command, env=environment, capture_output=True, text=True, timeout=60, check=False)
    if result.stdout:
        print("[C Client stdout]\n" + result.stdout, file=sys.stderr, end="", flush=True)
    if result.stderr:
        print("[C Client stderr]\n" + result.stderr, file=sys.stderr, end="", flush=True)
    require(result.returncode == 0 and re.search(r"\bcompleted=200 failed=0\b", result.stdout),
            f"既有 Server 壓測失敗：exit={result.returncode}。")
    _tls, _total, robots, _resources = read_live_snapshot(port, observer_id)
    require(set(range(601, 701)).issubset(robots), "Server 快照缺少壓測身分。")
    return ["既有 Server：C pthread 100 個執行緒、各執行 2 次；只使用展示資源。",
            *result.stdout.strip().splitlines(), "Server 快照包含全部 100 個專用測試 ID。"]


def live_architecture(port, _observer_id, _credential_path):
    with contextlib.closing(lease.connect_and_auth(port, 601)) as connection:
        status = struct.unpack("!I", lease.command(connection, lease.HEARTBEAT, 123))[0]
    trace(f"既有 Server HEARTBEAT status={status}")
    require(status == lease.OK, "既有 Server 未成功回應 LSv1 Heartbeat。")
    client = ROOT / "build" / "lease_client"
    commands = [["ldd", str(client)]]
    if os.environ.get("DEMO_CAPTURE_MODE", "host") == "docker":
        commands.append(["docker", "compose", "-f", str(ROOT / "docker" / "docker-compose.yml"),
                         "exec", "-T", "lease-server", "ldd", "/workspace/build/lease_server"])
    else:
        commands.append(["ldd", str(ROOT / "build" / "lease_server")])
    for command in commands:
        trace(f"執行 {shlex.join(command)}")
        result = subprocess.run(command, capture_output=True, text=True, timeout=10, check=False)
        if result.stdout:
            print("[ldd stdout]\n" + result.stdout, file=sys.stderr, end="", flush=True)
        if result.stderr:
            print("[ldd stderr]\n" + result.stderr, file=sys.stderr, end="", flush=True)
        require(result.returncode == 0 and
                any("liblease_common.so" in line and "not found" not in line
                    for line in result.stdout.splitlines()), "共用函式庫檢查失敗。")
    return ["既有 Server 成功回應 TLS／HMAC 認證後的 LSv1 Heartbeat。",
            "Server 與 Client 的 ldd 輸出均包含共用函式庫；未宣稱兩者為相同檔案。",
            "TLS 封包載荷未解密；封包擷取不能直接展示 LSv1 欄位。"]


def run_command(command, timeout=30):
    trace(f"執行：{shlex.join(command)}")
    result = subprocess.run(command, capture_output=True, text=True, timeout=timeout, check=False)
    if result.stdout:
        print(result.stdout, file=sys.stderr, end="", flush=True)
    if result.stderr:
        print(result.stderr, file=sys.stderr, end="", flush=True)
    require(result.returncode == 0, f"命令失敗：exit={result.returncode}；{shlex.join(command)}")
    return result.stdout.strip()


def live_shutdown(evidence):
    require(os.environ.get("DEMO_CAPTURE_MODE") == "docker",
            "關閉測試目前僅支援 Docker Compose；未對原生 Server 發送訊號。")
    port, observer_id = live_settings()
    require(port == 17077, "Docker 關閉測試只支援 Compose 發布埠 17077。")
    _tls, _total, robots, _resources = read_live_snapshot(port, observer_id)
    connected = sum(1 for robot_id, robot in robots.items()
                    if 1 <= robot_id <= 500 and robot[1] & lease.ROBOT_FLAG_CONNECTED)
    require(connected > 0, "車隊未連線，未執行關閉測試。")
    compose = ["docker", "compose", "-f", str(ROOT / "docker" / "docker-compose.yml")]

    container_id = run_command([*compose, "ps", "-q", "lease-server"])
    require(bool(container_id) and "\n" not in container_id, "無法唯一辨識 Compose Server 容器。")
    require(run_command([*compose, "port", "lease-server", "17077"]) == f"127.0.0.1:{port}",
            "Compose Server 發布埠與目標不符，未執行關閉測試。")
    master, _children = live_process_tree()
    mounts = json.loads(run_command(["docker", "inspect", "--format", "{{json .Mounts}}", container_id]))
    directory = Path(os.environ.get("LEASE_DOCKER_DIR", ".")).resolve() / "data"
    require(any(mount["Destination"] == "/var/lib/lease" and
                Path(mount["Source"]).resolve() == directory for mount in mounts),
            "Server 稽核目錄與 LEASE_DOCKER_DIR 不符，未執行關閉測試。")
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
                f"Server 未正常結束：running={state['Running']} exit={state['ExitCode']}。")
        with audit_path.open("r", encoding="utf-8") as audit:
            audit.seek(offset)
            for line in audit:
                record = json.loads(line)
                if record.get("event") == "server.stopped" and record.get("pid") == master:
                    stopped_event = line.rstrip()
        require(stopped_event is not None, "未找到本次 Server 的 server.stopped 稽核事件。")
        evidence["server_log"] = stopped_event
    except (OSError, RuntimeError, ValueError, subprocess.TimeoutExpired) as error:
        failure = f"關閉驗證失敗：{type(error).__name__}: {error}"
    finally:
        try:
            run_command([*compose, "up", "-d", "--no-deps", "lease-server"], timeout=30)
            run_command([*compose, "restart", "-t", "20", "lease-rviz-fleet"], timeout=30)
            deadline = time.monotonic() + 40
            last_error = "車隊尚未恢復"
            while time.monotonic() < deadline:
                try:
                    _tls, _total, current, _resources = read_live_snapshot(port, observer_id)
                    recovered = sum(1 for robot_id, robot in current.items()
                                    if 1 <= robot_id <= 500 and robot[1] & lease.ROBOT_FLAG_CONNECTED)
                    if recovered >= connected:
                        break
                    last_error = f"車隊恢復 {recovered}/{connected}"
                except (OSError, RuntimeError, ssl.SSLError) as error:
                    last_error = str(error)
                time.sleep(1)
            else:
                raise RuntimeError(f"恢復逾時：{last_error}")
        except (OSError, RuntimeError, ValueError, subprocess.TimeoutExpired) as error:
            recovery_error = f"服務恢復失敗：{type(error).__name__}: {error}"
            failure = f"{failure}；{recovery_error}" if failure else recovery_error
    require(failure is None, failure)
    return [f"同一 Compose Server 容器正常關閉，找到本次 server.stopped 稽核事件。",
            f"已重新啟動 Server 與車隊；連線機器人恢復至 {recovered}/{connected}。",
            "重啟會清除原有租約；重啟後是相同部署的新 Server 行程。"]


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
    sources = [{"label": "本次 Python 測試流程與呼叫函式（工作區來源）",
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
            sources.append({"label": "Server C 原始碼讀取失敗",
                            "text": "$ " + shlex.join(command) + "\n" + result.stderr})
            return sources
        server_source = result.stdout
        label = "Server 容器中的 C 原始碼（未證明與執行檔完全一致）"
    else:
        server_source = (ROOT / source_path).read_text(encoding="utf-8")
        label = "工作區 Server C 原始碼（未證明與執行檔完全一致）"
    snippets = []
    for name in names:
        match = re.search(r"(?ms)^static [^\n]*\b" + re.escape(name) +
                          r"\([^\n]*\n?.*?^}", server_source)
        require(match is not None, f"無法在 Server 原始碼中找到 {name}。")
        snippets.append(match.group())
    sources.append({"label": label, "text": "\n\n".join(snippets)})
    if scenario == "decrypt":
        if os.environ.get("DEMO_CAPTURE_MODE", "host") == "docker":
            command = ["docker", "compose", "-f", str(ROOT / "docker" / "docker-compose.yml"),
                       "exec", "-T", "lease-server", "cat",
                       "/usr/local/libexec/robot-lease-decrypt",
                       "/workspace/part1_server_common/src/common/tls.c"]
            result = subprocess.run(command, capture_output=True, text=True, timeout=10, check=False)
            sources.append({"label": "容器內解密擷取及 TLS 原始碼（未證明與執行檔完全一致）",
                            "text": result.stdout if result.returncode == 0 else
                            "$ " + shlex.join(command) + "\n" + result.stderr})
        else:
            sources.append({"label": "工作區解密擷取及 TLS 原始碼（未證明與執行檔完全一致）",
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
                sources.append({"label": "Server 容器中的協定 C 程式碼與封包擷取腳本（未證明與執行檔完全一致）",
                                "text": result.stdout})
            else:
                sources.append({"label": "協定原始碼與擷取腳本讀取失敗",
                                "text": "$ " + shlex.join(command) + "\n" + result.stderr})
        else:
            sources.append({"label": "工作區協定 C 程式碼與擷取腳本（未證明與執行檔完全一致）",
                            "text": (ROOT / "part1_server_common/src/common/protocol.c").read_text(encoding="utf-8") +
                                    "\n\n" + (ROOT / "demo/capture-fleet.sh").read_text(encoding="utf-8")})
    if scenario == "stress":
        sources.append({"label": "工作區 C 壓測 Client 原始碼（未證明與執行檔完全一致）",
                        "text": (ROOT / "part2_stress_client/src/client/client.c").read_text(encoding="utf-8")})
    return sources


def read_live_snapshot(port, observer_id):
    try:
        with contextlib.closing(lease.connect_and_auth(port, observer_id)) as observer:
            tls_version = observer.version()
            total, robots, resources = lease.snapshot(observer, 3)
    except ConnectionRefusedError as error:
        raise RuntimeError(
            f"無法連接租約 Server 127.0.0.1:{port}；請先啟動 Server，"
            "並設定 LEASE_SERVER_PORT 與 Server/RViz 使用相同埠號。"
        ) from error
    return tls_version, total, robots, resources


def live_snapshot():
    port, robot_id = live_settings()
    tls_version, total, robots, resources = read_live_snapshot(port, robot_id)
    trace(f"GET_SYSINFO 127.0.0.1:{port} TLS={tls_version} robots={len(robots)} resources={len(resources)} requests={total}")
    occupied = sum(1 for resource in resources.values() if resource[0])
    connected = sum(1 for robot in robots.values() if robot[1] & lease.ROBOT_FLAG_CONNECTED)
    details = [
        f"127.0.0.1:{port}；TLS：{tls_version}；觀察者 ID：{robot_id}。",
        f"累計請求：{total}；機器人紀錄：{len(robots)}；目前連線：{connected}。",
        f"資源：{len(resources)}；至少一份租約的資源：{occupied}。",
        "唯讀查詢不申請或釋放租約；連線、請求計數與稽核紀錄仍可能增加。",
    ]
    for (resource_type, index), (is_occupied, owner, remaining) in sorted(resources.items()):
        if is_occupied:
            name = "充電樁" if resource_type == 1 else "通道"
            if (resource_type, index) in ((1, 20), (2, 15)):
                name = "展示專用" + name
            details.append(f"{name} {index}：持有者 {owner}，代表租約剩餘 {remaining} ms。")
    if occupied:
        details.append("通道可有多位持有者；以上通道持有者與期限僅代表其中一份租約。")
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
            "封包擷取工具固定監聽本機 TCP 17077；請將 Server 與 LEASE_SERVER_PORT 設為 17077。")
    tls_version, _total, robots, _resources = read_live_snapshot(port, observer_id)
    connected = sum(1 for robot_id, robot in robots.items()
                    if 1 <= robot_id <= 500 and robot[1] & lease.ROBOT_FLAG_CONNECTED)
    require(connected > 0, "快照中沒有連線中的車隊範圍機器人（ID 1–500），未執行封包擷取。")
    mode = os.environ.get("DEMO_CAPTURE_MODE", "host")
    require(mode in ("host", "docker"), "DEMO_CAPTURE_MODE 僅支援 host 或 docker。")
    if mode == "docker":
        command = ["docker", "compose", "-f", str(ROOT / "docker" / "docker-compose.yml"),
                   "exec", "-T", "--user", "0", "lease-server",
                   "/usr/local/libexec/robot-lease-capture"]
    else:
        command = ["sudo", "-n", "/usr/local/libexec/robot-lease-capture"]
    displayed_command = shlex.join(command)
    trace(f"執行封包擷取：{displayed_command}")
    try:
        result = subprocess.run(command, capture_output=True, text=True, timeout=10, check=False)
    except FileNotFoundError as error:
        raise RuntimeError(f"找不到 {command[0]}；請依文件設定封包擷取工具。") from error
    except subprocess.TimeoutExpired as error:
        raise RuntimeError("封包擷取逾時，未能完成驗證。") from error
    evidence["capture_log"] = (
        "$ " + displayed_command + "\n" +
        result.stdout + ("\n[擷取工具 stderr]\n" + result.stderr if result.stderr else "")
    )
    require(result.returncode == 0,
            f"封包擷取失敗（結束碼 {result.returncode}）；請檢查擷取權限與下方原始輸出。")
    summary = parse_tcpdump_packets(result.stdout.splitlines(), port)
    evidence["packet_summary"] = summary
    require(summary["packet_count"] > 0, "未擷取到 TCP 17077 流量；請確認車隊運行中且擷取工具位於相同網路命名空間。")
    return [
        f"擷取前快照：{connected} 台 ID 1–500 的機器人連線中；觀察者連線協商 {tls_version}。",
        f"實際擷取本機 TCP 17077 流量：{summary['packet_count']} 筆；下方顯示 tcpdump 原始輸出。",
        "封包依埠號過濾，不能單憑封包確認機器人 ID；觀察者的 TLS 版本不代表逐一驗證所有連線。",
        "TLS 載荷未解密；封包擷取本身不能證明 LSv1 欄位、CRC 或 HMAC 的正確性。",
    ]


def capture_decrypted_fleet(evidence):
    port, observer_id = live_settings()
    require(port == 17077, "解密擷取固定使用 TCP 17077。")
    _tls, _total, robots, _resources = read_live_snapshot(port, observer_id)
    connected = sum(1 for robot_id, robot in robots.items()
                    if 1 <= robot_id <= 500 and robot[1] & lease.ROBOT_FLAG_CONNECTED)
    mode = os.environ.get("DEMO_CAPTURE_MODE", "host")
    require(mode in ("host", "docker"), "DEMO_CAPTURE_MODE 僅支援 host 或 docker。")
    if mode == "docker":
        require(connected > 0, "目前沒有連線中的車隊機器人。")
    compose = ["docker", "compose", "-f", str(ROOT / "docker" / "docker-compose.yml")]
    if mode == "docker":
        server_id = run_command([*compose, "ps", "-q", "lease-server"], timeout=10)
        fleet_id = run_command([*compose, "ps", "-q", "lease-rviz-fleet"], timeout=10)
        require(bool(server_id) and "\n" not in server_id and bool(fleet_id) and "\n" not in fleet_id,
                "無法唯一辨識 Server 與車隊容器，未重新啟動。")
        require(run_command([*compose, "port", "lease-server", "17077"], timeout=10) == f"127.0.0.1:{port}",
                "Compose Server 發布埠與目標不符，未重新啟動車隊。")
        network = run_command(["docker", "inspect", "--format", "{{.HostConfig.NetworkMode}}",
                               fleet_id], timeout=10)
        require(network == f"container:{server_id}",
                "車隊未使用目標 Server 的網路命名空間，未重新啟動。")
        configured = run_command([*compose, "exec", "-T", "lease-server", "printenv", "LEASE_DEMO_KEYLOG"],
                                 timeout=10)
        require(configured == "/run/lease-debug/tls.keys",
                "目前 Server 未啟用 TLS 解密展示模式；請依文件設定並重新部署。")
        command = [*compose, "exec", "-T", "--user", "0", "lease-server",
                   "/usr/local/libexec/robot-lease-decrypt"]
    else:
        command = ["sudo", "-n", "/usr/local/libexec/robot-lease-decrypt"]
    trace(f"執行解密擷取：{shlex.join(command)}")
    if mode == "host":
        trace("擷取開始後請在 30 秒內手動啟動原生車隊；Server 不需重啟。")
    process = None
    fleet_needs_start = False
    try:
        if mode == "docker":
            fleet_needs_start = True
            trace("先停止既有車隊，再開始擷取，避免原有流量耗盡擷取上限。")
            run_command([*compose, "stop", "-t", "3", "lease-rviz-fleet"], timeout=20)
        process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        ready, _, _ = select.select([process.stdout], [], [], 10)
        require(bool(ready), "解密擷取工具未在期限內啟動。")
        first = process.stdout.readline()
        if first.strip() != "READY":
            if not first:
                _stdout, stderr = process.communicate(timeout=5)
                raise RuntimeError(f"解密擷取啟動失敗（結束碼 {process.returncode}）：{stderr[-1000:] or '沒有輸出'}")
            try:
                message = json.loads(first).get("error", first.strip())
            except json.JSONDecodeError:
                message = first.strip() or "沒有輸出"
            raise RuntimeError(f"解密擷取啟動失敗：{message}")
        if mode == "docker":
            trace("擷取已開始；啟動既有車隊容器以擷取新的 TLS 握手。")
            run_command([*compose, "start", "lease-rviz-fleet"], timeout=20)
            fleet_needs_start = False
        stdout, stderr = process.communicate(timeout=110)
        require(process.returncode == 0,
                f"解密擷取失敗（結束碼 {process.returncode}）：{stdout[-2000:]} {stderr[-1000:]}")
        result = json.loads(stdout)
        require(result.get("ok") is True and result.get("streams", 0) > 0 and
                isinstance(result.get("packets"), list),
                "解密擷取工具回傳的結果不完整。")
        evidence["decrypted_summary"] = result
        evidence["capture_log"] = (
            "$ " + shlex.join(command) + "\n"
            "擷取完整 TLS 握手並由 tshark 解密；原始 pcap 與階段金鑰不會送到網站。\n"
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
            trace("嘗試恢復車隊容器。")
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
            f"解密結果已取得，但車隊尚未完全恢復：{recovered}/{connected}。請檢查 RViz 和車隊服務。")
    return [
        f"擷取前車隊 {connected} 台；擷取後快照 {recovered} 台連線。",
        f"擷取並解密 {result['streams']} 條已認證的車隊連線，共 {result['packet_count']} 個 LSv1 訊息；顯示其中 {len(result['packets'])} 個。",
        "畫面中的 CRC 為重新計算結果；AUTH 成功狀態來自 Server 回覆，不是獨立重算 HMAC。",
        "認證內容已遮蔽；階段金鑰和完整原始封包暫存於受限記憶體檔案系統並在處理後刪除。",
    ]


def live_control(action, resource_type, index, lease_id, evidence):
    require((resource_type, index) in ((1, 20), (2, 15)),
            "網站受控操作僅允許展示充電樁 20 或展示通道 15。")
    port, observer_id = live_settings()
    control_id_text = os.environ.get("DEMO_CONTROL_ID")
    credentials = os.environ.get("DEMO_CONTROL_CREDENTIALS")
    require(bool(control_id_text) and bool(credentials),
            "請先設定獨立的 DEMO_CONTROL_ID 與 DEMO_CONTROL_CREDENTIALS。")
    control_id = int(control_id_text)
    require(control_id == 512 and control_id != observer_id,
            "展示專用資源僅允許機器人 ID 512。")
    load_identity(credentials, control_id, 1, exclusive=True)
    _tls, _total, robots, _resources = read_live_snapshot(port, observer_id)
    robot = robots.get(control_id)
    trace(f"操作前 GET_SYSINFO：robot={control_id}, record={robot is not None}")

    if action == "acquire":
        require(not robot or not (robot[1] & (lease.ROBOT_FLAG_CONNECTED | lease.ROBOT_FLAG_LEASE_ACTIVE)),
                "展示 ID 正在線上或已有租約，已拒絕操作；請使用專屬且閒置的 ID。")
        with contextlib.closing(lease.connect_and_auth(port, control_id)) as connection:
            status, new_lease_id, _expiry = lease.acquire(
                connection, control_id, resource_type, index, ttl=20, request_id=3)
            trace(f"REQUEST_LEASE robot={control_id} type={resource_type} index={index} ttl=20 status={status} lease_id={new_lease_id}")
            require(status == lease.OK and new_lease_id != 0,
                    f"申請未成功，Server status={status}（1=BUSY）；未搶占既有租約。")
            evidence["lease_id"] = str(new_lease_id)
        _tls, _total, robots, _resources = read_live_snapshot(port, observer_id)
        robot = robots.get(control_id)
        require(bool(robot) and robot[1] & lease.ROBOT_FLAG_LEASE_ACTIVE and
                robot[2:4] == (resource_type, index) and robot[6] == new_lease_id,
                "Server 已回覆取得租約，但後續快照未確認；請使用釋放按鈕或等待 TTL。")
        trace(f"操作後 GET_SYSINFO：robot={control_id}, lease_id={robot[6]}")
        return [
            f"既有 Server 已核發租約：展示 ID {control_id}，資源類型 {resource_type}、編號 {index}。",
            f"租約 ID {new_lease_id}；TTL 20 秒；快照已確認，請觀察 RViz 對應資源。",
            "如未手動釋放，逾期租約會在下次租約操作或快照查詢時回收。",
        ]

    require(lease_id is not None and 1 <= lease_id <= 0xFFFFFFFFFFFFFFFF, "缺少有效的展示租約 ID。")
    require(bool(robot) and robot[1] & lease.ROBOT_FLAG_LEASE_ACTIVE and
            robot[2:4] == (resource_type, index) and robot[6] == lease_id,
            "快照中找不到本網站的指定租約：可能已到期或狀態已變更，未送出釋放。")
    with contextlib.closing(lease.connect_and_auth(port, control_id)) as connection:
        reply = lease.command(connection, lease.RELEASE_LEASE, 3, struct.pack("!Q", lease_id))
        require(len(reply) == 4, "釋放租約的回覆長度不正確。")
        status = struct.unpack("!I", reply)[0]
        trace(f"RELEASE_LEASE robot={control_id} lease_id={lease_id} status={status}")
        require(status == lease.OK, f"Server 拒絕釋放租約，status={status}。")
        evidence["released"] = True
    return [
        f"既有 Server 已釋放展示 ID {control_id} 的租約 {lease_id}。",
        "請觀察 RViz；若其他機器人立即取得相同資源，標記仍可能顯示占用。",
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
            evidence["source_code"] = [{"label": "原始碼讀取失敗", "text": str(error)}]
        require(__debug__, "請勿以 Python 最佳化模式執行驗證，否則既有測試斷言會被停用。")
        if args.scenario == "live":
            details = live_snapshot()
        elif args.scenario == "shutdown":
            details = live_shutdown(evidence)
        elif args.scenario == "decrypt":
            details = capture_decrypted_fleet(evidence)
        elif args.scenario.startswith("control-"):
            require(args.resource_type is not None and args.resource_index is not None,
                    "缺少資源類型或編號。")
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
                    "[本次測試起點後的 Server 稽核紀錄：測試 ID 601–700 與觀察者；"
                    "觀察者可能與其他程序共用]\n"
                ) + (
                    "[稽核紀錄過長，僅顯示最後 8192 字元]\n" if len(audit) > 8192 else ""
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
