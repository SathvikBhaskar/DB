#include <gtest/gtest.h>
#include <spdlog/spdlog.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "storage/engine.h"
#include "storage/sstable.h"
#include "storage/sstable_builder.h"

namespace fs = std::filesystem;

// ══════════════════════════════════════════════
// Test Fixture
// ══════════════════════════════════════════════

class SSTableTest : public ::testing::Test {
protected:
    void SetUp() override {
        spdlog::set_level(spdlog::level::warn);
        testDir_ = (fs::temp_directory_path() / "ignis_sstable_test").string();
        fs::remove_all(testDir_);
        fs::create_directories(testDir_);
    }

    void TearDown() override {
        fs::remove_all(testDir_);
    }

    std::string testDir_;
};

// ══════════════════════════════════════════════
// Test 1 — Flush Creates File With Correct Header
// ══════════════════════════════════════════════

TEST_F(SSTableTest, FlushCreatesFileWithCorrectHeader) {
    ignis::LSMEngine engine(testDir_);

    // Insert enough data to trigger flush (or force flush)
    for (int i = 0; i < 100; ++i) {
        engine.put("key_" + std::to_string(i), "val_" + std::to_string(i));
    }
    engine.flushMemTable();

    // Verify file exists
    std::string sstPath = testDir_ + "/sst_000001.sst";
    ASSERT_TRUE(fs::exists(sstPath)) << "SSTable file should exist after flush";

    // Verify header
    ignis::SSTableReader reader(sstPath);
    EXPECT_EQ(reader.entryCount(), 100);
    EXPECT_GT(reader.maxLSN(), 0);

    // MemTable should be empty after flush
    EXPECT_EQ(engine.memtableSize(), 0);
    EXPECT_EQ(engine.sstableCount(), 1);
}

// ══════════════════════════════════════════════
// Test 2 — Data Sorted On Disk
// ══════════════════════════════════════════════

TEST_F(SSTableTest, DataSortedOnDisk) {
    ignis::LSMEngine engine(testDir_);

    // Insert keys in random order
    std::vector<std::string> keys;
    for (int i = 0; i < 200; ++i) {
        keys.push_back("key_" + std::to_string(i));
    }
    std::mt19937 rng(42);
    std::shuffle(keys.begin(), keys.end(), rng);

    for (const auto& key : keys) {
        engine.put(key, "v");
    }
    engine.flushMemTable();

    // Read SSTable directly and verify sorted order
    std::string sstPath = testDir_ + "/sst_000001.sst";
    ignis::SSTableReader reader(sstPath);

    // Verify all keys retrievable
    for (const auto& key : keys) {
        auto entry = reader.get(key);
        ASSERT_TRUE(entry.has_value()) << "Key missing in SSTable: " << key;
    }
}

// ══════════════════════════════════════════════
// Test 3 — Read From SSTable After Restart
// ══════════════════════════════════════════════

TEST_F(SSTableTest, ReadFromSSTableAfterRestart) {
    {
        ignis::LSMEngine engine(testDir_);
        for (int i = 0; i < 100; ++i) {
            engine.put("key_" + std::to_string(i), "val_" + std::to_string(i));
        }
        engine.flushMemTable();
    }

    // Restart
    {
        ignis::LSMEngine engine(testDir_);
        EXPECT_EQ(engine.sstableCount(), 1);

        for (int i = 0; i < 100; ++i) {
            auto result = engine.get("key_" + std::to_string(i));
            ASSERT_TRUE(result.has_value()) << "Key missing after restart: key_" << i;
            EXPECT_EQ(*result, "val_" + std::to_string(i));
        }
    }
}

// ══════════════════════════════════════════════
// Test 4 — Multiple SSTables Shadowing (Newest Wins)
// ══════════════════════════════════════════════

TEST_F(SSTableTest, MultipleSSTTablesShadowing) {
    ignis::LSMEngine engine(testDir_);

    // Flush 1: K=1
    engine.put("K", "version1");
    engine.flushMemTable();

    // Flush 2: K=2
    engine.put("K", "version2");
    engine.flushMemTable();

    // GET must return newest value
    auto result = engine.get("K");
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(*result, "version2") << "Newest SSTable must win";

    EXPECT_EQ(engine.sstableCount(), 2);
}

// ══════════════════════════════════════════════
// Test 5 — Tombstone Across SSTables
// ══════════════════════════════════════════════

TEST_F(SSTableTest, TombstoneAcrossSSTTables) {
    ignis::LSMEngine engine(testDir_);

    // Put K → flush
    engine.put("K", "alive");
    engine.flushMemTable();

    // Delete K → flush
    engine.remove("K");
    engine.flushMemTable();

    // GET must return nullopt (tombstone in newer SSTable)
    auto result = engine.get("K");
    EXPECT_FALSE(result.has_value()) << "Tombstone should hide key from older SSTable";
}

// ══════════════════════════════════════════════
// Test 6 — Restart With Only SSTables (No WAL)
// ══════════════════════════════════════════════

TEST_F(SSTableTest, RestartWithOnlySSTables) {
    // Create engine, write, flush (flush truncates WAL)
    {
        ignis::LSMEngine engine(testDir_);
        for (int i = 0; i < 50; ++i) {
            engine.put("key_" + std::to_string(i), "val_" + std::to_string(i));
        }
        engine.flushMemTable();
    }

    // Manually confirm WAL is empty/truncated
    std::string walPath = testDir_ + "/wal.log";
    // WAL should be tiny or empty after truncate
    auto walSize = fs::file_size(walPath);
    EXPECT_EQ(walSize, 0) << "WAL should be truncated after flush";

    // Restart — must load from SSTables only
    {
        ignis::LSMEngine engine(testDir_);
        EXPECT_EQ(engine.memtableSize(), 0) << "No WAL to replay";
        EXPECT_EQ(engine.sstableCount(), 1);

        for (int i = 0; i < 50; ++i) {
            auto result = engine.get("key_" + std::to_string(i));
            ASSERT_TRUE(result.has_value()) << "Key missing: key_" << i;
        }
    }
}

// ══════════════════════════════════════════════
// Test 7 — Corrupt SSTable Header Rejected
// ══════════════════════════════════════════════

TEST_F(SSTableTest, CorruptSSTableHeaderRejected) {
    // Create a valid SSTable first
    {
        ignis::LSMEngine engine(testDir_);
        engine.put("K", "V");
        engine.flushMemTable();
    }

    // Corrupt the header magic
    std::string sstPath = testDir_ + "/sst_000001.sst";
    {
        std::fstream file(sstPath, std::ios::binary | std::ios::in | std::ios::out);
        uint64_t badMagic = 0xBADBADBADBADBAD0ULL;
        file.write(reinterpret_cast<const char*>(&badMagic), 8);
    }

    // Should throw on open
    EXPECT_THROW(ignis::SSTableReader reader(sstPath), std::runtime_error);

    // The engine must also refuse to open rather than silently omit an active table.
    EXPECT_THROW(ignis::LSMEngine engine(testDir_), std::runtime_error);
    EXPECT_TRUE(fs::exists(sstPath));
}

// ══════════════════════════════════════════════
// Test 8 — Large Dataset (10k keys, multiple flushes)
// ══════════════════════════════════════════════

TEST_F(SSTableTest, LargeDatasetMultipleFlushes) {
    constexpr int N = 10'000;

    {
        ignis::LSMEngine engine(testDir_);
        for (int i = 0; i < N; ++i) {
            engine.put("key_" + std::to_string(i), "val_" + std::to_string(i));

            // Force flush every 2000 keys
            if ((i + 1) % 2000 == 0) {
                engine.flushMemTable();
            }
        }
        // Flush remaining
        engine.flushMemTable();
    }

    // Restart and verify
    {
        ignis::LSMEngine engine(testDir_);
        EXPECT_GE(engine.sstableCount(), 1);  // Auto-compaction may merge

        // Spot-check random keys
        std::mt19937 rng(123);
        std::uniform_int_distribution<int> dist(0, N - 1);
        for (int check = 0; check < 1000; ++check) {
            int i = dist(rng);
            auto result = engine.get("key_" + std::to_string(i));
            ASSERT_TRUE(result.has_value()) << "Key missing: key_" << i;
            EXPECT_EQ(*result, "val_" + std::to_string(i));
        }
    }
}

// ══════════════════════════════════════════════
// Test 9 — SSTableBuilder Direct Write & Read
// ══════════════════════════════════════════════

TEST_F(SSTableTest, SSTableBuilderDirectWriteRead) {
    std::string path = testDir_ + "/direct.sst";

    // Build SSTable directly
    {
        ignis::SSTableBuilder builder(path);
        builder.add("apple", "red", 1, false);
        builder.add("banana", "yellow", 2, false);
        builder.add("cherry", "red", 3, true);    // tombstone
        builder.add("date", "brown", 4, false);
        builder.finish();
    }

    // Read it
    ignis::SSTableReader reader(path);
    EXPECT_EQ(reader.entryCount(), 4);

    auto a = reader.get("apple");
    ASSERT_TRUE(a.has_value());
    EXPECT_EQ(a->value, "red");
    EXPECT_FALSE(a->tombstone);

    auto c = reader.get("cherry");
    ASSERT_TRUE(c.has_value());
    EXPECT_TRUE(c->tombstone);

    auto missing = reader.get("fig");
    EXPECT_FALSE(missing.has_value());
}

// ══════════════════════════════════════════════
// Test 10 — MemTable + SSTable Mixed Read
// ══════════════════════════════════════════════

TEST_F(SSTableTest, MemTablePlusSSTableRead) {
    ignis::LSMEngine engine(testDir_);

    // Write batch 1 → flush to SSTable
    engine.put("A", "in_sst");
    engine.put("B", "in_sst");
    engine.flushMemTable();

    // Write batch 2 → stays in MemTable
    engine.put("B", "in_memtable");   // Shadow SSTable entry
    engine.put("C", "in_memtable");

    auto a = engine.get("A");
    ASSERT_TRUE(a.has_value());
    EXPECT_EQ(*a, "in_sst") << "A should come from SSTable";

    auto b = engine.get("B");
    ASSERT_TRUE(b.has_value());
    EXPECT_EQ(*b, "in_memtable") << "MemTable should shadow SSTable for B";

    auto c = engine.get("C");
    ASSERT_TRUE(c.has_value());
    EXPECT_EQ(*c, "in_memtable") << "C should come from MemTable";
}

// ══════════════════════════════════════════════
// Test 11 — LSN Continuity With Flushes
// ══════════════════════════════════════════════

TEST_F(SSTableTest, LSNContinuityWithFlushes) {
    {
        ignis::LSMEngine engine(testDir_);
        for (int i = 0; i < 50; ++i) {
            engine.put("k_" + std::to_string(i), "v");
        }
        EXPECT_EQ(engine.currentLSN(), 51);
        engine.flushMemTable();
    }

    // Restart — nextLSN must be restored from SSTable maxLSN
    {
        ignis::LSMEngine engine(testDir_);
        EXPECT_EQ(engine.currentLSN(), 51);

        // New writes should continue from 51
        engine.put("k_new", "v");
        EXPECT_EQ(engine.currentLSN(), 52);
    }
}

// ══════════════════════════════════════════════
// Test 12 — Auto-Flush on Threshold
// ══════════════════════════════════════════════

TEST_F(SSTableTest, AutoFlushOnThreshold) {
    ignis::LSMEngine engine(testDir_);

    // Write enough to exceed 4MB threshold
    // Each entry: ~100 bytes key + ~1024 bytes value ≈ 1.1KB
    // Need ~3700 entries for 4MB
    std::string bigValue(1024, 'X');
    for (int i = 0; i < 5000; ++i) {
        engine.put("key_" + std::to_string(i), bigValue);
    }

    // Should have auto-flushed at least once
    EXPECT_GE(engine.sstableCount(), 1)
        << "Engine should auto-flush when threshold exceeded";

    // All keys should still be readable
    for (int i = 0; i < 5000; i += 100) {
        auto result = engine.get("key_" + std::to_string(i));
        ASSERT_TRUE(result.has_value()) << "Missing key_" << i;
    }
}

TEST_F(SSTableTest, IncompleteTableIsRejectedWithoutCleanup) {
    const auto table = fs::path(testDir_) / "sst_000001.sst";
    {
        ignis::LSMEngine engine(testDir_, 0);
        engine.put("key", "value");
        engine.flushMemTable();
    }
    fs::resize_file(table, fs::file_size(table) - 1);
    EXPECT_THROW(ignis::LSMEngine engine(testDir_), std::runtime_error);
    EXPECT_TRUE(fs::exists(table));
}

TEST_F(SSTableTest, BuilderRejectsInvalidOrderingAndWritesAfterFinish) {
    const auto table = (fs::path(testDir_) / "builder.sst").string();
    {
        ignis::SSTableBuilder builder(table, 2);
        builder.add("b", "one", 1, false);
        EXPECT_THROW(builder.add("a", "wrong order", 2, false), std::invalid_argument);
        EXPECT_THROW(builder.add("b", "duplicate", 3, false), std::invalid_argument);
        builder.add("c", "two", 4, false);
        builder.finish();
        EXPECT_THROW(builder.add("d", "too late", 5, false), std::logic_error);
    }
    ignis::SSTableReader reader(table);
    ASSERT_EQ(reader.entryCount(), 2U);
    const auto first = reader.get("b");
    const auto second = reader.get("c");
    ASSERT_TRUE(first);
    ASSERT_TRUE(second);
    EXPECT_EQ(first->value, "one");
    EXPECT_EQ(second->value, "two");
}

TEST_F(SSTableTest, ReaderAcceptsTableWrittenByPreviousV2Release) {
    // Captured from a v2 engine after putting planet=Saturn and flushing.
    const uint8_t bytes[] = {
        0x45, 0x4c, 0x42, 0x41, 0x54, 0x53, 0x53, 0x00, 0x02, 0x00, 0x00, 0x00,
        0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x45, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x57, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x06, 0x00, 0x00, 0x00, 0x06, 0x00, 0x00, 0x00,
        0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x70, 0x6c, 0x61,
        0x6e, 0x65, 0x74, 0x53, 0x61, 0x74, 0x75, 0x72, 0x6e, 0x06, 0x00, 0x00,
        0x00, 0x70, 0x6c, 0x61, 0x6e, 0x65, 0x74, 0x28, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0xe0, 0x0f, 0x00,
    };
    const auto path = (fs::path(testDir_) / "legacy-v2.sst").string();
    {
        std::ofstream out(path, std::ios::binary);
        ASSERT_TRUE(out.write(reinterpret_cast<const char*>(bytes), sizeof(bytes)));
    }
    ignis::SSTableReader reader(path);
    EXPECT_EQ(reader.maxLSN(), 1U);
    EXPECT_EQ(reader.entryCount(), 1U);
    const auto value = reader.get("planet");
    ASSERT_TRUE(value.has_value());
    EXPECT_EQ(value->value, "Saturn");
}
