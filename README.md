# 多機器人充電樁與關鍵通道租約排程

本專案以 C 實作網路租約 Server、壓測 Client 與共用函式庫，並以 ROS 2 Jazzy / RViz2 呈現 100 台可移動、避障與自動充電的虛擬車隊。展示模式不需要外部模擬器；機器人、地圖與資源均由 ROS 節點以 Marker 顯示。Client/Server 使用 LSv1 二進位 TCP 協定，不使用 HTTP/WebSocket。

設計架構、程式碼解析及期末展示截圖位置請參閱 [期末專案報告](./report.md)。

<div style="page-break-before: always;"></div>

## 開始使用

選擇一種執行方式：

- **本機建置**：Ubuntu 24.04 + ROS 2 Jazzy；Windows 可使用 WSL2 Ubuntu 24.04 與 WSLg 顯示 RViz。依下方「建置與執行」操作。
- **Docker**：不必在宿主機安裝 ROS 2；需要 Docker Engine/Compose，以及顯示 RViz 的 X11 環境或 WSLg。完整的首次安裝與操作見 [Docker 容器化部署指南](./Docker容器化部署指南.md)。

在 Ubuntu 或 WSL 的 Bash 終端機執行：

```bash
cd "$HOME"
git clone "https://github.com/ZipkxLee/robot-lease-system.git" robot-lease-system
cd "$HOME/robot-lease-system"
```

也可從 GitHub 的 **Code → Download ZIP** 下載並解壓縮。以下指令假設專案放在 `~/robot-lease-system`；若位置不同，請將每次 `cd` 的路徑改成自己的專案根目錄（包含 `Makefile` 的目錄）。所有指令都在 Linux/WSL Bash 執行，僅複製程式碼區塊，不要複製終端機提示字元或輸出。

<div style="page-break-before: always;"></div>

## 功能與架構

- **分區車隊**：預設 100 台虛擬機器人分為 10 區，每區 10 台，在區內桌旁模擬送餐，並使用所屬區域的兩座充電樁。
- **資源租約**：20 座充電樁各供一台機器人使用；15 條關鍵通道每條最多核發 5 份租約。機器人在低電量時前往充電樁附近等待；資源使用完畢後釋放租約。
- **導航與顯示**：60 × 20 公尺地圖配置 56 組桌椅；模擬器使用網格 A*、碰撞檢查與讓行，RViz 顯示機器人、電量及資源狀態，並提供電源與租約操作。
- **網路服務**：多行程 Server 使用共享記憶體與行程間 mutex 管理狀態；獨立的 pthread Client 提供多執行緒壓測。
- **安全與可靠性**：TLS 1.3、HMAC 身分驗證、CRC、Heartbeat、逾時、重連及租約 TTL。

此專案是軟體模擬，不含實際訂單、實體機器人或物理模擬；避障與讓行無法保證所有擁塞都能自動解除。區域限制由車隊模擬器執行，並非 Server 對所有 Client 的授權限制。

<div style="page-break-before: always;"></div>

## 專案目錄

| 目錄 | 內容 |
|---|---|
| [part1_server_common](./part1_server_common/) | 共用函式庫、自訂協定、多行程 Server 與測試 |
| [part2_stress_client](./part2_stress_client/) | pthread 壓測 Client |
| [part3_ros2_visualization](./part3_ros2_visualization/) | 車隊模擬器、Visualizer、RViz 面板與設定 |
| [docker](./docker/) | Dockerfile 與 Compose 設定 |

<div style="page-break-before: always;"></div>

## 自訂協定 LSv1

所有整數採 big-endian，浮點數以 IEEE-754 binary32 位元序列再採 big-endian。TCP 是 byte stream，因此收發函式會累積讀滿固定 Header 和 Payload；最大 Payload 為 32 KiB。

| Offset | 長度 | 欄位 |
|---:|---:|---|
| 0 | 4 | Magic `0x4c534531` (`LSE1`) |
| 4 | 1 | Version (`1`) |
| 5 | 1 | OpCode |
| 6 | 2 | Flags（bit 0 = response） |
| 8 | 4 | Request ID |
| 12 | 4 | Payload Length |
| 16 | 4 | CRC-32/ISO-HDLC |

CRC 覆蓋 Header 前 16 bytes 與完整 Payload（不含 checksum 欄位）。Body 定義如下；所有回覆先以 `u32 Status` 開頭，例外欄位列在表中。

| OpCode | Request Payload | Response Payload（Status 之後） |
|---|---|---|
| `AUTH=1`（第一步） | `u32 robot_id, u32 key_id, 32-byte client_nonce` | `32-byte server_nonce` |
| `AUTH=1`（第二步） | `u32 robot_id, u32 key_id, 32-byte client_proof` | `32-byte server_proof` |
| `REQUEST_LEASE=2` | `u8 resource_type, u8 index, u16 ttl_seconds` | `u64 lease_id, u64 expires_at_monotonic_ms` |
| `RENEW_LEASE=3` | `u64 lease_id, u16 ttl_seconds` | `u64 expires_at_monotonic_ms` |
| `RELEASE_LEASE=4` | `u64 lease_id` | 無 |
| `STATUS=5` | `u32 robot_id, u8 battery_pct, u8 power_state, 2 reserved bytes, f32 x, f32 y` | 無 |
| `HEARTBEAT=6` | 空 | 無 |
| `GET_SYSINFO=7` | 空 | `u32 robot_count, u32 resource_count, u64 total_requests`、每台機器人 32 bytes、每項資源 16 bytes |

`power_state` 為 `0=online`、`1=manual_off`、`2=depleted`；兩個 reserved bytes 必須為 0。Robot record 中的 `flags` 是 bit flags：`0x01=lease_active`、`0x02=connected`、`0x04=manual_off`、`0x08=depleted`。Robot record 維持 32 bytes，Resource record 維持 16 bytes：`u8 type, u8 index, u8 occupied, u8 reserved, u32 owner, u64 remaining_ms`。對可多人持有的通道，`occupied` 表示至少一份租約，`owner` 與 `remaining_ms` 僅代表其中一位持有者；完整持有者、個別租約 ID 及到期時間應從 Robot records 查詢。預設 Socket 收送及完整封包 I/O 逾時為 5000 ms；精準讀取採單次傳輸期限，避免慢速逐 byte 傳輸持續重設逾時。

`AUTH` 使用雙向 HMAC-SHA-256 challenge-response：Client 與 Server 各自驗證對方持有該機器人密鑰，雙方 proof 使用不同 domain label，nonce 由 OpenSSL CSPRNG 產生；Server 以常數時間比較 proof。所有 LSv1 TCP 連線另強制使用 TLS 1.3，Client 以指定 CA 驗證 Server 憑證及連線主機名/IP，提供傳輸加密與完整性；TLS 與 HMAC 都沒有降級到明文的路徑。憑證檔每行為 `robot_id key_id permissions valid_until_epoch secret_hex`，密鑰固定 32 bytes，檔案必須由執行身分擁有且權限不得開放給 group/other。權限 bit `1` 是機器人操作、`2` 是唯讀快照；可撤銷或以新 key ID 輪替，Server 收到 `SIGHUP` 後重新載入，且會在每項請求前檢查憑證仍有效。`credential_admin.py` 支援產生主憑證檔、匯出限定 ID 的用戶端憑證，以及保留寬限期的輪替；Server 將不含密鑰的 JSONL 安全事件寫入權限受限的稽核檔。

HMAC 負責逐機器人身分與權限，TLS 1.3 負責傳輸加密；兩者用途不同。需自行保護 TLS 私鑰並使用受信任 CA。Server 預設只監聽 loopback，若跨主機部署仍應限制網路存取。

Docker 環境的憑證輪替方式見 [Docker 容器化部署指南](./Docker容器化部署指南.md)。

<div style="page-break-before: always;"></div>

## 建置與執行（Ubuntu 24.04 + ROS 2 Jazzy）

本節需 Ubuntu 24.04、可用的圖形桌面；WSL 使用者需 WSL2 與可運作的 WSLg。ROS 2 Jazzy 官方 deb 套件對應 Ubuntu Noble 24.04。依 [ROS 官方 Jazzy Ubuntu 安裝說明](https://docs.ros.org/en/jazzy/Installation/Ubuntu-Install-Debs.html) 設定 ROS apt source 後，安裝建置和 RViz 依賴：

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

通道索引為 `0..14`，每條容量為 5，共有 35 項資源。從舊版升級時請重新建置 Server、Client 和 ROS 套件，並由服務擁有者停止舊版程序再啟動新版，避免新舊版本混用。

<a id="credentials-setup"></a>
### 首次產生憑證

本節也供 Docker 使用，只需在宿主機安裝 Python 3 和 OpenSSL，**不需要先安裝 ROS 2**。Server 預設只監聽 `127.0.0.1`。憑證放在 Linux 家目錄；WSL 的 Windows 掛載路徑若未啟用 Linux 權限中繼資料，可能無法設定 `0600`。

以下只適用全新安裝：目錄已存在時會停止，不覆蓋既有憑證；請保留並使用原有檔案，或先確認及備份後再處理。若中途失敗，也請先檢查已建立的目錄，不要盲目重跑。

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

`server.txt` 是 Server 主憑證；`rviz.txt`、`bench.txt` 是由同一主檔匯出的用戶端憑證。自簽 TLS 憑證僅供本機示範，信任範圍為 `localhost` 與 `127.0.0.1`；若用其他主機名或 IP，須簽發包含實際名稱/IP 的憑證，Client 會驗證 Subject Alternative Name。勿公開主憑證、用戶端密鑰或 TLS 私鑰。

### 啟動服務與 RViz 車隊

以下範例使用 `17077`；Server、車隊、控制面板及壓測程式必須使用相同埠號。先執行 `ss -ltnp 'sport = :17077'`；若已被使用，不要重複啟動 Server。確認既有服務與憑證正確後使用它，或由服務擁有者停止後再啟動。終端機一啟動 Server：

```bash
cd "$HOME/robot-lease-system"
export LEASE_CREDENTIALS_FILE="$HOME/.local/share/robot-lease/server.txt"
export LEASE_AUDIT_LOG="$HOME/.local/share/robot-lease/audit.jsonl"
export LEASE_TLS_CERT="$HOME/.local/share/robot-lease/server.crt"
export LEASE_TLS_KEY="$HOME/.local/share/robot-lease/server.key"
./build/lease_server 17077
```

若既有的 `rviz.txt` 只有 ID `101–150`，須先以主憑證檔重新匯出上述 `101–200` 範圍；匯出會取代指定的用戶端檔案，請先確認或備份，無須重新產生 Server 憑證。

```bash
cd "$HOME/robot-lease-system"
python3 part1_server_common/tools/credential_admin.py export \
  --file "$HOME/.local/share/robot-lease/server.txt" \
  --output "$HOME/.local/share/robot-lease/rviz.txt" \
  --ids 1,101-200,4294967293-4294967294
```

終端機二啟動 RViz-only 車隊。Launch 會啟動 Marker Visualizer、100 台機器人 Client 和 RViz2；不需另開 Visualizer/RViz，也不需其他模擬器。

```bash
cd "$HOME/robot-lease-system"
source /opt/ros/jazzy/setup.bash
source ros2_ws/install/setup.bash
export LEASE_CREDENTIALS_FILE="$HOME/.local/share/robot-lease/rviz.txt"
export LEASE_TLS_CA="$HOME/.local/share/robot-lease/ca.crt"
ros2 launch lease_rviz lease_rviz_fleet.launch.py robot_count:=100 server_port:=17077
```

RViz 顯示固定地圖、10 個服務區、障礙、20 個充電樁、15 個通道、充電等待區及機器人位置/電量/電源/租約狀態。控制面板的 TCP 埠號預設為 `7077`，使用本範例時請改為 `17077`。車隊 ID 預設為 `101–200`。可調整 `robot_count`（1–400）、`first_robot_id`（ID 範圍必須在 1–500）；所選 ID 必須存在於車隊憑證檔中。若 Visualizer 或 RViz 已由其他終端啟動，可設定 `launch_visualizer:=False` 或 `launch_rviz:=False`，避免重複節點。

結束時，先在終端機二按 `Ctrl+C` 停止車隊，再在終端機一按 `Ctrl+C` 停止 Server。若看到 `Address already in use`，請檢查埠號及現有服務，不要直接終止不屬於自己的程序。

### 100+ Client 負載測試

RViz 車隊負責展示 100 台持續移動與自動充電的 Client；期末規範要求的多執行緒並行壓測另由 C 壓測程式驗證。Server 和 RViz 車隊執行時，在第三個終端執行：

```bash
cd "$HOME/robot-lease-system"
export LEASE_CREDENTIALS_FILE="$HOME/.local/share/robot-lease/bench.txt"
export LEASE_TLS_CA="$HOME/.local/share/robot-lease/ca.crt"
./build/lease_client --host 127.0.0.1 --port 17077 --threads 100 --iterations 10
```

C Client 使用 ID `1–100`，與 RViz 車隊 ID `101–200` 不衝突。成功時會顯示 `threads=100`、完成/失敗循環數，以及 latency/throughput 統計。

RViz 左側 `網路租約控制台` 可查詢伺服器快照、手動操作租約及上報電量/座標；操作台使用 `LEASE_CREDENTIALS_FILE` 與 `LEASE_TLS_CA`，或在介面指定受保護憑證檔路徑。操作台每 2 秒更新快照，Visualizer 每 500 ms 更新 Marker。程式預設使用 TLS 1.3 over TCP/7077；本節範例使用 17077。跨主機時仍應限制防火牆。

雙層除錯：`LEASE_DEBUG_BUILD=ON`（預設）時 Debug 巨集會編入 `.so`；`LEASE_LOG_LEVEL=error|warn|info|debug` 控制執行期輸出等級。若設定 CMake `-DLEASE_DEBUG_BUILD=OFF`，`LS_DEBUG` 呼叫會在編譯期移除。

<div style="page-break-before: always;"></div>

## Docker 部署

Docker 方式不需在宿主機安裝 ROS 2；使用 RViz 時仍需可用的 X11 或 WSLg 圖形環境。首次設定、啟動、憑證掛載及常見錯誤處理請參閱 [Docker 容器化部署指南](./Docker容器化部署指南.md)。Compose 預設使用 `7077`，不需另行啟動本機 Server。

<div style="page-break-before: always;"></div>

## 團隊分工

| 成員 | 學號 | 班級 | 分工 |
|---|---|---|---|
| 唐于田 | 115C75020 | 資安碩一 | Server 與 Client 說明：通訊協定、加密 |
| 高胤宸 | 115C75010 | 資安碩一 | Server 與 Client 說明：通訊協定、加密 |
| 李冠伯 | 115C75034 | 資安碩一 | 系統設計說明：ROS 2、RViz、系統與介面設計 |
| 陳思宥 | 115C75027 | 資安碩一 | 測試說明：壓力測試、斷線重連等 |
