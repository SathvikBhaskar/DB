# Storage Engine Library
add_library(ignis_storage STATIC
    memtable.cpp
    engine.cpp
    sstable.cpp
    sstable_builder.cpp
    bloom.cpp
    manifest.cpp
)

target_include_directories(ignis_storage PUBLIC ${CMAKE_SOURCE_DIR})
target_link_libraries(ignis_storage PUBLIC ignis_wal Threads::Threads spdlog::spdlog fmt::fmt)
target_compile_features(ignis_storage PUBLIC cxx_std_20)
