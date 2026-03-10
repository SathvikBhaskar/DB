# WAL Library
add_library(ignis_wal STATIC
    wal.cpp
)

target_include_directories(ignis_wal PUBLIC ${CMAKE_SOURCE_DIR})
target_link_libraries(ignis_wal PUBLIC Threads::Threads spdlog::spdlog fmt::fmt)
target_compile_features(ignis_wal PUBLIC cxx_std_20)
