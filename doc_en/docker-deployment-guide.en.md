# Docker Deployment Guide (ROS 2 Jazzy + RViz2 + C Server/Client)

[繁體中文](../doc_tw/Docker容器化部署指南.md)

This guide explains how to build and run the **C lease server**, **multi-threaded stress client**, and **ROS 2 Jazzy / RViz2 virtual fleet** with Docker Compose. ROS 2 is not required on the host, but credentials and a graphical environment are needed for first use.

<div style="page-break-before: always; <br> "></div>

## Before You Begin

These steps use **Windows + WSL2 Ubuntu + WSLg + Docker Desktop** and run in WSL Bash. Native Linux can use the same Compose configuration, but users must check Docker bridge networking, X11 sockets and graphical authorization. Complete instructions for macOS, direct Wayland forwarding and remote Docker are not provided here.

1. Clone or download the project from GitHub:
   ```bash
   cd "$HOME"
   git clone "https://github.com/ZipkxLee/robot-lease-system.git" robot-lease-system
   cd "$HOME/robot-lease-system"
   ```
   If downloaded as a ZIP or stored elsewhere, replace `cd "$HOME/robot-lease-system"` throughout with the actual project directory containing `Makefile`.
2. Install and start Docker Desktop and enable Docker integration for the WSL distribution. WSLg must be able to open graphical programs. Linux users need Docker Engine and the Compose plugin. Verify:
   ```bash
   docker version
   docker compose version
   python3 --version
   openssl version
   ```
   If Python 3 or OpenSSL is missing, Ubuntu users can run `sudo apt update && sudo apt install -y python3 openssl`. Docker builds require network access to download the base image and packages.
3. Compose publishes `127.0.0.1:17077`. Check WSL with `ss -ltnp 'sport = :17077'` and check for the same port published by Docker. If there is a conflict, have the service owner resolve it; <br>  do not arbitrarily stop other services.

Copy only the code blocks below, not Bash prompts or output. Example environment variables apply only to the current terminal; <br>  set them again in a new terminal.

---

<div style="page-break-before: always; <br> "></div>

## 1. Container Architecture

The system uses a **single image with multiple services orchestrated by Docker Compose**, built from the official `ros:jazzy-ros-base` image. It separates the system into three container roles:

1. **`lease-server` (core lease server)**
   * Runs `./build/lease_server 17077`, managing a shared-memory ledger (20 fleet charging stations, 15 fleet corridors and two demo-only resources) and `fork()` worker processes.
2. **`lease-rviz-fleet` (100-robot fleet simulation and visualization)**
   * Starts `lease_rviz_fleet.launch.py`, running 100 persistently connected robot clients, the grid A* obstacle-avoidance simulator, marker visualizer and RViz2 GUI, including lease and robot power controls.
3. **`lease-client-bench` (on-demand high-concurrency stress client)**
   * Uses the `bench` profile and does not run permanently. Start it with `docker compose run` to test 100+ concurrent threads and produce latency/throughput statistics.

---

<div style="page-break-before: always; <br> "></div>

## 2. Three Key Container Settings

Because the project combines **low-level Linux IPC shared memory** with a **Qt5 / RViz2 GUI**, three system resources require special configuration:

### A. GUI Forwarding (X11 / WSLg)
* `RViz2` and its `LeaseControlPanel` are Qt5 GUI applications. Containers must connect to the host X server through a Unix domain socket.
* The control panel sends robot power-off, reboot and rescue-reset commands on ROS topic `lease_robot_power_control`; <br>  simulator and RViz must share a ROS 2 network.
* **Configuration:**
  * Mount the host X11 socket; <br>  on WSLg set `LEASE_X11_SOCKET_DIR=/mnt/wslg/.X11-unix`.
  * Forward `DISPLAY=${DISPLAY}` and set `QT_X11_NO_MITSHM=1` to avoid Qt5 black screens or crashes caused by MIT-SHM permission issues inside the container.
  * WSLg availability and X11 authorization depend on the environment. The local test did not require changing `xhost`. If another X server refuses the connection, follow its documentation to grant the minimum required access.

### B. Increasing Shared Memory (`/dev/shm`)
* `lease_server` uses `mmap(MAP_SHARED | MAP_ANONYMOUS)` for its cross-process ledger. ROS 2 DDS middleware (Fast DDS / Cyclone DDS) also uses `/dev/shm` by default for zero-copy communication among nodes.
* **Configuration:** Docker defaults to only `64MB` of `/dev/shm`; <br>  Compose sets `shm_size: '512mb'` to reserve space for fleet and visualization processes.

### C. Dedicated Bridge Network and Local Publishing
* The server requires TLS 1.3 transport encryption and HMAC-SHA-256 challenge-response to authenticate individual robot identities and permissions.
* The server joins a dedicated Compose bridge and publishes `127.0.0.1:17077:17077` only to host loopback. `LEASE_BIND=0.0.0.0` inside the container permits Docker port forwarding; <br>  other containers on the same Docker network can also connect, although TLS and authentication are still required. Do not add untrusted containers to that network.
* Fleet and stress containers use `network_mode: "service:lease-server"`, sharing the server network namespace and connecting to `127.0.0.1:17077`. Docker-mode packet capture also runs on that namespace's loopback. This does not require Docker Desktop host networking.

---

<div style="page-break-before: always; <br> "></div>

## 3. Container Configuration

Configuration is in the root `docker/` directory. Docker Compose uses the project root as build context. The root `.dockerignore` allows only required build files, three source directories and the fixed capture tools into the context, preventing files such as `docker/secrets/`, `docker/tls/`, local `build/` and `log/` from being sent to the builder. The image installs Noto CJK fonts and Fontconfig so RViz/Qt can display Traditional and Simplified Chinese, Japanese and Korean without host fonts.

### `docker/Dockerfile`

The following is the excerpt in the original guide; <br>  consult the actual [Dockerfile](../docker/Dockerfile) for the current image, including the decryption tool and its dependencies.

```dockerfile
FROM ros:jazzy-ros-base

ENV DEBIAN_FRONTEND=noninteractive
SHELL ["/bin/bash", "-o", "pipefail", "-c"]

# Install build tools, RViz/Qt font support and Noto CJK fonts
RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential \
    cmake \
    fontconfig \
    fonts-noto-cjk \
    libssl-dev \
    openssl \
    python3-colcon-common-extensions \
    qtbase5-dev \
    ros-jazzy-rviz2 \
    ros-jazzy-rviz-common \
    tcpdump \
    && fc-cache -f \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /workspace
COPY CMakeLists.txt Makefile ./
COPY part1_server_common/ part1_server_common/
COPY part2_stress_client/ part2_stress_client/
COPY part3_ros2_visualization/ part3_ros2_visualization/
COPY demo/capture-fleet.sh /usr/local/libexec/robot-lease-capture

RUN chmod 755 /usr/local/libexec/robot-lease-capture

RUN source /opt/ros/jazzy/setup.bash && make ros

RUN echo "source /opt/ros/jazzy/setup.bash" >> /root/.bashrc \
    && echo "source /workspace/ros2_ws/install/setup.bash" >> /root/.bashrc
```

### `docker/docker-compose.yml`

The actual [`docker/docker-compose.yml`](../docker/docker-compose.yml) is authoritative. `LEASE_DOCKER_DIR` specifies credentials and audit directories; <br>  `LEASE_X11_SOCKET_DIR` specifies the X11 socket directory. Set `LEASE_LAUNCH_RVIZ=False` for headless verification and adjust the fleet size with `LEASE_ROBOT_COUNT`.

---

<div style="page-break-before: always; <br> "></div>

## 4. Operation and Verification

### Step 1: Prepare Restricted Per-Identity Credentials

First follow [initial credential generation in the README](../README.md#credentials-setup) to create the server master, fleet and stress credentials and TLS certificate. Only Python 3 and OpenSSL are needed for that step. If credentials already exist, retain them rather than regenerating them. On WSL use the Linux home directory; <br>  do not put private keys on a Windows mount without Linux permission metadata.

At the project root, configure the current terminal's identity and mount paths:

```bash
cd "$HOME/robot-lease-system"
export LEASE_UID="$(id -u)" LEASE_GID="$(id -g)"
export LEASE_DOCKER_DIR="$HOME/.local/share/robot-lease-docker"
export LEASE_X11_SOCKET_DIR="/mnt/wslg/.X11-unix"
```

For native Linux X11, `LEASE_X11_SOCKET_DIR` can be `/tmp/.X11-unix`. On first deployment copy credentials into protected directories. If the directory exists, the first `mkdir` fails; <br>  skip it and inspect existing files to avoid overwriting them:

```bash
mkdir -m 700 "$LEASE_DOCKER_DIR" &&
install -d -m 700 "$LEASE_DOCKER_DIR/secrets/server" "$LEASE_DOCKER_DIR/secrets/fleet" "$LEASE_DOCKER_DIR/secrets/bench" "$LEASE_DOCKER_DIR/tls/server" "$LEASE_DOCKER_DIR/tls/ca" "$LEASE_DOCKER_DIR/data" &&
install -m 600 "$HOME/.local/share/robot-lease/server.txt" "$LEASE_DOCKER_DIR/secrets/server/credentials.txt" &&
install -m 600 "$HOME/.local/share/robot-lease/rviz.txt" "$LEASE_DOCKER_DIR/secrets/fleet/credentials.txt" &&
install -m 600 "$HOME/.local/share/robot-lease/bench.txt" "$LEASE_DOCKER_DIR/secrets/bench/credentials.txt" &&
install -m 600 "$HOME/.local/share/robot-lease/server.key" "$LEASE_DOCKER_DIR/tls/server/server.key" &&
install -m 600 "$HOME/.local/share/robot-lease/server.crt" "$LEASE_DOCKER_DIR/tls/server/server.crt" &&
install -m 600 "$HOME/.local/share/robot-lease/ca.crt" "$LEASE_DOCKER_DIR/tls/ca/ca.crt"
```

If a step fails, inspect directory contents, file ownership and permissions before adding missing files; <br>  do not overwrite existing credentials.

Server master, fleet and stress credentials are mounted separately. HMAC credentials and TLS private keys must be owned by the container's executing identity and inaccessible to group/other. The sample self-signed certificate covers only `localhost` and `127.0.0.1`; <br>  other server names/IPs require reissuance with appropriate SANs. Never commit private keys or credential secrets.

### Step 2: Build the Image and Start the Server and 100-Robot Fleet

Check GUI environment variables and the socket first. For headless operation see below:

```bash
echo "$DISPLAY"
ls "$LEASE_X11_SOCKET_DIR"
```

To build only, without starting containers:

```bash
docker build -f docker/Dockerfile -t robot-lease-system:latest .
```

Build and start with Compose. When upgrading an older version, rebuild the image and recreate server and fleet containers; <br>  older port and host-network settings differ, and recreation interrupts existing connections and leases. The first build may take several minutes; <br>  wait until build and startup complete and the prompt returns:

```bash
docker compose -f docker/docker-compose.yml up --build -d
```

If the build fails, containers are not thereby updated or started. Follow troubleshooting below before retrying. On success check:

```bash
docker compose -f docker/docker-compose.yml ps
docker compose -f docker/docker-compose.yml logs --tail 30 lease-server lease-rviz-fleet
```

Normally both services run, `lease-server` is `healthy`, the new server log reports 37 resources, the fleet log says `started 100 autonomous robots`, and **RViz2** opens when a GUI is available. The map contains 10 zones, normally 10 robots and two chargers per zone, tables and chairs, waiting areas and 15 corridors; <br>  two demo resources lie outside the map. A simulator startup message does not prove every robot authenticated. If robots are missing, check subsequent logs.

The demo website still runs on the host, using `LEASE_SERVER_PORT=17077`, `DEMO_OBSERVER_CREDENTIALS="$LEASE_DOCKER_DIR/secrets/fleet/credentials.txt"` and `LEASE_TLS_CA="$LEASE_DOCKER_DIR/tls/ca/ca.crt"`. Demo ID `512` uses separately exported control credentials. With `DEMO_CAPTURE_MODE=docker`, the site runs the fixed capture tool as root inside the server container through Docker Compose. Use the same Docker context and Compose project; <br>  see [README](../README.md#configure-fleet-packet-capture). Docker access is generally equivalent to host root and should not be given to untrusted users. If no fleet traffic is observed on container `lo`, the site explicitly reports failure instead of presenting endpoint tests as captured traffic.

IPC, lease, security and stress tests against the same server require dedicated IDs `601..700`. Follow [README](../README.md#configure-dedicated-test-identities) to add and export credentials, then rebuild and redeploy server and ROS fleet. Do not overwrite credentials used by the existing fleet. Tests add server load; <br>  shutdown testing requires separate confirmation, interrupts the fleet and clears leases.

Start the website in another WSL terminal (Node.js 18+ required; <br>  adjust the project path):

```bash
cd "$HOME/robot-lease-system"
export LEASE_DOCKER_DIR="$HOME/.local/share/robot-lease-docker"
export LEASE_SERVER_PORT=17077
export DEMO_OBSERVER_CREDENTIALS="$LEASE_DOCKER_DIR/secrets/fleet/credentials.txt"
export LEASE_TLS_CA="$LEASE_DOCKER_DIR/tls/ca/ca.crt"
export DEMO_CAPTURE_MODE=docker
export DEMO_TEST_CREDENTIALS="$HOME/.local/share/robot-lease/demo-test.txt"
export DEMO_CONTROL_ID=512
export DEMO_CONTROL_CREDENTIALS="$HOME/.local/share/robot-lease/demo-control.txt"
node demo/server.js
```

Open `http://127.0.0.1:3000`. Control credential ID `512` must match the Docker server master file. If not yet created, use `$LEASE_DOCKER_DIR/secrets/server/credentials.txt` as the source and follow the safe export instructions in [README](../README.md); <br>  do not overwrite existing credentials. If `node` reports that the port is in use, inspect the existing site process rather than starting another.

If no window appears, first run `docker compose -f docker/docker-compose.yml ps -a`. `Exited` means the container stopped; <br>  `logs` may still show output from an older container and cannot alone prove the new version started. After checking build and container state, follow the RViz troubleshooting below.

For headless execution set `export LEASE_LAUNCH_RVIZ=False` before `up`; <br>  an existing `LEASE_X11_SOCKET_DIR` mount directory is still required. This disables the RViz window, not the fleet simulator or visualizer. To restore the window, run `unset LEASE_LAUNCH_RVIZ` and then `docker compose -f docker/docker-compose.yml up -d`.

### Step 3: Run a 100+ Thread Concurrent Stress Test

While the system is running, start the stress container to examine latency and throughput:

```bash
# Default 100-thread stress test
docker compose -f docker/docker-compose.yml run --rm lease-client-bench
```

Default stress credentials cover only IDs `1–100`. More threads require exporting the necessary IDs without overlapping the running fleet.

### Step 4: Run Automated Integration Tests (CTest)

Run the complete unit and integration tests in the container, including TLS 1.3, CRC, socket I/O timeouts, HMAC challenge-response, replay rejection, permission isolation, credential rotation/revocation, audit events, TTL reclamation and 100-way contention:

```bash
docker compose -f docker/docker-compose.yml exec -T --user 0 lease-server ctest --test-dir build --output-on-failure
docker compose -f docker/docker-compose.yml exec -T --user 0 lease-server bash -c 'source /opt/ros/jazzy/setup.bash && source /workspace/ros2_ws/install/setup.bash && ctest --test-dir ros2_ws/build/lease_rviz --output-on-failure'
```

The build directory is root-owned, so test commands specify root. Normal services still use `LEASE_UID`/`LEASE_GID`.

### Step 5: Rotate Credentials

Rotate the server master first, then export corresponding client credentials. Directories are mounted, so containers see the atomically replaced file. The server reloads on `SIGHUP` and revokes removed or expired keys before each request. Clients should restart during the old key's grace period:

```bash
python3 part1_server_common/tools/credential_admin.py rotate \
  --file "$LEASE_DOCKER_DIR/secrets/server/credentials.txt" --ids 101 --grace-seconds 3600
python3 part1_server_common/tools/credential_admin.py export \
  --file "$LEASE_DOCKER_DIR/secrets/server/credentials.txt" \
  --output "$LEASE_DOCKER_DIR/secrets/fleet/credentials.txt" \
  --ids 1,101-200,4294967293-4294967294
docker compose -f docker/docker-compose.yml kill -s HUP lease-server
docker compose -f docker/docker-compose.yml restart lease-rviz-fleet
```

Server audit events are written without secrets as JSONL to `$LEASE_DOCKER_DIR/data/audit.jsonl` with mode `0600`. Configure restricted backups and retention separately.

### Step 6: Graceful Shutdown and Resource Cleanup

After testing, `docker compose down` sends `SIGTERM` to containers and triggers the server's graceful shutdown to reap worker processes and release shared memory:

```bash
docker compose -f docker/docker-compose.yml down
```

This stops and removes only the current Compose project's containers and network, not credentials or audit data in `$LEASE_DOCKER_DIR`. Run `docker compose -f docker/docker-compose.yml up -d` from the same directory with the same environment variables to start again.

---

<div style="page-break-before: always; <br> "></div>

## 5. Troubleshooting

* **Compose build reports a non-printable ASCII error for `x-docker-expose-session-sharedkey`:**
  * Temporarily disable Compose Bake and rerun the build/start command:
    ```bash
    COMPOSE_BAKE=false docker compose -f docker/docker-compose.yml up --build -d
    ```
  * This workaround was tested with Compose 2.40.3 in this environment. `COMPOSE_BAKE=false` is deprecated and may be removed; <br>  if it still fails, check Docker Desktop, Compose, Buildx updates and the Docker context.
* **`docker-credential-desktop.exe: exec format error`:**
  * WSL cannot execute Docker Desktop's Windows credential helper. Check `ls /proc/sys/fs/binfmt_misc/WSLInterop`; <br>  if missing, inspect WSL Windows interop and Docker Desktop WSL integration. Restarting WSL interrupts all WSL work; <br>  save and close other work first.
  * If deploying only this project, which uses a public base image, an alternative is to run the following in a WSL terminal after setting the step-one environment variables. This also avoids the Bake error above:
    ```bash
    temp_docker_config="$(mktemp -d)" &&
    export DOCKER_CONFIG="$temp_docker_config" &&
    COMPOSE_BAKE=false docker compose -f docker/docker-compose.yml up --build -d
    ```
  * After the build completes, check service state and logs in the **same terminal**:
    ```bash
    docker compose -f docker/docker-compose.yml ps -a
    docker compose -f docker/docker-compose.yml logs --tail 30 lease-server lease-rviz-fleet
    ```
    The temporary directory does not modify the original Docker configuration, but `DOCKER_CONFIG` now points to an empty configuration without prior login information or context. The default Docker connection must work; <br>  this method is unsuitable for private registries requiring login. Use the same Docker context for subsequent management. When finished, if `DOCKER_CONFIG` was originally unset, run `unset DOCKER_CONFIG`; <br>  otherwise restore its original value. Once no longer needed, remove the specific temporary directory referenced by `temp_docker_config`. `COMPOSE_BAKE=false` is deprecated and may disappear; <br>  the long-term fix is to repair WSL/Docker Desktop integration.
* **RViz2 window does not appear:**
  * First verify successful build and running server and fleet containers. If a container stopped, inspect its latest error log. If an old resource count appears, verify that the new image was built and containers updated.
  * Verify `LEASE_LAUNCH_RVIZ` is not `False` and inspect WSLg display settings:
    ```bash
    echo "DISPLAY=$DISPLAY"
    echo "LEASE_LAUNCH_RVIZ=${LEASE_LAUNCH_RVIZ:-not set}"
    ls -l "$LEASE_X11_SOCKET_DIR"
    ```
  * For `qt.qpa.xcb: could not connect to display`, check the X11 socket and configure appropriate authorization according to the X server documentation. A set `DISPLAY` and existing socket directory do not guarantee a working graphical connection.
* **RViz2 frame drops with an NVIDIA discrete GPU:**
  * After installing `nvidia-container-toolkit`, add `runtime: nvidia` and `NVIDIA_VISIBLE_DEVICES=all` to `lease-rviz-fleet` in `docker-compose.yml` to enable GPU rendering.
* **Client `AUTH` failure:**
  * Check that server and client credentials contain the same robot ID/key ID/secret, and that `LEASE_UID`/`LEASE_GID` match the credential file owner and mode is `0600`.
* **`Address already in use`:**
  * Port `17077` is occupied. Inspect WSL and Docker published ports and identify the owner before acting. Do not run a native server simultaneously on the same port.
* **TLS connection failure or hostname mismatch:**
  * Confirm the client's `LEASE_TLS_CA` is correct, the CA trusts the server certificate, and the connection hostname/IP appears in its SAN. The server private key must be owned by its executing UID and have mode `0600`.
