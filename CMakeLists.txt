cmake_minimum_required(VERSION 3.16)
project(seqlock_market_data LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(Threads REQUIRED)

# The library is the three headers in include/.
add_library(seqlock INTERFACE)
target_include_directories(seqlock INTERFACE include)
target_link_libraries(seqlock INTERFACE Threads::Threads)

# Demo: a feed thread per symbol and two reader threads per symbol, for 5 seconds.
add_executable(market_data_demo src/main.cpp)
target_link_libraries(market_data_demo PRIVATE seqlock)

# Benchmark: write and read cost, readers under a writer, seqlock vs mutex.
add_executable(benchmark benchmarks/benchmark.cpp)
target_link_libraries(benchmark PRIVATE seqlock)

# Tests. The checks do not use assert(), so they also run in a Release build.
enable_testing()
add_executable(tests_seqlock tests/tests_seqlock.cpp)
target_link_libraries(tests_seqlock PRIVATE seqlock)
add_test(NAME tests_seqlock COMMAND tests_seqlock)
