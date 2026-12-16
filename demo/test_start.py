import os
import socket
import stat
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
START = ROOT / "start.sh"
ADMIN = ROOT / "part1_server_common" / "tools" / "credential_admin.py"


class LauncherTests(unittest.TestCase):
    def setUp(self):
        self.home = tempfile.TemporaryDirectory()
        self.addCleanup(self.home.cleanup)
        self.env = {**os.environ, "HOME": self.home.name}
        self.native = Path(self.home.name) / ".local" / "share" / "robot-lease"
        self.demo = Path(self.home.name) / ".local" / "share" / "robot-lease-launcher" / "native"

    def run_shell(self, command, *args, input_text=""):
        return subprocess.run(
            ["bash", "-c", 'source "$1"; shift; ' + command, "launcher-test", str(START), *map(str, args)],
            env=self.env,
            input=input_text,
            capture_output=True,
            text=True,
            timeout=60,
            check=False,
        )

    def test_new_credentials_are_valid_and_not_overwritten(self):
        created = self.run_shell("prepare_native_credentials", input_text="y\n")
        self.assertEqual(created.returncode, 0, created.stderr)
        exported = self.run_shell('prepare_demo_credentials "$1" "$2"',
                                  self.native / "server.txt", self.demo, input_text="y\n")
        self.assertEqual(exported.returncode, 0, exported.stderr)
        names = ("server.txt", "rviz.txt", "bench.txt", "server.key")
        for name in names:
            path = self.native / name
            self.assertTrue(path.is_file())
            self.assertEqual(stat.S_IMODE(path.stat().st_mode) & 0o077, 0)
        for name in ("demo-test.txt", "demo-control.txt"):
            self.assertEqual(stat.S_IMODE((self.demo / name).stat().st_mode) & 0o077, 0)
        master = (self.native / "server.txt").read_bytes()
        existing = self.run_shell("prepare_native_credentials")
        self.assertEqual(existing.returncode, 0, existing.stderr)
        self.assertEqual((self.native / "server.txt").read_bytes(), master)
        demo_before = (self.demo / "demo-control.txt").read_bytes()
        existing_demo = self.run_shell('prepare_demo_credentials "$1" "$2"',
                                       self.native / "server.txt", self.demo)
        self.assertEqual(existing_demo.returncode, 0, existing_demo.stderr)
        self.assertEqual((self.demo / "demo-control.txt").read_bytes(), demo_before)
        checked = self.run_shell(
            'validate_credentials "$@"',
            self.native / "server.txt",
            self.native / "rviz.txt",
            self.demo / "demo-test.txt",
            self.demo / "demo-control.txt",
        )
        self.assertEqual(checked.returncode, 0, checked.stderr)
        tls = self.run_shell(
            'validate_tls "$@"',
            self.native / "server.crt",
            self.native / "server.key",
            self.native / "ca.crt",
        )
        self.assertEqual(tls.returncode, 0, tls.stderr)

        other = Path(self.home.name) / "other.txt"
        bad_control = Path(self.home.name) / "bad-control.txt"
        subprocess.run(["python3", str(ADMIN), "generate", "--output", str(other), "--ids", "512"],
                       check=True, capture_output=True)
        subprocess.run(["python3", str(ADMIN), "export", "--file", str(other), "--output",
                        str(bad_control), "--ids", "512"], check=True, capture_output=True)
        mismatch = self.run_shell(
            'validate_credentials "$@"',
            self.native / "server.txt",
            self.native / "rviz.txt",
            self.demo / "demo-test.txt",
            bad_control,
        )
        self.assertNotEqual(mismatch.returncode, 0)
        self.assertIn("credential mismatch for ID 512", mismatch.stderr)

    def test_partial_existing_directory_is_not_overwritten(self):
        self.native.mkdir(parents=True)
        master = self.native / "server.txt"
        master.write_text("existing", encoding="ascii")
        result = self.run_shell('prepare_native_credentials; require_files "$NATIVE_DIR/rviz.txt"')
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(master.read_text(encoding="ascii"), "existing")
        self.assertFalse((self.native / "rviz.txt").exists())

    def test_partial_docker_directory_is_not_overwritten(self):
        docker_dir = Path(self.home.name) / ".local" / "share" / "robot-lease-docker"
        docker_dir.mkdir(parents=True)
        marker = docker_dir / "existing"
        marker.write_text("untouched", encoding="ascii")
        result = self.run_shell(
            'prepare_docker_credentials; require_files "$DOCKER_DIR/secrets/server/credentials.txt"'
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(marker.read_text(encoding="ascii"), "untouched")
        self.assertFalse((docker_dir / "secrets").exists())

    def test_invalid_mode_exits_before_starting_services(self):
        result = subprocess.run(
            ["bash", str(START)], env=self.env, input="3\n", capture_output=True,
            text=True, timeout=10, check=False,
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("Invalid option", result.stderr)
        self.assertFalse(self.native.exists())

    def test_occupied_port_is_rejected(self):
        with socket.socket() as sock:
            sock.bind(("127.0.0.1", 0))
            sock.listen()
            port = sock.getsockname()[1]
            result = self.run_shell('port_available "$1"', port)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("unavailable", result.stderr)

    def test_anonymous_docker_config_requires_consent_and_preserves_original(self):
        config = Path(self.home.name) / "docker-config"
        config.mkdir()
        original = config / "config.json"
        original.write_text('{"credsStore":"desktop.exe"}', encoding="utf-8")
        fake_bin = Path(self.home.name) / "bin"
        fake_bin.mkdir()
        for name, body in (("docker", "echo default"), ("docker-credential-desktop.exe", "exit 1")):
            path = fake_bin / name
            path.write_text("#!/bin/sh\n" + body + "\n", encoding="ascii")
            path.chmod(0o755)
        self.env["DOCKER_CONFIG"] = str(config)
        self.env["PATH"] = str(fake_bin) + os.pathsep + os.environ["PATH"]
        logdir = Path(self.home.name) / "logs"
        logdir.mkdir()
        rejected = self.run_shell('prepare_docker_registry "$1"', logdir, input_text="n\n")
        self.assertNotEqual(rejected.returncode, 0)
        self.assertFalse((logdir / "docker-config").exists())
        approved = self.run_shell('prepare_docker_registry "$1"; printf "%s" "$DOCKER_CONFIG"',
                                  logdir, input_text="y\n")
        self.assertEqual(approved.returncode, 0, approved.stderr)
        self.assertIn(str(logdir / "docker-config"), approved.stdout)
        self.assertEqual((logdir / "docker-config" / "config.json").read_text(), "{}\n")
        self.assertEqual(original.read_text(), '{"credsStore":"desktop.exe"}')


if __name__ == "__main__":
    unittest.main()
