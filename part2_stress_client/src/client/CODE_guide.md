# 程式碼檔案說明

本專案目前找到的程式碼檔案如下。

## 檔案目錄

| 檔案 | 說明 |
| --- | --- |
| `src/client/client.c` | 壓力測試用的多執行緒 TCP 客戶端主程式 |

## `src/client/client.c`

此檔案負責建立大量並行客戶端工作執行緒，對租借系統伺服器執行認證、心跳、租借、狀態更新、續租及釋放租借等完整流程，並統計成功、失敗、輸送量與延遲。

### 1. 引入標頭與編譯設定

檔案一開始設定 `_POSIX_C_SOURCE 200809L`，啟用目標功能所需的 POSIX API。

引入的專案標頭包括：

- `lease/auth.h`：載入機器人憑證並執行 TLS/MQTT 等相關的客戶端認證。
- `lease/log.h`：提供除錯日誌巨集，例如 `LS_DEBUG`。
- `lease/protocol.h`：提供操作碼、狀態碼、資源數量、資料封包編碼及解碼常數。
- `lease/socket.h`：提供 TCP 連線、封包傳送/接收及連線關閉函式。

也引入執行緒、原子變數、時間、字串與標準輸入輸出等 C 語言標準函式庫。

### 2. 常數與工作執行緒參數

主要常數：

- `RESPONSE_FLAG`：表示伺服器回覆封包的回應旗標。
- `SOCKET_TIMEOUT_MS`：沿用通用 socket 預設逾時設定。
- `MAX_THREADS`：限制可建立的執行緒數量為最多 512。

`worker_args` 結構保存每個工作執行緒的設定：

- 執行緒編號與迭代次數。
- 伺服器主機名稱與連接埠。
- 憑證檔案路徑。
- 第一個機器人識別碼。
- 是否使用展示用資源及展示用機器人識別碼。

### 3. 共用狀態與同步

程式使用 pthread mutex 和 condition variable 控制所有工作執行緒同時開始：

- `start_mutex`：保護開始旗標。
- `start_condition`：通知所有等待中的執行緒。
- `start_workers`：是否已到達壓力測試開始時刻。

原子變數用於安全累加跨執行緒統計：

- `completed_cycles`：成功完成的完整測試週期數。
- `failed_cycles`：失敗的完整測試週期數。
- `total_requests`：送出的請求數量。

`latency_mutex`、`latencies_ms` 與 `latency_count` 用於保存每個工作週期的完成時間，以便最後計算平均延遲與 P95 延遲。

### 4. 時間與通訊輔助函式

#### `now_ns()`

使用 `CLOCK_MONOTONIC` 取得單調時鐘的 Unix nanosecond 數值，避免系統時間調整影響耗時計算。

#### `request()`

負責送出一個協定請求並驗證伺服器回覆：

1. 呼叫 `ls_send_packet()` 傳送封包。
2. 呼叫 `ls_recv_packet()` 接收回覆。
3. 確認回覆操作碼相同。
4. 確認回覆有設定 `RESPONSE_FLAG`。
5. 確認回覆的請求識別碼相同。
6. 確認回覆至少包含 4 bytes 的狀態資料。

任何條件不符合時回傳 `-1`。此函式也會累加總請求數。

#### `authenticate()`

從憑證檔案載入指定機器人的 `LS_PERMISSION_ROBOT_OPS` 權限憑證，然後呼叫 `ls_client_authenticate()` 完成認證。

函式結束前會清除記憶體中的憑證資料，避免明文字串持續留在記憶體中。

#### `command_status()`

呼叫 `request()` 後，從回覆 payload 的前 4 bytes 讀取伺服器狀態碼。此函式供 heartbeat、status、renew lease 與 release lease 等需要檢查狀態的操作使用。

#### `compare_double()`

供 `qsort()` 排序延遲陣列使用，讓程式可計算 P95 延遲。

### 5. 壓力測試工作執行緒 `run_worker()`

每個執行緒執行 `iterations` 次完整租借週期。

執行開始前，每個執行緒先取得 `start_mutex`，等待 `start_condition` 發出開始訊號，以確保所有執行緒盡量同步發動。

每次迭代依序執行：

1. 記錄開始時間。
2. 嘗試最多三次連線伺服器。
3. 重試連線失敗時等待 100ms。
4. 使用執行緒編號對應的機器人識別碼進行認證。
5. 建立回覆封包。
6. 執行下列協定操作。

#### Heartbeat

送出 `LS_OP_HEARTBEAT`，要求回覆 payload 長度為 4 bytes，並確認伺服器狀態為 `LS_STATUS_OK`。

#### Request Lease

組裝 lease 要求資料：

- byte 0：資源類型，奇數執行緒選擇 1，偶數執行緒選擇 2。
- byte 1：資源索引。一般模式依執行緒分配；`--demo-resources` 模式使用展示資源索引。
- byte 2-3：租借時間，以 uint16 格式寫入 5。

送出 `LS_OP_REQUEST_LEASE`。成功時 payload 長度應為 20 bytes：前 4 bytes 為狀態碼，後 8 bytes 為 lease ID。

伺服器回傳 `LS_STATUS_BUSY` 但不建立租借時，仍視為正常的非成功情況，不會計入失敗週期。

#### Status Update

取得租借後組裝機器人狀態資料：

- byte 0-3：機器人識別碼。
- byte 4：電量，範圍介於 20 到 100。
- byte 8-11：X座標浮點數。
- byte 12-15：Y座標浮點數。

送出 `LS_OP_STATUS`，並確認狀態回覆為 `LS_STATUS_OK`。

#### Renew Lease

只有成功取得租借時才執行續租：

- byte 0-7：lease ID。
- byte 8-9：續租時間，設為 5。

送出 `LS_OP_RENEW_LEASE`，要求回覆 payload 長度為 12 bytes，並確認狀態碼為成功。

#### Release Lease

有 lease ID 時送出 `LS_OP_RELEASE_LEASE`：

- byte 0-7：lease ID。

確認回覆 payload 長度為 4 bytes且伺服器狀態為 `LS_STATUS_OK`。

週期結束時：

- 無論成功或失敗，都計算並保存單次週期延遲。
- 成功時累加 `completed_cycles`。
- 失敗或協定不符時累加 `failed_cycles`。
- 關閉 TCP 連線並釋放回覆封包。

### 6. 指令列參數與環境變數

`usage()` 顯示支援的參數格式：

- `--host HOST`：伺服器主機，預設為 `127.0.0.1`。
- `--port PORT`：伺服器連接埠，預設為 `17077`。
- `--threads N`：工作執行緒數量，預設為 100。
- `--iterations N`：每個執行緒的測試週期數，預設為 10。
- `--demo-resources`：使用展示用機器人識別碼與展示資源。

程式啟動前需要環境變數：

- `LEASE_CREDENTIALS_FILE`：機器人憑證檔案路徑。
- `LEASE_TLS_CA`：TLS CA 檔案路徑。

雖然程式讀取 `LEASE_TLS_CA`，實際 socket 連線細節由引入的 lease socket 模組處理。

參數限制：

- 執行緒數量必須介於 1 到 512。
- 每個執行緒的迭代次數必須介於 1 到 100000。
- 使用 `--demo-resources` 時，執行緒數不能超過展示測試機器人 ID 的可用數量。

### 7. `main()` 啟動與統計流程

`main()` 負責完整的壓力測試生命週期：

1. 解析預設值與指令列參數。
2. 檢查參數範圍及必要環境變數。
3. 配置延遲陣列、執行緒陣列與參數陣列。
4. 建立所有壓力測試執行緒。
5. 建立失敗時回報已建立執行緒的數量。
6. 設定 `start_workers` 並廣播開始訊號。
7. 記錄開始與結束時間。
8. 等待所有執行緒結束。
9. 排序延遲資料並計算平均值及 P95。
10. 輸出測試統計。
11. 關閉並釋放陣列。

輸出包含：

- `threads`：實際要求建立的執行緒數量。
- `iterations`：每個執行緒的週期數量。
- `completed`：成功週期數。
- `failed`：失敗週期數。
- `requests`：送出的協定請求數。
- `elapsed`：整體測試耗時。
- `throughput cycles/s`：每秒成功週期數。
- `requests/s`：每秒請求數。
- `avg_latency`：所有週期的平均延遲。
- `p95`：第 95 百分位延遲。

若建立執行緒失敗或任一次週期失敗，程式最後會以結束碼 1 回傳；正常完成則回傳 0。
