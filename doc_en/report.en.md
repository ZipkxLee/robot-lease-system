# Final Project Report: Multi-Robot Charging Station and Critical Corridor Lease Scheduling System

[繁體中文](../doc_tw/report.md)

> This report is based on the [final project specification](./project-specification.en.md) and current source code. Read it alongside the [architecture description](./project-architecture.en.md) and [README](../README.md). Code blocks are selected excerpts, not complete programs that can be compiled independently.

| Item | Details |
|---|---|
| Course, team | To be completed |
| Project | Multi-Robot Charging Station and Critical Corridor Lease Scheduling System |
| Members and student IDs | 唐于田 (115C75020), 高胤宸 (115C75010), 李冠伯 (115C75034), 陳思宥 (115C75027); <br>  all first-year cybersecurity master's students |
| GitHub repository | https://github.com/ZipkxLee/robot-lease-system |
| Report updated | 2026-12-16; <br>  formal submission date to be completed |
| Test environment | WSL2 Ubuntu 24.04.1 LTS on Windows; <br>  Intel Core i9-13900H, 4 CPUs and 3.8 GiB memory visible to WSL; <br>  ROS 2 Jazzy |
| Tool versions | CMake 3.28.3, Python 3.12.3, Node.js 18.20.8, Docker 28.5.1, Compose 2.40.3-desktop.1 |

Section 9 distinguishes the isolated tests run in this session from the earlier Docker fleet demo; <br>  numbers describe only the respective conditions. Full output not yet saved, formal submission information and screenshots still need to be added. Report text cannot replace execution evidence.

<div style="page-break-before: always; <br> "></div>

## 1. Project Goals and Application Scenario

This project implements a high-concurrency client-server network service that demonstrates resource scheduling with a multi-robot restaurant delivery scenario. It manages charging station and critical corridor leases: robots must acquire a lease before using a controlled resource and release it afterward; <br>  leases expire after disconnection or failure to renew.

C is used for the multi-process server, shared library and multi-threaded stress client. ROS 2 Jazzy and RViz2 display the virtual fleet. Clients and server use the custom **LSv1 binary protocol** over TCP protected by TLS 1.3, not HTTP or WebSocket.

Service logic:

1. Robots report position, battery level and power state.
2. The server enforces exclusive charging stations and corridor capacity, processing requests, renewals, releases and expiry.
3. By default 100 virtual robots are divided into 10 service zones, each with 10 robots and two chargers.
4. Robots stop near tables to simulate deliveries; <br>  when low on battery they wait near a charger in their zone.
5. A separate C stress client uses multiple threads to simulate concurrent requests and collect performance statistics.

**Scope:** Delivery consists of virtual positions and stops; <br>  there are no real orders, food transport, physical robots, sensors or physics simulation. RViz does not show real restaurant equipment. Avoidance and yielding can reduce congestion but do not guarantee that all deadlocks can be resolved.

<div style="page-break-before: always; <br> "></div>

## 2. Final Specification and Implementation

| Requirement | Project design | Main evidence |
|---|---|---|
| Multi-threaded client, stress testing with at least 100 concurrent connections | C client uses pthreads and supports 100 or more worker threads; <br>  a separate integration test has 100-way contention | [client.c](../part2_stress_client/src/client/client.c), [integration.py](../part1_server_common/tests/integration.py) |
| Multi-process server | Master accepts connections and `fork()`s workers | [server.c](../part1_server_common/src/server/server.c) |
| IPC and synchronization | Anonymous shared memory stores state, protected by a process-shared robust mutex | [server.c](../part1_server_common/src/server/server.c) |
| Custom application protocol, no HTTP/WebSocket | LSv1 custom header, payload, OpCode and CRC over TCP/TLS | [protocol.h](../part1_server_common/include/lease/protocol.h), [protocol.c](../part1_server_common/src/common/protocol.c) |
| Shared static or dynamic library | `lease_common` builds as `.so` for the C server, client and ROS nodes | [CMakeLists.txt](../CMakeLists.txt) |
| Actual business logic | Charging station and corridor leases and robot state | [server.c](../part1_server_common/src/server/server.c) |
| Security | TLS 1.3, mutual HMAC-SHA-256 authentication, CRC and credential permissions | [tls.c](../part1_server_common/src/common/tls.c), [auth.c](../part1_server_common/src/common/auth.c) |
| Reliability | Heartbeats, reconnection, request timeouts, lease TTL and graceful shutdown | [server.c](../part1_server_common/src/server/server.c), [fleet simulator](../part3_ros2_visualization/lease_rviz/src/lease_rviz_fleet_simulator.cpp) |
| Team roles, GitHub and build | Three source workspaces; <br>  CMake, Make and colcon; <br>  roles and repository documented | [README](../README.md), [Makefile](../Makefile) |
| Security and reliability runtime screenshots | Section 10 reserves screenshot locations; <br>  section 9 records test results | **Screenshots still required** |

This table describes design and verification methods, not a guarantee of success in every environment. See section 9 for actual coverage; <br>  save raw output and add screenshots before submission.

<div style="page-break-before: always; <br> "></div>

## 3. Overall System Design

### 3.1 Components and Data Flow

```text
                  pthread stress client (IDs 1–100)
                              │
                              │ TLS 1.3 + LSv1/TCP
                              ▼
Virtual fleet (default IDs 101–200) ──► lease_server master
   One persistent connection each        │ accept / fork
   Reports status, requests leases      ├── Worker A ──┐
                                        ├── Worker B ──┼── Shared ledger
                                        └── Worker ... ┘   mmap + robust mutex
                                                                │
                                      GET_SYSINFO snapshot ◄────┘
                                              │
                                      lease_visualizer
                                              │ ROS MarkerArray
                                              ▼
                                      RViz2 + control panel
                                              │
                                   ROS topic power commands
                                              ▼
                                        Fleet simulator

Browser ── local HTTP ──► Node.js demo platform ──► existing lease_server
                                  └──► restricted tcpdump / tshark capture tool
```

Server state is the authoritative source; <br>  the visualizer **periodically polls** snapshots rather than receiving broadcasts. The RViz control panel operates leases and queries state over the network; <br>  manual power-off, reboot and rescue reset are sent to the simulator via a ROS topic.

Browser HTTP is only for the local demo interface. Robot, stress-client and observer application communication with the server remains LSv1 over TLS 1.3, not HTTP. The demo and fleet use the same existing server, but packet capture and negative tests must be interpreted separately (section 9.3).

### 3.2 Three Workspaces

| Workspace | Main programs | Technical responsibility |
|---|---|---|
| [part1_server_common](../part1_server_common/) | `src/common/`, `src/server/server.c`, `include/lease/`, `tests/` | Shared socket, protocol and authentication library; <br>  multi-process server, IPC, leases and tests |
| [part2_stress_client](../part2_stress_client/) | `src/client/client.c` | pthread concurrent requests, load testing and statistics |
| [part3_ros2_visualization](../part3_ros2_visualization/) | `lease_rviz/`, `rviz/` | Fleet/map simulation, routing, avoidance, visualizer and RViz panel |
| Shared build/deployment | [CMakeLists.txt](../CMakeLists.txt), [Makefile](../Makefile), [docker](../docker/) | C and ROS 2 builds, tests and Compose deployment |
| Demo and verification | [demo](../demo/) | Local verification page, test procedures, packet summaries and optional fleet TLS decryption tool |

Team documentation and testing may span workspaces; <br>  consult actual GitHub commit/PR history separately:

| Member | Student ID | Class | Responsibility |
|---|---|---|---|
| 唐于田 | 115C75020 | First-year cybersecurity master's | Server/client documentation: communications protocol, encryption |
| 高胤宸 | 115C75010 | First-year cybersecurity master's | Server/client documentation: communications protocol, encryption |
| 李冠伯 | 115C75034 | First-year cybersecurity master's | System design documentation: ROS 2, RViz, system and interface design |
| 陳思宥 | 115C75027 | First-year cybersecurity master's | Testing documentation: stress testing, disconnection/reconnection |

<div style="page-break-before: always; <br> "></div>

## 4. Part One: Shared Library, Custom Protocol and Server

### 4.1 Shared Library and Build

`lease_common` centralizes packet encoding/decoding, sockets, TLS, HMAC authentication and logging. Server, stress client and ROS nodes reuse the same interfaces instead of independently defining packet formats.

Excerpt from [CMakeLists.txt](../CMakeLists.txt):

```cmake
add_library(lease_common SHARED
  part1_server_common/src/common/auth.c
  part1_server_common/src/common/protocol.c
  part1_server_common/src/common/socket.c
  part1_server_common/src/common/tls.c
  part1_server_common/src/common/log.c
)
```

`SHARED` produces a dynamic library. Root CMake also links it to `lease_server` and `lease_client`; <br>  the ROS package links the same library separately.

### 4.2 LSv1 Packet Design

TCP is a byte stream and does not guarantee a complete packet per read. LSv1 uses a fixed **20-byte header**, then reads the payload according to its length. Integers are big-endian and coordinates use IEEE-754 binary32. Shared definitions limit header and payload size.

| Offset | Length | Field | Purpose |
|---:|---:|---|---|
| 0 | 4 | Magic | `0x4c534531`, identifying `LSE1` |
| 4 | 1 | Version | Currently 1 |
| 5 | 1 | OpCode | Authentication, leases, status, etc. |
| 6 | 2 | Flags | Bit 0 marks a response |
| 8 | 4 | Request ID | Matches requests and responses |
| 12 | 4 | Payload length | Body length, maximum 32 KiB |
| 16 | 4 | CRC-32 | Checks first 16 header bytes and payload |

| OpCode | Operation | Request body summary | Successful response summary |
|---:|---|---|---|
| 1 | `AUTH` | Step 1: `u32` ID, `u32` key ID, 32-byte client nonce; <br>  step 2: same ID/key ID, 32-byte client proof | Server nonce, then server proof |
| 2 | `REQUEST_LEASE` | Resource type `u8`, index `u8`, TTL `u16` | Status, lease ID, expiration |
| 3 | `RENEW_LEASE` | Lease ID `u64`, TTL `u16` | Status, new expiration |
| 4 | `RELEASE_LEASE` | Lease ID `u64` | Status |
| 5 | `STATUS` | `u32` robot ID, `u8` battery, `u8` power state, 2 reserved bytes, `f32` x and y | Status |
| 6 | `HEARTBEAT` | Empty | Status |
| 7 | `GET_SYSINFO` | Empty | Status, counters and robot/resource snapshots |

Successful responses begin with `u32 Status`; <br>  `GET_SYSINFO` then returns robot count, resource count, total requests and fixed-length records. A corridor resource record represents only one holder; <br>  consult robot records for complete ownership. Exact definitions are in the [README protocol section](../README.md#custom-protocol-lsv1).

Header encoding excerpt from [protocol.c](../part1_server_common/src/common/protocol.c):

```c
  ls_put_u32(header, LS_MAGIC); <br> 
  header[4] = LS_VERSION; <br> 
  header[5] = opcode; <br> 
  ls_put_u16(header + 6, flags); <br> 
  ls_put_u32(header + 8, request_id); <br> 
  ls_put_u32(header + 12, payload_len); <br> 
  ls_put_u32(header + 16, checksum); <br> 
```

The sender encodes and calculates CRC, then sends header and payload separately. The receiver checks magic, version, length and CRC. Exact I/O uses a monotonic deadline so small partial reads do not extend the wait indefinitely. CRC detects accidental corruption; <br>  it is **not** encryption or authentication. See the [README protocol section](../README.md#custom-protocol-lsv1) for exact body formats.

### 4.3 Multi-Process Server and IPC Shared Ledger

The master creates a listening socket and starts a worker for each accepted connection. Workers perform TLS handshakes and process requests. They are separate processes but inherit the same shared-memory mapping for robot states, leases, credentials and counters.

Shared-memory and lock excerpts from [server.c](../part1_server_common/src/server/server.c):

```c
  state = mmap(NULL, sizeof(*state), PROT_READ | PROT_WRITE,
               MAP_SHARED | MAP_ANONYMOUS, -1, 0); <br> 
```

```c
    mutex_error = pthread_mutexattr_setpshared(&mutex_attributes, PTHREAD_PROCESS_SHARED); <br> 
```

```c
    mutex_error = pthread_mutexattr_setrobust(&mutex_attributes, PTHREAD_MUTEX_ROBUST); <br> 
```

`MAP_SHARED` gives parent and children a shared ledger; <br>  `PTHREAD_PROCESS_SHARED` permits the same mutex across processes. The robust mutex detects an owner that died while holding the lock. On `EOWNERDEAD`, the program clears uncertain leases and connection state, then marks the mutex consistent, avoiding retention of unconfirmed resource occupancy.

Connection handling excerpt from [server.c](../part1_server_common/src/server/server.c):

```c
    pid_t child = fork(); <br> 
    if (child == 0) {
      close(listener_fd); <br> 
      listener_fd = -1; <br> 
```

The child then configures socket timeouts, establishes TLS and runs `serve_client`; <br>  the parent closes its client descriptor and records the child. On `SIGINT`/`SIGTERM`, the server stops accepting new connections, signals and waits for workers, then releases the mutex and shared memory.

### 4.4 Lease Contention and Capacity

| Type | Count / indices | Capacity each | Lease slots |
|---|---|---:|---:|
| Charging stations | 20, `0..19` | 1 | 20 |
| Critical corridors | 15, `0..14` | 5 | 75 |
| Demo charging station | 1, `20` | 1 | 1 |
| Demo corridor | 1, `15` | 5 | 5 |
| Total | **37 resources** | — | **101 lease slots** |

`GET_SYSINFO.resource_count` is 37; <br>  101 is the internal number of slots used to store holders' leases. The two demo resources allow ID `512` and test IDs `601..700`; <br>  test IDs cannot use fleet resources.

Lease-request excerpt from [server.c](../part1_server_common/src/server/server.c):

```c
  uint64_t now = monotonic_ms(); <br> 
  expire_leases_locked(now); <br> 
  const size_t capacity = resource_capacity(type, index); <br> 
  shared_lease *lease = NULL; <br> 
  enum ls_status result = LS_STATUS_BUSY; <br> 
```

Steps:

1. Check resource type, index and TTL; <br>  current TTL range is 2–30 seconds.
2. Lock shared state, clear expired leases and determine capacity.
3. Check whether the robot holds another resource, then find its existing lease or a free slot.
4. Allocate/update lease ID and expiry and record robot state if a slot is available; <br>  otherwise respond `BUSY`.
5. Unlock, respond and write an audit event. The holder can later renew or release.

Expiry cleanup is triggered by lease request, renewal/release, snapshot and similar operations, not a separate background scheduler. Expiry uses a monotonic clock so wall-clock changes do not affect TTL. A robot holds at most one resource at a time, avoiding holding one while waiting for another; <br>  this does not eliminate all map traffic congestion.

### 4.5 Authentication, Encryption and Reliability

**TLS 1.3** protects the entire LSv1 connection; <br>  the client validates the server certificate and hostname/IP against the specified CA. **HMAC-SHA-256 challenge-response** authenticates identity and permissions using per-robot keys, with distinct client and server domain labels. OpenSSL generates secure nonces and proofs are compared in constant time.

Mutual proof excerpts from [auth.c](../part1_server_common/src/common/auth.c):

```c
  return auth_proof(credential, "LSv1 HMAC client auth v1", client_nonce,
                    server_nonce, proof); <br> 
```

```c
  return auth_proof(credential, "LSv1 HMAC server auth v1", client_nonce,
                    server_nonce, proof); <br> 
```

The labels prevent client and server proofs from being treated as interchangeable. Credential administration supports generation, ID-limited export and rotation. The server reloads on `SIGHUP` and writes events to a restricted audit file. Real deployments must protect private keys, restrict file permissions and configure a firewall as appropriate.

The fleet sends a heartbeat every 2 seconds, reports state every 500 ms, and renews held leases every 10 seconds, with a default TTL of 30 seconds. On connection failure it reconnects and authenticates; <br>  the server can reclaim expired leases during subsequent processing. Timeouts and reconnection reduce failure impact but do not guarantee network availability.

<div style="page-break-before: always; <br> "></div>

## 5. Part Two: Multi-Threaded Stress Client

### 5.1 Concurrency and Request Flow

Each pthread represents one stress worker. After creating workers, the main thread broadcasts a condition variable to reduce start-time differences. Each iteration connects and performs authentication, heartbeat, lease request and status reporting; <br>  if it acquires a lease it also renews and releases it before closing.

Synchronized-start excerpt from [client.c](../part2_stress_client/src/client/client.c):

```c
  pthread_mutex_lock(&start_mutex); <br> 
  start_workers = 1; <br> 
  pthread_cond_broadcast(&start_condition); <br> 
  pthread_mutex_unlock(&start_mutex); <br> 
  for (unsigned i = 0; <br>  i < created; <br>  ++i) pthread_join(threads[i], NULL); <br> 
```

Workers wait on `start_condition` until the broadcast; <br>  actual socket connection times still depend on OS scheduling and network conditions. A full resource returning `BUSY` is a valid contention outcome, not a transport failure.

### 5.2 Metrics and Interpretation

| Metric | Meaning in this program |
|---|---|
| `threads`, `iterations` | Requested threads and iterations per thread |
| `completed`, `failed` | Successful and failed cycles; <br>  do not ignore failures when interpreting throughput |
| `cycles/s` | Successful cycles divided by overall runtime |
| `requests/s` | Client-recorded request count divided by runtime; <br>  two AUTH requests are counted in advance, so this is not the number actually received or successfully handled by the server |
| `avg_latency`, `p95` | Mean and 95th percentile of complete cycle time, including connection, authentication, requests and failed cycles; <br>  not individual packet latency |

Calculation excerpt from [client.c](../part2_stress_client/src/client/client.c):

```c
  qsort(latencies_ms, latency_count, sizeof(*latencies_ms), compare_double); <br> 
  double average = 0; <br> 
  for (size_t i = 0; <br>  i < latency_count; <br>  ++i) average += latencies_ms[i]; <br> 
  if (latency_count) average /= (double)latency_count; <br> 
  size_t p95_index = latency_count ? (latency_count * 95 + 99) / 100 - 1 : 0; <br> 
```

Record environment, thread and iteration counts, service load and repetitions. The [README](../README.md) shows `--threads 100 --iterations 10`; <br>  additional threads require corresponding credentials and non-overlapping fleet IDs. Section 9.2 reports one isolated-server `100 × 2` run, not performance under actual fleet load.

<div style="page-break-before: always; <br> "></div>

## 6. Part Three: ROS 2 Fleet Simulation and RViz

### 6.1 Map and Service Zones

The map spans `x=-30..30`, `y=-10..10` meters, with 0.25-meter grid resolution, 56 table-and-chair sets, 15 Y-axis-parallel corridors and 20 charging stations. It is divided left-to-right into 10 zones; <br>  robot centers retain a 0.30-meter margin from zone boundaries.

Assignment excerpt from [fleet_map.hpp](../part3_ros2_visualization/lease_rviz/include/lease_rviz/fleet_map.hpp):

```cpp
inline constexpr std::size_t service_zone_for_robot(std::size_t ordinal) {
  return ordinal % kServiceZoneCount; <br> 
}

inline constexpr std::size_t service_charger(std::size_t zone,
                                              std::size_t side) {
  return zone + side * kServiceZoneCount; <br> 
}
```

`ordinal = robot_id - first_robot_id`; <br>  the default first ID is 101. For zero-based `zone`:

- The robot's zone is `ordinal % 10`; <br>  default IDs `101, 111, …, 191` belong to zone 1.
- Its chargers are `zone` and `zone + 10`; <br>  zone 1 uses `0, 10`.
- Fleet size and starting ID can be changed. With other than 100 robots there may not be exactly 10 per zone, and selected IDs need credentials.

The simulator enforces service zones; <br>  the server does not enforce them as authorization rules for arbitrary clients.

### 6.2 A* Routing and Obstacle Avoidance

The simulator converts start and goal to grid coordinates, restricted to the assigned zone. Other robots can be treated as dynamic obstacles. Search uses four-direction movement, unit step cost and Manhattan-distance heuristic.

A* excerpt from [lease_rviz_fleet_simulator.cpp](../part3_ros2_visualization/lease_rviz/src/lease_rviz_fleet_simulator.cpp):

```cpp
        const int next_cost = costs[current] + 1; <br> 
        if (next_cost >= costs[next]) continue; <br> 
        costs[next] = next_cost; <br> 
        parents[next] = current; <br> 
        open.emplace(next_cost + manhattan_distance(next, goal), next); <br> 
```

Checks include tables, fixed facilities, boundaries and safe robot spacing. During movement the segment is checked again for obstacles and proximity. Adjacent robots maintain at least 0.60 meters; <br>  if blocked, they first replan and then try yielding. With no safe path they stop instead of crossing obstacles.

Delivery targets are valid stopping points near tables in the zone; <br>  robots stop for 2 seconds. When start and goal are on the same side of the central controlled area, routes avoiding it are preferred. If crossing is required, entry, crossing and exit segments are planned; <br>  the robot acquires a corridor lease at entry and releases it after exit.

### 6.3 Battery, Charging and Waiting

Parameter excerpt from [lease_rviz_fleet_simulator.cpp](../part3_ros2_visualization/lease_rviz/src/lease_rviz_fleet_simulator.cpp):

```cpp
constexpr uint16_t kLeaseTtlSeconds = 30; <br> 
constexpr auto kStatusPeriod = std::chrono::milliseconds(500); <br> 
constexpr auto kRetryPeriod = std::chrono::milliseconds(500); <br> 
constexpr auto kRenewPeriod = std::chrono::seconds(10); <br> 
constexpr auto kWorkerPeriod = std::chrono::milliseconds(100); <br> 
constexpr double kLowBatteryPercent = 40.0; <br> 
```

1. Below 40% battery, interrupt delivery and select a station in the assigned zone; <br>  if already crossing a corridor, complete that flow first.
2. Without holding a charger lease, move to its waiting area, 0.70–1.40 meters away.
3. Wait there without consuming battery, periodically checking the route and requesting the lease.
4. Once leased, travel to the charger. The default charging rate is 10% per second; <br>  release when full and plan the next delivery.
5. If blocked for a long time en route, release the held lease and wait again to avoid occupying a station the robot cannot reach.

Normal movement consumes 0.2% battery per second by default; <br>  ordinary blocked waiting consumes less. On depletion the robot reports state, stops and disconnects. This software battery model is not a real charging curve.

### 6.4 Visualizer and RViz Control Panel

`lease_visualizer` connects with snapshot permission, periodically sends `GET_SYSINFO`, and publishes the resulting state as `visualization_msgs/MarkerArray` on `lease_markers`. RViz displays the map, zones, robots and lease state.

Publisher and timer excerpt from [lease_visualizer.cpp](../part3_ros2_visualization/lease_rviz/src/lease_visualizer.cpp):

```cpp
    publisher_ = create_publisher<visualization_msgs::msg::MarkerArray>(
        "lease_markers", rclcpp::QoS(10)); <br> 
    timer_ = create_wall_timer(std::chrono::milliseconds(period_ms),
                               std::bind(&LeaseVisualizer::poll_and_publish, this)); <br> 
```

`LeaseControlPanel` is a Qt/RViz plugin. Normal network operations run in the background using `QtConcurrent` so synchronous requests do not block the interface. Power operations publish `[robot_id, command]` for the simulator.

Power command excerpt from [lease_control_panel.cpp](../part3_ros2_visualization/lease_rviz/src/lease_control_panel.cpp):

```cpp
  std_msgs::msg::UInt32MultiArray message; <br> 
  message.data = {static_cast<uint32_t>(robot_id_->value()), command}; <br> 
  power_command_publisher_->publish(message); <br> 
```

Commands are `1=manual power off`, `2=reboot`, `3=rescue reset`. Sending a message only means the control side published it; <br>  observe later state to confirm processing.

<div style="page-break-before: always; <br> "></div>

## 7. Typical Operation Sequences

### 7.1 Charging Station Lease

```text
Fleet simulator           lease_server                  Visualizer / RViz
    │                          │                               │
    │ TCP + TLS 1.3            │                               │
    │ Mutual HMAC auth         │                               │
    │──── STATUS ─────────────►│ Record position, battery      │
    │ Move to waiting area     │                               │
    │──── REQUEST_LEASE ──────►│ Lock, expire, check capacity  │
    │◄─── OK / BUSY ───────────│                               │
    │ OK: go charge            │◄──────── GET_SYSINFO ─────────│
    │──── RENEW_LEASE ────────►│                               │
    │ RELEASE when full ──────►│ Release lease                 │
    │                          │                               │
```

If the station is busy the client waits and retries. If disconnected without releasing, the server reclaims an expired lease during later operations.

### 7.2 Corridor Lease

Before crossing the central controlled area, the robot moves to the corridor entrance and requests it. On success it crosses, exits and releases the lease. Each corridor permits up to five leases, but actual simultaneous movement is also constrained by geometry and the 0.60-meter safe distance. Same-side deliveries that do not enter the controlled area need no corridor lease.

<div style="page-break-before: always; <br> "></div>

## 8. Build and Docker Deployment Design

- **Native build:** `make ros` builds the C programs and shared library, then the ROS package with colcon. See [README](../README.md) for dependencies, credentials and startup order.
- **Container build:** [Dockerfile](../docker/Dockerfile) installs build and RViz dependencies in a ROS Jazzy image, copies the three workspaces and builds them.
- **Compose roles:** [docker-compose.yml](../docker/docker-compose.yml) defines `lease-server`, `lease-rviz-fleet` and on-demand `lease-client-bench`. Fleet starts after the server passes its health check.
- **Port and GUI:** Compose uses a dedicated bridge and publishes only host `127.0.0.1:17077`; <br>  fleet shares the server network namespace. RViz uses X11/WSLg. Inside the container the server listens on `0.0.0.0`, so containers on the same Docker network can also connect but must pass TLS and authentication.
- **Credential isolation:** Roles mount only required credentials; <br>  TLS private keys and audit data must not be committed. See the [Docker guide](./docker-deployment-guide.en.md) for setup and troubleshooting.
- **Decryption demo:** The image includes fixed-purpose capture tools, tcpdump and tshark; <br>  Compose provides restricted `/run/lease-debug` tmpfs. `LEASE_DEMO_KEYLOG` is empty by default; <br>  session secrets are logged only if deliberately enabled and the protected key file exists. See section 9.3 for risks.
- **Health-check limit:** Compose checks only whether the TCP port accepts connections. `healthy` does not mean TLS, authentication, leases and fleet behavior all passed.

<div style="page-break-before: always; <br> "></div>

## 9. Verification Design and Results

### 9.1 Automated Tests

The following ran on 2026-12-16 in the WSL environment listed above, using existing build artifacts without rebuilding in this round. `test_runner.py` contains both real isolated-server tests and mocks; <br>  mocks do not imply that actual Docker services were operated. C tests and `test_runner.py` ran separately so their isolated servers did not interfere with process observation.

| Test | Focus | Result in this run |
|---|---|---|
| `protocol_wire_helpers` | CRC and numeric protocol encoding/decoding | Passed |
| `socket_timeout_configuration` | Socket timeouts and slow-transfer deadlines | Passed |
| `hmac_credentials` | HMAC and credential behavior | Passed |
| `lease_service_integration` | TLS/authentication, leases, TTL, permissions, state and 100-way contention | Passed; <br>  CTest total 4/4, 13.75 s |
| `fleet_map`, `fleet_traffic`, `charging_zones` | Map, zones, collision and waiting-area geometry | Passed 3/3 |
| `charging_queue` | Charging waits and leases with isolated server/fleet | Not run this time |
| `service_zones` | 100 connections, positions, zone deliveries and observed charging lease ownership | Not run this time |
| `test_runner.py` | Demo scenarios, isolated server, control and failure recovery; <br>  some mocks | Passed 15/15, 13.227 s |
| `test_server.js` | Local HTTP request checks and decrypted table display | Passed 2/2 |
| `test_decrypt_capture.py` | Stream direction, segmented reassembly, authentication redaction and invalid data | Unit tests 3/3 passed; <br>  integration test requiring an isolated root container skipped this time |

The 100-way corridor contention test uses a barrier and expects exactly five `OK` and 95 `BUSY`; <br>  see [integration.py](../part1_server_common/tests/integration.py). `service_zones` observes at least 30 seconds and checks delivery and charging in 10 zones. Even a pass cannot prove that long-running congestion never occurs.

Before reproducing these tests or running the full ROS tests, build and configure the environment as described in [README](../README.md). Run sequentially from the project root in Linux/WSL Bash to avoid interference:

```bash
ctest --test-dir build --output-on-failure
python3 -E -B -m unittest discover -s demo -p 'test_runner.py' -v
python3 -E -B -m unittest discover -s demo -p 'test_decrypt_capture.py' -v
node --test demo/test_server.js
source /opt/ros/jazzy/setup.bash
source ros2_ws/install/setup.bash
ctest --test-dir ros2_ws/build/lease_rviz -R 'fleet_map|fleet_traffic|charging_|service_zones' --output-on-failure
```

Full ROS tests can consume CPU and network resources; <br>  ensure they do not disturb other users. Save complete output, environment and failures separately. This table is not a tamper-proof record.

### 9.2 Measured Results

The following single observations came from the isolated-server `test_runner.py` test on 2026-12-16. It used temporary credentials, a random local port and demo resources; <br>  it was **not** a stress test of the actual server with an RViz fleet connected, nor a repeated statistical study.

| Experiment | Conditions | Single-run result |
|---|---|---|
| Concurrent stress | 100 threads, 2 cycles each, demo resources | 200 completed, 0 failed; <br>  0.964 s; <br>  207.49 cycles/s, 1062.34 requests/s; <br>  mean 400.61 ms, p95 543.90 ms |
| Charger contention | 100 contenders, demo station `20` | 1 `OK`, 99 `BUSY` |
| Corridor contention | 100 contenders, demo corridor `15` | 5 `OK`, 95 `BUSY` |
| TTL reclamation | 2-second TTL; <br>  first ID acquires and waits for expiry, another ID requests | Second ID acquired the lease; <br>  precise reclamation latency not separately measured |
| Security and reliability | TLS, invalid CRC/HMAC, cross-connection replay, role permissions, reconnection | Isolated test passed; <br>  invalid HMAC/replay returned `UNAUTHENTICATED=3`, unauthorized operations returned `FORBIDDEN=7` |

Stress output excerpt:

```text
threads=100 iterations=2 completed=200 failed=0 requests=1024
elapsed=0.964s throughput=207.49 cycles/s 1062.34 requests/s avg_latency=400.61ms p95=543.90ms
```

`BUSY` is an expected full-capacity result and does not count as a failed cycle. See section 5.2 for `requests/s` and latency definitions. Claims about performance under an actual fleet require its load, conditions, repeated measurements and raw output.

### 9.3 Interactive Demo and Fleet Packet Evidence

The [demo](../demo/) Node.js local website defaults to `http://127.0.0.1:3000` and connects to the existing `127.0.0.1:17077` server. Nine tabs cover live snapshots, IPC, resource contention, security, reliability, stress, controlled operations, architecture and packet decryption. They display actual commands, process output, relevant source and available audit events. Displayed source does not prove it matches the binary; <br>  timestamps and output are not tamper-proof.

Ordinary tests use dedicated IDs `601..700` and demo resources and add server load, connections and audit records. Controlled operations use ID `512` to request demo station `20` or corridor `15` with a 20-second TTL; <br>  they do not move fleet robots. Reconnecting after disconnection is not equivalent to testing automatic fleet reconnection. Docker shutdown testing needs confirmation, interrupts service, clears leases and attempts recovery; <br>  native mode does not support this button.

#### Packet Summary Without Decryption

“Protocol and Security” and “Architecture and Custom Protocol” first confirm the fleet is online, then capture TCP `17077` in the same server network namespace for up to 5 seconds or 100 packets. This port-filtered tcpdump summary alone cannot identify robot IDs, reveal LSv1 inside TLS or verify CRC/HMAC. Capture precedes subsequent test requests and cannot be presented as their packets. Invalid CRC/HMAC tests separately send requests to the same server. An observer's negotiated TLS version applies only to its own connection.

#### Optional Fleet TLS Decryption Demo

“Fleet Packet Decryption” is a separate, disabled-by-default demo:

1. A snapshot-authorized observer checks the target server and fleet. Docker mode also checks the Compose published port, server/fleet network namespace and demo configuration.
2. Docker mode stops the fleet, starts the fixed-purpose capture tool and restarts the fleet to capture new TCP/TLS handshakes and traffic; <br>  it does not restart the server. In native mode manually stop the fleet first and start it during capture after pressing the button.
3. A server with `LEASE_DEMO_KEYLOG` enabled records session secrets for new connections while the protected key file exists. After tcpdump captures traffic, tshark decrypts and reassembles TLS streams for LSv1 parsing.
4. Only connections whose captured server AUTH response succeeded and whose ID is `1..500` are displayed. The page shows direction, OpCode, request ID, header, payload summary and recalculated CRC. AUTH nonces/proofs are redacted; <br>  other payloads show at most 128 bytes. Full pcaps and session secrets are not sent to the website.
5. Session secrets and pcaps are stored only in restricted tmpfs/ramfs, cleaned after success or failure, with additional delayed cleanup. The tool attempts to restore the Docker fleet on failure; <br>  a snapshot checks recovery afterward.

Capture is limited to 30 seconds or 10,000 TCP packets, analyzing at most the first 150 new connections. The page shows at most eight AUTH and 40 other LSv1 messages. Frame and time refer to the connection's TCP SYN, not each LSv1 message's send time; <br>  one message can span packets. Loss, missed handshakes or truncation can cause omissions. AUTH success is the server response, **not an independent HMAC recalculation**.

In an earlier demo against the actual Docker server and 100-robot fleet, **100 authenticated connections and 2,310 LSv1 messages were captured/decrypted; <br>  48 were displayed**. Recalculated CRCs matched for the 48 displayed messages, eight displayed AUTH contents were redacted, and the post-capture snapshot returned to 100 connected robots. This is a single-run summary, not a full packet archive or proof of every connection's security. Full raw output and screenshots still need to be saved. Native fleet decryption has only been mock-tested in this round, not tested with an actual native fleet.

**Operation and risk:** See [Enable the Fleet Packet Decryption Demo](../README.md#enable-the-fleet-packet-decryption-demo) for setup, credentials and shutdown. Docker requires the same Compose project, `DEMO_CAPTURE_MODE=docker` and `LEASE_DEMO_KEYLOG=/run/lease-debug/tls.keys`. Initial enablement and disablement require redeploying server/fleet and clearing leases; <br>  every capture temporarily interrupts the fleet, and leases may expire. Session secrets can decrypt corresponding connections and tmpfs may enter swap. The website binds locally but has **no login**; <br>  others able to access the local interface can see results. Disable key logging after the demo. Do not publish credentials, private keys, session secrets, full packets or sensitive screenshots.

<div style="page-break-before: always; <br> "></div>

## 10. Implementation Screenshots and Demo Evidence

This section reserves image locations. Run the project and replace them with **your own** screenshots. Suggested location: create an `images/` directory in this report's `doc_en/` directory and link relatively. Example Markdown; <br>  replace the filename with the actual image:

```markdown
![Figure 1: Project build result](./images/build.png)
```

Before capturing, redact secrets, TLS private keys, credential contents, personal data and unnecessary host information. Do not upload private keys or sensitive logs to GitHub.

### Figure 1: Build and Automated Tests

**Insert image here.** Show C/ROS builds and CTest results, including test names, pass counts and environment. Do not claim tests marked not run in section 9.1 passed.

Caption / result: to be completed.

### Figure 2: 100-Thread Stress Test

**Insert image here.** Show thread count, completed/failed cycles, throughput, mean latency and p95; <br>  record conditions and whether the server was isolated or the existing fleet server.

Caption / result: to be completed.

### Figure 3: Multi-Process and Shared Resources

**Insert image here.** Show the server and worker processes you started and server startup logs, with the shared ledger and lock explained. A screenshot alone cannot prove all IPC correctness.

Caption / result: to be completed.

### Figure 4: Corridor Capacity and Lease Contention

**Insert image here.** Show integration-test results or RViz corridor `usage/5` and explain the sixth request when full.

Caption / result: to be completed.

### Figure 5: Security

**Insert image here.** Show actual TLS 1.3, invalid CRC/HMAC, replay or permission-check output. Without enabling decryption, TLS traffic does not directly show plaintext LSv1 headers; <br>  negative test results are not decrypted contents of the ordinary packet summary.

Caption / result: to be completed.

### Figure 6: Reliability

**Insert image here.** Demonstrate TTL reclamation, timeout/reconnection or graceful shutdown, with steps and measured results.

Caption / result: to be completed.

### Figure 7: RViz Fleet, Zones and Charging

**Insert image here.** Show the 10 service zones, tables, corridors, chargers, robot state and control panel; <br>  identify it as a software simulation.

Caption / result: to be completed.

### Figure 8: Docker Deployment

**Insert image here.** Show Compose service state, server `healthy`, fleet startup logs and RViz. If build failed, old container logs do not prove the new version started.

Caption / result: to be completed.

### Figure 9: Actual Fleet Packet Decryption

**Insert image here.** Show fleet decryption capture statistics, authenticated connection count, LSv1 fields, CRC calculations and AUTH redaction. The caption must state capture time, environment, display limits and the message-time limitation. Do not include session secrets or full pcaps. If using the single-run result in section 9.3, obtain its screenshot or rerun and record that run's actual values; <br>  do not represent a different run's screenshot as that result.

Caption / result: to be completed.

<div style="page-break-before: always; <br> "></div>

## 11. Limitations, Future Work and Conclusion

Service zones are currently assigned by simulator rules; <br>  the server's lease protocol does not restrict every client to a particular zone. Routing and avoidance are software models and cannot directly establish physical-robot localization, network delay or physical safety. Dense traffic can still have no temporarily safe yielding route. Packet decryption is only for trusted local demonstration; <br>  it needs new handshakes and sensitive session secrets and is not suitable as routine production monitoring.

Future work could include server-side zone authorization, real orders for task assignment, more complete multi-robot traffic coordination, or integration with physical robots and sensors. Performance and reliability claims should remain supported by reproducible tests and screenshots.

The project combines custom LSv1, a multi-process server, shared memory, a dynamic library, multi-threaded stress testing and ROS 2 fleet visualization. Leases, TTL, TLS and HMAC address resource contention, disconnection recovery, transport security and identity respectively. Isolated tests and one actual fleet decryption demo have been recorded; <br>  raw output, required remaining tests and report screenshots still need to be completed before submission.
