cmake_minimum_required(VERSION 3.16)
project(lease_rviz)

# ROS 2 ament 套件與 Qt RViz 面板共用 C++17 和自動 moc。
set(CMAKE_AUTOMOC ON)
if(NOT CMAKE_CXX_STANDARD)
  set(CMAKE_CXX_STANDARD 17)
endif()

find_package(ament_cmake REQUIRED)
find_package(rclcpp REQUIRED)
find_package(rclcpp_action QUIET)
find_package(visualization_msgs REQUIRED)
find_package(geometry_msgs REQUIRED)
find_package(nav2_msgs QUIET)
find_package(nav_msgs QUIET)
find_package(std_msgs REQUIRED)
find_package(rviz_common REQUIRED)
find_package(pluginlib REQUIRED)
find_package(Qt5 REQUIRED COMPONENTS Widgets Concurrent)
# lease_common 由專案根目錄建置；執行檔會把該路徑寫入 runtime search path。
find_library(LEASE_COMMON_LIBRARY
  NAMES lease_common
  PATHS "${CMAKE_CURRENT_SOURCE_DIR}/../../build/lib"
  NO_DEFAULT_PATH
)

if(NOT LEASE_COMMON_LIBRARY)
  message(FATAL_ERROR "lease_common.so not found; run `make` at project root first")
endif()

# 建置租約狀態視覺化器與純 ROS 2 艦隊模擬器。
add_executable(lease_visualizer src/lease_visualizer.cpp)
target_include_directories(lease_visualizer PRIVATE
  include
  "${CMAKE_CURRENT_SOURCE_DIR}/../../part1_server_common/include"
)
ament_target_dependencies(lease_visualizer
  rclcpp visualization_msgs geometry_msgs std_msgs
)
target_link_libraries(lease_visualizer "${LEASE_COMMON_LIBRARY}")
target_link_options(lease_visualizer PRIVATE
  "-Wl,-rpath,${CMAKE_CURRENT_SOURCE_DIR}/../../build/lib"
)
target_compile_options(lease_visualizer PRIVATE -Wall -Wextra -Wpedantic)

add_executable(lease_rviz_fleet_simulator src/lease_rviz_fleet_simulator.cpp)
target_include_directories(lease_rviz_fleet_simulator PRIVATE
  include
  "${CMAKE_CURRENT_SOURCE_DIR}/../../part1_server_common/include"
)
ament_target_dependencies(lease_rviz_fleet_simulator rclcpp std_msgs)
target_link_libraries(lease_rviz_fleet_simulator "${LEASE_COMMON_LIBRARY}")
target_link_options(lease_rviz_fleet_simulator PRIVATE
  "-Wl,-rpath,${CMAKE_CURRENT_SOURCE_DIR}/../../build/lib"
)
target_compile_options(lease_rviz_fleet_simulator PRIVATE -Wall -Wextra -Wpedantic)

# Nav2 coordinator 僅在可選的 action/Nav2 相依套件都存在時才加入。
if(rclcpp_action_FOUND AND nav2_msgs_FOUND AND nav_msgs_FOUND)
  add_executable(lease_nav2_coordinator src/lease_nav2_coordinator.cpp)
  target_include_directories(lease_nav2_coordinator PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../part1_server_common/include"
  )
  ament_target_dependencies(lease_nav2_coordinator
    rclcpp rclcpp_action nav2_msgs nav_msgs geometry_msgs
  )
  target_link_libraries(lease_nav2_coordinator "${LEASE_COMMON_LIBRARY}")
  target_link_options(lease_nav2_coordinator PRIVATE
    "-Wl,-rpath,${CMAKE_CURRENT_SOURCE_DIR}/../../build/lib"
  )
  target_compile_options(lease_nav2_coordinator PRIVATE -Wall -Wextra -Wpedantic)
  install(TARGETS lease_nav2_coordinator
    RUNTIME DESTINATION lib/${PROJECT_NAME}
  )
  message(STATUS "Nav2 lease coordinator enabled")
else()
  message(STATUS
    "Nav2 lease coordinator disabled; install Jazzy nav2_msgs, nav_msgs, and rclcpp_action"
  )
endif()

# RViz 控制面板以 pluginlib 匯出，並連結 Qt Widgets/Concurrent。
add_library(lease_rviz_panel SHARED
  src/lease_control_panel.cpp
  include/lease_rviz/lease_control_panel.hpp
)
target_include_directories(lease_rviz_panel PRIVATE
  include
  "${CMAKE_CURRENT_SOURCE_DIR}/../../part1_server_common/include"
)
ament_target_dependencies(lease_rviz_panel rclcpp rviz_common pluginlib std_msgs)
target_link_libraries(lease_rviz_panel
  "${LEASE_COMMON_LIBRARY}"
  Qt5::Widgets
  Qt5::Concurrent
)
target_link_options(lease_rviz_panel PRIVATE
  "-Wl,-rpath,${CMAKE_CURRENT_SOURCE_DIR}/../../build/lib"
)
target_compile_options(lease_rviz_panel PRIVATE -Wall -Wextra -Wpedantic)

pluginlib_export_plugin_description_file(rviz_common plugin_description.xml)

# 安裝節點、外掛、標頭、launch 檔與 RViz 預設設定。
install(TARGETS lease_visualizer lease_rviz_fleet_simulator lease_rviz_panel
  RUNTIME DESTINATION lib/${PROJECT_NAME}
  LIBRARY DESTINATION lib
)
install(DIRECTORY include/ DESTINATION include)
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/../../part1_server_common/include/lease/"
  DESTINATION include/lease
)
install(DIRECTORY launch/ DESTINATION share/${PROJECT_NAME}/launch)
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/../rviz/lease.rviz"
  DESTINATION share/${PROJECT_NAME}/rviz
)

# CTest 驗證地圖/交通幾何及需要測試伺服器的整合行為。
if(BUILD_TESTING)
  enable_testing()
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  add_executable(test_charging_zones test/test_charging_zones.cpp)
  target_include_directories(test_charging_zones PRIVATE
    include "${CMAKE_CURRENT_SOURCE_DIR}/../../part1_server_common/include"
  )
  add_test(NAME charging_zones COMMAND test_charging_zones)
  add_executable(test_fleet_map test/test_fleet_map.cpp)
  target_include_directories(test_fleet_map PRIVATE
    include "${CMAKE_CURRENT_SOURCE_DIR}/../../part1_server_common/include"
  )
  add_test(NAME fleet_map COMMAND test_fleet_map)
  add_executable(test_fleet_traffic test/test_fleet_traffic.cpp)
  target_include_directories(test_fleet_traffic PRIVATE
    include "${CMAKE_CURRENT_SOURCE_DIR}/../../part1_server_common/include"
  )
  add_test(NAME fleet_traffic COMMAND test_fleet_traffic)
  add_test(NAME charging_queue
    COMMAND Python3::Interpreter
      "${CMAKE_CURRENT_SOURCE_DIR}/test/test_charging_queue.py"
      "$<TARGET_FILE:lease_rviz_fleet_simulator>"
  )
  set_tests_properties(charging_queue PROPERTIES TIMEOUT 90)
  add_test(NAME service_zones
    COMMAND Python3::Interpreter
      "${CMAKE_CURRENT_SOURCE_DIR}/test/test_service_zones.py"
      "$<TARGET_FILE:lease_rviz_fleet_simulator>"
  )
  set_tests_properties(service_zones PROPERTIES TIMEOUT 120)
endif()

ament_package()
