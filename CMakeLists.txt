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
find_package(spdlog REQUIRED)
find_package(fmt REQUIRED)

include(CTest)

# ──────────────────────────────────────────────
# Sub-directories
# ──────────────────────────────────────────────
add_subdirectory(wal)
add_subdirectory(storage)
if(BUILD_TESTING)
    find_package(GTest REQUIRED)
    add_subdirectory(tests)
endif()

# Minimal command-line example for exercising the embedded engine.
add_executable(ignis cli/main.cpp)
target_link_libraries(ignis PRIVATE ignis_storage)

# Fixed, disposable walkthrough used by the browser Engine Inspector.
add_executable(ignis-inspect cli/inspect.cpp)
target_link_libraries(ignis-inspect PRIVATE ignis_storage)
