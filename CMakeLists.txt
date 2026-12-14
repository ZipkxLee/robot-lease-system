cmake_minimum_required(VERSION 3.16)
project(robot_lease_system C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)

option(LEASE_DEBUG_BUILD "Compile debug logging into lease_common" ON)

find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED COMPONENTS Crypto SSL)
include(CTest)

add_library(lease_common SHARED
  part1_server_common/src/common/auth.c
  part1_server_common/src/common/protocol.c
  part1_server_common/src/common/socket.c
  part1_server_common/src/common/tls.c
  part1_server_common/src/common/log.c
)
target_include_directories(lease_common PUBLIC part1_server_common/include)
target_link_libraries(lease_common PUBLIC Threads::Threads OpenSSL::Crypto OpenSSL::SSL)
target_compile_options(lease_common PRIVATE -Wall -Wextra -Wpedantic)
if(LEASE_DEBUG_BUILD)
  target_compile_definitions(lease_common PUBLIC LS_DEBUG_BUILD=1)
endif()
set_target_properties(lease_common PROPERTIES
  VERSION 1.0.0
  SOVERSION 1
  LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib"
)

add_executable(lease_server part1_server_common/src/server/server.c)
target_include_directories(lease_server PRIVATE part1_server_common/include)
target_link_libraries(lease_server PRIVATE lease_common Threads::Threads)
target_compile_options(lease_server PRIVATE -Wall -Wextra -Wpedantic)

add_executable(lease_client part2_stress_client/src/client/client.c)
target_include_directories(lease_client PRIVATE part1_server_common/include)
target_link_libraries(lease_client PRIVATE lease_common Threads::Threads)
target_compile_options(lease_client PRIVATE -Wall -Wextra -Wpedantic)

if(BUILD_TESTING)
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  add_executable(test_protocol part1_server_common/tests/test_protocol.c)
  target_include_directories(test_protocol PRIVATE part1_server_common/include)
  target_link_libraries(test_protocol PRIVATE lease_common)
  add_test(NAME protocol_wire_helpers COMMAND test_protocol)
  add_executable(test_socket part1_server_common/tests/test_socket.c)
  target_include_directories(test_socket PRIVATE part1_server_common/include)
  target_link_libraries(test_socket PRIVATE lease_common)
  add_test(NAME socket_timeout_configuration COMMAND test_socket)
  add_executable(test_auth part1_server_common/tests/test_auth.c)
  target_include_directories(test_auth PRIVATE part1_server_common/include)
  target_link_libraries(test_auth PRIVATE lease_common)
  add_test(NAME hmac_credentials COMMAND test_auth)
  add_test(NAME lease_service_integration
    COMMAND Python3::Interpreter
      "${CMAKE_CURRENT_SOURCE_DIR}/part1_server_common/tests/integration.py"
      "$<TARGET_FILE:lease_server>"
      "$<TARGET_FILE:lease_client>"
  )
  set_tests_properties(lease_service_integration PROPERTIES TIMEOUT 60)
endif()

install(TARGETS lease_common lease_server lease_client
  LIBRARY DESTINATION lib
  RUNTIME DESTINATION bin
)
install(DIRECTORY part1_server_common/include/ DESTINATION include)
