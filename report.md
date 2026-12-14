# 期末專案報告：多機器人充電樁與關鍵通道租約排程系統

> 本報告依 [期末專案規範](./期末專案規範.md) 與目前原始碼撰寫，搭配 [專案架構說明](./補齊專案架構.md)、[README](./README.md) 閱讀。程式碼區塊為重點摘錄，並非可獨立編譯的完整程式。

| 項目 | 內容 |
|---|---|
| 課程、組別 | 待填 |
| 專案名稱 | 多機器人充電樁與關鍵通道租約排程系統 |
| 組員與學號 | 唐于田（115C75020）、高胤宸（115C75010）、李冠伯（115C75034）、陳思宥（115C75027）；皆為資安碩一 |
| GitHub Repository | https://github.com/ZipkxLee/robot-lease-system |
| 報告日期 | 待填 |
| 使用環境 | 待填：作業系統、CPU、記憶體、ROS 2、Docker 版本 |

<div style="page-break-before: always;"></div>

## 1. 專案目標與應用情境

本專案實作高併發 Client-Server 網路服務，以餐廳中的多機器人送餐場景展示資源排程。系統管理充電樁及關鍵通道租約：機器人取得租約後才能使用受控資源，結束後主動釋放；若失聯或未續租，租約會到期。

系統以 C 語言建立多行程 Server、共用函式庫與多執行緒壓測 Client；以 ROS 2 Jazzy 和 RViz2 呈現虛擬車隊。Client 與 Server 使用自行定義的 **LSv1 二進位協定**，在 TLS 1.3 保護的 TCP 連線上傳輸，不使用 HTTP 或 WebSocket。

此專案具備下列服務邏輯：

1. 機器人回報位置、電量與電源狀態。
2. Server 控制充電樁獨占及通道容量，處理申請、續約、釋放與到期。
3. 預設 100 台虛擬機器人分為 10 個服務區，每區 10 台、兩座充電樁。
4. 機器人在區內桌旁停靠模擬送餐，低電量時前往區內充電樁附近等待。
5. 獨立的 C 壓測 Client 以多執行緒模擬併發請求並統計效能。

**範圍限制：**送餐為虛擬位置與停靠行為，沒有真實訂單、餐點載運、實體機器人、感測器或物理模擬；RViz 畫面不是實際餐廳設備。避障與讓行可以降低擁塞，但不保證所有路況都能解除僵持。

<div style="page-break-before: always;"></div>

## 2. 期末規範與實作對照

| 規範 | 本專案設計 | 主要依據 |
|---|---|---|
| Client 為 Multi-threaded，至少 100 併發連線壓測 | C Client 使用 pthread；可設定 100 個或更多工作執行緒；另有 100 路競爭整合測試 | [client.c](./part2_stress_client/src/client/client.c)、[integration.py](./part1_server_common/tests/integration.py) |
| Server 為 Multi-Process | Master 接受連線後 `fork()` Worker 處理 | [server.c](./part1_server_common/src/server/server.c) |
| IPC 與同步 | 匿名共享記憶體保存狀態，以 process-shared robust mutex 保護 | [server.c](./part1_server_common/src/server/server.c) |
| 自訂應用層協定，禁止 HTTP/WebSocket | LSv1 自訂 Header、Payload、OpCode、CRC；以 TCP/TLS 傳輸 | [protocol.h](./part1_server_common/include/lease/protocol.h)、[protocol.c](./part1_server_common/src/common/protocol.c) |
| 共用靜態或動態函式庫 | `lease_common` 編譯為 `.so`，由 C Server、Client 與 ROS 節點使用 | [CMakeLists.txt](./CMakeLists.txt) |
| 實際業務邏輯 | 充電樁、通道租約與機器人狀態管理 | [server.c](./part1_server_common/src/server/server.c) |
| 安全機制 | TLS 1.3、HMAC-SHA-256 雙向驗證、CRC 與憑證權限 | [tls.c](./part1_server_common/src/common/tls.c)、[auth.c](./part1_server_common/src/common/auth.c) |
| 可靠性機制 | Heartbeat、重新連線、請求逾時、租約 TTL、正常關閉 | [server.c](./part1_server_common/src/server/server.c)、[車隊模擬器](./part3_ros2_visualization/lease_rviz/src/lease_rviz_fleet_simulator.cpp) |
| 團隊分工、GitHub 與建置 | 原始碼分三個工作區，使用 CMake、Make、colcon；團隊分工及儲存庫資訊見文件 | [README](./README.md)、[Makefile](./Makefile) |
| 安全及可靠性執行截圖 | 本報告第 10 節保留圖片位置 | **待自行執行與補圖** |

本表描述程式設計與驗證方法，不等同保證所有環境均已通過測試。提交前仍須填寫實際測試結果與執行截圖。

<div style="page-break-before: always;"></div>

## 3. 整體系統設計

### 3.1 系統元件與資料流

```text
                  pthread 壓測 Client（ID 1–100）
                              │
                              │ TLS 1.3 + LSv1/TCP
                              ▼
虛擬車隊（預設 ID 101–200）───► lease_server Master
   每台一條持續連線              │ accept / fork
   回報狀態、申請租約            ├── Worker A ──┐
                                ├── Worker B ──┼── 共享帳本
                                └── Worker ... ┘   mmap + robust mutex
                                                        │
                              GET_SYSINFO 快照 ◄────────┘
                                      │
                              lease_visualizer
                                      │ ROS MarkerArray
                                      ▼
                              RViz2 + 控制面板
                                      │
                           ROS topic 電源控制命令
                                      ▼
                                車隊模擬器
```

Server 的狀態是權威資料來源；Visualizer **定期查詢**快照，不是 Server 主動廣播。RViz 控制面板可透過網路操作租約與查詢狀態；手動關機、重啟與救援重置則透過 ROS topic 傳給模擬器。

### 3.2 三個工作區

| 工作區 | 主要程式 | 技術責任 |
|---|---|---|
| [part1_server_common](./part1_server_common/) | `src/common/`、`src/server/server.c`、`include/lease/`、`tests/` | Socket、協定與認證共用函式庫；多行程 Server、IPC、租約、測試 |
| [part2_stress_client](./part2_stress_client/) | `src/client/client.c` | pthread 併發請求、負載測試與效能統計 |
| [part3_ros2_visualization](./part3_ros2_visualization/) | `lease_rviz/`、`rviz/` | 車隊與地圖模擬、路徑規劃、避障、Visualizer、RViz 面板 |
| 共用建置與部署 | [CMakeLists.txt](./CMakeLists.txt)、[Makefile](./Makefile)、[docker](./docker/) | C 與 ROS 2 建置、測試及 Compose 部署 |

團隊分工如下，說明與測試工作可跨越上述工作區；GitHub Commit／PR 以實際歷史為準：

| 組員 | 學號 | 班級 | 分工 |
|---|---|---|---|
| 唐于田 | 115C75020 | 資安碩一 | Server 與 Client 說明：通訊協定、加密 |
| 高胤宸 | 115C75010 | 資安碩一 | Server 與 Client 說明：通訊協定、加密 |
| 李冠伯 | 115C75034 | 資安碩一 | 系統設計說明：ROS 2、RViz、系統與介面設計 |
| 陳思宥 | 115C75027 | 資安碩一 | 測試說明：壓力測試、斷線重連等 |

<div style="page-break-before: always;"></div>

## 4. 第一區：共用函式庫、自訂協定與 Server

### 4.1 共用函式庫與建置

`lease_common` 集中處理封包編解碼、Socket、TLS、HMAC 驗證與記錄；Server、壓測 Client 與 ROS 節點重用相同介面，避免各端自行定義不同封包格式。

程式碼摘錄：[CMakeLists.txt](./CMakeLists.txt)

```cmake
add_library(lease_common SHARED
  part1_server_common/src/common/auth.c
  part1_server_common/src/common/protocol.c
  part1_server_common/src/common/socket.c
  part1_server_common/src/common/tls.c
  part1_server_common/src/common/log.c
)
```

`SHARED` 指定產生動態函式庫；根目錄 CMake 亦將其連結至 `lease_server` 和 `lease_client`。ROS 套件另外連結相同的共用函式庫。

### 4.2 LSv1 封包設計

TCP 為位元組串流，不保證每次讀取剛好取得完整封包。LSv1 固定使用 **20 bytes Header**，再根據 Payload Length 讀取內容；整數為 Big-Endian，浮點座標為 IEEE-754 binary32。Header 與 Payload 的最大長度由共用定義限制。

| 位移 | 長度 | 欄位 | 用途 |
|---:|---:|---|---|
| 0 | 4 | Magic | `0x4c534531`，識別 `LSE1` |
| 4 | 1 | Version | 目前為 1 |
| 5 | 1 | OpCode | 代表認證、租約、狀態等操作 |
| 6 | 2 | Flags | bit 0 標示回覆 |
| 8 | 4 | Request ID | 對應請求與回覆 |
| 12 | 4 | Payload Length | Body 長度，上限 32 KiB |
| 16 | 4 | CRC-32 | 驗證 Header 前 16 bytes 與 Payload |

| OpCode | 操作 | Request Body 摘要 | 成功回覆摘要 |
|---:|---|---|---|
| 1 | `AUTH` | ID、Key ID 與 nonce／proof，分兩次交換 | Server nonce／proof |
| 2 | `REQUEST_LEASE` | 資源類型 `u8`、索引 `u8`、TTL `u16` | Status、Lease ID、到期時間 |
| 3 | `RENEW_LEASE` | Lease ID `u64`、TTL `u16` | Status、新到期時間 |
| 4 | `RELEASE_LEASE` | Lease ID `u64` | Status |
| 5 | `STATUS` | Robot ID、電量、電源狀態、保留欄位與座標 | Status |
| 6 | `HEARTBEAT` | 空 | Status |
| 7 | `GET_SYSINFO` | 空 | Status、計數器、機器人與資源快照 |

來源：[protocol.c](./part1_server_common/src/common/protocol.c)，Header 編碼摘錄：

```c
  ls_put_u32(header, LS_MAGIC);
  header[4] = LS_VERSION;
  header[5] = opcode;
  ls_put_u16(header + 6, flags);
  ls_put_u32(header + 8, request_id);
  ls_put_u32(header + 12, payload_len);
  ls_put_u32(header + 16, checksum);
```

傳送端先編碼並計算 CRC，再分別送出 Header 與 Payload；接收端檢查 Magic、版本、長度及 CRC。精準收送採 monotonic deadline，不會因每次只收到少量資料而無限延長等待。CRC 用於偵測意外毀損，**不是**加密或身分驗證；精確 Body 格式見 [README 的協定說明](./README.md)。

### 4.3 Multi-Process 與 IPC 共享帳本

Master 建立監聽 Socket，每次接受連線後建立 Worker；Worker 進行 TLS 握手與請求處理。多個 Worker 各自是獨立行程，但都繼承同一份共享記憶體映射，能存取機器人狀態、租約、憑證及計數器。

來源：[server.c](./part1_server_common/src/server/server.c)，共享記憶體與鎖設定摘錄：

```c
  state = mmap(NULL, sizeof(*state), PROT_READ | PROT_WRITE,
               MAP_SHARED | MAP_ANONYMOUS, -1, 0);
```

```c
    mutex_error = pthread_mutexattr_setpshared(&mutex_attributes, PTHREAD_PROCESS_SHARED);
```

```c
    mutex_error = pthread_mutexattr_setrobust(&mutex_attributes, PTHREAD_MUTEX_ROBUST);
```

`MAP_SHARED` 讓父子行程使用共享帳本；`PTHREAD_PROCESS_SHARED` 允許不同 process 使用同一把 mutex。Robust mutex 讓後續 Worker 能偵測鎖持有者異常死亡；程式在 `EOWNERDEAD` 時清除不確定的租約及連線狀態，再標記 mutex 一致，優先避免保留無法確認的資源占用。

來源：[server.c](./part1_server_common/src/server/server.c)，連線處理摘錄：

```c
    pid_t child = fork();
    if (child == 0) {
      close(listener_fd);
      listener_fd = -1;
```

後續子行程設定 Socket 逾時、建立 TLS、執行 `serve_client`；父行程關閉自己持有的 client descriptor 並記錄子行程。Server 收到 `SIGINT`／`SIGTERM` 時停止接收新連線、通知並等待 Worker，最後釋放 mutex 與共享記憶體。

### 4.4 租約競爭與容量控制

| 類型 | 數量／索引 | 每項容量 | 租約儲存槽 |
|---|---|---:|---:|
| 充電樁 | 20，`0..19` | 1 | 20 |
| 關鍵通道 | 15，`0..14` | 5 | 75 |
| 合計 | **35 項資源** | — | **95 個租約槽** |

`GET_SYSINFO.resource_count` 是 35，而非 95；95 是 Server 內部用來儲存各持有者租約的槽位數。程式日誌中的資源數也使用 35。

來源：[server.c](./part1_server_common/src/server/server.c)，租約申請摘錄：

```c
  uint64_t now = monotonic_ms();
  expire_leases_locked(now);
  const size_t capacity = type == 1 ? 1u : LS_CORRIDOR_CAPACITY;
  shared_lease *lease = NULL;
  enum ls_status result = LS_STATUS_BUSY;
```

執行步驟：

1. 檢查資源類型、索引與 TTL；目前 TTL 範圍為 2–30 秒。
2. 取得共享鎖，清理已到期租約，依資源類型決定容量。
3. 檢查該機器人是否已持有其他資源，再尋找已有租約或空位。
4. 有可用槽時配置／更新 Lease ID 和到期時間，寫入機器人狀態；否則回覆 `BUSY`。
5. 解鎖後回應與寫入稽核事件。後續可由持有人續約或釋放。

到期清理由租約申請、續約／釋放或快照等操作觸發；不是獨立的背景排程器。到期時間使用 monotonic clock，避免系統牆上時間調整影響 TTL。每台機器人一次最多持有一項資源，避免同時持有一項並等待另一項而形成資源 hold-and-wait；這不代表地圖上的所有交通擁塞都不會發生。

### 4.5 認證、加密與可靠性

**TLS 1.3** 保護整條 LSv1 連線；Client 以指定 CA 驗證 Server 憑證及主機名稱／IP。**HMAC-SHA-256 challenge-response** 以逐機器人密鑰驗證身分與權限，Client 與 Server 使用不同的 domain label。nonce 由 OpenSSL 安全亂數產生，proof 以常數時間比較。

來源：[auth.c](./part1_server_common/src/common/auth.c)，雙向 proof 摘錄：

```c
  return auth_proof(credential, "LSv1 HMAC client auth v1", client_nonce,
                    server_nonce, proof);
```

```c
  return auth_proof(credential, "LSv1 HMAC server auth v1", client_nonce,
                    server_nonce, proof);
```

兩種 label 避免 Client 與 Server 的 proof 被當成同一用途。憑證管理工具支援產生、限縮 ID 匯出及輪替；Server 可透過 `SIGHUP` 重載，事件寫入權限受限的稽核檔。實際部署仍須保護私鑰、限制檔案權限，並視網路環境設定防火牆。

車隊每 2 秒送 Heartbeat、每 500 ms 回報狀態，持有租約時每 10 秒續租，預設 TTL 為 30 秒。連線失敗會重新建立連線並認證；伺服器可在後續處理中回收已過期租約。逾時與重連降低故障影響，但不保證網路持續可用。

<div style="page-break-before: always;"></div>

## 5. 第二區：多執行緒壓測 Client

### 5.1 並行方式與請求流程

每個 pthread 對應一個壓測工作者；主執行緒建立工作者後以 condition variable 廣播開始，減少啟動時間差。每次 iteration 建立連線並完成認證、Heartbeat、租約申請與狀態回報；取得租約時還會續約並釋放，最後關閉連線。

來源：[client.c](./part2_stress_client/src/client/client.c)，同步起跑摘錄：

```c
  pthread_mutex_lock(&start_mutex);
  start_workers = 1;
  pthread_cond_broadcast(&start_condition);
  pthread_mutex_unlock(&start_mutex);
  for (unsigned i = 0; i < created; ++i) pthread_join(threads[i], NULL);
```

工作者在 `start_condition` 上等待，主執行緒廣播後開始工作；不同執行緒的實際 Socket 連線時間仍受作業系統排程與網路影響。資源已滿回覆 `BUSY` 是合法的競爭結果，不等同傳輸失敗。

### 5.2 指標與解讀

| 指標 | 本程式的意義 |
|---|---|
| `threads`、`iterations` | 要求的執行緒數與每執行緒循環次數 |
| `completed`、`failed` | 成功與失敗的循環數；不能只看吞吐量而忽略失敗 |
| `cycles/s` | 成功循環數除以整體執行時間 |
| `requests/s` | Client 記錄的請求計數除以整體執行時間；不是 Server 保證成功處理的數量 |
| `avg_latency`、`p95` | 每次完整循環耗時的平均與第 95 百分位；包含連線、認證與請求，並包含失敗循環，不是單一封包延遲 |

來源：[client.c](./part2_stress_client/src/client/client.c)，計算摘錄：

```c
  qsort(latencies_ms, latency_count, sizeof(*latencies_ms), compare_double);
  double average = 0;
  for (size_t i = 0; i < latency_count; ++i) average += latencies_ms[i];
  if (latency_count) average /= (double)latency_count;
  size_t p95_index = latency_count ? (latency_count * 95 + 99) / 100 - 1 : 0;
```

測試前應記錄執行環境、執行緒數、循環數、服務負載與重複次數。可依 [README](./README.md) 執行 `--threads 100 --iterations 10`；若增加執行緒，須配置相應憑證並避免與車隊 ID 衝突。此報告不虛構 throughput 或 latency 數值，應以實測輸出填入第 10 節。

<div style="page-break-before: always;"></div>

## 6. 第三區：ROS 2 車隊模擬與 RViz

### 6.1 地圖與服務區

地圖範圍為 `x=-30..30`、`y=-10..10` 公尺；網格解析度 0.25 公尺，包含 56 組桌椅、15 條平行 Y 軸通道及 20 座充電樁。地圖由左至右分成 10 區；機器人中心須保留距區界 0.30 公尺的邊界。

來源：[fleet_map.hpp](./part3_ros2_visualization/lease_rviz/include/lease_rviz/fleet_map.hpp)，分配規則摘錄：

```cpp
inline constexpr std::size_t service_zone_for_robot(std::size_t ordinal) {
  return ordinal % kServiceZoneCount;
}

inline constexpr std::size_t service_charger(std::size_t zone,
                                              std::size_t side) {
  return zone + side * kServiceZoneCount;
}
```

`ordinal = robot_id - first_robot_id`；預設第一個 ID 為 101。以 0 起算的區域 `zone`：

- 機器人所屬區域為 `ordinal % 10`；預設 ID `101、111、…、191` 屬於第 1 區。
- 可使用充電樁為 `zone` 與 `zone + 10`；第 1 區為 `0、10`。
- 可調整車隊數與起始 ID；非 100 台時，不一定每區恰有 10 台，所選 ID 也必須有憑證。

服務區限制由車隊模擬器執行，不是 Server 對所有任意 Client 強制實施的授權規則。

### 6.2 A* 路徑與避障

模擬器將起點與目標轉為網格座標，限制在所屬區域；可選擇把其他機器人視為動態障礙。搜尋使用四方向移動、單步成本 1 與 Manhattan 距離啟發式。

來源：[lease_rviz_fleet_simulator.cpp](./part3_ros2_visualization/lease_rviz/src/lease_rviz_fleet_simulator.cpp)，A* 核心摘錄：

```cpp
        const int next_cost = costs[current] + 1;
        if (next_cost >= costs[next]) continue;
        costs[next] = next_cost;
        parents[next] = current;
        open.emplace(next_cost + manhattan_distance(next, goal), next);
```

桌椅、固定設施、邊界與機器人安全間距納入檢查；移動時再次檢查線段是否穿過障礙或太接近其他機器人。相鄰機器人最低距離為 0.60 公尺；受阻時先嘗試重新規劃，仍受阻則嘗試讓行。沒有安全路徑時會停下，而非穿過障礙。

送餐目標由區內桌旁的合法停靠點選取，到達後停靠 2 秒。起點與目標位於中央受控區同一側時，優先規劃不進入受控區的路徑；需要穿越時，規劃入口、穿越及離開路段，於入口取得通道租約、離開後釋放。

### 6.3 電量、充電與等待

來源：[lease_rviz_fleet_simulator.cpp](./part3_ros2_visualization/lease_rviz/src/lease_rviz_fleet_simulator.cpp)，參數摘錄：

```cpp
constexpr uint16_t kLeaseTtlSeconds = 30;
constexpr auto kStatusPeriod = std::chrono::milliseconds(500);
constexpr auto kRetryPeriod = std::chrono::milliseconds(500);
constexpr auto kRenewPeriod = std::chrono::seconds(10);
constexpr auto kWorkerPeriod = std::chrono::milliseconds(100);
constexpr double kLowBatteryPercent = 40.0;
```

1. 電量低於 40% 時，中止送餐並選擇所屬區域的充電樁；若正在通過通道，先處理既有通道流程。
2. 不持充電樁租約，先移動至該樁附近的等待區；等待區半徑為 0.70–1.40 公尺。
3. 進入等待區後待機，不扣電，定期檢查通往樁位的路徑並申請租約。
4. 取得租約後前往充電樁；預設以每秒 10% 充電，充滿後釋放並規劃下一趟送餐。
5. 前往充電途中長時間受阻時會釋放已持有租約、重新等待，避免占用卻無法到達。

一般移動耗電預設每秒 0.2%，一般受阻等待使用較低耗電率；電量耗盡則回報狀態、停止並斷線。這是軟體電池模型，不代表真實充電曲線。

### 6.4 Visualizer 與 RViz 控制面板

`lease_visualizer` 以具快照權限的憑證連線，週期性送 `GET_SYSINFO`，將收到的狀態轉成 `visualization_msgs/MarkerArray` 發布至 `lease_markers`，由 RViz 顯示地圖、區域、機器人與租約狀態。

來源：[lease_visualizer.cpp](./part3_ros2_visualization/lease_rviz/src/lease_visualizer.cpp)，發布與計時器摘錄：

```cpp
    publisher_ = create_publisher<visualization_msgs::msg::MarkerArray>(
        "lease_markers", rclcpp::QoS(10));
    timer_ = create_wall_timer(std::chrono::milliseconds(period_ms),
                               std::bind(&LeaseVisualizer::poll_and_publish, this));
```

`LeaseControlPanel` 使用 Qt／RViz plugin 實作；一般網路操作以 `QtConcurrent` 在背景執行，避免同步網路請求阻塞介面。電源操作則送出 `[robot_id, command]`，供模擬器處理。

來源：[lease_control_panel.cpp](./part3_ros2_visualization/lease_rviz/src/lease_control_panel.cpp)，電源命令摘錄：

```cpp
  std_msgs::msg::UInt32MultiArray message;
  message.data = {static_cast<uint32_t>(robot_id_->value()), command};
  power_command_publisher_->publish(message);
```

命令值分別為 `1=手動關機`、`2=重啟`、`3=救援重置`。送出訊息只表示控制端已發布，仍應觀察後續狀態確認處理結果。

<div style="page-break-before: always;"></div>

## 7. 典型操作時序

### 7.1 充電樁租約

```text
車隊模擬器              lease_server                 Visualizer / RViz
    │                       │                              │
    │ TCP + TLS 1.3         │                              │
    │ HMAC 雙向認證         │                              │
    │──── STATUS ──────────►│ 記錄位置、電量                │
    │ 移至所屬樁等待區       │                              │
    │──── REQUEST_LEASE ───►│ 加鎖、回收過期、檢查容量      │
    │◄─── OK / BUSY ────────│                              │
    │ OK：移至樁位並充電     │◄──────── GET_SYSINFO ────────│
    │──── RENEW_LEASE ─────►│                              │
    │ 充滿後 RELEASE ──────►│ 釋放租約                     │
    │                       │                              │
```

當樁位忙碌時 Client 等待後重試；若連線中斷且租約未釋放，Server 在後續操作檢查時回收已逾期租約。

### 7.2 通道租約

跨越中央受控區前，機器人移至通道入口並申請該通道；成功後穿越、離開出口並釋放。每條通道最多五份租約，實際同時移動數還受到幾何空間與 0.60 公尺安全間距限制。未進入中央受控區的同側直達送餐不需該通道租約。

<div style="page-break-before: always;"></div>

## 8. 建置與 Docker 部署設計

- **本機建置**：`make ros` 先建置 C 程式與動態函式庫，再以 colcon 建置 ROS 套件。詳細依賴、憑證及啟動順序見 [README](./README.md)。
- **容器建置**：[Dockerfile](./docker/Dockerfile) 以 ROS Jazzy 映像安裝編譯及 RViz 依賴，複製三個原始碼工作區並建置。
- **Compose 角色**：[docker-compose.yml](./docker/docker-compose.yml) 定義 `lease-server`、`lease-rviz-fleet` 與按需啟動的 `lease-client-bench`。Server 健康檢查成功後才啟動車隊服務。
- **埠號與 GUI**：Compose 預設以 host networking 使用 `127.0.0.1:7077`，RViz 透過 X11／WSLg 顯示；不同平台須檢查 host network 與圖形授權。
- **憑證隔離**：各角色透過掛載取得必要憑證，TLS 私鑰與稽核資料不應提交 Git。首次設定與排錯見 [Docker 容器化部署指南](./Docker容器化部署指南.md)。

<div style="page-break-before: always;"></div>

## 9. 驗證設計與結果紀錄

### 9.1 自動化測試

| 測試 | 檢查重點 | 實際結果 |
|---|---|---|
| `protocol_wire_helpers` | CRC 與協定數值編解碼 | 待填：日期、結果 |
| `socket_timeout_configuration` | Socket 逾時與慢速傳輸期限 | 待填 |
| `hmac_credentials` | HMAC 與憑證相關行為 | 待填 |
| `lease_service_integration` | TLS／認證、租約、TTL、權限、狀態與 100 路競爭 | 待填 |
| `fleet_map`、`fleet_traffic`、`charging_zones` | 地圖、區域、碰撞與等待區相關幾何 | 待填 |
| `charging_queue` | 隔離 Server／車隊下的充電等待與租約流程 | 待填 |
| `service_zones` | 100 台同時連線、100 台位置、各區送餐、觀察到的充電租約歸屬 | 待填 |

其中 100 路通道競爭測試使用 barrier 讓 100 個 Client 競爭同一通道，預期恰有 5 個 `OK`、95 個 `BUSY`；來源為 [integration.py](./part1_server_common/tests/integration.py)。`service_zones` 至少觀察 30 秒並檢查 10 區送餐及充電活動，屬於有限時間、有限執行次數的驗證，不能證明長時間絕無擁塞。

本機建置完成後可依 [README](./README.md) 使用：

```bash
ctest --test-dir build --output-on-failure
source /opt/ros/jazzy/setup.bash
source ros2_ws/install/setup.bash
ctest --test-dir ros2_ws/build/lease_rviz -R 'fleet_map|fleet_traffic|charging_|service_zones' --output-on-failure
```

請記錄測試時間、環境、原始輸出與失敗項目；不要只填寫「通過」而不保存佐證。測試可能佔用 CPU 與網路資源，應避免干擾他人正在使用的服務。

### 9.2 實測數據表

| 實驗 | 執行緒／循環 | 成功／失敗 | cycles/s | requests/s | 平均／p95 latency | 環境、日期 |
|---|---|---|---|---|---|---|
| 併發壓測 | 待填 | 待填 | 待填 | 待填 | 待填 | 待填 |
| 通道容量競爭 | 100 個競爭者 | 待填：OK／BUSY 數量 | 不適用 | 不適用 | 不適用 | 待填 |
| 租約 TTL 回收 | 待填：TTL、情境 | 待填 | 不適用 | 不適用 | 待填：回收觀察時間 | 待填 |

<div style="page-break-before: always;"></div>

## 10. 實作截圖與展示佐證

本節保留圖片位置，請自行執行專案並拍攝**自己的**畫面後替換。建議將圖片存放在專案內自行建立的 `images/` 目錄，使用相對路徑。以下為 Markdown 寫法範例，請將檔名換成實際圖片：

```markdown
![圖 1：專案建置結果](./images/build.png)
```

截圖前請遮蔽密鑰、TLS 私鑰、憑證內容、個資與不必要的主機資訊；不要把私鑰或敏感日誌上傳 GitHub。

### 圖 1：專案建置與自動化測試

**請在此插入圖片。** 建議呈現 C／ROS 建置與 CTest 結果，並保留測試名稱、通過數量及執行環境。

圖片說明／結果：待填。

### 圖 2：100 執行緒壓測

**請在此插入圖片。** 保留執行緒數、成功／失敗循環、吞吐量、平均延遲與 p95，並記錄測試條件。

圖片說明／結果：待填。

### 圖 3：多行程與共享資源

**請在此插入圖片。** 呈現自己啟動的 Server 與 Worker 行程、Server 啟動日誌，並搭配說明共享帳本與鎖；截圖本身不能單獨證明所有 IPC 正確性。

圖片說明／結果：待填。

### 圖 4：通道容量與租約競爭

**請在此插入圖片。** 可呈現整合測試結果或 RViz 通道 `使用數/5`，說明第 6 個申請遇到滿載時的處理。

圖片說明／結果：待填。

### 圖 5：安全機制

**請在此插入圖片。** 可使用 TLS 1.3 握手與加密 Application Data、認證測試或拒絕錯誤憑證的輸出。TLS 加密後，Wireshark 不會直接顯示 LSv1 明文 Header。

圖片說明／結果：待填。

### 圖 6：可靠性機制

**請在此插入圖片。** 選擇租約 TTL 回收、逾時／重新連線或正常關閉示範，說明操作步驟與實測結果。

圖片說明／結果：待填。

### 圖 7：RViz 車隊、分區與充電

**請在此插入圖片。** 建議展示 10 個服務區、桌椅、通道、充電樁、機器人狀態及控制面板，並註明這是軟體模擬。

圖片說明／結果：待填。

### 圖 8：Docker 部署

**請在此插入圖片。** 建議顯示 Compose 服務狀態、Server `healthy`、車隊啟動日誌與 RViz 畫面；若建置失敗，舊容器日誌不代表新版已啟動。

圖片說明／結果：待填。

<div style="page-break-before: always;"></div>

## 11. 限制、改進方向與結論

目前版本以模擬器內部規則分配服務區；Server 的租約協定本身沒有強制每個 Client 只能使用特定區域。路徑規劃與避障是軟體模型，無法直接推論真實機器人的定位、通訊延遲或物理安全；高密度交通下也可能出現暫時無安全讓行路徑。

後續可依實際需求評估：在 Server 增加區域授權、以真實訂單決定任務、以更完整的多機器人交通協調改善擁塞，或串接實體機器人及感測器。任何效能與可靠性主張仍應以可重現的測試及截圖佐證。

本專案以自行設計的 LSv1 協定整合多行程 Server、共享記憶體、動態函式庫、多執行緒壓測，以及 ROS 2 車隊視覺化；租約、TTL、TLS 與 HMAC 分別處理資源競爭、失聯回收、傳輸安全和身分驗證。實際提交前請完成測試紀錄與本報告截圖。
