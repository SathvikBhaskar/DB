cmake_minimum_required(VERSION 3.20)
project(Ignis VERSION 0.1.0 LANGUAGES CXX)

# ──────────────────────────────────────────────
# C++20 Standard
# ──────────────────────────────────────────────
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# ──────────────────────────────────────────────
# Compiler Flags
# ──────────────────────────────────────────────
add_compile_options(-Wall -Wextra -Wpedantic -Werror)

option(ENABLE_ASAN "Enable Address Sanitizer" OFF)
if(ENABLE_ASAN)
    add_compile_options(-fsanitize=address -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address)
endif()

# ──────────────────────────────────────────────
# Threading
# ──────────────────────────────────────────────
set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)

# ──────────────────────────────────────────────
# Dependencies
# ──────────────────────────────────────────────
find_package(Protobuf REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(GRPC REQUIRED grpc++ grpc)

find_package(spdlog REQUIRED)
find_package(fmt REQUIRED)

# GoogleTest
enable_testing()
find_package(GTest REQUIRED)

# Google Benchmark
find_package(benchmark REQUIRED)

# ──────────────────────────────────────────────
# Sub-directories
# ──────────────────────────────────────────────
add_subdirectory(wal)
add_subdirectory(storage)
add_subdirectory(raft)
add_subdirectory(rpc)
add_subdirectory(server)
add_subdirectory(client)
add_subdirectory(tests)
add_subdirectory(benchmark)
