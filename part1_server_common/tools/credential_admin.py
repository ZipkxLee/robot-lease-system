#!/usr/bin/env python3
import argparse
import os
import secrets
import stat
import tempfile
import time
from pathlib import Path

ROBOT_OPS = 1
SYSINFO = 2
OBSERVER_IDS = (0xFFFFFFFD, 0xFFFFFFFE)


def parse_ids(value):
    ids = set()
    for item in value.split(","):
        if "-" in item:
            start_text, end_text = item.split("-", 1)
            start, end = int(start_text), int(end_text)
            if start > end:
                raise argparse.ArgumentTypeError("ID ranges must be ascending")
            ids.update(range(start, end + 1))
        else:
            ids.add(int(item))
    if not ids or any(robot_id < 1 or robot_id > 0xFFFFFFFF for robot_id in ids):
        raise argparse.ArgumentTypeError("IDs must be between 1 and 4294967295")
    return sorted(ids)


def read_file(path):
    file_path = Path(path)
    fd = os.open(file_path, os.O_RDONLY | os.O_NOFOLLOW)
    metadata = os.fstat(fd)
    if not stat.S_ISREG(metadata.st_mode) or metadata.st_uid != os.geteuid():
        os.close(fd)
        raise ValueError("credential file must be a regular file owned by this user")
    if metadata.st_mode & 0o077:
        os.close(fd)
        raise ValueError("credential file permissions must not allow group/other access")
    entries = []
    seen = set()
    with os.fdopen(fd, "r", encoding="ascii") as credential_file:
        for line_number, raw_line in enumerate(credential_file, 1):
            line = raw_line.strip()
            if not line or line.startswith("#"):
                continue
            fields = line.split()
            if len(fields) != 5:
                raise ValueError(f"line {line_number}: expected five fields")
            robot_id, key_id, permissions, valid_until = map(int, fields[:4])
            secret = fields[4]
            if (
                robot_id < 1
                or key_id < 1
                or permissions not in (ROBOT_OPS, SYSINFO, ROBOT_OPS | SYSINFO)
                or valid_until < 0
                or len(secret) != 64
            ):
                raise ValueError(f"line {line_number}: invalid credential fields")
            try:
                decoded_secret = bytes.fromhex(secret)
            except ValueError as error:
                raise ValueError(f"line {line_number}: secret must be 32-byte hex") from error
            if len(decoded_secret) != 32:
                raise ValueError(f"line {line_number}: secret must be 32-byte hex")
            identity = (robot_id, key_id)
            if identity in seen:
                raise ValueError(f"line {line_number}: duplicate robot/key ID")
            seen.add(identity)
            entries.append([robot_id, key_id, permissions, valid_until, secret.lower()])
    return entries


def write_file(path, entries, exclusive=False):
    destination = Path(path)
    destination.parent.mkdir(parents=True, exist_ok=True)
    fd, temporary_path = tempfile.mkstemp(prefix=".credentials-", dir=destination.parent)
    try:
        os.fchmod(fd, 0o600)
        with os.fdopen(fd, "w", encoding="ascii", newline="\n") as output:
            output.write("# robot_id key_id permissions valid_until_epoch secret_hex\n")
            for entry in sorted(entries, key=lambda row: (row[0], row[1])):
                output.write("{} {} {} {} {}\n".format(*entry))
            output.flush()
            os.fsync(output.fileno())
        if exclusive:
            os.link(temporary_path, destination)
            os.unlink(temporary_path)
        else:
            os.replace(temporary_path, destination)
    finally:
        if os.path.exists(temporary_path):
            os.unlink(temporary_path)


def generate(args):
    robot_ids = set(args.ids)
    robot_ids.update(OBSERVER_IDS)
    entries = [
        [robot_id, 1, SYSINFO if robot_id in OBSERVER_IDS else ROBOT_OPS, 0,
         secrets.token_hex(32)]
        for robot_id in sorted(robot_ids)
    ]
    write_file(args.output, entries, exclusive=True)
    print(f"Created {len(entries)} credentials in {args.output} (mode 0600).")
    print("Store a protected copy on the server and distribute only each robot's own credential.")


def export(args):
    source = Path(args.file).resolve()
    destination = Path(args.output).resolve()
    if source == destination:
        raise ValueError("input and output credential files must be different")
    requested_ids = set(args.ids)
    entries = read_file(args.file)
    selected = [entry for entry in entries if entry[0] in requested_ids]
    found_ids = {entry[0] for entry in selected}
    missing_ids = sorted(requested_ids - found_ids)
    if missing_ids:
        raise ValueError("no credential found for robot ID(s): " +
                         ", ".join(map(str, missing_ids)))
    write_file(args.output, selected)
    print(f"Exported {len(selected)} credential(s) to {args.output} (mode 0600).")


def add(args):
    entries = read_file(args.file)
    existing = {entry[0] for entry in entries}
    duplicates = sorted(set(args.ids) & existing)
    if duplicates:
        raise ValueError("credentials already exist for ID(s): " +
                         ", ".join(map(str, duplicates)))
    entries.extend(
        [robot_id, 1, ROBOT_OPS, 0, secrets.token_hex(32)]
        for robot_id in args.ids
    )
    write_file(args.file, entries)
    print(f"Added {len(args.ids)} robot credentials to {args.file} (mode 0600).")


def rotate(args):
    entries = read_file(args.file)
    rotation_ids = set(args.ids)
    current_time = int(time.time())
    grace_deadline = current_time + args.grace_seconds
    for robot_id in rotation_ids:
        owned = [entry for entry in entries if entry[0] == robot_id]
        if not owned:
            raise ValueError(f"no credential found for robot ID {robot_id}")
        next_key_id = max(entry[1] for entry in owned) + 1
        if next_key_id > 0xFFFFFFFF:
            raise ValueError(f"key ID space exhausted for robot ID {robot_id}")
        current = max(
            (entry for entry in owned if entry[3] == 0 or entry[3] >= current_time),
            key=lambda entry: entry[1],
            default=max(owned, key=lambda entry: entry[1]),
        )
        permissions = current[2]
        for entry in owned:
            if entry[3] == 0 or entry[3] > grace_deadline:
                entry[3] = grace_deadline
        entries.append([robot_id, next_key_id, permissions, 0, secrets.token_hex(32)])
    write_file(args.file, entries)
    print(
        f"Rotated {len(rotation_ids)} credential(s); old keys remain valid until "
        f"{grace_deadline}."
    )
    print("Signal the server with SIGHUP, then restart clients or reconnect them to use the new key.")


def main():
    parser = argparse.ArgumentParser(description="Provision and rotate LSv1 HMAC credentials.")
    commands = parser.add_subparsers(dest="command", required=True)
    generate_parser = commands.add_parser("generate")
    generate_parser.add_argument("--output", required=True)
    generate_parser.add_argument("--ids", type=parse_ids, default=parse_ids("1-512"))
    generate_parser.set_defaults(run=generate)
    export_parser = commands.add_parser(
        "export", help="Export selected IDs without changing their key material."
    )
    export_parser.add_argument("--file", required=True)
    export_parser.add_argument("--output", required=True)
    export_parser.add_argument("--ids", type=parse_ids, required=True)
    export_parser.set_defaults(run=export)
    add_parser = commands.add_parser("add", help="Add new robot IDs without replacing existing keys.")
    add_parser.add_argument("--file", required=True)
    add_parser.add_argument("--ids", type=parse_ids, required=True)
    add_parser.set_defaults(run=add)
    rotate_parser = commands.add_parser("rotate")
    rotate_parser.add_argument("--file", required=True)
    rotate_parser.add_argument("--ids", type=parse_ids, required=True)
    rotate_parser.add_argument("--grace-seconds", type=int, default=3600)
    rotate_parser.set_defaults(run=rotate)
    args = parser.parse_args()
    if getattr(args, "grace_seconds", 1) < 1:
        parser.error("--grace-seconds must be positive")
    args.run(args)


if __name__ == "__main__":
    main()
