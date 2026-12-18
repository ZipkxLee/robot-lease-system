# 程式碼與設定檔說明

本文件說明 `part3_ros2_visualization` 工作區中各個程式碼、測試及執行設定檔的用途。對應檔案也已加入中文註解，標示檔案責任與重要邏輯區塊。

## 套件建置與外掛描述

| 檔案 | 內容 |
|---|---|
| `lease_rviz/CMakeLists.txt` | 定義 `lease_rviz` 的 C++17/Qt 建置方式、ROS 2 相依套件、執行檔與 RViz 外掛、安裝資源，以及 C++/Python 測試。Nav2 coordinator 會在相依套件可用時才建置。 |
| `lease_rviz/package.xml` | ROS 2 套件中繼資料與執行、建置相依性，並宣告 ament_cmake 建置類型及 RViz 外掛描述檔。 |
| `lease_rviz/plugin_description.xml` | 將 `lease_rviz::LeaseControlPanel` 註冊為 RViz `Panel` 外掛，讓 RViz 可載入控制面板。 |

## 共用地圖與控制面板介面

| 檔案 | 內容 |
|---|---|
| `lease_rviz/include/lease_rviz/fleet_map.hpp` | 定義餐廳地圖、服務區、充電器、走廊、桌椅與障礙物常數，以及座標/網格轉換、充電等待區判定和路徑可通行檢查。 |
| `lease_rviz/include/lease_rviz/fleet_traffic.hpp` | 提供機器人移動線段的安全距離檢查，以及在受限範圍內尋找安全讓路位置的共用函式。 |
| `lease_rviz/include/lease_rviz/lease_control_panel.hpp` | 宣告 RViz 租約控制面板的 Qt 事件、輸入欄位、狀態表格、ROS 2 publisher 與非同步操作介面。 |

## ROS 2 節點與啟動檔

| 檔案 | 內容 |
|---|---|
| `lease_rviz/src/lease_control_panel.cpp` | 實作 RViz 控制面板：透過 TLS/LSv1 查詢伺服器快照、申請/續租/釋放資源租約、回報機器人狀態，並顯示機器人和資源清單；電源控制命令則經 ROS 2 topic 發送。 |
| `lease_rviz/src/lease_nav2_coordinator.cpp` | 管理少量 Nav2 機器人的示範節點；透過租約伺服器取得走廊或充電器，使用 Nav2 action 導航，並模擬電量消耗與充電。 |
| `lease_rviz/src/lease_rviz_fleet_simulator.cpp` | 多機器人自主模擬節點；為機器人分派服務區、規劃避障路徑、管理走廊/充電器租約、處理充電排隊與電源命令，並回報伺服器狀態。 |
| `lease_rviz/src/lease_visualizer.cpp` | 以唯讀憑證定期擷取伺服器狀態，將地圖、服務區、資源租約、機器人位置與狀態轉成 RViz `MarkerArray`。 |
| `lease_rviz/launch/lease_nav2_sim.launch.py` | 啟動 1–4 台 TurtleBot3/Nav2 模擬器、租約視覺化/協調節點及可選的 RViz；檢查 Gazebo 與必要 TLS 憑證設定。 |
| `lease_rviz/launch/lease_rviz_fleet.launch.py` | 啟動多機器人租約模擬器、可選的視覺化節點及可選的 RViz，並提供伺服器和機器人範圍參數。 |

## 測試

| 檔案 | 內容 |
|---|---|
| `lease_rviz/test/test_charging_queue.py` | 建立暫時測試伺服器和憑證，確認機器人會在所屬服務區的充電器等待區排隊、等待時不移動，且充電器釋放後能取得租約。 |
| `lease_rviz/test/test_charging_zones.cpp` | 檢查各充電器等待環帶的內外半徑邊界，並確認每個等待區都有安全且可通行的位置。 |
| `lease_rviz/test/test_fleet_map.cpp` | 驗證地圖尺寸與幾何配置、網格連通性、走廊/桌椅安全距離、服務區資源歸屬及服務區內目的地可達性。 |
| `lease_rviz/test/test_fleet_traffic.cpp` | 驗證迎面而來的機器人會被判定為阻塞、讓路目標不越出走廊且移動路徑保持安全。 |
| `lease_rviz/test/test_service_zones.py` | 執行 100 台機器人的整合測試，檢查連線、位置服務區限制、桌位配送和充電器租約分配。 |

## RViz 顯示設定

| 檔案 | 內容 |
|---|---|
| `rviz/lease.rviz` | 設定 RViz 固定座標框架、地圖 MarkerArray、Nav2 路徑顯示、租約控制面板、互動工具及初始視角。 |
