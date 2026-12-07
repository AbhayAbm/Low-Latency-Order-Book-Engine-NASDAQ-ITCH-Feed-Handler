cmake_minimum_required(VERSION 3.25)
project(order_book LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

option(OB_SANITIZE    "AddressSanitizer + UBSan" OFF)
# ThreadSanitizer cannot be combined with AddressSanitizer, so it is a third
# build rather than part of the debug one. It is the only tool that can show
# a data race in the ring buffer: concurrent tests that merely pass prove
# nothing, because a race is free to not happen.
option(OB_TSAN        "ThreadSanitizer"           OFF)
option(OB_NATIVE_ARCH "Optimize for this CPU"    OFF)

# Downloaded on first configure. Pinned so every machine gets the same version.
include(FetchContent)
FetchContent_Declare(googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG v1.15.2 GIT_SHALLOW TRUE)
FetchContent_Declare(benchmark
    GIT_REPOSITORY https://github.com/google/benchmark.git
    GIT_TAG v1.9.1 GIT_SHALLOW TRUE)
set(INSTALL_GTEST            OFF)
set(BENCHMARK_ENABLE_TESTING OFF)
set(BENCHMARK_ENABLE_WERROR  OFF)
FetchContent_MakeAvailable(googletest benchmark)

# Applies to the targets declared below, not to the dependencies above.
add_compile_options(-Wall -Wextra -Wconversion)

if(OB_NATIVE_ARCH)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64")
        add_compile_options(-mcpu=native)   # ARM: -mcpu picks the core
    else()
        add_compile_options(-march=native)  # x86: -march does
    endif()
endif()

if(OB_SANITIZE AND OB_TSAN)
    message(FATAL_ERROR "OB_SANITIZE and OB_TSAN cannot both be on")
endif()

if(OB_TSAN)
    add_compile_options(-fsanitize=thread -g -fno-omit-frame-pointer)
    add_link_options(-fsanitize=thread)
endif()

if(OB_SANITIZE)
    # -fno-sanitize-recover: make UB abort instead of warn-and-continue.
    add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=undefined)
    add_link_options(-fsanitize=address,undefined)
endif()

# The ring buffer tests start threads.
find_package(Threads REQUIRED)

enable_testing()

# PUBLIC on the include directory means anything linking ob_engine also gets
# engine/include on its include path, so the tests need no setup of their own.
add_library(ob_engine engine/src/order_book.cpp)
target_include_directories(ob_engine PUBLIC engine/include)

# The order-flow simulator. Not part of the engine: it generates input for it.
add_library(ob_feed
    feed/src/book_builder.cpp
    feed/src/udp_receiver.cpp
    feed/src/feed_handler.cpp)
target_include_directories(ob_feed PUBLIC feed/include)
target_link_libraries(ob_feed PUBLIC ob_engine Threads::Threads)

add_library(ob_sim matching/src/simulator.cpp)
target_include_directories(ob_sim PUBLIC matching/include)
target_link_libraries(ob_sim PUBLIC ob_engine)

add_executable(ob_tests
    tests/test_order.cpp
    tests/test_order_index.cpp
    tests/test_level_bitmap.cpp
    tests/test_order_book.cpp
    tests/test_matching.cpp
    tests/test_simulator.cpp
    tests/test_itch.cpp
    tests/test_book_building.cpp
    tests/test_book_builder.cpp
    tests/test_spsc_ring.cpp
    tests/test_moldudp64.cpp
    tests/test_udp_receiver.cpp
    tests/test_feed_handler.cpp)
# ob_sim links ob_engine PUBLIC, so ob_engine arrives transitively.
target_include_directories(ob_tests PRIVATE tests)
target_link_libraries(ob_tests PRIVATE ob_sim ob_feed GTest::gtest_main Threads::Threads)
add_test(NAME ob_tests COMMAND ob_tests)

add_executable(ob_bench bench/bench_engine.cpp)
target_link_libraries(ob_bench PRIVATE ob_sim benchmark::benchmark)

# Latency histogram harness. No Google Benchmark: it reports batch means, and
# a trading engine is judged on its tail.
# The actual programs: everything else is a test, a benchmark or a library.
add_executable(ob_feed_handler apps/feed_handler_main.cpp)
target_link_libraries(ob_feed_handler PRIVATE ob_feed)

# Sends a real ITCH file over UDP as MoldUDP64, to drive ob_feed_handler.
add_executable(ob_publish apps/publish_main.cpp)
target_link_libraries(ob_publish PRIVATE ob_feed)

# Replays a real NASDAQ ITCH day file. Needs the timer, hence the . include.
add_executable(ob_replay apps/replay_main.cpp)
target_include_directories(ob_replay PRIVATE .)
target_link_libraries(ob_replay PRIVATE ob_feed)

add_executable(ob_ring_bench bench/bench_ring.cpp)
target_include_directories(ob_ring_bench PRIVATE .)
target_link_libraries(ob_ring_bench PRIVATE ob_feed Threads::Threads)

add_executable(ob_latency bench/latency.cpp)
target_include_directories(ob_latency PRIVATE .)
target_link_libraries(ob_latency PRIVATE ob_sim)

