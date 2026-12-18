# `part1_server_common` 程式碼說明

本文件逐一說明此子專案中 C 標頭、C 實作、測試及 Python 工具檔案的用途。各檔案內的繁體中文註解會標示其主要資料結構、函式責任或測試情境。

## 公用介面：`include/lease/`

| 檔案 | 內容 |
| --- | --- |
| [`auth.h`](include/lease/auth.h) | 定義憑證與權限資料結構、金鑰與 nonce 長度，以及載入憑證、產生 HMAC 證明、比較證明和執行用戶端認證的介面。 |
| [`log.h`](include/lease/log.h) | 定義錯誤、警告、一般資訊及除錯層級，並提供帶有檔案和行號資訊的日誌函式與便利巨集。 |
| [`protocol.h`](include/lease/protocol.h) | 定義 LSv1 封包、操作碼、狀態碼、機器人狀態與資源數量常數，並宣告封包收送、CRC32 及網路位元組序轉換介面。 |
| [`socket.h`](include/lease/socket.h) | 宣告 TCP 用戶端連線、伺服器監聽、socket 逾時設定及連線關閉介面。 |
| [`tls.h`](include/lease/tls.h) | 宣告 TLS 1.3 伺服器初始化、用戶端／伺服器握手、完整長度資料傳輸及 TLS 連線關閉介面。 |

## 共用實作：`src/common/`

| 檔案 | 內容 |
| --- | --- |
| [`auth.c`](src/common/auth.c) | 解析受保護的憑證檔、驗證欄位與有效期限、選取符合權限的金鑰，並使用 OpenSSL 提供的安全亂數、HMAC-SHA256、常數時間比較和用戶端雙向認證。憑證及暫存認證資料在使用後會清除。 |
| [`log.c`](src/common/log.c) | 讀取 `LEASE_LOG_LEVEL` 作為日誌門檻，並以互斥鎖輸出含時間、行程 ID、來源檔案及行號的日誌。 |
| [`protocol.c`](src/common/protocol.c) | 實作 LSv1 固定長度標頭與 payload 的封包編碼／解碼、CRC32 驗證、整數和浮點數位元組序轉換，以及具整體逾時的完整資料收送。 |
| [`socket.c`](src/common/socket.c) | 解析 TCP 位址並建立用戶端或監聽 socket；用戶端連線使用逾時控制，成功後會進行 TLS 連線，關閉時委派 TLS 層清理工作階段。 |
| [`tls.c`](src/common/tls.c) | 建立只允許 TLS 1.3 的 OpenSSL context，檢查伺服器私鑰權限，驗證用戶端所連接的主機名稱與憑證，管理 socket 對應的 TLS 工作階段，並實作有期限的握手與完整資料傳輸。另包含明確啟用時使用的受保護展示用 key log。 |

## 伺服器：`src/server/`

| 檔案 | 內容 |
| --- | --- |
| [`server.c`](src/server/server.c) | 伺服器主程式。透過跨行程共享記憶體保存憑證、機器人狀態與租約表，並以具復原能力的互斥鎖保護狀態。負責 TLS 用戶端連線、nonce/HMAC 認證、每次請求的憑證撤銷與權限檢查、租約申請／續租／釋放、狀態與系統資訊回覆、JSON Lines 稽核、SIGHUP 憑證重載及子行程管理。 |

## 測試：`tests/`

| 檔案 | 內容 |
| --- | --- |
| [`test_auth.c`](tests/test_auth.c) | 認證模組單元測試：使用固定 HMAC-SHA256 測試向量檢查計算結果，並確認憑證檔載入、權限篩選及金鑰輪替時選取最高有效 `key_id`。 |
| [`test_protocol.c`](tests/test_protocol.c) | 協定模組單元測試：檢查 CRC32 標準向量，以及 16／32／64 位元整數和 32 位元浮點數的編碼、解碼往返結果。 |
| [`test_socket.c`](tests/test_socket.c) | Socket／封包接收測試：檢查逾時值設定、拒絕無效逾時，以及資料分段到達時封包接收是否遵守整體逾時上限。 |
| [`integration.py`](tests/integration.py) | Python 端對端測試工具。啟動測試伺服器並建立臨時 TLS 憑證和認證資料，驗證 TLS 版本、純文字拒絕、封包完整性、雙向認證與重放拒絕、權限、資源政策、租約期限與並行容量、憑證輪替／撤銷、稽核紀錄及 C 用戶端壓力測試。需以伺服器和 C 用戶端執行檔路徑作為命令列參數。 |

## 憑證管理工具：`tools/`

| 檔案 | 內容 |
| --- | --- |
| [`credential_admin.py`](tools/credential_admin.py) | 命令列憑證管理工具，提供 `generate`（建立憑證）、`export`（匯出指定 ID）、`add`（新增機器人）及 `rotate`（輪替金鑰並設定舊金鑰寬限期限）。讀取時會驗證檔案擁有者、權限及欄位；寫入時使用權限為 `0600` 的暫存檔並以原子操作更新。 |

## 程式碼流程概覽

1. `socket.c` 建立 TCP 連線後呼叫 `tls.c` 完成 TLS 1.3 握手；封包資料由 `protocol.c` 編碼及驗證。
2. 伺服器在 `server.c` 驗證客戶端 nonce/HMAC，依請求操作檢查憑證權限，再更新共用的租約或機器人狀態。
3. `auth.c` 與 `credential_admin.py` 共用相同的憑證欄位格式；伺服器可在收到 SIGHUP 後重新載入憑證。
4. `tests/` 中的 C 測試涵蓋模組行為，`integration.py` 則測試伺服器與用戶端之間的完整協定流程。
