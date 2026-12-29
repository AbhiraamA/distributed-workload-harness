cmake_minimum_required(VERSION 3.22)
project(dwh VERSION 1.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(PLATFORM_SOURCE src/platform/linux.cpp)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
  set(PLATFORM_SOURCE src/platform/macos.cpp)
else()
  message(FATAL_ERROR "Unsupported system ${CMAKE_SYSTEM_NAME}. Build on Linux or macOS.")
endif()

option(DWH_BUILD_TESTS "Build unit tests" ON)
set(DWH_SANITIZE "" CACHE STRING "Sanitizer, e.g. address,undefined or thread")

find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
find_package(nlohmann_json REQUIRED)
pkg_check_modules(GRPC REQUIRED IMPORTED_TARGET grpc++ protobuf)
pkg_check_modules(YAML REQUIRED IMPORTED_TARGET yaml-cpp)
find_program(PROTOC protoc REQUIRED)
find_program(GRPC_PLUGIN grpc_cpp_plugin REQUIRED)

if(DWH_SANITIZE)
  add_compile_options(-fsanitize=${DWH_SANITIZE} -fno-omit-frame-pointer)
  add_link_options(-fsanitize=${DWH_SANITIZE})
endif()

set(GEN ${CMAKE_BINARY_DIR}/gen)
file(MAKE_DIRECTORY ${GEN})
add_custom_command(
  OUTPUT ${GEN}/dwh.pb.cc ${GEN}/dwh.pb.h ${GEN}/dwh.grpc.pb.cc ${GEN}/dwh.grpc.pb.h
  COMMAND ${PROTOC} -I ${CMAKE_SOURCE_DIR}/proto --cpp_out=${GEN} --grpc_out=${GEN}
          --plugin=protoc-gen-grpc=${GRPC_PLUGIN} dwh.proto
  DEPENDS proto/dwh.proto)
add_library(dwh_proto STATIC ${GEN}/dwh.pb.cc ${GEN}/dwh.grpc.pb.cc)
target_include_directories(dwh_proto SYSTEM PUBLIC ${GEN})
target_link_libraries(dwh_proto PUBLIC PkgConfig::GRPC Threads::Threads)

add_library(dwh_warnings INTERFACE)
target_compile_options(dwh_warnings INTERFACE -Wall -Wextra -Wshadow)

# System under test. Shares only proto and input generation with the harness.
add_library(kernels STATIC src/workloads/kernels.cpp)
target_include_directories(kernels PUBLIC src)
target_link_libraries(kernels PUBLIC nlohmann_json::nlohmann_json PRIVATE dwh_warnings)
foreach(name worker worker_mutant)
  add_executable(${name} src/worker/main.cpp)
  target_link_libraries(${name} PRIVATE dwh_proto kernels dwh_warnings)
endforeach()
target_compile_definitions(worker_mutant PRIVATE DWH_MUTANTS)

# Harness.
add_library(harness STATIC
  src/oracle/oracle.cpp src/harness/config.cpp src/harness/ledger.cpp src/harness/proxy.cpp
  src/harness/launcher.cpp src/harness/dispatcher.cpp src/harness/stats.cpp
  src/harness/runner.cpp src/harness/analysis.cpp src/platform/posix.cpp ${PLATFORM_SOURCE})
target_include_directories(harness PUBLIC src)
target_link_libraries(harness PUBLIC dwh_proto PkgConfig::YAML nlohmann_json::nlohmann_json
                      PRIVATE dwh_warnings)
add_executable(dwh src/harness/main.cpp)
target_link_libraries(dwh PRIVATE harness dwh_warnings)

if(DWH_BUILD_TESTS)
  enable_testing()
  find_package(GTest REQUIRED)
  add_executable(unit_tests tests/test_stats.cpp tests/test_config.cpp tests/test_oracle.cpp
                 tests/test_ledger.cpp tests/test_proxy.cpp tests/test_analysis.cpp
                 tests/test_platform.cpp)
  target_link_libraries(unit_tests PRIVATE harness kernels GTest::gtest_main dwh_warnings)
  target_compile_definitions(unit_tests PRIVATE SOURCE_DIR="${CMAKE_SOURCE_DIR}"
                             TEST_CHILD="$<TARGET_FILE:test_child>")
  add_dependencies(unit_tests test_child)
  # Stands in for a worker, so it is never sanitized: AddressSanitizer replaces the
  # allocator whose behaviour is under test.
  add_executable(test_child tests/child.cpp)
  target_compile_options(test_child PRIVATE -fno-sanitize=all)
  target_link_options(test_child PRIVATE -fno-sanitize=all)
  include(GoogleTest)
  gtest_discover_tests(unit_tests)
endif()
