# Docker 容器化部署指南（ROS 2 Jazzy + RViz2 + C Server/Client）

本文件說明如何用 Docker Compose 建置並執行 **C 語言租約 Server**、**多執行緒壓測 Client** 與 **ROS 2 Jazzy / RViz2 虛擬車隊**。 <br> 宿主機不需安裝 ROS 2，但首次使用須準備憑證與圖形環境。 <br> 

<div style="page-break-before: always;"></div>

## 開始之前

以下步驟以 **Windows + WSL2 Ubuntu + WSLg + Docker Desktop** 為例，在 WSL 的 Bash 執行； <br> 原生 Linux 可參考相同 Compose 設定，但須自行確認 Docker bridge 網路、X11 socket 與圖形授權。 <br> macOS、Wayland 直接透傳和遠端 Docker 未在此提供完整設定。 <br> 

1. 從 GitHub 複製或下載專案：
   ```bash
   cd "$HOME"
   git clone "https://github.com/ZipkxLee/robot-lease-system.git" robot-lease-system
   cd "$HOME/robot-lease-system"
   ```
   若以 ZIP 下載或放在其他目錄，請將本指南的 `cd "$HOME/robot-lease-system"` 改為包含 `Makefile` 的實際專案目錄。 <br> 
2. 安裝並啟動 Docker Desktop，啟用該 WSL 發行版的 Docker 整合； <br> WSLg 須能開啟圖形程式。 <br> Linux 使用者需 Docker Engine 和 Compose plugin。 <br> 確認下列指令可執行：
   ```bash
   docker version
   docker compose version
   python3 --version
   openssl version
   ```
   若缺少 Python 3 或 OpenSSL，可在 Ubuntu 執行 `sudo apt update && sudo apt install -y python3 openssl`。 <br> Docker build 需網路下載基底映像與套件。 <br> 
3. Compose 發布 `127.0.0.1:17077`。 <br> 先以 `ss -ltnp 'sport = :17077'` 檢查 WSL 端是否占用，並檢查 Docker 已發布的相同埠號； <br> 若衝突，請由服務擁有者處理，不要任意停止其他服務。 <br> 

以下指令只複製程式碼區塊，不要複製 Bash 提示字元或輸出。 <br> 範例設定的環境變數僅對目前終端機有效； <br> 換終端機後請重新設定。 <br> 

---

<div style="page-break-before: always;"></div>

## 1. 容器架構設計

系統採用 **單一映像檔（Single Image）搭配 Docker Compose 多服務編排** 的架構，基於官方 `ros:jazzy-ros-base` 映像檔建置，將系統拆分為三個獨立運作的容器角色：

1. **`lease-server`（核心租約伺服器）**
   * 執行 `./build/lease_server 17077`，管理共享記憶體帳本（20 個車隊充電樁、15 個車隊通道及兩項展示專用資源）與 `fork()` Worker 子行程。 <br> 
2. **`lease-rviz-fleet`（100 台虛擬車隊模擬與視覺化）**
   * 啟動 `lease_rviz_fleet.launch.py`，執行 100 台持續連線的機器人 Client、網格 A* 避障模擬器、Marker 視覺化節點以及 RViz2 圖形操作介面（含租約與機器人電源控制）。 <br> 
3. **`lease-client-bench`（按需執行的高併發壓力測試端）**
   * 設定為 `bench` Profile，平常不隨系統常駐啟動； <br> 需要驗證 100+ 執行緒併發效能時，透過 `docker compose run` 隨時啟動並產出 Latency / Throughput 統計報告。 <br> 

---

<div style="page-break-before: always;"></div>

## 2. 容器化三大關鍵技術設定

由於本專案同時包含 **Linux 底層 IPC 共享記憶體** 與 **Qt5 / RViz2 圖形化介面**，在撰寫容器設定時需特別處理以下三項系統資源：

### A. GUI 圖形介面透傳（X11 / WSLg Forwarding）
* `RViz2` 與左側的 `LeaseControlPanel` 皆為 Qt5 圖形應用程式，容器必須透過 Unix Domain Socket 連接宿主機的 X Server 才能顯示畫面。 <br> 
* 控制面板以 ROS topic `lease_robot_power_control` 傳送機器人關機、重啟及救援重置命令； <br> 模擬器和 RViz 必須在同一 ROS 2 網路中。 <br> 
* **設定方式：**
  * 掛載宿主機 X11 Socket； <br> WSLg 可設定 `LEASE_X11_SOCKET_DIR=/mnt/wslg/.X11-unix`。 <br> 
  * 傳遞顯示器環境變數：`DISPLAY=${DISPLAY}` 與 `QT_X11_NO_MITSHM=1`（防止 Qt5 在容器內因 MIT-SHM 擴充權限問題導致視窗黑屏或崩潰）。 <br> 
  * WSLg 的可用性與 X11 授權取決於環境； <br> 本機測試不需要修改 `xhost`。 <br> 其他 X Server 若拒絕連線，請依其文件配置必要的最小權限。 <br> 

### B. 共享記憶體空間擴充（`/dev/shm`）
* `lease_server` 使用 `mmap(MAP_SHARED | MAP_ANONYMOUS)` 建立跨行程共享帳本，且 ROS 2 底層的 DDS 通訊中介軟體（Fast DDS / Cyclone DDS）預設會使用 `/dev/shm` 進行節點間零拷貝傳輸。 <br> 
* **設定方式：** Docker 預設僅分配 `64MB` 的 `/dev/shm`，為車隊與視覺化程序預留空間，Compose 中配置 `shm_size: '512mb'`。 <br> 

### C. 專屬橋接網路與本機發布
* Server 強制 TLS 1.3 傳輸加密，並以 HMAC-SHA-256 challenge-response 驗證逐機器人身分與權限。 <br> 
* Server 加入 Compose 專屬 bridge，並以 `127.0.0.1:17077:17077` 只將埠發布到宿主機 loopback。 <br> 容器內設定 `LEASE_BIND=0.0.0.0`，使 Docker 的埠轉發能連入； <br> 這也表示同一 Docker 網路中的其他容器可以連到 Server，仍須通過 TLS 與身分驗證，請勿將不受信任的容器加入此網路。 <br> 
* 車隊與壓測容器使用 `network_mode: "service:lease-server"`，共享 Server 的網路命名空間，以 `127.0.0.1:17077` 連線； <br> Docker 模式的封包擷取也在這個命名空間的 loopback 上進行。 <br> 此設定不需 Docker Desktop 的 host networking。 <br> 

---

<div style="page-break-before: always;"></div>

## 3. 容器設定檔

容器設定集中放在專案根目錄的 `docker/` 資料夾。 <br> Docker Compose 以專案根目錄作為建置 context； <br> 根目錄的 `.dockerignore` 僅允許必要的建置檔、三個原始碼資料夾及固定擷取工具進入 context，避免將 `docker/secrets/`、`docker/tls/`、本機 `build/` 和 `log/` 等檔案傳送給建置器。 <br> 映像檔會安裝 Noto CJK 字型與 Fontconfig，讓 RViz/Qt 可顯示繁體中文、簡體中文、日文與韓文字形，不依賴宿主機字型。 <br> 

### `docker/Dockerfile`

```dockerfile
FROM ros:jazzy-ros-base

ENV DEBIAN_FRONTEND=noninteractive
SHELL ["/bin/bash", "-o", "pipefail", "-c"]

# 安裝建置工具、RViz/Qt 字型支援與 Noto CJK 字型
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

以實際的 [`docker/docker-compose.yml`](../docker/docker-compose.yml) 為準。 <br> `LEASE_DOCKER_DIR` 可指定憑證與稽核目錄； <br> `LEASE_X11_SOCKET_DIR` 可指定 X11 socket 目錄。 <br> `LEASE_LAUNCH_RVIZ=False` 可用於無 GUI 的驗證，`LEASE_ROBOT_COUNT` 可調整車隊數量。 <br> 

---

<div style="page-break-before: always;"></div>

## 4. 操作與驗證指令

### 步驟一：準備權限受限的逐身分憑證檔
先依 [README 的首次產生憑證步驟](./README.md#credentials-setup) 建立 Server 主憑證、車隊及壓測憑證與 TLS 憑證。 <br> 該步驟只需 Python 3 和 OpenSSL； <br> 已有憑證時請保留原檔，不要重新產生。 <br> WSL 請使用 Linux 家目錄，不要把私鑰放在預設未啟用 Linux 權限中繼資料的 Windows 掛載路徑。 <br> 

在專案根目錄設定目前終端機的執行身分和掛載路徑：

```bash
cd "$HOME/robot-lease-system"
export LEASE_UID="$(id -u)" LEASE_GID="$(id -g)"
export LEASE_DOCKER_DIR="$HOME/.local/share/robot-lease-docker"
export LEASE_X11_SOCKET_DIR="/mnt/wslg/.X11-unix"
```

原生 Linux 使用 X11 時可將 `LEASE_X11_SOCKET_DIR` 改為 `/tmp/.X11-unix`。 <br> 首次部署時將憑證複製至受保護目錄； <br> 目錄已存在則第一個 `mkdir` 會失敗，請跳過並確認已有檔案，避免覆蓋：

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

如果途中失敗，請先檢查目錄內容及檔案擁有者、權限，再補齊缺少的檔案； <br> 不要直接覆蓋既有憑證。 <br> 

Server 主憑證、車隊和壓測憑證分開掛載； <br> HMAC 憑證與 TLS 私鑰須由容器執行身分擁有，且權限不得開放給 group/other。 <br> 示範自簽 TLS 憑證只包含 `localhost` 與 `127.0.0.1`，其他 Server 名稱/IP 須重新簽發並加入 SAN。 <br> 不得將私鑰或憑證秘密提交到版本控制。 <br> 

### 步驟二：建置映像檔並啟動 Server 與 100 台車隊視覺化
先確認 GUI 環境變數和 socket 存在； <br> 若無圖形環境，見後面的無 GUI 模式：

```bash
echo "$DISPLAY"
ls "$LEASE_X11_SOCKET_DIR"
```

若只要建置映像、不啟動容器，可從專案根目錄執行：

```bash
docker build -f docker/Dockerfile -t robot-lease-system:latest .
```

使用 Compose 建置並啟動服務。 <br> 從舊版升級時須重新建置映像並重建 Server、車隊容器； <br> 舊版埠號及 host 網路設定與新版不同，重建會中斷現有連線與租約。 <br> 第一次建置可能需要數分鐘； <br> 請等到建置和啟動結束、終端機提示字元重新出現：

```bash
docker compose -f docker/docker-compose.yml up --build -d
```

如果建置失敗，容器不會因此更新或啟動； <br> 請先依下方排錯章節處理，再重新執行。 <br> 成功後檢查狀態：

```bash
docker compose -f docker/docker-compose.yml ps
docker compose -f docker/docker-compose.yml logs --tail 30 lease-server lease-rviz-fleet
```
正常時兩個服務均為執行中，`lease-server` 顯示 `healthy`，新版 Server 日誌顯示管理 37 項資源，車隊日誌出現 `started 100 autonomous robots`，GUI 可用時會開啟 **RViz2**。 <br> 畫面包含 10 個服務區，每區預設 10 台機器人、兩座充電樁； <br> 也顯示桌椅、各樁等待區及 15 條通道，地圖外另有兩項展示資源。 <br> 模擬器啟動訊息不等於每台車均已成功認證，若車輛未出現請檢查後續日誌。 <br> 

展示網站仍在宿主機執行，使用 `LEASE_SERVER_PORT=17077`、`DEMO_OBSERVER_CREDENTIALS="$LEASE_DOCKER_DIR/secrets/fleet/credentials.txt"`、`LEASE_TLS_CA="$LEASE_DOCKER_DIR/tls/ca/ca.crt"`； <br> 展示 ID `512` 使用單獨匯出的操作憑證。 <br> 設定 `DEMO_CAPTURE_MODE=docker` 後，網站透過 Docker Compose 在 Server 容器中以 root 執行固定的擷取工具； <br> 須使用相同 Docker context 及 Compose 專案，詳見 [README](./README.md#設定車隊封包擷取)。 <br> Docker 存取權通常相當於主機 root，不應授予不受信任的使用者。 <br> 若容器的 `lo` 未觀察到車隊流量，網站會明確顯示失敗，不會以端點測試冒充擷取結果。 <br> 

同一 Server 的 IPC、租約、安全與壓測需要專用 ID `601..700`，請先依 [README](./README.md#設定專用測試身分) 新增並匯出憑證，再重新建置並部署 Server 和 ROS 車隊。 <br> 既有車隊使用的憑證不可覆蓋。 <br> 這些測試會增加 Server 負載； <br> 關閉測試需另行確認，會中斷車隊並清除租約。 <br> 

在另一個 WSL 終端機啟動網站（需 Node.js 18 以上，路徑依實際專案位置調整）：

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

使用瀏覽器開啟 `http://127.0.0.1:3000`。 <br> 展示操作憑證的 ID `512` 必須與 Docker Server 主憑證相符； <br> 如尚未建立，請以 `$LEASE_DOCKER_DIR/secrets/server/credentials.txt` 為來源，依 [README](./README.md) 的安全匯出方式建立，不要覆蓋既有憑證。 <br> `node` 若回報埠號已使用，先確認既有網站程序，勿重複啟動。 <br> 

若沒有視窗，先執行 `docker compose -f docker/docker-compose.yml ps -a`。 <br> `Exited` 表示容器已停止； <br> `logs` 仍可能顯示舊容器之前的輸出，不能只憑舊日誌判定新版已啟動。 <br> 確認建置及容器狀態後，再依下方 RViz 排錯步驟檢查。 <br> 

若只需無 GUI 執行，可在 `up` 前執行 `export LEASE_LAUNCH_RVIZ=False`； <br> 仍須提供存在的 `LEASE_X11_SOCKET_DIR` 掛載目錄。 <br> 這會停用 RViz 視窗，不會停用車隊模擬器或 Visualizer。 <br> 要恢復視窗請執行 `unset LEASE_LAUNCH_RVIZ`，再重新執行 `docker compose -f docker/docker-compose.yml up -d`。 <br> 

### 步驟三：執行 100+ 執行緒併發壓力測試
在系統運作期間，可隨時啟動壓測容器驗證高併發下的延遲與吞吐量：

```bash
# 預設 100 執行緒壓測
docker compose -f docker/docker-compose.yml run --rm lease-client-bench
```

預設壓測憑證僅涵蓋 ID `1–100`。 <br> 若增加執行緒，須另外匯出所需 ID，並避免與正在執行的車隊 ID 衝突。 <br> 

### 步驟四：執行自動化整合測試（CTest）
可在容器內直接執行完整單元與整合測試（包含 TLS 1.3、CRC 校驗、Socket 收送逾時、HMAC challenge-response、重放拒絕、權限隔離、憑證輪替/撤銷、稽核事件、TTL 過期回收與 100 路競爭測試）：

```bash
docker compose -f docker/docker-compose.yml exec -T --user 0 lease-server ctest --test-dir build --output-on-failure
docker compose -f docker/docker-compose.yml exec -T --user 0 lease-server bash -c 'source /opt/ros/jazzy/setup.bash && source /workspace/ros2_ws/install/setup.bash && ctest --test-dir ros2_ws/build/lease_rviz --output-on-failure'
```

建置目錄由 root 擁有，因此測試命令指定 root； <br> 正常服務仍使用 `LEASE_UID`/`LEASE_GID`。 <br> 

### 步驟五：輪替憑證
先輪替 Server 主檔，再從主檔匯出對應 Client 憑證； <br> 掛載的是目錄，原子替換檔案後容器可見新版本。 <br> 收到 `SIGHUP` 後 Server 會重新載入，並在每次請求前撤銷已移除或過期的 key。 <br> Client 應在舊 key 寬限期內重新啟動：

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

Server 稽核事件以不含密鑰的 JSONL 格式寫入 `$LEASE_DOCKER_DIR/data/audit.jsonl`，檔案為 `0600`。 <br> 請另行設定受限權限的備份與保留政策。 <br> 

### 步驟六：優雅關閉與清理資源
測試完成後，透過 `docker compose down` 發送 `SIGTERM` 給容器，觸發 `lease_server` 的 Graceful Shutdown 流程回收所有 Worker 子行程與共享記憶體：

```bash
docker compose -f docker/docker-compose.yml down
```

此命令只停止並移除目前 Compose 專案的容器與網路，不會刪除 `$LEASE_DOCKER_DIR` 中的憑證和稽核資料。 <br> 下次在相同目錄、同一組環境變數下執行 `docker compose -f docker/docker-compose.yml up -d` 可再次啟動。 <br> 

---

<div style="page-break-before: always;"></div>

## 5. 常見排錯（Troubleshooting）

* **Compose 建置出現 `x-docker-expose-session-sharedkey` 的 non-printable ASCII 錯誤：**
  * 可暫時停用 Compose Bake，再執行原本的建置與啟動指令：
    ```bash
    COMPOSE_BAKE=false docker compose -f docker/docker-compose.yml up --build -d
    ```
  * 此方法已在本環境的 Compose 2.40.3 測試建置； <br> `COMPOSE_BAKE=false` 已被標示為 deprecated，未來版本可能移除。 <br> 若仍失敗，請檢查 Docker Desktop、Compose 與 Buildx 更新及 Docker 使用的 context。 <br> 
* **`docker-credential-desktop.exe: exec format error`：**
  * 這表示 WSL 無法執行 Docker Desktop 的 Windows 憑證輔助程式。 <br> 可檢查 `ls /proc/sys/fs/binfmt_misc/WSLInterop`； <br> 若檔案不存在，請檢查 WSL Windows interop 與 Docker Desktop 的 WSL 整合。 <br> 重啟 WSL 會中斷所有 WSL 工作，請先儲存並關閉其他工作。 <br> 
  * 若只是要部署此使用公開基底映像的專案，可在已完成步驟一環境變數設定的 WSL 終端機執行以下暫時替代方式。 <br> 這也同時避開前述 Bake 錯誤：
    ```bash
    temp_docker_config="$(mktemp -d)" &&
    export DOCKER_CONFIG="$temp_docker_config" &&
    COMPOSE_BAKE=false docker compose -f docker/docker-compose.yml up --build -d
    ```
  * 等建置完成後，在**同一個終端機**確認服務狀態與日誌：
    ```bash
    docker compose -f docker/docker-compose.yml ps -a
    docker compose -f docker/docker-compose.yml logs --tail 30 lease-server lease-rviz-fleet
    ```
    暫時目錄不修改原有 Docker 設定檔，但 `DOCKER_CONFIG` 會在目前終端機切換至空設定，不含原本的登入資訊與 context； <br> 此方法需要預設 Docker 連線可用，不適用需要登入的私有 registry。 <br> 後續管理容器時應使用同一 Docker context。 <br> 處理完畢後，若原先未設定 `DOCKER_CONFIG`，可執行 `unset DOCKER_CONFIG`； <br> 否則恢復原本的值。 <br> 確認不再需要後，可自行移除 `temp_docker_config` 指向的暫時目錄。 <br> `COMPOSE_BAKE=false` 已被棄用，未來可能移除； <br> 長期應修復 WSL 與 Docker Desktop 整合。 <br> 
* **RViz2 視窗沒有出現：**
  * 先依上方步驟確認建置成功、Server 與車隊容器均在執行； <br> 若容器停止，查看最新錯誤日誌。 <br> 若仍顯示舊版的資源數，請確認新版映像已建置且容器已更新。 <br> 
  * 確認 `LEASE_LAUNCH_RVIZ` 未設為 `False`，並檢查 WSLg 的顯示設定：
    ```bash
    echo "DISPLAY=$DISPLAY"
    echo "LEASE_LAUNCH_RVIZ=${LEASE_LAUNCH_RVIZ:-未設定}"
    ls -l "$LEASE_X11_SOCKET_DIR"
    ```
  * 若日誌顯示 `qt.qpa.xcb: could not connect to display`，請確認 X11 socket 可用，並依 X Server 文件設定適當授權。 <br> `DISPLAY` 有值及 socket 目錄存在並不保證圖形連線一定成功。 <br> 
* **若使用 NVIDIA 獨立顯示卡且 RViz2 畫面掉幀：**
  * 安裝 `nvidia-container-toolkit` 後，可在 `docker-compose.yml` 的 `lease-rviz-fleet` 服務下加入 `runtime: nvidia` 與 `NVIDIA_VISIBLE_DEVICES=all` 啟用 GPU 硬體渲染。 <br> 
* **Client 顯示 `AUTH` 驗證失敗：**
  * 確認 Server 與該 Client 憑證檔含有相同 robot ID/key ID/密鑰，並檢查 `LEASE_UID`/`LEASE_GID` 與憑證檔擁有者一致、權限為 `0600`。 <br> 
* **`Address already in use`：**
  * `17077` 已被占用； <br> 檢查 WSL 與 Docker 已發布的埠號，確認擁有者後再處理。 <br> 不要同時啟動使用相同埠號的本機 Server。 <br> 
* **TLS 連線失敗或主機名稱不符：**
  * 確認 Client 設定了正確 `LEASE_TLS_CA`，CA 信任 Server 憑證，且連線的主機名/IP 位於憑證 SAN； <br> Server 私鑰須由執行 UID 擁有且模式為 `0600`。 <br> 