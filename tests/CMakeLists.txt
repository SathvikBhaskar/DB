# Tests
# Sanity test
add_executable(ignis_sanity_test sanity_test.cpp)
target_link_libraries(ignis_sanity_test PRIVATE GTest::GTest GTest::Main Threads::Threads spdlog::spdlog)
add_test(NAME SanityTest COMMAND ignis_sanity_test)

# WAL tests
add_executable(ignis_wal_test test_wal.cpp)
target_include_directories(ignis_wal_test PRIVATE ${CMAKE_SOURCE_DIR})
target_link_libraries(ignis_wal_test PRIVATE ignis_wal GTest::GTest GTest::Main Threads::Threads spdlog::spdlog)
add_test(NAME WALTest COMMAND ignis_wal_test)

# MemTable tests
add_executable(ignis_memtable_test test_memtable.cpp)
target_include_directories(ignis_memtable_test PRIVATE ${CMAKE_SOURCE_DIR})
target_link_libraries(ignis_memtable_test PRIVATE ignis_storage GTest::GTest GTest::Main Threads::Threads spdlog::spdlog)
add_test(NAME MemTableTest COMMAND ignis_memtable_test)

# Engine integration tests
add_executable(ignis_engine_test test_engine.cpp)
target_include_directories(ignis_engine_test PRIVATE ${CMAKE_SOURCE_DIR})
target_link_libraries(ignis_engine_test PRIVATE ignis_storage GTest::GTest GTest::Main Threads::Threads spdlog::spdlog)
add_test(NAME EngineTest COMMAND ignis_engine_test)

# SSTable tests
add_executable(ignis_sstable_test test_sstable.cpp)
target_include_directories(ignis_sstable_test PRIVATE ${CMAKE_SOURCE_DIR})
target_link_libraries(ignis_sstable_test PRIVATE ignis_storage GTest::GTest GTest::Main Threads::Threads spdlog::spdlog)
add_test(NAME SSTableTest COMMAND ignis_sstable_test)

# Bloom filter tests
add_executable(ignis_bloom_test test_bloom.cpp)
target_include_directories(ignis_bloom_test PRIVATE ${CMAKE_SOURCE_DIR})
target_link_libraries(ignis_bloom_test PRIVATE ignis_storage GTest::GTest GTest::Main Threads::Threads spdlog::spdlog)
add_test(NAME BloomTest COMMAND ignis_bloom_test)

# Manifest tests
add_executable(ignis_manifest_test test_manifest.cpp)
target_include_directories(ignis_manifest_test PRIVATE ${CMAKE_SOURCE_DIR})
target_link_libraries(ignis_manifest_test PRIVATE ignis_storage GTest::GTest GTest::Main Threads::Threads spdlog::spdlog)
add_test(NAME ManifestTest COMMAND ignis_manifest_test)

# Compaction tests
add_executable(ignis_compaction_test test_compaction.cpp)
target_include_directories(ignis_compaction_test PRIVATE ${CMAKE_SOURCE_DIR})
target_link_libraries(ignis_compaction_test PRIVATE ignis_storage GTest::GTest GTest::Main Threads::Threads spdlog::spdlog)
add_test(NAME CompactionTest COMMAND ignis_compaction_test)

# Recovery stress tests
add_executable(ignis_recovery_test test_recovery.cpp)
target_include_directories(ignis_recovery_test PRIVATE ${CMAKE_SOURCE_DIR})
target_link_libraries(ignis_recovery_test PRIVATE ignis_storage GTest::GTest GTest::Main Threads::Threads spdlog::spdlog)
add_test(NAME RecoveryTest COMMAND ignis_recovery_test)

# Group commit tests
add_executable(ignis_groupcommit_test test_groupcommit.cpp)
target_include_directories(ignis_groupcommit_test PRIVATE ${CMAKE_SOURCE_DIR})
target_link_libraries(ignis_groupcommit_test PRIVATE ignis_storage GTest::GTest GTest::Main Threads::Threads spdlog::spdlog)
add_test(NAME GroupCommitTest COMMAND ignis_groupcommit_test)

# Optimization benchmarks
add_executable(ignis_optimize_test test_optimize.cpp)
target_include_directories(ignis_optimize_test PRIVATE ${CMAKE_SOURCE_DIR})
target_link_libraries(ignis_optimize_test PRIVATE ignis_storage GTest::GTest GTest::Main Threads::Threads spdlog::spdlog)
add_test(NAME OptimizeTest COMMAND ignis_optimize_test)

# Group commit benchmarks + async crash test
add_executable(ignis_bench_test test_bench.cpp)
target_include_directories(ignis_bench_test PRIVATE ${CMAKE_SOURCE_DIR})
target_link_libraries(ignis_bench_test PRIVATE ignis_storage GTest::GTest GTest::Main Threads::Threads spdlog::spdlog)
add_test(NAME BenchTest COMMAND ignis_bench_test)
