cmake_minimum_required(VERSION 3.20)
project(lsm_kv_store CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(LSM_BUILD_TESTS "Build tests" ON)
set(LSM_SANITIZE "" CACHE STRING "Sanitizers to enable, e.g. address,undefined or thread")
option(LSM_UBSAN_TRAP "UBSan in trap mode (no runtime library needed, works on MinGW)" OFF)

set(LSM_WARNINGS -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion -Werror)

if(LSM_SANITIZE)
  add_compile_options(-fsanitize=${LSM_SANITIZE} -fno-omit-frame-pointer)
  add_link_options(-fsanitize=${LSM_SANITIZE})
endif()
if(LSM_UBSAN_TRAP)
  add_compile_options(-fsanitize=undefined -fsanitize-undefined-trap-on-error)
endif()

find_package(Threads REQUIRED)

add_library(lsm
  src/bloom.cpp
  src/coding.cpp
  src/crc32.cpp
  src/db.cpp
  src/fault.cpp
  src/file_util.cpp
  src/iterator.cpp
  src/manifest.cpp
  src/memtable.cpp
  src/sstable.cpp
  src/status.cpp
  src/wal.cpp
)
target_include_directories(lsm PUBLIC include PRIVATE src)
target_compile_options(lsm PRIVATE ${LSM_WARNINGS})
target_link_libraries(lsm PUBLIC Threads::Threads)

add_executable(lsm_cli tools/lsm_cli.cpp)
target_link_libraries(lsm_cli PRIVATE lsm)
target_compile_options(lsm_cli PRIVATE ${LSM_WARNINGS})

add_executable(lsm_bench tools/lsm_bench.cpp)
target_link_libraries(lsm_bench PRIVATE lsm)
target_compile_options(lsm_bench PRIVATE ${LSM_WARNINGS})

if(LSM_BUILD_TESTS)
  include(FetchContent)
  FetchContent_Declare(googletest
    URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.tar.gz
    URL_HASH SHA256=7b42b4d6ed48810c5362c265a17faebe90dc2373c885e5216439d37927f02926
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
  set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
  set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(googletest)

  add_executable(lsm_crash_helper tests/crash_helper.cpp tests/test_util.cpp)
  target_link_libraries(lsm_crash_helper PRIVATE lsm)
  target_include_directories(lsm_crash_helper PRIVATE src)
  target_compile_options(lsm_crash_helper PRIVATE ${LSM_WARNINGS})

  add_executable(lsm_tests
    tests/bloom_test.cpp
    tests/coding_test.cpp
    tests/compaction_test.cpp
    tests/manifest_test.cpp
    tests/model_test.cpp
    tests/sstable_test.cpp
    tests/crash_test.cpp
    tests/crc32_test.cpp
    tests/db_test.cpp
    tests/memtable_test.cpp
    tests/test_util.cpp
    tests/wal_test.cpp
  )
  target_link_libraries(lsm_tests PRIVATE lsm GTest::gtest_main)
  target_include_directories(lsm_tests PRIVATE src)
  target_compile_options(lsm_tests PRIVATE ${LSM_WARNINGS})
  target_compile_definitions(lsm_tests PRIVATE LSM_CRASH_HELPER="$<TARGET_FILE:lsm_crash_helper>")
  add_dependencies(lsm_tests lsm_crash_helper)

  enable_testing()
  include(GoogleTest)
  gtest_discover_tests(lsm_tests DISCOVERY_TIMEOUT 60)
endif()
