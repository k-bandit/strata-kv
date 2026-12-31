cmake_minimum_required(VERSION 3.20)
project(strata_kv LANGUAGES CXX)

option(STRATA_BUILD_TESTS "Build the tests" ${PROJECT_IS_TOP_LEVEL})
option(STRATA_BUILD_TOOLS "Build the command-line tool and benchmark" ${PROJECT_IS_TOP_LEVEL})
option(STRATA_WERROR "Treat warnings as errors" OFF)
set(STRATA_SANITIZE "" CACHE STRING "Sanitizers to enable, e.g. address,undefined or thread")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(PROJECT_IS_TOP_LEVEL AND NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

if(STRATA_SANITIZE)
  add_compile_options(-fsanitize=${STRATA_SANITIZE} -fno-omit-frame-pointer -fno-sanitize-recover=all)
  add_link_options(-fsanitize=${STRATA_SANITIZE})
endif()

find_package(Threads REQUIRED)

add_library(strata
  src/block.cc src/block_cache.cc src/bloom.cc src/checksum.cc src/db_impl.cc
  src/file.cc src/memtable.cc src/table.cc src/version.cc src/wal.cc)
target_include_directories(strata PUBLIC include PRIVATE src)
target_link_libraries(strata PUBLIC Threads::Threads)

add_library(strata_warnings INTERFACE)
if(MSVC)
  target_compile_options(strata_warnings INTERFACE /W4 $<$<BOOL:${STRATA_WERROR}>:/WX>)
else()
  target_compile_options(strata_warnings INTERFACE -Wall -Wextra -Wpedantic -Wshadow -Wconversion
    $<$<BOOL:${STRATA_WERROR}>:-Werror>)
endif()
target_link_libraries(strata PRIVATE $<BUILD_INTERFACE:strata_warnings>)

if(STRATA_BUILD_TOOLS)
  foreach(tool cli bench)
    add_executable(strata_${tool} tools/${tool}.cc)
    target_link_libraries(strata_${tool} PRIVATE strata strata_warnings)
  endforeach()
endif()

if(STRATA_BUILD_TESTS)
  include(FetchContent)
  set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
  set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(googletest
    URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.tar.gz
    URL_HASH SHA256=7b42b4d6ed48810c5362c265a17faebe90dc2373c885e5216439d37927f02926
    DOWNLOAD_EXTRACT_TIMESTAMP ON)
  FetchContent_MakeAvailable(googletest)
  enable_testing()
  include(GoogleTest)
  add_executable(strata_tests tests/storage_test.cc tests/db_test.cc tests/recovery_test.cc)
  target_include_directories(strata_tests PRIVATE src)
  target_link_libraries(strata_tests PRIVATE strata strata_warnings GTest::gtest_main)
  gtest_discover_tests(strata_tests DISCOVERY_TIMEOUT 60)
endif()
