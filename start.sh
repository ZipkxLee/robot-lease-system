#!/usr/bin/env bash
set -Eeuo pipefail

ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)"
NATIVE_DIR="${HOME}/.local/share/robot-lease"
DOCKER_DIR="${LEASE_DOCKER_DIR:-${HOME}/.local/share/robot-lease-docker}"
ADMIN="${ROOT}/part1_server_common/tools/credential_admin.py"
SERVER_PORT=17077
WEB_PORT=3000
PROJECT=robot-lease-launcher
SERVER_PID=""
FLEET_PID=""
WEB_PID=""
DOCKER_STARTED=0

fail() { printf 'Error: %s\n' "$*" >&2; exit 1; }

confirm() {
  local answer
  read -r -p "$1 [y/N] " answer || return 1
  [[ "$answer" == "y" || "$answer" == "Y" ]]
}

require_command() {
  command -v "$1" >/dev/null 2>&1 || fail "Cannot find $1. Install the required tools as described in README."
}

prepare_native_credentials() {
  if [[ ! -e "$NATIVE_DIR" ]]; then
    printf 'Create new local demo credentials in %s (existing files will not be overwritten).\n' "$NATIVE_DIR"
    confirm 'Create them?' || fail 'Credentials were not created; startup cancelled.'
    mkdir -p -- "$(dirname -- "$NATIVE_DIR")"
    mkdir -m 700 -- "$NATIVE_DIR"
    umask 077
    python3 "$ADMIN" generate --output "$NATIVE_DIR/server.txt" --ids 1-512,601-700
    python3 "$ADMIN" export --file "$NATIVE_DIR/server.txt" --output "$NATIVE_DIR/rviz.txt" --ids 1,101-200,4294967293-4294967294
    python3 "$ADMIN" export --file "$NATIVE_DIR/server.txt" --output "$NATIVE_DIR/bench.txt" --ids 1-100
    openssl req -x509 -newkey rsa:3072 -sha256 -nodes -days 365 \
      -keyout "$NATIVE_DIR/server.key" -out "$NATIVE_DIR/server.crt" \
      -subj '/CN=localhost' -addext 'subjectAltName=DNS:localhost,IP:127.0.0.1'
    chmod 600 "$NATIVE_DIR/server.key"
    cp -- "$NATIVE_DIR/server.crt" "$NATIVE_DIR/ca.crt"
  fi
}

prepare_demo_credentials() {
  local master="$1" directory="$2"
  if [[ ! -e "$directory" ]]; then
    printf 'Export demo-only identities from the selected server master credentials to %s.\n' "$directory"
    confirm 'Create them?' || fail 'Demo credentials were not created; startup cancelled.'
    mkdir -p -- "$(dirname -- "$directory")"
    mkdir -m 700 -- "$directory"
    python3 "$ADMIN" export --file "$master" --output "$directory/demo-test.txt" --ids 601-700
    python3 "$ADMIN" export --file "$master" --output "$directory/demo-control.txt" --ids 512
  fi
}

require_files() {
  local file
  for file in "$@"; do
    [[ -f "$file" && -r "$file" ]] || fail "Missing or unreadable file: $file. Existing settings will not be overwritten; check the documentation."
  done
}

validate_credentials() {
  python3 - "$ADMIN" "$1" "$2" "$3" "$4" <<'PY'
import importlib.util
import sys
import time

spec = importlib.util.spec_from_file_location("credential_admin", sys.argv[1])
admin = importlib.util.module_from_spec(spec)
spec.loader.exec_module(admin)
master, fleet, tests, control = [admin.read_file(p) for p in sys.argv[2:]]
now = time.time()
def active(entries, robot_id, permission):
    rows = [r for r in entries if r[0] == robot_id and r[2] == permission
            and (r[3] == 0 or r[3] >= now)]
    if not rows:
        raise ValueError(f"missing active ID {robot_id} with permission {permission}")
    return max(rows, key=lambda row: row[1])
def check(entries, ids, permission):
    for robot_id in ids:
        client = active(entries, robot_id, permission)
        matches = [r for r in master if r[0] == robot_id and r[1] == client[1]
                   and r[2] == permission and (r[3] == 0 or r[3] >= now)]
        if not matches or client[4] != matches[0][4]:
            raise ValueError(f"credential mismatch for ID {robot_id}")
check(fleet, range(101, 201), 1)
check(fleet, (4294967293, 4294967294), 2)
check(tests, range(601, 701), 1)
check(control, (512,), 1)
if any(r[0] not in range(601, 701) or r[2] != 1 for r in tests):
    raise ValueError("demo test credentials must contain only IDs 601-700")
if any(r[0] != 512 or r[2] != 1 for r in control):
    raise ValueError("demo control credentials must contain only ID 512")
PY
}

validate_tls() {
  local cert="$1" key="$2" ca="$3"
  openssl x509 -in "$cert" -noout -checkend 0 >/dev/null || fail "The server TLS certificate is invalid or expired."
  openssl verify -CAfile "$ca" -verify_hostname localhost "$cert" >/dev/null || fail "The TLS CA cannot verify the server certificate."
  openssl verify -CAfile "$ca" -verify_ip 127.0.0.1 "$cert" >/dev/null || fail "The server certificate does not cover 127.0.0.1."
  local cert_pub key_pub
  cert_pub="$(openssl x509 -in "$cert" -pubkey -noout)"
  key_pub="$(openssl pkey -in "$key" -pubout)"
  [[ "$cert_pub" == "$key_pub" ]] || fail "The TLS certificate and private key do not match."
}

prepare_docker_credentials() {
  if [[ ! -e "$DOCKER_DIR" ]]; then
    printf 'Copy existing local credentials to the new Docker-specific directory: %s\n' "$DOCKER_DIR"
    confirm 'Create it?' || fail 'Docker credentials were not created; startup cancelled.'
    mkdir -p -- "$(dirname -- "$DOCKER_DIR")"
    mkdir -m 700 -- "$DOCKER_DIR"
    install -d -m 700 "$DOCKER_DIR/secrets/server" "$DOCKER_DIR/secrets/fleet" \
      "$DOCKER_DIR/secrets/bench" "$DOCKER_DIR/tls/server" "$DOCKER_DIR/tls/ca" "$DOCKER_DIR/data"
    install -m 600 "$NATIVE_DIR/server.txt" "$DOCKER_DIR/secrets/server/credentials.txt"
    install -m 600 "$NATIVE_DIR/rviz.txt" "$DOCKER_DIR/secrets/fleet/credentials.txt"
    install -m 600 "$NATIVE_DIR/bench.txt" "$DOCKER_DIR/secrets/bench/credentials.txt"
    install -m 600 "$NATIVE_DIR/server.key" "$DOCKER_DIR/tls/server/server.key"
    install -m 600 "$NATIVE_DIR/server.crt" "$DOCKER_DIR/tls/server/server.crt"
    install -m 600 "$NATIVE_DIR/ca.crt" "$DOCKER_DIR/tls/ca/ca.crt"
  fi
}

port_available() {
  python3 - "$1" <<'PY'
import socket
import sys
with socket.socket() as sock:
    try:
        sock.bind(("127.0.0.1", int(sys.argv[1])))
    except OSError as error:
        print(f"127.0.0.1:{sys.argv[1]} is unavailable: {error}", file=sys.stderr)
        sys.exit(1)
PY
}

wait_for_port() {
  python3 - "$1" "$2" <<'PY'
import socket
import sys
import time
port, timeout = map(int, sys.argv[1:])
deadline = time.monotonic() + timeout
while time.monotonic() < deadline:
    try:
        with socket.create_connection(("127.0.0.1", port), timeout=1):
            sys.exit(0)
    except OSError:
        time.sleep(0.5)
sys.exit(f"Timed out waiting for 127.0.0.1:{port}")
PY
}

verify_website() {
  python3 - "$WEB_PORT" <<'PY'
import json
import sys
import urllib.request

url = f"http://127.0.0.1:{sys.argv[1]}"
with urllib.request.urlopen(url + "/", timeout=5) as response:
    if response.status != 200:
        raise RuntimeError(f"Website returned HTTP {response.status}")
request = urllib.request.Request(
    url + "/api/run/live", data=b"", method="POST",
    headers={"Origin": url, "Content-Type": "application/json"},
)
with urllib.request.urlopen(request, timeout=30) as response:
    result = json.load(response)
if not result.get("ok"):
    raise RuntimeError(result.get("error", "Live snapshot failed"))
for detail in result["details"][:3]:
    print(detail)
PY
}

prepare_docker_registry() {
  local directory="$1" config="${DOCKER_CONFIG:-$HOME/.docker}/config.json" helper
  [[ -f "$config" ]] || return 0
  helper="$(python3 - "$config" <<'PY'
import json
import sys
with open(sys.argv[1], encoding="utf-8") as stream:
    config = json.load(stream)
helpers = config.get("credHelpers", {})
print(helpers.get("docker.io") or helpers.get("https://index.docker.io/v1/") or
      config.get("credsStore") or "")
PY
)"
  if [[ "$helper" == *.exe ]] && ! "docker-credential-$helper" version >/dev/null 2>&1; then
    [[ "$(docker context show)" == default ]] || fail 'The Docker credential helper cannot run; repair WSL Docker integration and try again.'
    printf 'WSL cannot run the Docker credential helper. You can use anonymous configuration for this operation only to pull the public ROS image; Docker Hub may rate-limit requests.\n'
    confirm 'Use anonymous Docker configuration for this operation?' || fail 'Repair the Docker credential helper before starting.'
    mkdir -m 700 -- "$directory/docker-config"
    printf '{}\n' >"$directory/docker-config/config.json"
    export DOCKER_CONFIG="$directory/docker-config"
  fi
}

find_node() {
  local candidate version
  NODE="$(command -v node || true)"
  if [[ -z "$NODE" && -d "$HOME/.nvm/versions/node" ]]; then
    while IFS= read -r candidate; do
      [[ -x "$candidate" ]] && NODE="$candidate"
    done < <(find "$HOME/.nvm/versions/node" -mindepth 3 -maxdepth 3 -path '*/bin/node' -type f | sort -V)
  fi
  [[ -n "$NODE" ]] || fail 'Node.js 18 or later was not found. Install it first.'
  version="$("$NODE" -p 'Number(process.versions.node.split(".")[0])')"
  [[ "$version" =~ ^[0-9]+$ && "$version" -ge 18 ]] || fail 'Node.js 18 or later is required.'
}

cleanup() {
  trap - EXIT INT TERM
  if [[ -n "$WEB_PID" ]]; then kill "$WEB_PID" 2>/dev/null || true; wait "$WEB_PID" 2>/dev/null || true; fi
  if [[ -n "$FLEET_PID" ]]; then kill "$FLEET_PID" 2>/dev/null || true; wait "$FLEET_PID" 2>/dev/null || true; fi
  if [[ -n "$SERVER_PID" ]]; then kill "$SERVER_PID" 2>/dev/null || true; wait "$SERVER_PID" 2>/dev/null || true; fi
  if [[ "$DOCKER_STARTED" == 1 ]]; then
    printf '\nStopping this launcher’s Docker fleet and server...\n'
    docker compose -f "$ROOT/docker/docker-compose.yml" stop lease-rviz-fleet lease-server || \
      printf 'Failed to stop Docker services; inspect project %s.\n' "$PROJECT" >&2
  fi
}

main() {
  cd "$ROOT"
  printf '\nRobot Lease System Launcher\n1. Build and start natively (Ubuntu / WSL + ROS 2 Jazzy)\n2. Build and start with Docker\n'
  local mode gui keylog
  read -r -p 'Select 1 or 2: ' mode
  [[ "$mode" == 1 || "$mode" == 2 ]] || fail 'Invalid option.'
  require_command python3
  require_command openssl
  require_command make
  require_command cmake
  find_node
  port_available "$SERVER_PORT" || fail "Server port $SERVER_PORT is already in use; existing services will not be stopped or taken over."
  port_available "$WEB_PORT" || fail "Website port $WEB_PORT is already in use; existing services will not be stopped or taken over."
  printf 'Server: 127.0.0.1:%s; website: http://127.0.0.1:%s (no login; for trusted local users only).\n' "$SERVER_PORT" "$WEB_PORT"
  gui=False
  if confirm 'Start the RViz graphical interface?'; then
    [[ -n "${DISPLAY:-}" ]] || fail 'DISPLAY is unset. Enable WSLg / X11 first, or choose not to start RViz.'
    gui=True
  fi
  keylog=""
  if [[ "$mode" == 2 ]] && confirm 'Enable sensitive fleet TLS decryption demo mode? For trusted local demonstrations only'; then
    keylog=/run/lease-debug/tls.keys
    printf 'When enabled, the website decryption action temporarily restarts the fleet; leases may expire.\n'
  fi
  if [[ "$mode" == 1 ]]; then
    [[ -r /opt/ros/jazzy/setup.bash ]] || fail 'ROS 2 Jazzy was not found. Install it as described in README.'
    require_command colcon
  else
    require_command docker
    docker compose version >/dev/null || fail 'Docker Compose is unavailable.'
    docker info >/dev/null 2>&1 || fail 'The Docker daemon is unavailable.'
    export COMPOSE_PROJECT_NAME="$PROJECT"
    if [[ -n "$(docker compose -f "$ROOT/docker/docker-compose.yml" ps -q --status running)" ]]; then
      fail "Docker project $PROJECT is already running; existing services will not be taken over or stopped."
    fi
    export LEASE_UID="$(id -u)" LEASE_GID="$(id -g)" LEASE_DOCKER_DIR="$DOCKER_DIR"
    export LEASE_LAUNCH_RVIZ="$gui" LEASE_DEMO_KEYLOG="$keylog"
    if [[ -d /mnt/wslg/.X11-unix ]]; then
      export LEASE_X11_SOCKET_DIR=/mnt/wslg/.X11-unix
    else
      export LEASE_X11_SOCKET_DIR="${LEASE_X11_SOCKET_DIR:-/tmp/.X11-unix}"
    fi
    if [[ "$gui" == True && ! -d "$LEASE_X11_SOCKET_DIR" ]]; then
      fail "X11 socket directory not found: $LEASE_X11_SOCKET_DIR"
    fi
  fi
  local master fleet demo_dir
  if [[ "$mode" == 2 ]]; then
    if [[ ! -e "$DOCKER_DIR" ]]; then
      prepare_native_credentials
      require_files "$NATIVE_DIR/server.txt" "$NATIVE_DIR/rviz.txt" "$NATIVE_DIR/bench.txt" \
        "$NATIVE_DIR/server.key" "$NATIVE_DIR/server.crt" "$NATIVE_DIR/ca.crt"
      prepare_docker_credentials
    fi
    require_files "$DOCKER_DIR/secrets/server/credentials.txt" "$DOCKER_DIR/secrets/fleet/credentials.txt" \
      "$DOCKER_DIR/secrets/bench/credentials.txt" "$DOCKER_DIR/tls/server/server.key" \
      "$DOCKER_DIR/tls/server/server.crt" "$DOCKER_DIR/tls/ca/ca.crt"
    master="$DOCKER_DIR/secrets/server/credentials.txt"
    fleet="$DOCKER_DIR/secrets/fleet/credentials.txt"
    demo_dir="$HOME/.local/share/robot-lease-launcher/docker"
    validate_tls "$DOCKER_DIR/tls/server/server.crt" "$DOCKER_DIR/tls/server/server.key" "$DOCKER_DIR/tls/ca/ca.crt"
    export DEMO_CAPTURE_MODE=docker DEMO_OBSERVER_CREDENTIALS="$fleet"
    export LEASE_TLS_CA="$DOCKER_DIR/tls/ca/ca.crt"
  else
    prepare_native_credentials
    require_files "$NATIVE_DIR/server.txt" "$NATIVE_DIR/rviz.txt" "$NATIVE_DIR/bench.txt" \
      "$NATIVE_DIR/server.key" "$NATIVE_DIR/server.crt" "$NATIVE_DIR/ca.crt"
    master="$NATIVE_DIR/server.txt"
    fleet="$NATIVE_DIR/rviz.txt"
    demo_dir="$HOME/.local/share/robot-lease-launcher/native"
    validate_tls "$NATIVE_DIR/server.crt" "$NATIVE_DIR/server.key" "$NATIVE_DIR/ca.crt"
    export DEMO_CAPTURE_MODE=host DEMO_OBSERVER_CREDENTIALS="$fleet"
    export LEASE_TLS_CA="$NATIVE_DIR/ca.crt" LEASE_AUDIT_LOG="$NATIVE_DIR/audit.jsonl"
  fi
  prepare_demo_credentials "$master" "$demo_dir"
  require_files "$demo_dir/demo-test.txt" "$demo_dir/demo-control.txt"
  validate_credentials "$master" "$fleet" "$demo_dir/demo-test.txt" "$demo_dir/demo-control.txt" || \
    fail 'Server, fleet, and demo credentials do not match or are incomplete; existing credentials will not be modified.'
  export LEASE_SERVER_PORT="$SERVER_PORT" DEMO_PORT="$WEB_PORT"
  export DEMO_TEST_CREDENTIALS="$demo_dir/demo-test.txt" DEMO_CONTROL_ID=512
  export DEMO_CONTROL_CREDENTIALS="$demo_dir/demo-control.txt"
  umask 077
  local logdir
  logdir="$(mktemp -d "${TMPDIR:-/tmp}/robot-lease-launcher.XXXXXXXX")"
  if [[ "$mode" == 2 && ! -d "$LEASE_X11_SOCKET_DIR" ]]; then
    mkdir -m 700 -- "$logdir/x11"
    export LEASE_X11_SOCKET_DIR="$logdir/x11"
  fi
  printf 'Run logs: %s (may contain environment information; do not share publicly)\n' "$logdir"
  trap cleanup EXIT
  trap 'exit 130' INT
  trap 'exit 143' TERM
  if [[ "$mode" == 2 ]]; then
    prepare_docker_registry "$logdir"
    printf 'Building the local C client used by the website, then building Docker images and starting services...\n'
    make
    DOCKER_STARTED=1
    docker compose -f "$ROOT/docker/docker-compose.yml" up --build -d lease-server lease-rviz-fleet
  else
    printf 'Building native programs and ROS packages...\n'
    set +u
    source /opt/ros/jazzy/setup.bash
    set -u
    make ros
    env LEASE_CREDENTIALS_FILE="$NATIVE_DIR/server.txt" LEASE_TLS_CERT="$NATIVE_DIR/server.crt" \
      LEASE_TLS_KEY="$NATIVE_DIR/server.key" LEASE_AUDIT_LOG="$NATIVE_DIR/audit.jsonl" \
      "$ROOT/build/lease_server" "$SERVER_PORT" >"$logdir/server.log" 2>&1 &
    SERVER_PID=$!
    wait_for_port "$SERVER_PORT" 30 || fail "Server did not start; inspect $logdir/server.log."
    set +u
    source "$ROOT/ros2_ws/install/setup.bash"
    set -u
    env LEASE_CREDENTIALS_FILE="$NATIVE_DIR/rviz.txt" LEASE_TLS_CA="$NATIVE_DIR/ca.crt" \
      ros2 launch lease_rviz lease_rviz_fleet.launch.py robot_count:=100 server_port:="$SERVER_PORT" \
      launch_rviz:="$gui" >"$logdir/fleet.log" 2>&1 &
    FLEET_PID=$!
  fi
  wait_for_port "$SERVER_PORT" 30 || fail 'The server did not start listening before the timeout.'
  "$NODE" "$ROOT/demo/server.js" >"$logdir/website.log" 2>&1 &
  WEB_PID=$!
  wait_for_port "$WEB_PORT" 30 || fail "Website did not start; inspect $logdir/website.log."
  kill -0 "$WEB_PID" 2>/dev/null || fail "Website process exited; inspect $logdir/website.log."
  if [[ "$mode" == 1 ]]; then
    kill -0 "$SERVER_PID" 2>/dev/null && kill -0 "$FLEET_PID" 2>/dev/null || fail "A native process exited; inspect $logdir."
  else
    [[ "$(docker compose -f "$ROOT/docker/docker-compose.yml" ps --status running -q | wc -l)" -ge 2 ]] || \
      fail 'The Docker server or fleet is no longer running; inspect the Compose logs.'
  fi
  verify_website || fail "Website or live server snapshot verification failed; inspect $logdir."
  printf '\nWebsite listening at http://127.0.0.1:%s\n' "$WEB_PORT"
  printf 'Confirmed that the website can read a server snapshot; verify fleet connections and other features.\n'
  printf 'Keep this window open. Press Ctrl+C to stop services started by this launcher.\n'
  wait "$WEB_PID"
}

if [[ "${BASH_SOURCE[0]}" == "$0" ]]; then
  main "$@"
fi
