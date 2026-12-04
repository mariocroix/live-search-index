cmake_minimum_required(VERSION 3.16)

project(live_search_index
        VERSION 0.1.0
        DESCRIPTION "Live search index with copy-on-write snapshots"
        LANGUAGES CXX)

# ---------------------------------------------------------------------------
# Language standard: C++17, no compiler-specific extensions (-std=c++17,
# not -std=gnu++17), so the code is portable between Clang and GCC.
# ---------------------------------------------------------------------------
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Used by editors and clang-tidy to know the exact compile flags.
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# No build type given on the command line -> Debug (single-config generators).
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type" FORCE)
endif()

# ---------------------------------------------------------------------------
# Options
# ---------------------------------------------------------------------------
option(LSI_BUILD_TESTS "Build the unit and concurrency tests" ON)
option(LSI_BUILD_BENCHMARKS "Build the benchmark program" ON)
set(LSI_SANITIZER "" CACHE STRING "Sanitizer to enable: thread, address, or empty")
set_property(CACHE LSI_SANITIZER PROPERTY STRINGS "" thread address)

# ---------------------------------------------------------------------------
# Dependencies
# ---------------------------------------------------------------------------
find_package(Threads REQUIRED)
include(cmake/CPM.cmake)

# ---------------------------------------------------------------------------
# Compiler settings shared by every target of this project
# ---------------------------------------------------------------------------
add_library(lsi_compile_options INTERFACE)
target_compile_options(lsi_compile_options INTERFACE
        $<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-Wall -Wextra -Wpedantic -Wshadow -Wconversion>)

# The checker compares scores bit for bit with a brute-force search. That
# only works if `score += tf * idf` is rounded the same way everywhere, so
# fusing it into one multiply-add instruction (FMA) is turned off: Clang
# does it by default on ARM64 (the M1), and only sometimes, depending on
# how the code is optimized.
target_compile_options(lsi_compile_options INTERFACE
        $<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-ffp-contract=off>)

if(LSI_SANITIZER STREQUAL "thread")
    target_compile_options(lsi_compile_options INTERFACE -fsanitize=thread -fno-omit-frame-pointer -g)
    target_link_options(lsi_compile_options INTERFACE -fsanitize=thread)
elseif(LSI_SANITIZER STREQUAL "address")
    target_compile_options(lsi_compile_options INTERFACE -fsanitize=address,undefined -fno-omit-frame-pointer -g)
    target_link_options(lsi_compile_options INTERFACE -fsanitize=address,undefined)
elseif(NOT LSI_SANITIZER STREQUAL "")
    message(FATAL_ERROR "LSI_SANITIZER must be 'thread', 'address' or empty, got '${LSI_SANITIZER}'")
endif()

# ---------------------------------------------------------------------------
# The library: all project code lives here; tests, benchmarks and the demo
# link against it.
# ---------------------------------------------------------------------------
add_library(lsi STATIC
        src/tokenizer.cpp
        src/segment.cpp
        src/scoring.cpp
        src/snapshot.cpp
        src/cow_index.cpp
        src/change_history.cpp
        src/checker.cpp
        src/recording_index.cpp
        src/mutable_index.cpp
        src/rwlock_index.cpp
        src/naive_index.cpp)
target_include_directories(lsi PUBLIC ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(lsi PUBLIC Threads::Threads lsi_compile_options)

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------
# Test helpers (tests/support/): the workloads, the brute-force search and
# the concurrency helpers. Used by the tests AND by the benchmark's
# correctness suite, so it is a target of its own rather than a path that
# the benchmark reaches into.
add_library(lsi_test_support INTERFACE)
target_include_directories(lsi_test_support INTERFACE ${PROJECT_SOURCE_DIR}/tests)
target_link_libraries(lsi_test_support INTERFACE lsi)

if(LSI_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

if(LSI_BUILD_BENCHMARKS)
    add_subdirectory(bench)
endif()
