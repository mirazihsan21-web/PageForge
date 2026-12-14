cmake_minimum_required(VERSION 3.20)
project(PageForge LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

if(NOT WIN32)
  message(FATAL_ERROR "PageForge currently targets Windows (VEH + VirtualAlloc). A POSIX backend is future work.")
endif()

add_compile_options(-Wall -Wextra)

# Third-party: LZ4 (BSD-2-Clause)
add_library(lz4 STATIC third_party/lz4/lz4.c)
target_include_directories(lz4 PUBLIC third_party/lz4)

# Core engine library
add_library(pf_core STATIC
  src/vm/sys.cpp
  src/vm/policy.cpp
  src/vm/store.cpp
  src/vm/pager.cpp
  src/vm/kswapd.cpp
  src/workloads/workload.cpp
  src/telemetry/telemetry.cpp
  src/bench/bench.cpp
  src/lib/memory.cpp
)
target_include_directories(pf_core PUBLIC src)
target_link_libraries(pf_core PUBLIC lz4 psapi)

add_executable(pageforge src/main.cpp examples/productdb.cpp)
target_link_libraries(pageforge PRIVATE pf_core)
# Static runtime so the .exe runs on machines without MinGW installed.
target_link_options(pageforge PRIVATE -static)

# Example application that uses the pf::Memory library
add_executable(productdb examples/productdb.cpp)
target_compile_definitions(productdb PRIVATE PF_PRODUCTDB_MAIN)
target_link_libraries(productdb PRIVATE pf_core)
target_link_options(productdb PRIVATE -static)

# PageForge Cache: Redis-compatible server whose values live in pf::Memory
add_library(pf_cache STATIC
  src/cache/arena.cpp
  src/cache/resp.cpp
  src/cache/keyspace.cpp
  src/cache/server.cpp
  src/cache/snapshot.cpp
)
target_link_libraries(pf_cache PUBLIC pf_core ws2_32)

add_executable(pfcache apps/pfcache.cpp)
target_link_libraries(pfcache PRIVATE pf_cache advapi32)
target_link_options(pfcache PRIVATE -static)

add_executable(pfbench apps/pfbench.cpp)   # load tester / data checker
target_include_directories(pfbench PRIVATE src)
target_link_libraries(pfbench PRIVATE ws2_32)
target_link_options(pfbench PRIVATE -static)

add_executable(pfhog apps/pfhog.cpp src/vm/sys.cpp)  # real memory pressure for testing
target_include_directories(pfhog PRIVATE src)
target_link_options(pfhog PRIVATE -static)

# Tests (doctest, MIT)
enable_testing()
add_executable(pf_tests
  tests/test_main.cpp
  tests/test_policy.cpp
  tests/test_queue.cpp
  tests/test_pager.cpp
  tests/test_workload.cpp
  tests/test_optim.cpp
  tests/test_cache.cpp
)
target_include_directories(pf_tests PRIVATE third_party/doctest)
target_link_libraries(pf_tests PRIVATE pf_cache)
target_link_options(pf_tests PRIVATE -static)

add_test(NAME unit_and_integration COMMAND pf_tests)
# The livelock guard must abort with a clear message instead of spinning forever.
add_test(NAME livelock_guard COMMAND pageforge selftest-livelock)
set_tests_properties(livelock_guard PROPERTIES
  PASS_REGULAR_EXPRESSION "livelock detected"
  TIMEOUT 20)
add_test(NAME belady_cli COMMAND pageforge belady --frames 3)
set_tests_properties(belady_cli PROPERTIES PASS_REGULAR_EXPRESSION "\"faults\":9")

# End-to-end test of the cache server over TCP (needs Python 3, stdlib only).
find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
  add_test(NAME cache_integration
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/cache_integration.py $<TARGET_FILE:pfcache>)
add_test(NAME cache_integration_threads
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/cache_integration.py $<TARGET_FILE:pfcache> --io threads)
  set_tests_properties(cache_integration PROPERTIES TIMEOUT 300 PASS_REGULAR_EXPRESSION "all passed")
endif()
