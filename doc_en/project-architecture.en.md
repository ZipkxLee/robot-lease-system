# Multi-Robot Charging Station and Critical Corridor Lease Scheduling: Project Architecture

[繁體中文文件索引](../doc_tw/README.md)

<div style="page-break-before: always; <br> "></div>

## 1. Project Overview

This project implements an LSv1 binary TCP lease service in C. <br> A multi-process server manages charging stations and critical corridors; <br>  a pthread stress client and a ROS 2 Jazzy / RViz2 fleet simulator provide load testing and visualization. <br> The ROS 2 demo can simulate up to 400 virtual robots and starts 100 by default.

The client/server protocol does not use HTTP or WebSocket. <br> The system comprises a shared library, server/IPC, load-testing client, and ROS 2 demo. <br> Source code is divided into three technical workspaces; <br>  team documentation and testing responsibilities may span workspaces.

<div style="page-break-before: always; <br> "></div>

## 2.  Project Layout

```text
Project root/
├── part1_server_common/                 # Protocol, shared library, server and tests
│   ├── include/lease/                   # Shared C headers
│   ├── src/
│   │   ├── common/                      # Socket, LSv1, log
│   │   └── server/                      # Multi-process lease server
│   └── tests/                           # Protocol unit and integration tests
├── part2_stress_client/                 # Stress client
│   └── src/client/
├── part3_ros2_visualization/            # ROS 2 / RViz2
│   ├── lease_rviz/                      # ROS 2 package, simulator, visualizer, panel
│   └── rviz/lease.rviz                  # RViz display configuration
├── docker/                              # Dockerfile, Compose and container settings
├── demo/                                # Local demo and verification platform
├── CMakeLists.txt                       # C/shared-library build, CTest
├── Makefile                             # C and colcon build entry point
├── README.md                            # English usage, protocol and tests
├── doc_tw/                              # Traditional Chinese documentation and PDF deliverables
│   ├── README.md
│   ├── Docker容器化部署指南.md
│   ├── report.md
│   └── 期末專案規範.md
└── doc_en/                              # English documentation
    ├── docker-deployment-guide.en.md
    ├── project-architecture.en.md
    ├── project-specification.en.md
    └── report.en.md
```

`build/`, `log/`, `ros2_ws/build/`, and `ros2_ws/install/` are build or runtime artifacts, not part of the three source workspaces. <br> Build and deployment settings remain at the root for all three teams.

### Responsibilities of the Three Workspaces

| Workspace | Module | Contents |
|---|---|---|
| `part1_server_common/` | Protocol, shared library, server/IPC | LSv1 packets, CRC-32, socket/logging, master-worker, shared ledger, robust mutex, leases and TTL, protocol and integration tests |
| `part2_stress_client/` | Multi-threaded stress testing | pthread concurrent connections, synchronized start, request load and latency/throughput statistics |
| `part3_ros2_visualization/` | ROS 2 fleet and visualization | Virtual robots, A* routing, movement and charging, RViz markers, control panel and launch settings |

<div style="page-break-before: always; <br> "></div>

## 3. System Data Flow

```text
part2_stress_client/lease_client ──┐
                                   ├── LSv1 / TCP ──> part1_server_common/lease_server
ROS 2 fleet (one connection each) ──┘                         │
                                                           ├── MAP_SHARED lease ledger
                                                           └── GET_SYSINFO snapshot
                                                                  │
                                                        ROS 2 Visualizer
                                                                  │ MarkerArray
                                                                  v
                                                     RViz2 and LeaseControlPanel
```

- `lease_common` packages socket operations, packet encoding/decoding, numeric serialization and logging shared by the client, server and ROS 2 nodes, and builds as `liblease_common.so`.
- `lease_server` accepts TCP connections and uses `fork()` to create a worker per connection. <br> Workers use a shared ledger and inter-process synchronization to manage robot state, leases and request counts.
- `lease_client` establishes concurrent connections with pthreads and collects latency and throughput statistics. <br> Its default IDs do not overlap with the RViz fleet.
- The ROS 2 fleet simulator maintains robot connections and reports state; <br>  `lease_visualizer` periodically fetches server snapshots and publishes `visualization_msgs/MarkerArray`. <br> The RViz control panel provides state queries and lease operations.

<div style="page-break-before: always; <br> "></div>

## 4.  In-House and External Libraries

### In-House Library

| Library | Source | Main functions |
|---|---|---|
| `lease_common` | `part1_server_common/src/common/`, `part1_server_common/include/lease/` | Exact TCP socket reads/writes, LSv1 header/payload encoding and decoding, big-endian conversion, CRC-32/ISO-HDLC, leveled logging |

### External Dependencies

| Scope | Library / tool | Purpose |
|---|---|---|
| C server / client | POSIX Threads | Concurrent client threads, process-shared robust mutex on the server |
| Server | POSIX Socket, `mmap`, `clock_gettime` | TCP communication, shared ledger and lease time management |
| ROS 2 | ROS 2 Jazzy, `rclcpp`, `visualization_msgs`, RViz2 | Fleet nodes, state visualization and RViz plugin |
| RViz panel | Qt 5, `rviz_common`, `pluginlib` | RViz control panel and asynchronous operations |
| Build and test | CMake 3.16+, Make, colcon, CTest, Python 3 | C/ROS 2 builds and unit/integration tests |

<div style="page-break-before: always; <br> "></div>

## 5. Server, Leases and Concurrency Policy

- The server uses a master-worker multi-process architecture. <br> Its shared ledger uses `MAP_SHARED | MAP_ANONYMOUS`, protected by a process-shared robust pthread mutex.
- Fleet resource type `1` is charging stations (20, indices `0..19`); <br>  type `2` is critical corridors (15, indices `0..14`). <br> Demo charging station `20` has capacity 1 and demo corridor `15` has capacity 5, for ID `512` and test IDs `601..700`. <br> Test IDs cannot use fleet resources. <br> There are 37 resources in total.
- Lease requests are non-blocking: a charging station has capacity 1 and each critical corridor capacity 5; <br>  a full resource returns `BUSY`. <br> Each lease can be renewed or released independently. <br> TTL is 2–30 seconds and the server reclaims expired leases.
- A robot can hold at most one resource at a time. <br> It requests a corridor at the entrance and releases it after exiting; <br>  it holds a charging station lease while charging.
- The state ledger retains up to 512 robots. <br> On `SIGINT` / `SIGTERM`, the server stops accepting connections and reaps workers.

<div style="page-break-before: always; <br> "></div>

## 6. LSv1 Custom Application-Layer Protocol

All integers use big-endian; <br>  floating-point values are IEEE-754 binary32 encoded in network byte order. <br> TCP is a byte stream, so readers and writers must use the length field to transfer the complete header and payload. <br> The maximum payload is 32 KiB.

| Offset | Length | Field |
|---:|---:|---|
| 0 | 4 bytes | Magic `0x4c534531` (`LSE1`) |
| 4 | 1 byte | Version |
| 5 | 1 byte | OpCode |
| 6 | 2 bytes | Flags (bit 0 indicates response) |
| 8 | 4 bytes | Request ID |
| 12 | 4 bytes | Payload length |
| 16 | 4 bytes | CRC-32/ISO-HDLC |

CRC covers the first 16 bytes of the header and the full payload, excluding the checksum field. <br> Request/response bodies:

| OpCode | Request payload | Response payload (after status) |
|---|---|---|
| `AUTH=1` step 1 | Robot ID, Key ID, 32-byte client nonce | Status and 32-byte server nonce |
| `AUTH=1` step 2 | Robot ID, Key ID, 32-byte client HMAC proof | Status and 32-byte server HMAC proof |
| `REQUEST_LEASE=2` | Resource type, index, TTL | Lease ID, expiration |
| `RENEW_LEASE=3` | Lease ID, TTL | New expiration |
| `RELEASE_LEASE=4` | Lease ID | None |
| `STATUS=5` | Robot ID, battery, power state, 2 reserved bytes, coordinates | None |
| `HEARTBEAT=6` | Empty | None |
| `GET_SYSINFO=7` | Empty | Robot and resource snapshots, request count |

`STATUS.power_state` is `0=online`, `1=manual_off`, `2=depleted`; <br>  both reserved bytes must be zero. <br> Robot record flag bits are `0x01=lease_active`, `0x02=connected`, `0x04=manual_off`, `0x08=depleted`. <br> Robot and resource records remain 32 and 16 bytes respectively. <br> `GET_SYSINFO.resource_count` is now 37. <br> See [README](../README.md#custom-protocol-lsv1) for exact field lengths and examples.

<div style="page-break-before: always; <br> "></div>

## 7. Fleet Simulation and Visualization

- The 60 × 20 meter restaurant map contains an entrance, 56 table-and-chair sets in four rows, 15 critical corridors parallel to the Y axis, and 20 charging stations distributed at both ends of the seating area. <br> Roads separate table rows; <br>  whole-cell and movement-segment collision checks prevent robots from cutting through tables and chairs.
- RViz shows floor zones, tables and chairs; <br>  15 corridors are highlighted with blue bands, yellow dashed lines and `usage/5` labels. <br> Each corridor's central 4-meter controlled area uses separate lanes for opposite directions; <br>  robots must still maintain a safe distance.
- The map is divided into 10 service zones, normally with 10 robots and two chargers per zone. <br> Robots remain in their own zone, stop beside tables to simulate deliveries, and use chargers in that zone.
- The fleet simulator uses a 0.25-meter grid and four-direction A* search, checking furniture, fixed facilities, boundaries and robot separation. <br> When blocked it replans using dynamic obstacles.
- Movement normally consumes 0.2% battery per second. <br> Below 40%, including at startup, the robot interrupts its patrol, maintains normal speed and prioritizes charging. <br> It first travels without a lease to an approach point near a station, then requests the lease. <br> Once holding it, the robot moves to the station and charges at 10% per second; <br>  it releases the lease when full and resumes patrol.
- Dispersed waiting areas lie 0.70–1.40 meters from each station. <br> A low-battery robot in its chosen station's waiting area waits without consuming energy, checking the route and retrying the lease every 0.5 seconds. <br> Normal blocked waiting consumes 0.05% per second. <br> If blocked for 5 seconds on the way to charge, the robot releases any acquired lease and returns to waiting nearby rather than occupying an unreachable station.
- RViz marks each station's waiting area with a blue ring and a “waiting to charge” number; <br>  a low-battery robot in that area is labeled with its zone.
- At 0% battery, the simulator reports `depleted`, closes TCP and stops moving. <br> RViz displays the offline robot in gray; <br>  the server reclaims its lease via TTL.
- `LeaseControlPanel` sends `[robot_id, command]` on ROS topic `lease_robot_power_control`: `1=manual power off`, `2=reboot`, `3=rescue reset`. <br> Power-off reports state before closing TCP; <br>  reboot preserves position and battery; <br>  rescue reset sets battery to 100%. <br> Powered-off or depleted robots stop renewing, and the server reclaims any remaining lease via TTL.
- Each robot maintains a TCP connection for periodic position, battery and power reports, heartbeats and lease renewal. <br> After disconnection it authenticates again; <br>  the server reclaims failed robots' leases via TTL.
- The visualizer periodically polls server state and publishes markers; <br>  control-panel network requests run in Qt background tasks.

This is a software simulation in ROS 2 nodes with RViz visualization, not physical robots, real sensors or a physics simulator.

<div style="page-break-before: always; <br> "></div>

## 8. <br> Build, Test and Container Deployment

Run `make` at the project root to build the C library, server and stress client; <br>  run `make ros` to build the `part3_ros2_visualization/lease_rviz` ROS 2 package. <br> Run CTest with:

```bash
ctest --test-dir build --output-on-failure
```

The Dockerfile copies the three workspaces and builds them with the same root CMake/Make workflow. <br> For container operations see the [Docker deployment guide](./docker-deployment-guide.en.md).

<div style="page-break-before: always; <br> "></div>

## 9. Security and Reliability

- The server listens on loopback by default. <br> `AUTH` uses OpenSSL CSPRNG nonces and mutual HMAC-SHA-256 challenge-response, with different domain labels and constant-time proof comparison.
- Credentials are managed by robot ID and key ID. <br> Permission `1` grants robot operations and `2` read-only snapshots. <br> Credential files must be owned by the executing user and inaccessible to group/other. <br> The tool supports generation, ID-limited export and rotation with a grace period.
- On `SIGHUP` the server reloads credentials and checks their validity before each request, supporting revocation and expiry. <br> Security audit events omit secrets and are written as JSONL to an owner-only file.
- All connections require TLS 1.3; <br>  clients validate the server certificate and hostname/IP against a CA. <br> TLS provides transport encryption, while HMAC separately supplies per-robot identity, permissions and challenge-response replay protection. <br> There is no plaintext fallback.
- CRC-32 detects accidental corruption; <br>  it is not encryption, authentication or protection against malicious modification.
- Heartbeats check connections every 2 seconds. <br> After disconnection the client re-establishes the TLS/HMAC session; <br>  lease TTL reclaims resources held by disconnected robots.
- Packet I/O and TLS handshakes default to a 5000 ms timeout, each using one monotonic deadline to prevent slow byte-by-byte transmission from indefinitely extending the request.
- On `SIGINT`/`SIGTERM`, the server stops accepting connections, signals and waits for workers, then releases shared memory and IPC resources.

<div style="page-break-before: always; <br> "></div>

## 10. Team Information

- **GitHub repository:** [ZipkxLee/robot-lease-system](https://github.com/ZipkxLee/robot-lease-system)

| Member | Student ID | Class | Responsibility |
|---|---|---|---|
| 唐于田 | 115C75020 | First-year cybersecurity master's | Server and client documentation: communications protocol, encryption |
| 高胤宸 | 115C75010 | First-year cybersecurity master's | Server and client documentation: communications protocol, encryption |
| 李冠伯 | 115C75034 | First-year cybersecurity master's | System design documentation: ROS 2, RViz, system and interface design |
| 陳思宥 | 115C75027 | First-year cybersecurity master's | Test documentation: stress testing, disconnection and reconnection |

The table records team responsibilities; <br>  consult actual GitHub commit/PR history separately.

<div style="page-break-before: always; <br> "></div>

## 11. Verification Scope

- `protocol_wire_helpers`: CRC and protocol numeric encoding/decoding.
- `socket_timeout_configuration`: verifies `SO_RCVTIMEO` and `SO_SNDTIMEO` are set to 5000 ms and that slow byte-by-byte transmission expires under one I/O deadline.
- `lease_service_integration`: verifies 20 charging stations, 15 corridors, boundary and invalid indices, robot power-state flags, lease policies, TTL and 100-way contention.
- ROS 2 build: verifies the simulator, visualizer, RViz panel and shared protocol headers can be built and installed with colcon.
