# Multi-Robot Charging Station and Critical Corridor Lease Scheduling

[繁體中文](./doc_tw/README.md)

This project implements a network lease server, stress client and shared library in C, and uses ROS 2 Jazzy / RViz2 to display a fleet of 100 virtual robots that move, avoid obstacles and charge automatically. <br> The demo needs no external simulator: ROS nodes display robots, the map and resources as markers. <br> Client/server communication uses the LSv1 binary TCP protocol, not HTTP or WebSocket.

For the design architecture, code explanations and final-demo screenshot placeholders, see the [final project report](./doc_en/report.en.md).

<div style="page-break-before: always;"></div>

## Getting Started

On Windows, double-click [start.cmd](./start.cmd); on Ubuntu/WSL, run `bash start.sh`. The interactive launcher builds and starts the server, fleet and local demo website in native or Docker mode. Keep its window open; Ctrl+C stops the services it started.

The launcher requires Python 3, OpenSSL, Node.js 18+, make, CMake and C build dependencies; native mode also needs ROS 2 Jazzy and colcon, while Docker mode needs Docker Engine/Compose. Docker mode also builds the local C client used by the demo website. Ports 17077 and 3000 must be free. RViz and Docker TLS-decryption mode are optional prompts; the website has no login and is intended only for trusted local users. Fresh demo credentials can be created with confirmation; existing or incomplete credentials are never overwritten. The launcher checks the website and an authenticated server snapshot, not every fleet connection or test.

If WSL cannot run Docker Desktop's credential helper, the launcher can, with confirmation, use a temporary anonymous Docker configuration to pull the public ROS image. It does not change existing Docker login settings; Docker Hub rate limits may apply.

Choose an execution method:

- **Native build:** Ubuntu 24.04 + ROS 2 Jazzy; Windows users can use WSL2 Ubuntu 24.04 and WSLg to display RViz. <br> Follow “Build and Run” below.
- **Docker:** ROS 2 is not required on the host. <br> Docker Engine/Compose and X11 or WSLg for RViz are required. <br> See the [Docker deployment guide](./doc_en/docker-deployment-guide.en.md) for initial installation and operation.

In an Ubuntu or WSL Bash terminal:

```bash
cd "$HOME"
git clone "https://github.com/ZipkxLee/robot-lease-system.git" robot-lease-system
cd "$HOME/robot-lease-system"
```

Alternatively, download and extract the ZIP from GitHub using **Code → Download ZIP**. <br> Commands below assume `~/robot-lease-system`; if the project is elsewhere, change each `cd` to your project root (the directory containing `Makefile`). <br> Run all commands in Linux/WSL Bash and copy only code blocks, not terminal prompts or output.

<div style="page-break-before: always;"></div>

## Features and Architecture

- **Zoned fleet:** By default 100 virtual robots are divided into 10 zones, 10 robots each. <br> They simulate deliveries beside tables and use the two chargers in their zone.
- **Resource leases:** Each of 20 charging stations serves one robot; each of 15 critical corridors issues at most five leases. <br> Low-battery robots wait near a charger and release leases when finished.
- **Navigation and display:** A 60 × 20 meter map has 56 table-and-chair sets. <br> The simulator uses grid A*, collision checks and yielding. <br> RViz displays robots, batteries and resource states, and provides power and lease controls.
- **Network service:** A multi-process server uses shared memory and inter-process mutexes to manage state; a separate pthread client performs load tests.
- **Security and reliability:** TLS 1.3, HMAC authentication, CRC, heartbeats, timeouts, reconnection and lease TTL.

This is a software simulation without real orders, physical robots or physics simulation. <br> Obstacle avoidance and yielding cannot guarantee that all congestion is resolved. <br> Zone restrictions are implemented by the fleet simulator, not enforced as authorization rules for all clients by the server.

<div style="page-break-before: always;"></div>

## Project Layout

| Directory | Contents |
|---|---|
| [part1_server_common](./part1_server_common/) | Shared library, custom protocol, multi-process server and tests |
| [part2_stress_client](./part2_stress_client/) | pthread stress client |
| [part3_ros2_visualization](./part3_ros2_visualization/) | Fleet simulator, visualizer, RViz panel and configuration |
| [docker](./docker/) | Dockerfile and Compose configuration |
| [demo](./demo/) | Local browser demo and verification platform |
| [Traditional Chinese documentation](./doc_tw/README.md) | Traditional Chinese Markdown documents and supplementary PDFs |
| [doc_en](./doc_en/) | English documentation |

<div style="page-break-before: always;"></div>

## Custom Protocol LSv1

All integers use big-endian. <br> Floating-point values use IEEE-754 binary32 bit sequences in big-endian order. <br> TCP is a byte stream, so send/receive functions accumulate the fixed header and payload; maximum payload is 32 KiB.

| Offset | Length | Field |
|---:|---:|---|
| 0 | 4 | Magic `0x4c534531` (`LSE1`) |
| 4 | 1 | Version (`1`) |
| 5 | 1 | OpCode |
| 6 | 2 | Flags (bit 0 = response) |
| 8 | 4 | Request ID |
| 12 | 4 | Payload length |
| 16 | 4 | CRC-32/ISO-HDLC |

CRC covers the first 16 header bytes and the complete payload, excluding the checksum field. <br> Bodies are defined below. <br> Every response begins with `u32 Status`; remaining fields are listed in the table.

| OpCode | Request payload | Response payload (after Status) |
|---|---|---|
| `AUTH=1` (step 1) | `u32 robot_id, u32 key_id, 32-byte client_nonce` | `32-byte server_nonce` |
| `AUTH=1` (step 2) | `u32 robot_id, u32 key_id, 32-byte client_proof` | `32-byte server_proof` |
| `REQUEST_LEASE=2` | `u8 resource_type, u8 index, u16 ttl_seconds` | `u64 lease_id, u64 expires_at_monotonic_ms` |
| `RENEW_LEASE=3` | `u64 lease_id, u16 ttl_seconds` | `u64 expires_at_monotonic_ms` |
| `RELEASE_LEASE=4` | `u64 lease_id` | None |
| `STATUS=5` | `u32 robot_id, u8 battery_pct, u8 power_state, 2 reserved bytes, f32 x, f32 y` | None |
| `HEARTBEAT=6` | Empty | None |
| `GET_SYSINFO=7` | Empty | `u32 robot_count, u32 resource_count, u64 total_requests`, 32 bytes per robot, 16 bytes per resource |

`power_state` is `0=online`, `1=manual_off`, `2=depleted`; both reserved bytes must be zero. <br> Robot-record `flags` are bit flags: `0x01=lease_active`, `0x02=connected`, `0x04=manual_off`, `0x08=depleted`. <br> Robot records remain 32 bytes; resource records remain 16 bytes: `u8 type, u8 index, u8 occupied, u8 reserved, u32 owner, u64 remaining_ms`. <br> For multi-holder corridors, `occupied` means at least one lease, while `owner` and `remaining_ms` represent only one holder. <br> Query robot records for all holders, individual lease IDs and expiry times. <br> Default socket send/receive and complete-packet I/O timeouts are 5000 ms; exact reads use one transfer deadline so slow byte-by-byte transfers cannot continually reset it.

`AUTH` uses mutual HMAC-SHA-256 challenge-response: client and server each verify that the other holds the robot key. <br> Their proofs use different domain labels, nonces come from OpenSSL's CSPRNG, and the server compares proofs in constant time. <br> All LSv1 TCP connections also require TLS 1.3; clients validate the server certificate and connection hostname/IP against the specified CA, providing transport encryption and integrity. <br> Neither TLS nor HMAC has a plaintext fallback. <br> Credential files contain one `robot_id key_id permissions valid_until_epoch secret_hex` record per line; keys are exactly 32 bytes, the executing identity must own the file, and group/other must have no access. <br> Permission bit `1` grants robot operations and `2` read-only snapshots. <br> Keys can be revoked or rotated using a new key ID; the server reloads them on `SIGHUP` and checks validity before each request. <br> `credential_admin.py` generates master credentials, exports client credentials limited to selected IDs, and rotates keys with a grace period. <br> The server writes secret-free JSONL security events to a restricted audit file.

HMAC supplies per-robot identity and authorization; TLS 1.3 supplies transport encryption. <br> Protect TLS private keys and use a trusted CA. <br> The server listens on loopback by default; restrict network access for cross-host deployments.

For credential rotation in Docker, see the [Docker deployment guide](./doc_en/docker-deployment-guide.en.md).

<div style="page-break-before: always;"></div>

## Build and Run (Ubuntu 24.04 + ROS 2 Jazzy)

This section requires Ubuntu 24.04 and a working graphical desktop; WSL users need WSL2 and working WSLg. <br> Official ROS 2 Jazzy deb packages target Ubuntu Noble 24.04. <br> Configure the ROS apt source according to the [official ROS Jazzy Ubuntu installation instructions](https://docs.ros.org/en/jazzy/Installation/Ubuntu-Install-Debs.html), then install build and RViz dependencies:

```bash
sudo apt update
sudo apt install -y build-essential cmake libssl-dev python3-colcon-common-extensions \
  openssl qtbase5-dev ros-jazzy-desktop ros-jazzy-rviz-common
cd "$HOME/robot-lease-system"
source /opt/ros/jazzy/setup.bash
make ros
ctest --test-dir build --output-on-failure
source ros2_ws/install/setup.bash
ctest --test-dir ros2_ws/build/lease_rviz -R 'fleet_map|fleet_traffic|charging_|service_zones' --output-on-failure
```

Fleet charging stations use indices `0..19` and corridors `0..14`, with five leases per corridor. <br> Demo-only station `20` has capacity 1 and corridor `15` capacity 5, for control ID `512` and test IDs `601..700`: 37 resources in total. <br> Test IDs cannot request fleet resources; do not assign them to the fleet. <br> When upgrading an older version, rebuild the server, client and ROS package, and have the service owner stop the old processes before starting the new version to avoid mixing versions.

<a id="credentials-setup"></a>
### Generate Credentials for the First Time

This section also applies to Docker; only Python 3 and OpenSSL are needed on the host, **not ROS 2**. <br> The server listens on `127.0.0.1` by default. <br> Keep credentials in the Linux home directory; WSL Windows-mounted paths may not support `0600` unless Linux permission metadata is enabled.

The following is for a fresh installation only. <br> It stops if the directory exists and does not overwrite existing credentials; retain and use existing files, or inspect and back them up first. <br> If it fails partway through, inspect the created directory before trying again.

```bash
(
set -e
cd "$HOME/robot-lease-system"
umask 077
mkdir -p "$HOME/.local/share"
mkdir -m 700 "$HOME/.local/share/robot-lease"
python3 part1_server_common/tools/credential_admin.py generate \
  --output "$HOME/.local/share/robot-lease/server.txt" --ids 1-512
python3 part1_server_common/tools/credential_admin.py export \
  --file "$HOME/.local/share/robot-lease/server.txt" \
  --output "$HOME/.local/share/robot-lease/rviz.txt" \
  --ids 1,101-200,4294967293-4294967294
python3 part1_server_common/tools/credential_admin.py export \
  --file "$HOME/.local/share/robot-lease/server.txt" \
  --output "$HOME/.local/share/robot-lease/bench.txt" --ids 1-100
openssl req -x509 -newkey rsa:3072 -sha256 -nodes -days 365 \
  -keyout "$HOME/.local/share/robot-lease/server.key" \
  -out "$HOME/.local/share/robot-lease/server.crt" \
  -subj '/CN=localhost' \
  -addext 'subjectAltName=DNS:localhost,IP:127.0.0.1'
chmod 600 "$HOME/.local/share/robot-lease/server.key"
cp "$HOME/.local/share/robot-lease/server.crt" "$HOME/.local/share/robot-lease/ca.crt"
)
```

`server.txt` is the server master credential file; `rviz.txt` and `bench.txt` are client credentials exported from it. <br> The self-signed TLS certificate is for local demonstration only and covers `localhost` and `127.0.0.1`. <br> For another hostname or IP, issue a certificate containing the actual name/IP; clients validate the Subject Alternative Name. <br> Do not disclose master credentials, client secrets or TLS private keys.

### Start the Service and RViz Fleet

The default port is `17077`; the server, fleet, control panel and stress client must use the same port. <br> First run `ss -ltnp 'sport = :17077'`; if it is in use, do not start another server. <br> Use the existing service after checking it and its credentials, or have its owner stop it before restarting. <br> In terminal one:

```bash
cd "$HOME/robot-lease-system"
export LEASE_CREDENTIALS_FILE="$HOME/.local/share/robot-lease/server.txt"
export LEASE_AUDIT_LOG="$HOME/.local/share/robot-lease/audit.jsonl"
export LEASE_TLS_CERT="$HOME/.local/share/robot-lease/server.crt"
export LEASE_TLS_KEY="$HOME/.local/share/robot-lease/server.key"
./build/lease_server 17077
```

If existing `rviz.txt` only includes IDs `101–150`, re-export the `101–200` range from the master file. <br> Export replaces the specified client file, so inspect or back it up first; there is no need to regenerate server credentials.

```bash
cd "$HOME/robot-lease-system"
python3 part1_server_common/tools/credential_admin.py export \
  --file "$HOME/.local/share/robot-lease/server.txt" \
  --output "$HOME/.local/share/robot-lease/rviz.txt" \
  --ids 1,101-200,4294967293-4294967294
```

In terminal two start the RViz-only fleet. <br> Launch starts the marker visualizer, 100 robot clients and RViz2; no separate visualizer, RViz or other simulator is needed.

```bash
cd "$HOME/robot-lease-system"
source /opt/ros/jazzy/setup.bash
source ros2_ws/install/setup.bash
export LEASE_CREDENTIALS_FILE="$HOME/.local/share/robot-lease/rviz.txt"
export LEASE_TLS_CA="$HOME/.local/share/robot-lease/ca.crt"
ros2 launch lease_rviz lease_rviz_fleet.launch.py robot_count:=100 server_port:=17077
```

RViz shows the fixed map, 10 service zones, obstacles, 20 fleet chargers, 15 fleet corridors, charging waiting areas and robot position/battery/power/lease state; a `DEMO ONLY` area also appears above the map. <br> The control panel defaults to port `17077`. <br> Fleet IDs default to `101–200`. <br> `robot_count` can be set to 1–400 and `first_robot_id` adjusted, provided all selected IDs are in 1–500 and exist in the fleet credentials. <br> If the visualizer or RViz is already running elsewhere, set `launch_visualizer:=False` or `launch_rviz:=False` to avoid duplicate nodes.

To stop, press `Ctrl+C` in terminal two first, then terminal one. <br> If `Address already in use` appears, inspect the port and existing service; do not terminate processes belonging to others.

### 100+ Client Load Test

The RViz fleet demonstrates 100 clients continuously moving and charging. <br> The separate C stress program verifies the multi-threaded concurrent load required by the final project. <br> With server and fleet running, in a third terminal:

```bash
cd "$HOME/robot-lease-system"
export LEASE_CREDENTIALS_FILE="$HOME/.local/share/robot-lease/bench.txt"
export LEASE_TLS_CA="$HOME/.local/share/robot-lease/ca.crt"
./build/lease_client --host 127.0.0.1 --port 17077 --threads 100 --iterations 10
```

The C client uses IDs `1–100`, avoiding fleet IDs `101–200`. <br> On success it displays `threads=100`, completed/failed cycle counts, and latency/throughput statistics.

The RViz “Network Lease Console” panel can query snapshots, operate leases and report battery/coordinates. <br> It uses `LEASE_CREDENTIALS_FILE` and `LEASE_TLS_CA`, or a protected credential path specified in the UI. <br> The panel updates snapshots every 2 seconds and the visualizer updates markers every 500 ms. <br> The default is TLS 1.3 over TCP/17077; restrict the firewall for cross-host use.

Two-level debugging: `LEASE_DEBUG_BUILD=ON` (default) compiles debug macros into the `.so`; `LEASE_LOG_LEVEL=error|warn|info|debug` controls runtime verbosity. <br> With CMake `-DLEASE_DEBUG_BUILD=OFF`, `LS_DEBUG` calls are removed at compile time.

### Report Demo: Browser Verification Platform

Run on Ubuntu/WSL with Node.js 18+, Python 3, OpenSSL and C build dependencies; no npm packages or ROS 2 are needed. <br> If Node.js is missing, Ubuntu 24.04 users can run `sudo apt install nodejs`. <br> Build the C server and client and start the website:

```bash
cd "$HOME/robot-lease-system"
make
node --version
node demo/server.js
```

Open **http://127.0.0.1:3000**. <br> The website interface currently uses Chinese labels; English descriptions below include the corresponding label when needed. <br> IPC, lease, negative security, reconnection, stress and protocol checks target the existing server using dedicated test IDs and demo resources; they generate connections, audit events and load. <br> Docker shutdown testing requires another confirmation, interrupts the fleet, clears leases and attempts to restore server and fleet; the button is unsupported in native mode. <br> The security and protocol pages additionally capture existing fleet port traffic, requiring the permissions below. <br> The evidence console displays commands, tcpdump, server audit records, test steps, relevant Python/C source and JSON. <br> Displayed C source does not prove it matches the binary; browser time is not a tamper-proof timestamp. <br> A listed capture command can be rerun in another terminal, but produces new packets. <br> Screenshots may contain local network addresses or system information.

#### Configure Dedicated Test Identities

Reserve IDs `601..700` for demo tests and do not share them with the fleet; the test credential file must contain only these IDs. <br> Back up the server master credentials first. <br> If these IDs already exist, confirm they are unused; do not overwrite or rotate existing keys. <br> If all are absent, this example adds and exports them from the Docker master file (for native deployment use the actual server master file):

```bash
(
set -eu
export LEASE_DOCKER_DIR="$HOME/.local/share/robot-lease-docker"
test ! -e "$HOME/.local/share/robot-lease/demo-test.txt" || { echo "Test credential file already exists; inspect it first" >&2; exit 1; }
python3 part1_server_common/tools/credential_admin.py add \
  --file "$LEASE_DOCKER_DIR/secrets/server/credentials.txt" --ids 601-700
python3 part1_server_common/tools/credential_admin.py export \
  --file "$LEASE_DOCKER_DIR/secrets/server/credentials.txt" \
  --output "$HOME/.local/share/robot-lease/demo-test.txt" --ids 601-700
)
```

The server must reload its credentials; for Docker, rebuild and redeploy the server and ROS images. <br> Before testing, confirm the test IDs are disconnected and demo resources idle. <br> The website defaults to `demo-test.txt` above; `DEMO_TEST_CREDENTIALS` selects another protected path. <br> In native mode set `LEASE_AUDIT_LOG` for the website to the server's audit path to read actual events.

The “Live Status” tab connects to the **existing** server and only queries `GET_SYSINFO`; it does not request or release leases, although connection, request and audit counts may increase. <br> It defaults to `127.0.0.1:17077`, read-only observer `4294967294` in `~/.local/share/robot-lease/rviz.txt` and `~/.local/share/robot-lease/ca.crt`. <br> Before starting the website, explicitly configure:

```bash
export LEASE_SERVER_PORT=17077
export DEMO_OBSERVER_CREDENTIALS="$HOME/.local/share/robot-lease/rviz.txt"
export LEASE_TLS_CA="$HOME/.local/share/robot-lease/ca.crt"
node demo/server.js
```

Docker's server also defaults to `17077`. <br> With the Docker guide's files, set `DEMO_OBSERVER_CREDENTIALS` to `$LEASE_DOCKER_DIR/secrets/fleet/credentials.txt` and `LEASE_TLS_CA` to `$LEASE_DOCKER_DIR/tls/ca/ca.crt`. <br> The Linux/WSL environment running the website must reach the server through `127.0.0.1`, and the executing user must own the credential file with mode `0600`. <br> `DEMO_OBSERVER_ID` can select another snapshot-only ID.

#### Configure Fleet Packet Capture

“Protocol and Security” and “Architecture and Custom Protocol” first check that robot IDs `1–500` are online on the existing server, then use a restricted tool to capture TCP `17077` on local `lo` for at most 5 seconds or 100 packets. <br> Only packet summaries are shown; no pcap or payload is saved. <br> Port filtering cannot identify individual robots, and TLS 1.3 prevents the capture from revealing LSv1 or verifying CRC/HMAC. <br> Those items are checked separately via requests to the existing server; the displayed observer TLS version applies only to that connection.

The packet table parses time, source, destination and TCP length from raw tcpdump output. <br> Direction is inferred only from port `17077`; unparsed lines remain in the raw output. <br> Capture occurs before subsequent verification requests and is not evidence of those requests. <br> The security page also lists each action, expectation and actual observation (including TLS alerts, CRC values and server status codes), plus filtered audit events in the test time window. <br> An observer may be shared with other processes, so time alone cannot attribute an audit event to a particular connection. <br> HMAC keys and proofs are not displayed.

Native server: an administrator must install `tcpdump`, `sudo` and GNU `timeout`, then run the following from the project root. <br> This creates a root-owned fixed-purpose tool; ordinary users must not be able to modify it or its parent directories:

```bash
sudo install -d -o root -g root -m 755 /usr/local/libexec
sudo install -o root -g root -m 755 demo/capture-fleet.sh /usr/local/libexec/robot-lease-capture
id -un
sudo visudo -f /etc/sudoers.d/robot-lease-capture
```

Add the following line, replacing `YOUR_USERNAME` with the name printed above. <br> `""` permits only execution of this fixed tool with no arguments; do not allow arbitrary `tcpdump` or other sudo commands:

```text
YOUR_USERNAME ALL=(root) NOPASSWD: /usr/local/libexec/robot-lease-capture ""
```

After saving, run `sudo -n /usr/local/libexec/robot-lease-capture` while the fleet is running to check permission, then restart the website. <br> The tool is fixed to `lo:17077`; if another port is used, these pages explicitly refuse capture.

Docker: rebuild the image and start the Compose fleet, then set `export DEMO_CAPTURE_MODE=docker` in the **website terminal**. <br> The website uses `docker compose exec --user 0` to run the image's fixed capture tool in the network namespace shared by server and fleet; the host sudo rule above is unnecessary. <br> The website user needs Docker access to that Compose project; Docker daemon access is generally equivalent to host root and should be granted only to trusted users. <br> Use the same Docker context, Compose project name and environment as the fleet. <br> If no fleet traffic is captured, the page reports an error rather than presenting an endpoint test as capture evidence.

#### Enable the Fleet Packet Decryption Demo

Unlike the tcpdump summary above, which does not decrypt traffic, this demo has the same server write TLS 1.3 session secrets for **new connections** to a restricted temporary file during capture. <br> The tool captures handshakes and uses `tshark` to decrypt and reassemble LSv1. <br> Only connections whose captured AUTH response succeeds and whose IDs are `1–500` are shown. <br> CRC is recalculated from captured data; AUTH success is a server response, not an independent HMAC recalculation. <br> Table frame and time belong to the connection's TCP handshake, not the message send time; one message can span packets. <br> Authentication nonces and proofs are not shown; other payloads show at most 128 bytes. <br> Missing handshakes or failure to confirm any fleet connection produce an error; packet loss can omit connections or messages and other tests are not substituted.

**Risk:** Session secrets can decrypt their corresponding connections, and full pcaps also contain sensitive information. <br> This feature is disabled by default and intended only for trusted local demonstrations. <br> Keys and pcaps are stored in restricted tmpfs/ramfs during capture and deleted after success or failure, with an additional delayed cleanup; OS swap may still write them to disk. <br> Do not back up or share temporary files or demo screenshots. <br> The site binds only locally but has no login, so others able to access the local interface can see results. <br> Disable demo mode and restart the server after use.

Docker: after confirming that service interruption and clearing leases are acceptable, use the same Compose environment and `LEASE_DOCKER_DIR` as the fleet:

```bash
export LEASE_DEMO_KEYLOG=/run/lease-debug/tls.keys
docker compose -f docker/docker-compose.yml up -d --build lease-server lease-rviz-fleet
```

The server uses a dedicated tmpfs; no secrets are logged until the temporary key file exists. <br> In the website configured with `DEMO_CAPTURE_MODE=docker`, choose “Fleet Packet Decryption” and confirm. <br> The tool stops the existing fleet, starts capture, then starts the fleet to generate new handshakes. <br> The fleet is temporarily interrupted and leases may expire. <br> The server is not restarted by this action, and the tool attempts to restart the fleet if capture fails. <br> After the demo, run `unset LEASE_DEMO_KEYLOG` and redeploy the server and fleet to restore the default no-key-logging setting; redeployment itself clears existing leases.

Native deployment: install `tcpdump`, `tshark`, `sudo` and GNU `timeout`. <br> As the server account, prepare an owner-controlled mode `0700` directory on tmpfs or ramfs. <br> The following filesystem type should show `tmpfs` or `ramfs`; if `/run/user/$(id -u)` does not exist, have the administrator create the user runtime directory first:

```bash
install -d -m 700 "/run/user/$(id -u)/lease-demo"
stat -f -c %T "/run/user/$(id -u)/lease-demo"
```

An administrator installs the fixed-purpose tool and adds a no-arguments-only rule to `/etc/sudoers.d/robot-lease-capture`:

```bash
sudo install -o root -g root -m 755 demo/decrypt_capture.py /usr/local/libexec/robot-lease-decrypt
sudo visudo -f /etc/sudoers.d/robot-lease-capture
```

```text
YOUR_USERNAME ALL=(root) NOPASSWD: /usr/local/libexec/robot-lease-decrypt ""
```

Set `export LEASE_DEMO_KEYLOG="/run/user/$(id -u)/lease-demo/tls.keys"` before starting the server, then rebuild and start it. <br> In native mode manually stop the fleet first; after pressing the demo button, start the fleet connected to that server during the 30-second capture to capture new handshakes. <br> Retry if no handshake is captured. <br> Afterward remove the environment variable and restart the server. <br> Prevent ordinary users from modifying the tool installed under `/usr/local/libexec` or its parent directories.

If `Connection refused` appears, use `ss -ltnp` to verify that the lease server is running and its port, then check that the website's `LEASE_SERVER_PORT` matches server/RViz. <br> Restart the website after changing environment variables; starting the website alone does not start the fleet server.

The “RViz Controlled Operations” tab uses ID `512` only to request or release a lease on the **existing server** for demo charging station `20` or demo corridor `15`. <br> Test IDs `601..700` also use these two resources; they do not consume fleet resources. <br> Do not share demo ID `512` with the fleet, RViz panel or stress client; the demo operation does not control fleet robot movement.

For example, export control credentials containing only ID `512` from the master file created during initial setup. <br> The following stops if the destination exists and does not overwrite it:

```bash
(
set -eu
file="$HOME/.local/share/robot-lease/demo-control.txt"
if [ -e "$file" ]; then echo "Demo credential file already exists; inspect it first: $file" >&2; exit 1; fi
python3 part1_server_common/tools/credential_admin.py export \
  --file "$HOME/.local/share/robot-lease/server.txt" --output "$file" --ids 512
)
```

After confirming the server loaded the same ID `512` credentials, stop the old website process and set the following before starting:

```bash
export DEMO_CONTROL_ID=512
export DEMO_CONTROL_CREDENTIALS="$HOME/.local/share/robot-lease/demo-control.txt"
node demo/server.js
```

The request operation asks for confirmation, uses a fixed 20-second TTL, and can release only leases acquired by this website. <br> After a website restart it no longer remembers old leases; once expired, the next lease operation or snapshot query triggers reclamation. <br> Rebuild and restart the server and ROS fleet first; older servers do not support these demo resources.

The website listens only locally; `DEMO_PORT` changes its port. <br> Stop it with `Ctrl+C` in its terminal after the demo. <br> The local website interface uses HTTP, but project client/server communication remains LSv1 encrypted with TLS 1.3. <br> The reconnection test verifies that a client can reconnect after disconnection; it **does not** verify automatic fleet reconnection. <br> The platform does not replace ROS fleet tests or the full CTest suite:

```bash
python3 -E -B -m unittest discover -s demo -p 'test_runner.py' -v
node --test demo/test_server.js
```

<div style="page-break-before: always;"></div>

## Docker Deployment

Docker does not require ROS 2 on the host; RViz still needs working X11 or WSLg. <br> For initial setup, startup, credential mounts and troubleshooting see the [Docker deployment guide](./doc_en/docker-deployment-guide.en.md). <br> Compose defaults to `17077`; no separate native server is needed.

<div style="page-break-before: always;"></div>

## Team Responsibilities

| Member | Student ID | Class | Responsibility |
|---|---|---|---|
| 唐于田 | 115C75020 | First-year cybersecurity master's | Server and client documentation: communications protocol, encryption |
| 高胤宸 | 115C75010 | First-year cybersecurity master's | Server and client documentation: communications protocol, encryption |
| 李冠伯 | 115C75034 | First-year cybersecurity master's | System design documentation: ROS 2, RViz, system and interface design |
| 陳思宥 | 115C75027 | First-year cybersecurity master's | Test documentation: stress testing, disconnection and reconnection |
