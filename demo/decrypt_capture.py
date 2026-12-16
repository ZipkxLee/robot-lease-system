#!/usr/bin/python3 -I
"""Capture TLS traffic and return redacted LSv1 evidence."""

import json
import os
import re
import signal
import stat
import struct
import subprocess
import sys
import time
import zlib

MAGIC = b"LSE1"
MAX_PAYLOAD = 32768
KEY_NAME = "tls.keys"
CAPTURE_SECONDS = 30


def decode_packets(lines):
    streams = {}
    for line in lines:
        fields = line.rstrip("\n").split("\t")
        if len(fields) != 9:
            raise RuntimeError("tshark returned an unexpected number of fields.")
        frame, timestamp, stream_id, source4, destination4, source6, destination6, source_port, chunks = fields
        source = source4 or source6
        destination = destination4 or destination6
        if not chunks:
            continue
        direction = "server" if source_port == "17077" else "client"
        stream = streams.setdefault(stream_id, {"buffers": {}, "packets": [], "invalid": False})
        if stream["invalid"]:
            continue
        buffer = stream["buffers"].setdefault(direction, bytearray())
        try:
            for chunk in chunks.split(","):
                buffer.extend(bytes.fromhex(chunk.replace(":", "")))
        except ValueError as error:
            raise RuntimeError("tshark returned invalid decrypted data.") from error
        while len(buffer) >= 20:
            magic, version, opcode, flags, request_id, length, checksum = struct.unpack(
                "!4sBBHIII", buffer[:20]
            )
            if magic != MAGIC or version != 1 or length > MAX_PAYLOAD:
                stream["invalid"] = True
                stream["invalid_info"] = {
                    "frame": int(frame), "direction": direction,
                    "bytes": len(buffer), "has_magic": magic == MAGIC,
                    "next_magic_offset": buffer.find(MAGIC, 1),
                    "parsed_before": len(stream["packets"]),
                    "messages": [[p["direction"], p["opcode"], p["request_id"],
                                  p["length"], p["crc_valid"]] for p in stream["packets"][:8]],
                }
                buffer.clear()
                break
            if len(buffer) < 20 + length:
                break
            header = bytes(buffer[:20])
            payload = bytes(buffer[20:20 + length])
            del buffer[:20 + length]
            computed = zlib.crc32(header[:16] + payload) & 0xFFFFFFFF
            packet = {
                "frame": int(frame), "time": timestamp, "direction": direction,
                "source": source, "destination": destination, "opcode": opcode,
                "flags": flags, "request_id": request_id, "length": length,
                "header_hex": header.hex(), "crc": f"{checksum:08x}",
                "calculated_crc": f"{computed:08x}", "crc_valid": checksum == computed,
            }
            if opcode == 1:
                packet["payload"] = "Authentication content redacted"
                if direction == "client" and (flags & 1) == 0 and request_id == 1 and length == 40 and checksum == computed:
                    packet["robot_id"] = struct.unpack("!I", payload[:4])[0]
                if direction == "server" and flags & 1 and request_id == 2 and length >= 4 and checksum == computed:
                    packet["status"] = struct.unpack("!I", payload[:4])[0]
            else:
                packet["payload"] = payload[:128].hex()
                packet["payload_truncated"] = len(payload) > 128
                if direction == "server" and len(payload) >= 4 and checksum == computed:
                    packet["status"] = struct.unpack("!I", payload[:4])[0]
            stream["packets"].append(packet)
    rows = []
    matched_streams = 0
    for stream_id, stream in streams.items():
        if stream["invalid"]:
            continue
        identities = [p["robot_id"] for p in stream["packets"] if "robot_id" in p]
        accepted = any(p["opcode"] == 1 and p["direction"] == "server" and
                       p["request_id"] == 2 and p.get("status") == 0
                       for p in stream["packets"])
        if len(set(identities)) != 1 or not 1 <= identities[0] <= 500 or not accepted:
            continue
        matched_streams += 1
        for packet in stream["packets"]:
            packet["stream"] = int(stream_id)
            packet["robot_id"] = identities[0]
            rows.append(packet)
    rows.sort(key=lambda packet: packet["frame"])
    auth = [p for p in rows if p["opcode"] == 1][:8]
    operations = [p for p in rows if p["opcode"] != 1][:40]
    diagnostics = {
        "streams_seen": len(streams),
        "invalid_streams": sum(bool(stream["invalid"]) for stream in streams.values()),
        "messages_seen": sum(len(stream["packets"]) for stream in streams.values()),
        "auth_requests": sum(sum("robot_id" in packet for packet in stream["packets"])
                             for stream in streams.values()),
        "auth_accepts": sum(sum(packet["opcode"] == 1 and packet["direction"] == "server" and
                                packet["request_id"] == 2 and packet.get("status") == 0
                                for packet in stream["packets"]) for stream in streams.values()),
        "invalid_examples": [stream["invalid_info"] for stream in streams.values()
                             if stream["invalid"]][:3],
        "message_examples": [[[p["direction"], p["opcode"], p["request_id"],
                               p["length"], p["crc_valid"]] for p in stream["packets"][:6]]
                             for stream in list(streams.values())[:3]],
    }
    return {"streams": matched_streams, "packet_count": len(rows), "diagnostics": diagnostics,
            "packets": sorted(auth + operations, key=lambda packet: packet["frame"])}


def follow_rows(text, connections):
    current = None
    server_node = None
    for line in text.splitlines():
        match = re.fullmatch(r"Filter: tcp\.stream eq (\d+)", line)
        if match:
            current = connections.get(match.group(1))
            server_node = None
            continue
        match = re.fullmatch(r"Node ([01]): (.+)", line)
        if match and match.group(2).rsplit(":", 1)[-1] == "17077":
            server_node = int(match.group(1))
            continue
        match = re.fullmatch(r"(\t?)([0-9a-fA-F]+)", line)
        if not match or current is None:
            continue
        if server_node is None:
            raise RuntimeError("Unable to determine the server direction in the tshark-decrypted stream.")
        frame, timestamp, stream_id, client4, server4, client6, server6, client_port = current
        if int(bool(match.group(1))) == server_node:
            source4, destination4, source6, destination6, source_port = (
                server4, client4, server6, client6, "17077"
            )
        else:
            source4, destination4, source6, destination6, source_port = (
                client4, server4, client6, server6, client_port
            )
        yield "\t".join((frame, timestamp, stream_id, source4, destination4,
                         source6, destination6, source_port, match.group(2)))


def cleanup(directory, entries):
    fd = os.open(directory, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
    try:
        for name, device, inode in entries:
            if name != KEY_NAME and not re.fullmatch(r"capture-[0-9a-f]{24}\.pcap", name):
                raise RuntimeError("Invalid temporary file name.")
            try:
                metadata = os.stat(name, dir_fd=fd, follow_symlinks=False)
                if stat.S_ISREG(metadata.st_mode) and (metadata.st_dev, metadata.st_ino) == (device, inode):
                    os.unlink(name, dir_fd=fd)
            except FileNotFoundError:
                continue
    finally:
        os.close(fd)


def capture():
    if os.geteuid() != 0:
        raise RuntimeError("This purpose-built capture tool requires administrator privileges.")
    sudo_uid = os.environ.get("SUDO_UID")
    if sudo_uid:
        if not sudo_uid.isdecimal() or int(sudo_uid) == 0:
            raise RuntimeError("Invalid sudo user.")
        directory = f"/run/user/{int(sudo_uid)}/lease-demo"
    else:
        directory = "/run/lease-debug"
    directory_fd = os.open(directory, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
    metadata = os.fstat(directory_fd)
    uid, gid = metadata.st_uid, metadata.st_gid
    if uid == 0 or (sudo_uid and uid != int(sudo_uid)) or metadata.st_mode & 0o077:
        raise RuntimeError("The demo temporary directory must be owned by the server user and have mode 0700.")
    filesystem = subprocess.run(
        ["/usr/bin/stat", "-f", "-c", "%T", f"/proc/self/fd/{directory_fd}"],
        capture_output=True, text=True, timeout=5, pass_fds=(directory_fd,),
        env={"PATH": "/usr/bin:/bin", "LC_ALL": "C"},
    )
    if filesystem.returncode or filesystem.stdout.strip() not in ("tmpfs", "ramfs"):
        os.close(directory_fd)
        raise RuntimeError("The demo temporary directory must be on tmpfs or ramfs.")
    capture_name = "capture-" + os.urandom(12).hex() + ".pcap"
    entries = []
    tcpdump = None
    try:
        for name in (KEY_NAME, capture_name):
            fd = os.open(name, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW,
                         0o600, dir_fd=directory_fd)
            try:
                os.fchown(fd, uid, gid)
                file_stat = os.fstat(fd)
                entries.append((name, file_stat.st_dev, file_stat.st_ino))
                if name == capture_name:
                    capture_fd = fd
                    fd = -1
            finally:
                if fd >= 0:
                    os.close(fd)
        def drop_privileges():
            os.setgroups([])
            os.setgid(gid)
            os.setuid(uid)

        subprocess.Popen(
            [sys.executable, "-I", __file__, "--cleanup", directory, json.dumps(entries)],
            stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            start_new_session=True, preexec_fn=drop_privileges,
        )
        tcpdump = subprocess.Popen(
            ["/usr/bin/timeout", "--signal=INT", str(CAPTURE_SECONDS),
             "/usr/bin/tcpdump", "-i", "lo", "-p", "-nn", "-s", "0", "-U",
             "-c", "10000", "-w", "-", "tcp port 17077"],
            stdin=subprocess.DEVNULL, stdout=capture_fd, stderr=subprocess.PIPE,
            env={"PATH": "/usr/bin:/bin", "LC_ALL": "C"},
        )
        os.close(capture_fd)
        while True:
            line = tcpdump.stderr.readline()
            if not line:
                raise RuntimeError("tcpdump failed to start capturing.")
            if b"listening on" in line:
                break
        print("READY", flush=True)
        stderr = tcpdump.communicate(timeout=CAPTURE_SECONDS + 5)[1]
        if tcpdump.returncode not in (0, 124):
            raise RuntimeError(f"tcpdump failed (exit code {tcpdump.returncode}): {stderr.decode(errors='replace')[-1000:]}")
        drop_privileges()
        file_path = f"/proc/self/fd/{directory_fd}/{capture_name}"
        key_path = f"/proc/self/fd/{directory_fd}/{KEY_NAME}"
        key_stat = os.stat(KEY_NAME, dir_fd=directory_fd, follow_symlinks=False)
        if key_stat.st_size == 0:
            raise RuntimeError("No TLS session keys were captured for a new connection; verify that server demo mode is enabled and reconnect the fleet.")
        metadata_command = [
            "/usr/bin/tshark", "-r", file_path, "-Y",
            "tcp.flags.syn == 1 && tcp.flags.ack == 0 && tcp.dstport == 17077",
            "-T", "fields", "-E", "separator=/t", "-E", "occurrence=f",
            "-e", "frame.number", "-e", "frame.time_epoch", "-e", "tcp.stream",
            "-e", "ip.src", "-e", "ip.dst", "-e", "ipv6.src", "-e", "ipv6.dst",
            "-e", "tcp.srcport",
        ]
        metadata_result = subprocess.run(metadata_command, capture_output=True, text=True, timeout=30,
                                         pass_fds=(directory_fd,),
                                         env={"PATH": "/usr/bin:/bin", "LC_ALL": "C"})
        if metadata_result.returncode:
            raise RuntimeError(f"tshark could not read the TCP handshake: {metadata_result.stderr[-1000:]}")
        connections = {}
        for line in metadata_result.stdout.splitlines():
            fields = line.split("\t")
            if len(fields) != 8 or not fields[2].isdecimal():
                raise RuntimeError("tshark returned invalid TCP handshake fields.")
            connections.setdefault(fields[2], fields)
        connections = dict(list(connections.items())[:150])
        if not connections:
            raise RuntimeError("No complete new TCP connection was captured; verify when the fleet reconnects.")
        command = [
            "/usr/bin/tshark", "-r", file_path, "-o", f"tls.keylog_file:{key_path}",
            "-o", "tls.desegment_ssl_application_data:FALSE",
            "-d", "tcp.port==17077,tls", "-q",
        ]
        for stream in connections:
            command.extend(("-z", f"follow,tls,raw,{stream}"))
        result = subprocess.run(command, capture_output=True, text=True, timeout=45,
                                pass_fds=(directory_fd,),
                                env={"PATH": "/usr/bin:/bin", "LC_ALL": "C"})
        if result.returncode:
            raise RuntimeError(f"tshark decryption failed (exit code {result.returncode}): {result.stderr[-1000:]}")
        evidence = decode_packets(follow_rows(result.stdout, connections))
        if not evidence["streams"]:
            raise RuntimeError("No fleet connection was decrypted and confirmed in this capture; "
                               f"parse diagnostics={evidence['diagnostics']}; "
                               f"tcpdump={stderr.decode(errors='replace')[-500:]}")
        evidence["capture_stats"] = stderr.decode(errors="replace")[-500:]
        return evidence
    finally:
        if tcpdump is not None and tcpdump.poll() is None:
            tcpdump.send_signal(signal.SIGINT)
            try:
                tcpdump.wait(timeout=3)
            except subprocess.TimeoutExpired:
                tcpdump.kill()
                tcpdump.wait()
        try:
            cleanup(directory, entries)
        finally:
            os.close(directory_fd)


def main():
    if len(sys.argv) == 4 and sys.argv[1] == "--cleanup":
        if os.geteuid() == 0:
            raise RuntimeError("The cleanup process must not run as root.")
        time.sleep(CAPTURE_SECONDS + 120)
        cleanup(sys.argv[2], json.loads(sys.argv[3]))
        return
    if len(sys.argv) != 1:
        raise RuntimeError("This tool does not accept arguments.")
    print(json.dumps({"ok": True, **capture()}, ensure_ascii=False))


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, subprocess.SubprocessError, ValueError) as error:
        print(json.dumps({"ok": False, "error": f"{type(error).__name__}: {error}"},
                         ensure_ascii=False), flush=True)
        sys.exit(1)
