# 多機器人充電樁與關鍵通道租約排程

[English](../README.md)

本專案以 C 實作網路租約 Server、壓測 Client 與共用函式庫，並以 ROS 2 Jazzy / RViz2 呈現 100 台可移動、避障與自動充電的虛擬車隊。 <br> 展示模式不需要外部模擬器； <br> 機器人、地圖與資源均由 ROS 節點以 Marker 顯示。 <br> Client/Server 使用 LSv1 二進位 TCP 協定，不使用 HTTP/WebSocket。 <br> 

設計架構、程式碼解析及期末展示截圖位置請參閱 [期末專案報告](./report.md)。 <br> 

<div style="page-break-before: always;"></div>

## 開始使用

選擇一種執行方式：

- **本機建置**：Ubuntu 24.04 + ROS 2 Jazzy； <br> Windows 可使用 WSL2 Ubuntu 24.04 與 WSLg 顯示 RViz。 <br> 依下方「建置與執行」操作。 <br> 
- **Docker**：不必在宿主機安裝 ROS 2； <br> 需要 Docker Engine/Compose，以及顯示 RViz 的 X11 環境或 WSLg。 <br> 完整的首次安裝與操作見 [Docker 容器化部署指南](./Docker容器化部署指南.md)。 <br> 

在 Ubuntu 或 WSL 的 Bash 終端機執行：

```bash
cd "$HOME"
git clone "https://github.com/ZipkxLee/robot-lease-system.git" robot-lease-system
cd "$HOME/robot-lease-system"
```

也可從 GitHub 的 **Code → Download ZIP** 下載並解壓縮。 <br> 以下指令假設專案放在 `~/robot-lease-system`； <br> 若位置不同，請將每次 `cd` 的路徑改成自己的專案根目錄（包含 `Makefile` 的目錄）。 <br> 所有指令都在 Linux/WSL Bash 執行，僅複製程式碼區塊，不要複製終端機提示字元或輸出。 <br> 

<div style="page-break-before: always;"></div>

## 功能與架構

- **分區車隊**：預設 100 台虛擬機器人分為 10 區，每區 10 台，在區內桌旁模擬送餐，並使用所屬區域的兩座充電樁。 <br> 
- **資源租約**：20 座充電樁各供一台機器人使用； <br> 15 條關鍵通道每條最多核發 5 份租約。 <br> 機器人在低電量時前往充電樁附近等待； <br> 資源使用完畢後釋放租約。 <br> 
- **導航與顯示**：60 × 20 公尺地圖配置 56 組桌椅； <br> 模擬器使用網格 A*、碰撞檢查與讓行，RViz 顯示機器人、電量及資源狀態，並提供電源與租約操作。 <br> 
- **網路服務**：多行程 Server 使用共享記憶體與行程間 mutex 管理狀態； <br> 獨立的 pthread Client 提供多執行緒壓測。 <br> 
- **安全與可靠性**：TLS 1.3、HMAC 身分驗證、CRC、Heartbeat、逾時、重連及租約 TTL。 <br> 

此專案是軟體模擬，不含實際訂單、實體機器人或物理模擬； <br> 避障與讓行無法保證所有擁塞都能自動解除。 <br> 區域限制由車隊模擬器執行，並非 Server 對所有 Client 的授權限制。 <br> 

<div style="page-break-before: always;"></div>

## 專案目錄

| 目錄 | 內容 |
|---|---|
| [part1_server_common](../part1_server_common/) | 共用函式庫、自訂協定、多行程 Server 與測試 |
| [part2_stress_client](../part2_stress_client/) | pthread 壓測 Client |
| [part3_ros2_visualization](../part3_ros2_visualization/) | 車隊模擬器、Visualizer、RViz 面板與設定 |
| [docker](../docker/) | Dockerfile 與 Compose 設定 |
| [demo](../demo/) | 本機瀏覽器展示與驗證平台 |
| [doc_tw](./) | 繁體中文文件 |
| [doc_en](../doc_en/) | 英文文件 |

<div style="page-break-before: always;"></div>

## 自訂協定 LSv1

所有整數採 big-endian，浮點數以 IEEE-754 binary32 位元序列再採 big-endian。 <br> TCP 是 byte stream，因此收發函式會累積讀滿固定 Header 和 Payload； <br> 最大 Payload 為 32 KiB。 <br> 

| Offset | 長度 | 欄位 |
|---:|---:|---|
| 0 | 4 | Magic `0x4c534531` (`LSE1`) |
| 4 | 1 | Version (`1`) |
| 5 | 1 | OpCode |
| 6 | 2 | Flags（bit 0 = response） |
| 8 | 4 | Request ID |
| 12 | 4 | Payload Length |
| 16 | 4 | CRC-32/ISO-HDLC |

CRC 覆蓋 Header 前 16 bytes 與完整 Payload（不含 checksum 欄位）。 <br> Body 定義如下； <br> 所有回覆先以 `u32 Status` 開頭，例外欄位列在表中。 <br> 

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

`power_state` 為 `0=online`、`1=manual_off`、`2=depleted`； <br> 兩個 reserved bytes 必須為 0。 <br> Robot record 中的 `flags` 是 bit flags：`0x01=lease_active`、`0x02=connected`、`0x04=manual_off`、`0x08=depleted`。 <br> Robot record 維持 32 bytes，Resource record 維持 16 bytes：`u8 type, u8 index, u8 occupied, u8 reserved, u32 owner, u64 remaining_ms`。 <br> 對可多人持有的通道，`occupied` 表示至少一份租約，`owner` 與 `remaining_ms` 僅代表其中一位持有者； <br> 完整持有者、個別租約 ID 及到期時間應從 Robot records 查詢。 <br> 預設 Socket 收送及完整封包 I/O 逾時為 5000 ms； <br> 精準讀取採單次傳輸期限，避免慢速逐 byte 傳輸持續重設逾時。 <br> 

`AUTH` 使用雙向 HMAC-SHA-256 challenge-response：Client 與 Server 各自驗證對方持有該機器人密鑰，雙方 proof 使用不同 domain label，nonce 由 OpenSSL CSPRNG 產生； <br> Server 以常數時間比較 proof。 <br> 所有 LSv1 TCP 連線另強制使用 TLS 1.3，Client 以指定 CA 驗證 Server 憑證及連線主機名/IP，提供傳輸加密與完整性； <br> TLS 與 HMAC 都沒有降級到明文的路徑。 <br> 憑證檔每行為 `robot_id key_id permissions valid_until_epoch secret_hex`，密鑰固定 32 bytes，檔案必須由執行身分擁有且權限不得開放給 group/other。 <br> 權限 bit `1` 是機器人操作、`2` 是唯讀快照； <br> 可撤銷或以新 key ID 輪替，Server 收到 `SIGHUP` 後重新載入，且會在每項請求前檢查憑證仍有效。 <br> `credential_admin.py` 支援產生主憑證檔、匯出限定 ID 的用戶端憑證，以及保留寬限期的輪替； <br> Server 將不含密鑰的 JSONL 安全事件寫入權限受限的稽核檔。 <br> 

HMAC 負責逐機器人身分與權限，TLS 1.3 負責傳輸加密； <br> 兩者用途不同。 <br> 需自行保護 TLS 私鑰並使用受信任 CA。 <br> Server 預設只監聽 loopback，若跨主機部署仍應限制網路存取。 <br> 

Docker 環境的憑證輪替方式見 [Docker 容器化部署指南](./Docker容器化部署指南.md)。 <br> 

<div style="page-break-before: always;"></div>

## 互動式啟動

Windows 使用者可雙擊專案根目錄的 [start.cmd](../start.cmd)；Ubuntu／WSL 可在終端執行 `bash start.sh`。選擇原生或 Docker 模式後，啟動器會建置並啟動 Server、車隊及本機展示網站，並詢問是否啟用 RViz。請保持視窗開啟；按 `Ctrl+C` 會停止本次啟動的服務。

- 先安裝 Ubuntu 24.04／WSL2、Python 3、OpenSSL、Node.js 18+、make、CMake 與 C 編譯依賴；原生模式另需 ROS 2 Jazzy、colcon，Docker 模式需 Docker Engine／Compose。Docker 模式也會在宿主機建置網站壓測所需的 C Client。
- 啟動器使用 Server `17077` 和網站 `3000`；任一埠已被占用時會停止，不接管或停止既有服務。網站沒有登入，僅供本機信任使用者操作。
- 全新安裝會詢問是否建立本機示範憑證；既有或不完整的憑證不會覆蓋。既有安裝需要有效且互相匹配的 Server、車隊、展示測試與操作憑證；缺少時請先依下方文件處理。
- Docker TLS 解密展示預設關閉，需在啟動時另行確認。啟用後，網站的擷取操作會暫時重啟車隊，且租約可能到期。原生模式的封包擷取權限仍須依下方說明手動設定。
- 若 WSL 無法執行 Docker Desktop 的憑證輔助程式，啟動器會詢問是否僅在本次使用匿名設定拉取公開 ROS 映像；原有 Docker 登入設定不會變更，匿名拉取可能受到 Docker Hub 限流。
- 啟動器確認網站可讀取 Server 快照，但不代表所有機器人已連線或其他測試已通過。若啟動失敗，請檢查畫面顯示的日誌目錄；不要公開日誌中的敏感資訊。

## 建置與執行（Ubuntu 24.04 + ROS 2 Jazzy）

本節需 Ubuntu 24.04、可用的圖形桌面； <br> WSL 使用者需 WSL2 與可運作的 WSLg。 <br> ROS 2 Jazzy 官方 deb 套件對應 Ubuntu Noble 24.04。 <br> 依 [ROS 官方 Jazzy Ubuntu 安裝說明](https://docs.ros.org/en/jazzy/Installation/Ubuntu-Install-Debs.html) 設定 ROS apt source 後，安裝建置和 RViz 依賴：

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

車隊充電樁索引為 `0..19`，通道索引為 `0..14`，每條通道容量為 5。 <br> 展示專用充電樁 `20` 容量為 1、通道 `15` 容量為 5，供操作 ID `512` 與測試 ID `601..700` 使用，共 37 項資源。 <br> 測試 ID 不得申請車隊資源； <br> 請勿把它們分配給車隊。 <br> 從舊版升級時請重新建置 Server、Client 和 ROS 套件，並由服務擁有者停止舊版程序再啟動新版，避免新舊版本混用。 <br> 

<a id="credentials-setup"></a>
### 首次產生憑證

本節也供 Docker 使用，只需在宿主機安裝 Python 3 和 OpenSSL，**不需要先安裝 ROS 2**。 <br> Server 預設只監聽 `127.0.0.1`。 <br> 憑證放在 Linux 家目錄； <br> WSL 的 Windows 掛載路徑若未啟用 Linux 權限中繼資料，可能無法設定 `0600`。 <br> 

以下只適用全新安裝：目錄已存在時會停止，不覆蓋既有憑證； <br> 請保留並使用原有檔案，或先確認及備份後再處理。 <br> 若中途失敗，也請先檢查已建立的目錄，不要盲目重跑。 <br> 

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

`server.txt` 是 Server 主憑證； <br> `rviz.txt`、`bench.txt` 是由同一主檔匯出的用戶端憑證。 <br> 自簽 TLS 憑證僅供本機示範，信任範圍為 `localhost` 與 `127.0.0.1`； <br> 若用其他主機名或 IP，須簽發包含實際名稱/IP 的憑證，Client 會驗證 Subject Alternative Name。 <br> 勿公開主憑證、用戶端密鑰或 TLS 私鑰。 <br> 

### 啟動服務與 RViz 車隊

預設使用 `17077`； <br> Server、車隊、控制面板及壓測程式必須使用相同埠號。 <br> 先執行 `ss -ltnp 'sport = :17077'`； <br> 若已被使用，不要重複啟動 Server。 <br> 確認既有服務與憑證正確後使用它，或由服務擁有者停止後再啟動。 <br> 終端機一啟動 Server：

```bash
cd "$HOME/robot-lease-system"
export LEASE_CREDENTIALS_FILE="$HOME/.local/share/robot-lease/server.txt"
export LEASE_AUDIT_LOG="$HOME/.local/share/robot-lease/audit.jsonl"
export LEASE_TLS_CERT="$HOME/.local/share/robot-lease/server.crt"
export LEASE_TLS_KEY="$HOME/.local/share/robot-lease/server.key"
./build/lease_server 17077
```

若既有的 `rviz.txt` 只有 ID `101–150`，須先以主憑證檔重新匯出上述 `101–200` 範圍； <br> 匯出會取代指定的用戶端檔案，請先確認或備份，無須重新產生 Server 憑證。 <br> 

```bash
cd "$HOME/robot-lease-system"
python3 part1_server_common/tools/credential_admin.py export \
  --file "$HOME/.local/share/robot-lease/server.txt" \
  --output "$HOME/.local/share/robot-lease/rviz.txt" \
  --ids 1,101-200,4294967293-4294967294
```

終端機二啟動 RViz-only 車隊。 <br> Launch 會啟動 Marker Visualizer、100 台機器人 Client 和 RViz2； <br> 不需另開 Visualizer/RViz，也不需其他模擬器。 <br> 

```bash
cd "$HOME/robot-lease-system"
source /opt/ros/jazzy/setup.bash
source ros2_ws/install/setup.bash
export LEASE_CREDENTIALS_FILE="$HOME/.local/share/robot-lease/rviz.txt"
export LEASE_TLS_CA="$HOME/.local/share/robot-lease/ca.crt"
ros2 launch lease_rviz lease_rviz_fleet.launch.py robot_count:=100 server_port:=17077
```

RViz 顯示固定地圖、10 個服務區、障礙、20 個車隊充電樁、15 個車隊通道、充電等待區及機器人位置/電量/電源/租約狀態； <br> 地圖上方另有 `DEMO ONLY` 展示專區。 <br> 控制面板預設埠號為 `17077`。 <br> 車隊 ID 預設為 `101–200`。 <br> 可調整 `robot_count`（1–400）、`first_robot_id`（ID 範圍必須在 1–500）； <br> 所選 ID 必須存在於車隊憑證檔中。 <br> 若 Visualizer 或 RViz 已由其他終端啟動，可設定 `launch_visualizer:=False` 或 `launch_rviz:=False`，避免重複節點。 <br> 

結束時，先在終端機二按 `Ctrl+C` 停止車隊，再在終端機一按 `Ctrl+C` 停止 Server。 <br> 若看到 `Address already in use`，請檢查埠號及現有服務，不要直接終止不屬於自己的程序。 <br> 

### 100+ Client 負載測試

RViz 車隊負責展示 100 台持續移動與自動充電的 Client； <br> 期末規範要求的多執行緒並行壓測另由 C 壓測程式驗證。 <br> Server 和 RViz 車隊執行時，在第三個終端執行：

```bash
cd "$HOME/robot-lease-system"
export LEASE_CREDENTIALS_FILE="$HOME/.local/share/robot-lease/bench.txt"
export LEASE_TLS_CA="$HOME/.local/share/robot-lease/ca.crt"
./build/lease_client --host 127.0.0.1 --port 17077 --threads 100 --iterations 10
```

C Client 使用 ID `1–100`，與 RViz 車隊 ID `101–200` 不衝突。 <br> 成功時會顯示 `threads=100`、完成/失敗循環數，以及 latency/throughput 統計。 <br> 

RViz 左側 `網路租約控制台` 可查詢伺服器快照、手動操作租約及上報電量/座標； <br> 操作台使用 `LEASE_CREDENTIALS_FILE` 與 `LEASE_TLS_CA`，或在介面指定受保護憑證檔路徑。 <br> 操作台每 2 秒更新快照，Visualizer 每 500 ms 更新 Marker。 <br> 程式預設使用 TLS 1.3 over TCP/17077。 <br> 跨主機時仍應限制防火牆。 <br> 

雙層除錯：`LEASE_DEBUG_BUILD=ON`（預設）時 Debug 巨集會編入 `.so`； <br> `LEASE_LOG_LEVEL=error|warn|info|debug` 控制執行期輸出等級。 <br> 若設定 CMake `-DLEASE_DEBUG_BUILD=OFF`，`LS_DEBUG` 呼叫會在編譯期移除。 <br> 

### 報告展示：瀏覽器驗證平台

在 Ubuntu／WSL 執行，需 Node.js 18 以上、Python 3、OpenSSL 和 C 建置依賴； <br> 不需 npm 套件或 ROS 2。 <br> 若尚未安裝 Node.js，Ubuntu 24.04 可執行 `sudo apt install nodejs`。 <br> 先建置 C Server 與 Client，再啟動網站：

```bash
cd "$HOME/robot-lease-system"
make
node --version
node demo/server.js
```

使用瀏覽器開啟 **http://127.0.0.1:3000**。 <br> IPC、租約、負向安全測試、重連、壓測與協定檢查均針對既有 Server，使用專用測試 ID 和展示資源； <br> 會產生連線、稽核紀錄與負載。 <br> Docker 的關閉測試需在網頁再次確認，會中斷車隊、清除租約並嘗試恢復 Server 和車隊； <br> 原生模式不支援此按鈕。 <br> 安全與協定兩頁另擷取既有車隊埠流量，需先依下方設定權限。 <br> 證據主控台顯示命令、tcpdump、Server 稽核紀錄、測試流程、相關 Python／C 原始碼及 JSON。 <br> C 原始碼畫面不證明它與執行檔完全一致； <br> 瀏覽器時間並非防竄改時間戳。 <br> 獨立終端可重跑所列擷取命令，但會得到新的封包。 <br> 截圖可能包含本機網路位址或系統資訊。 <br> 

#### 設定專用測試身分

保留 ID `601..700` 給展示測試，不得與車隊共用； <br> 測試憑證檔只能包含這些 ID。 <br> 先備份 Server 主憑證； <br> 若這些 ID 已存在，請先確認它們沒有其他用途，勿覆蓋或旋轉現有金鑰。 <br> 若均不存在，以下以 Docker 主憑證為例新增並匯出（原生部署請換成實際 Server 主檔）：

```bash
(
set -eu
export LEASE_DOCKER_DIR="$HOME/.local/share/robot-lease-docker"
test ! -e "$HOME/.local/share/robot-lease/demo-test.txt" || { echo "測試憑證檔已存在，請先檢查" >&2; exit 1; }
python3 part1_server_common/tools/credential_admin.py add \
  --file "$LEASE_DOCKER_DIR/secrets/server/credentials.txt" --ids 601-700
python3 part1_server_common/tools/credential_admin.py export \
  --file "$LEASE_DOCKER_DIR/secrets/server/credentials.txt" \
  --output "$HOME/.local/share/robot-lease/demo-test.txt" --ids 601-700
)
```

Server 必須重新載入憑證； <br> Docker 更新 Server 與 ROS 映像後重新部署。 <br> 測試前須確認測試 ID 未連線、展示資源閒置。 <br> 網站預設讀取上述 `demo-test.txt`； <br> 可用 `DEMO_TEST_CREDENTIALS` 指定其他受保護路徑。 <br> 原生模式還須在網站設定與 Server 相同的 `LEASE_AUDIT_LOG`，以讀取實際稽核紀錄。 <br> 

「即時狀態」分頁連接**既有** Server，僅查詢 `GET_SYSINFO`，不申請或釋放租約； <br> 連線、請求計數與稽核紀錄仍可能增加。 <br> 預設連線 `127.0.0.1:17077`，使用 `~/.local/share/robot-lease/rviz.txt` 中純唯讀觀察者 `4294967294` 與 `~/.local/share/robot-lease/ca.crt`。 <br> 啟動網站前可明確設定：

```bash
export LEASE_SERVER_PORT=17077
export DEMO_OBSERVER_CREDENTIALS="$HOME/.local/share/robot-lease/rviz.txt"
export LEASE_TLS_CA="$HOME/.local/share/robot-lease/ca.crt"
node demo/server.js
```

Docker Server 的預設埠亦為 `17077`； <br> 若使用 Docker 指南的檔案，將 `DEMO_OBSERVER_CREDENTIALS` 設為 `$LEASE_DOCKER_DIR/secrets/fleet/credentials.txt`，`LEASE_TLS_CA` 設為 `$LEASE_DOCKER_DIR/tls/ca/ca.crt`。 <br> 網站所在的 Linux／WSL 環境必須能透過 `127.0.0.1` 連到 Server，且憑證檔須由執行者擁有、權限為 `0600`。 <br> 也可用 `DEMO_OBSERVER_ID` 指定另一個僅具快照權限的 ID。 <br> 

#### 設定車隊封包擷取

「協定與安全性」及「模組化與自訂協定」先確認既有 Server 有 ID `1–500` 的機器人在線，再用受限工具擷取本機 `lo` 上的 TCP `17077`，最多 5 秒或 100 筆，僅顯示封包摘要，不儲存 pcap 或顯示載荷。 <br> 埠號過濾不能識別個別機器人； <br> TLS 1.3 下也無法由擷取結果讀出 LSv1、驗證 CRC 或 HMAC。 <br> 這些項目另以請求對既有 Server 檢查； <br> 畫面的觀察者 TLS 版本只代表該連線。 <br> 

頁面的封包表由 tcpdump 原始輸出解析時間、來源、目的地及 TCP 長度； <br> 方向僅依 `17077` 埠號判斷，未能解析的行仍可在原始輸出查看。 <br> 擷取發生在後續驗證請求之前，不能當成這些請求的封包。 <br> 安全頁另逐項列出測試動作、預期與實際觀察（包含 TLS alert、CRC 值及 Server 狀態碼），以及本次時間範圍內的篩選稽核事件； <br> 觀察者可能與其他程序共用，稽核事件不可僅憑時間歸屬特定連線。 <br> 測試不顯示 HMAC 金鑰或 proof。 <br> 

原生 Server：管理者須先安裝 `tcpdump`、`sudo` 和 GNU `timeout`，並從專案根目錄執行以下操作。 <br> 這會建立 root 擁有的固定用途工具，不要讓一般使用者修改它或其上層目錄：

```bash
sudo install -d -o root -g root -m 755 /usr/local/libexec
sudo install -o root -g root -m 755 demo/capture-fleet.sh /usr/local/libexec/robot-lease-capture
id -un
sudo visudo -f /etc/sudoers.d/robot-lease-capture
```

在編輯器加入下行，將 `YOUR_USERNAME` 換成前一指令顯示的實際使用者名稱； <br> `""` 僅允許無參數執行此固定工具，不應開放任意 `tcpdump` 或其他 sudo 命令：

```text
YOUR_USERNAME ALL=(root) NOPASSWD: /usr/local/libexec/robot-lease-capture ""
```

儲存後可在車隊運行時執行 `sudo -n /usr/local/libexec/robot-lease-capture` 檢查權限； <br> 完成後重新啟動網站。 <br> 工具固定只看 `lo:17077`； <br> 若改用其他埠，這兩頁會明確拒絕擷取。 <br> 

Docker 部署：重新建置映像並啟動 Compose 車隊後，在**網站終端**另外設定 `export DEMO_CAPTURE_MODE=docker`。 <br> 網站會透過 `docker compose exec --user 0` 在 Server 與車隊共用的網路命名空間執行映像內固定擷取工具，不需上述主機 sudo 設定。 <br> 執行網站的使用者須有該 Compose 專案的 Docker 存取權； <br> Docker daemon 存取權本身通常相當於主機 root，應只授予受信任的使用者。 <br> 請使用與啟動車隊相同的 Docker context、Compose 專案名稱及環境變數。 <br> 若未擷取到車隊流量，頁面會明確報錯，不會以端點測試冒充擷取結果。 <br> 

#### 啟用車隊封包解密展示

此功能不同於上方不解密的 tcpdump 摘要：展示模式讓同一個 Server 在擷取期間將**新連線**的 TLS 1.3 階段金鑰寫入受限暫存檔，工具擷取握手並使用 `tshark` 解密、重組 LSv1。 <br> 只有擷取到 AUTH 回覆成功、且 ID 為 `1–500` 的連線會顯示； <br> CRC 由擷取內容重新計算，AUTH 成功是 Server 回覆，不是獨立重算 HMAC。 <br> 表格中的影格和時間屬於該連線的 TCP 握手，不代表訊息發送時間； <br> 一個訊息可能跨多個封包。 <br> 認證 nonce 和 proof 不顯示； <br> 其他 payload 最多顯示 128 bytes。 <br> 未捕捉握手或無法確認任何車隊連線時會報錯； <br> 封包遺失可能使部分連線或訊息缺漏，不會以其他測試代替。 <br> 

**風險：**階段金鑰可解密對應連線； <br> 完整 pcap 亦包含敏感資訊。 <br> 此功能預設關閉，僅供受信任的本機展示。 <br> 擷取期間金鑰和 pcap 放在權限受限的 tmpfs／ramfs，正常完成或失敗會刪除，另有短時間後的清理程序； <br> 作業系統交換空間仍可能寫入磁碟。 <br> 勿備份、分享暫存檔或展示截圖。 <br> 網站只有本機綁定，沒有登入，其他能存取該本機介面的使用者也能看到結果。 <br> 使用完畢應關閉展示模式並重新啟動 Server。 <br> 

Docker：確認可以中斷服務、清除既有租約後，以與原車隊相同的 Compose 環境及 `LEASE_DOCKER_DIR` 執行：

```bash
export LEASE_DEMO_KEYLOG=/run/lease-debug/tls.keys
docker compose -f docker/docker-compose.yml up -d --build lease-server lease-rviz-fleet
```

Server 使用專屬 tmpfs； <br> 未建立暫存金鑰檔時不會記錄金鑰。 <br> 在設定 `DEMO_CAPTURE_MODE=docker` 的網站選擇「車隊封包解密」並確認後，工具會先停止既有車隊、開始擷取，再啟動車隊以產生新握手； <br> 車隊會暫時中斷，租約可能到期。 <br> 此操作不重啟 Server，擷取失敗時也會嘗試啟動車隊。 <br> 展示結束後，執行 `unset LEASE_DEMO_KEYLOG` 並重新部署 Server 和車隊，恢復預設不記錄金鑰的設定； <br> 重新部署本身會清除既有租約。 <br> 

原生部署：先安裝 `tcpdump`、`tshark`、`sudo` 及 GNU `timeout`。 <br> 使用 Server 執行帳號準備位於 tmpfs 或 ramfs、權限 `0700` 的目錄； <br> 目錄須由該帳號擁有。 <br> 下列檔案系統類型應顯示 `tmpfs` 或 `ramfs`，若 `/run/user/$(id -u)` 不存在，請先由系統管理者建立對應的使用者執行時目錄：

```bash
install -d -m 700 "/run/user/$(id -u)/lease-demo"
stat -f -c %T "/run/user/$(id -u)/lease-demo"
```

管理者安裝固定工具，並在 `/etc/sudoers.d/robot-lease-capture` 加入只允許無參數執行的規則：

```bash
sudo install -o root -g root -m 755 demo/decrypt_capture.py /usr/local/libexec/robot-lease-decrypt
sudo visudo -f /etc/sudoers.d/robot-lease-capture
```

```text
YOUR_USERNAME ALL=(root) NOPASSWD: /usr/local/libexec/robot-lease-decrypt ""
```

啟動 Server 前設定 `export LEASE_DEMO_KEYLOG="/run/user/$(id -u)/lease-demo/tls.keys"`，再重建並啟動 Server。 <br> 原生模式請先手動停止車隊，按下展示按鈕後在 30 秒擷取期間啟動連接該 Server 的車隊，才能捕捉新握手； <br> 若尚未擷取到握手，請重試。 <br> 結束後移除環境變數並重啟 Server。 <br> 安裝於 `/usr/local/libexec` 的工具及其上層目錄須防止一般使用者修改。 <br> 

若顯示 `Connection refused`，先用 `ss -ltnp` 確認租約 Server 是否已啟動及其埠號，再確認網站的 `LEASE_SERVER_PORT` 與 Server/RViz 一致。 <br> 設定環境變數後須重新啟動網站； <br> 單獨啟動網站不會啟動車隊 Server。 <br> 

「RViz 受控操作」分頁只會以 ID `512` 對**既有 Server** 的展示充電樁 `20` 或展示通道 `15` 申請或釋放租約； <br> 這兩項資源亦供測試 ID `601..700` 使用，不占用車隊資源。 <br> 請勿讓車隊、RViz 面板或壓測 Client 共用展示 ID `512`； <br> 展示操作不是操控車隊機器人移動。 <br> 

例如，使用首次憑證設定產生的 Server 主檔，匯出僅含 ID `512` 的操作憑證。 <br> 以下會在目的檔已存在時停止，不會覆蓋：

```bash
(
set -eu
file="$HOME/.local/share/robot-lease/demo-control.txt"
if [ -e "$file" ]; then echo "展示憑證檔已存在，請先確認：$file" >&2; exit 1; fi
python3 part1_server_common/tools/credential_admin.py export \
  --file "$HOME/.local/share/robot-lease/server.txt" --output "$file" --ids 512
)
```

確定 Server 已載入相同的 ID `512` 憑證後，先停止舊的網站程序，再於啟動前設定：

```bash
export DEMO_CONTROL_ID=512
export DEMO_CONTROL_CREDENTIALS="$HOME/.local/share/robot-lease/demo-control.txt"
node demo/server.js
```

此分頁的申請操作有確認提示、TTL 固定 20 秒，僅允許釋放本網站取得的租約； <br> 網站重啟後不再記得舊租約，逾期後由下次租約操作或快照查詢觸發回收。 <br> 請先重建並重啟 Server 和 ROS 車隊，舊版 Server 不支援這兩項展示資源。 <br> 

網站只監聽本機； <br> `DEMO_PORT` 可更改網站埠號。 <br> 展示完畢在網站終端按 `Ctrl+C`。 <br> 網站本機介面使用 HTTP，但專案 Client／Server 之間仍是 TLS 1.3 加密的 LSv1。 <br> 重新連線測試驗證斷線後可再次連線，**不等同**驗證車隊自動重連。 <br> 平台不會取代 ROS 車隊測試或完整 CTest：

```bash
python3 -E -B -m unittest discover -s demo -p 'test_runner.py' -v
node --test demo/test_server.js
```

<div style="page-break-before: always;"></div>

## Docker 部署

Docker 方式不需在宿主機安裝 ROS 2； <br> 使用 RViz 時仍需可用的 X11 或 WSLg 圖形環境。 <br> 首次設定、啟動、憑證掛載及常見錯誤處理請參閱 [Docker 容器化部署指南](./Docker容器化部署指南.md)。 <br> Compose 預設使用 `17077`，不需另行啟動本機 Server。 <br> 

<div style="page-break-before: always;"></div>

## 團隊分工

| 成員 | 學號 | 班級 | 分工 |
|---|---|---|---|
| 唐于田 | 115C75020 | 資安碩一 | Server 與 Client 說明：通訊協定、加密 |
| 高胤宸 | 115C75010 | 資安碩一 | Server 與 Client 說明：通訊協定、加密 |
| 李冠伯 | 115C75034 | 資安碩一 | 系統設計說明：ROS 2、RViz、系統與介面設計 |
| 陳思宥 | 115C75027 | 資安碩一 | 測試說明：壓力測試、斷線重連等 |
