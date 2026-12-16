include(FetchContent)
FetchContent_Declare(
  benchmark
  URL https://github.com/google/benchmark/archive/refs/tags/v1.8.3.tar.gz
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(BENCHMARK_ENABLE_GTEST_TESTS OFF CACHE BOOL "" FORCE)
set(BENCHMARK_INSTALL_DOCS OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(benchmark)

add_executable(fastbook_bench smoke_bench.cpp)
target_include_directories(fastbook_bench PRIVATE ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(fastbook_bench PRIVATE fastbook_warnings benchmark::benchmark_main)

# replay.cpp uses rdtsc, sched_getcpu and /proc/cpuinfo.
if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64" AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(fastbook_replay replay.cpp)
  target_include_directories(fastbook_replay PRIVATE ${PROJECT_SOURCE_DIR}/include)
  target_link_libraries(fastbook_replay PRIVATE fastbook_core fastbook_itch fastbook_warnings)
  # Printed in the report header, so debug numbers cannot pass for results.
  string(TOUPPER "${CMAKE_BUILD_TYPE}" replay_config)
  string(STRIP "${CMAKE_CXX_FLAGS} ${CMAKE_CXX_FLAGS_${replay_config}}" replay_flags)
  target_compile_definitions(fastbook_replay PRIVATE
    FASTBOOK_BUILD_TYPE="${CMAKE_BUILD_TYPE}"
    FASTBOOK_CXX_FLAGS="${replay_flags}")
endif()
