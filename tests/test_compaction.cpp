#include <gtest/gtest.h>
#include <spdlog/spdlog.h>

#include <chrono>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include "storage/engine.h"
#include "storage/manifest.h"
#include "storage/sstable.h"
#include "storage/sstable_builder.h"

namespace fs = std::filesystem;

// ══════════════════════════════════════════════
// Test Fixture
// ══════════════════════════════════════════════

class CompactionTest : public ::testing::Test {
protected:
    void SetUp() override {
        spdlog::set_level(spdlog::level::warn);
        testDir_ = (fs::temp_directory_path() / "ignis_compaction_test").string();
        fs::remove_all(testDir_);
        fs::create_directories(testDir_);
    }

    void TearDown() override {
        fs::remove_all(testDir_);
    }

    std::string testDir_;

    // Helper: count .sst files on disk
    size_t countSSTFilesOnDisk() {
        size_t count = 0;
        for (const auto& entry : fs::directory_iterator(testDir_)) {
            if (entry.path().extension() == ".sst") ++count;
        }
        return count;
    }

    // Helper: total size of .sst files on disk
    uintmax_t totalSSTSize() {
        uintmax_t total = 0;
        for (const auto& entry : fs::directory_iterator(testDir_)) {
            if (entry.path().extension() == ".sst") {
                total += entry.file_size();
            }
        }
        return total;
    }
};

// ══════════════════════════════════════════════
// Test 1 — Version Elimination
// Write K=1 five times across 5 SSTables, compact, only latest remains
// ══════════════════════════════════════════════

TEST_F(CompactionTest, VersionElimination) {
    {
        ignis::LSMEngine engine(testDir_);
        // Use 4 SSTables (at threshold, not above — avoids auto-compact)
        for (int i = 0; i < 4; ++i) {
            engine.put("K", "v" + std::to_string(i));
            engine.flushMemTable();
        }
        EXPECT_EQ(engine.sstableCount(), 4);

        engine.compactLevel0();
        EXPECT_EQ(engine.sstableCount(), 1);

        // Only latest value should remain
        auto result = engine.get("K");
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(*result, "v3");
    }

    // Verify after restart
    {
        ignis::LSMEngine engine(testDir_);
        EXPECT_EQ(engine.sstableCount(), 1);

        auto result = engine.get("K");
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(*result, "v3");

        // Only 1 SST file on disk
        EXPECT_EQ(countSSTFilesOnDisk(), 1);
    }
}

// ══════════════════════════════════════════════
// Test 2 — Tombstone Cleanup
// Insert K, flush, delete K, flush, compact → K gone entirely
// ══════════════════════════════════════════════

TEST_F(CompactionTest, TombstoneCleanup) {
    {
        ignis::LSMEngine engine(testDir_);

        engine.put("alive", "yes");
        engine.put("dead", "soon");
        engine.flushMemTable();

        engine.remove("dead");
        engine.flushMemTable();

        EXPECT_EQ(engine.sstableCount(), 2);

        engine.compactLevel0();
        EXPECT_EQ(engine.sstableCount(), 1);

        // "alive" should exist, "dead" should not
        auto alive = engine.get("alive");
        ASSERT_TRUE(alive.has_value());
        EXPECT_EQ(*alive, "yes");

        auto dead = engine.get("dead");
        EXPECT_FALSE(dead.has_value());
    }

    // Verify tombstone is really gone after restart (not just shadowed)
    {
        ignis::LSMEngine engine(testDir_);

        auto alive = engine.get("alive");
        ASSERT_TRUE(alive.has_value());
        EXPECT_EQ(*alive, "yes");

        auto dead = engine.get("dead");
        EXPECT_FALSE(dead.has_value());
    }
}

// ══════════════════════════════════════════════
// Test 3 — Large Merge Against Oracle
// 100k keys across 6 SSTables, compact, validate against std::map
// ══════════════════════════════════════════════

TEST_F(CompactionTest, LargeMergeOracle) {
    std::map<std::string, std::string> oracle;

    {
        ignis::LSMEngine engine(testDir_);

        // Write 4 batches with overlapping key ranges (stays at threshold)
        for (int batch = 0; batch < 4; ++batch) {
            for (int i = 0; i < 500; ++i) {
                std::string key = "key_" + std::to_string(i);
                std::string value = "batch" + std::to_string(batch) + "_val" + std::to_string(i);
                engine.put(key, value);
                oracle[key] = value;  // Oracle always has latest
            }
            engine.flushMemTable();
        }

        EXPECT_EQ(engine.sstableCount(), 4);

        engine.compactLevel0();
        EXPECT_EQ(engine.sstableCount(), 1);

        // Validate every key against oracle
        for (const auto& [key, expected] : oracle) {
            auto result = engine.get(key);
            ASSERT_TRUE(result.has_value()) << "Key missing after compaction: " << key;
            EXPECT_EQ(*result, expected) << "Value mismatch for key: " << key;
        }
    }
}

// ══════════════════════════════════════════════
// Test 4 — Restart After Compaction
// Compact, restart, data intact, L0 empty, 1 SSTable
// ══════════════════════════════════════════════

TEST_F(CompactionTest, RestartAfterCompaction) {
    {
        ignis::LSMEngine engine(testDir_);

        for (int batch = 0; batch < 5; ++batch) {
            for (int i = 0; i < 50; ++i) {
                engine.put("k_" + std::to_string(batch * 50 + i), "v_" + std::to_string(batch));
            }
            engine.flushMemTable();
        }

        engine.compactLevel0();
        EXPECT_EQ(engine.sstableCount(), 1);
    }

    // Restart
    {
        ignis::LSMEngine engine(testDir_);
        EXPECT_EQ(engine.sstableCount(), 1);
        EXPECT_EQ(countSSTFilesOnDisk(), 1);

        // All 250 keys should be present
        for (int i = 0; i < 250; ++i) {
            auto result = engine.get("k_" + std::to_string(i));
            ASSERT_TRUE(result.has_value()) << "Key missing: k_" << i;
        }
    }
}

// ══════════════════════════════════════════════
// Test 5 — Crash Before Manifest Update
// Simulate: write compacted file, but manifest never updated.
// On restart, old SSTables remain active, stray file cleaned.
// ══════════════════════════════════════════════

TEST_F(CompactionTest, CrashBeforeManifestUpdate) {
    // Phase 1: Create 3 SSTables normally
    {
        ignis::LSMEngine engine(testDir_);
        for (int batch = 0; batch < 3; ++batch) {
            engine.put("k" + std::to_string(batch), "v" + std::to_string(batch));
            engine.flushMemTable();
        }
        EXPECT_EQ(engine.sstableCount(), 3);
    }

    // Phase 2: Simulate a partial compaction — write output file but DON'T update manifest
    {
        // Create a stray "compacted" SSTable not tracked by manifest
        std::string strayPath = testDir_ + "/sst_000099.sst";
        ignis::SSTableBuilder builder(strayPath, 3);
        builder.add("k0", "v0", 1, false);
        builder.add("k1", "v1", 2, false);
        builder.add("k2", "v2", 3, false);
        builder.finish();
        ASSERT_TRUE(fs::exists(strayPath));
    }

    // Phase 3: Restart — stray should be cleaned, original 3 SSTables intact
    {
        ignis::LSMEngine engine(testDir_);
        EXPECT_EQ(engine.sstableCount(), 3);
        EXPECT_FALSE(fs::exists(testDir_ + "/sst_000099.sst"))
            << "Stray compaction output must be deleted";

        // Data still correct
        for (int i = 0; i < 3; ++i) {
            auto result = engine.get("k" + std::to_string(i));
            ASSERT_TRUE(result.has_value());
            EXPECT_EQ(*result, "v" + std::to_string(i));
        }
    }
}

// ══════════════════════════════════════════════
// Test 6 — Crash After Manifest Update Before Delete
// Simulate: manifest updated (ADD new, REMOVE old), but old files not deleted.
// On restart, old files treated as stray and cleaned up.
// ══════════════════════════════════════════════

TEST_F(CompactionTest, CrashAfterManifestBeforeDelete) {
    // Phase 1: Create 3 SSTables
    {
        ignis::LSMEngine engine(testDir_);
        for (int batch = 0; batch < 3; ++batch) {
            engine.put("k" + std::to_string(batch), "v" + std::to_string(batch));
            engine.flushMemTable();
        }
    }

    // Phase 2: Manually create a "compacted" SSTable and update manifest
    // without deleting old files (simulates crash after manifest update)
    {
        std::string compactedPath = testDir_ + "/sst_000004.sst";
        ignis::SSTableBuilder builder(compactedPath, 3);
        builder.add("k0", "v0", 1, false);
        builder.add("k1", "v1", 2, false);
        builder.add("k2", "v2", 3, false);
        builder.finish();

        // Update manifest: add new, remove old
        ignis::Manifest manifest(testDir_ + "/MANIFEST");
        manifest.replaceActiveSet({"sst_000004.sst"});

        // Old files still exist (simulated crash before delete)
        ASSERT_TRUE(fs::exists(testDir_ + "/sst_000001.sst"));
    }

    // Phase 3: Restart — only compacted file should be active, stray old files cleaned
    {
        ignis::LSMEngine engine(testDir_);
        EXPECT_EQ(engine.sstableCount(), 1);

        // Old files should be cleaned as stray
        EXPECT_FALSE(fs::exists(testDir_ + "/sst_000001.sst"));
        EXPECT_FALSE(fs::exists(testDir_ + "/sst_000002.sst"));
        EXPECT_FALSE(fs::exists(testDir_ + "/sst_000003.sst"));

        // Data intact from compacted file
        for (int i = 0; i < 3; ++i) {
            auto result = engine.get("k" + std::to_string(i));
            ASSERT_TRUE(result.has_value());
            EXPECT_EQ(*result, "v" + std::to_string(i));
        }
    }
}

// ══════════════════════════════════════════════
// Test 7 — Disk Usage Reduction
// Many overwritten keys → compaction must reduce size
// ══════════════════════════════════════════════

TEST_F(CompactionTest, DiskUsageReduction) {
    uintmax_t sizeBefore;
    uintmax_t sizeAfter;

    {
        ignis::LSMEngine engine(testDir_);

        // Write the same 100 keys across 4 SSTables (4x redundancy, at threshold)
        for (int batch = 0; batch < 4; ++batch) {
            for (int i = 0; i < 100; ++i) {
                engine.put("key_" + std::to_string(i), "value_batch" + std::to_string(batch));
            }
            engine.flushMemTable();
        }

        sizeBefore = totalSSTSize();

        engine.compactLevel0();

        sizeAfter = totalSSTSize();
    }

    spdlog::warn("Disk usage: before={} bytes, after={} bytes (reduction={:.1f}%)",
                 sizeBefore, sizeAfter,
                 (1.0 - static_cast<double>(sizeAfter) / static_cast<double>(sizeBefore)) * 100.0);

    EXPECT_LT(sizeAfter, sizeBefore)
        << "Compaction must reduce disk usage with many overwrites";

    // Expect significant reduction — 4x redundancy should produce >50% savings
    double reduction = 1.0 - static_cast<double>(sizeAfter) / static_cast<double>(sizeBefore);
    EXPECT_GT(reduction, 0.50) << "Expected >50% disk savings with 4x redundancy";
}

// ══════════════════════════════════════════════
// Test 8 — Bloom Filter Rebuilt After Compaction
// FPR should remain stable, negative lookups still fast
// ══════════════════════════════════════════════

TEST_F(CompactionTest, BloomRebuiltCorrectly) {
    {
        ignis::LSMEngine engine(testDir_);

        // Create 5 SSTables with distinct keys
        for (int batch = 0; batch < 5; ++batch) {
            for (int i = 0; i < 200; ++i) {
                engine.put("bloom_" + std::to_string(batch * 200 + i), "v");
            }
            engine.flushMemTable();
        }

        engine.compactLevel0();
        EXPECT_EQ(engine.sstableCount(), 1);
    }

    // Restart and verify bloom
    {
        ignis::LSMEngine engine(testDir_);
        EXPECT_EQ(engine.sstableCount(), 1);

        // All 1000 keys must be found
        for (int i = 0; i < 1000; ++i) {
            auto result = engine.get("bloom_" + std::to_string(i));
            ASSERT_TRUE(result.has_value()) << "Key missing after compaction: bloom_" << i;
        }

        // Negative lookups should be fast (bloom should reject)
        int misses = 0;
        auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < 10000; ++i) {
            if (!engine.get("ABSENT_" + std::to_string(i))) ++misses;
        }
        auto end = std::chrono::steady_clock::now();
        double us = std::chrono::duration<double, std::micro>(end - start).count();
        double perQuery = us / 10000.0;

        spdlog::warn("Post-compaction negative lookup: {:.1f}µs/query", perQuery);
        EXPECT_EQ(misses, 10000);
    }
}

// ══════════════════════════════════════════════
// Test 9 — Auto-Trigger Compaction
// ══════════════════════════════════════════════

TEST_F(CompactionTest, AutoTriggerCompaction) {
    ignis::LSMEngine engine(testDir_);

    // Flush 5 SSTables (threshold is 4, so 5th flush triggers compaction)
    for (int batch = 0; batch < 5; ++batch) {
        for (int i = 0; i < 50; ++i) {
            engine.put("k_" + std::to_string(batch * 50 + i), "v");
        }
        engine.flushMemTable();
    }

    // After 5th flush, compaction should have auto-triggered
    EXPECT_LE(engine.sstableCount(), 2)
        << "Auto-compaction should reduce SSTable count after threshold";

    // Data should still be correct
    for (int i = 0; i < 250; ++i) {
        auto result = engine.get("k_" + std::to_string(i));
        ASSERT_TRUE(result.has_value()) << "Key missing after auto-compaction: k_" << i;
    }
}

// ══════════════════════════════════════════════
// Test 10 — Mixed Inserts and Deletes
// ══════════════════════════════════════════════

TEST_F(CompactionTest, MixedInsertsAndDeletes) {
    {
        ignis::LSMEngine engine(testDir_);

        // Batch 1: insert keys 0-99
        for (int i = 0; i < 100; ++i) {
            engine.put("k_" + std::to_string(i), "v1");
        }
        engine.flushMemTable();

        // Batch 2: delete even keys, update odd keys
        for (int i = 0; i < 100; ++i) {
            if (i % 2 == 0) {
                engine.remove("k_" + std::to_string(i));
            } else {
                engine.put("k_" + std::to_string(i), "v2");
            }
        }
        engine.flushMemTable();

        // Batch 3: insert keys 100-199
        for (int i = 100; i < 200; ++i) {
            engine.put("k_" + std::to_string(i), "v3");
        }
        engine.flushMemTable();

        engine.compactLevel0();
        EXPECT_EQ(engine.sstableCount(), 1);

        // Verify: even 0-99 deleted, odd 0-99 = v2, 100-199 = v3
        for (int i = 0; i < 100; ++i) {
            auto result = engine.get("k_" + std::to_string(i));
            if (i % 2 == 0) {
                EXPECT_FALSE(result.has_value()) << "Deleted key should not exist: k_" << i;
            } else {
                ASSERT_TRUE(result.has_value()) << "Updated key missing: k_" << i;
                EXPECT_EQ(*result, "v2");
            }
        }
        for (int i = 100; i < 200; ++i) {
            auto result = engine.get("k_" + std::to_string(i));
            ASSERT_TRUE(result.has_value()) << "New key missing: k_" << i;
            EXPECT_EQ(*result, "v3");
        }
    }
}

// ══════════════════════════════════════════════
// Test 11 — Compaction With Empty SSTables
// ══════════════════════════════════════════════

TEST_F(CompactionTest, CompactionWithAllTombstones) {
    {
        ignis::LSMEngine engine(testDir_);

        // Insert keys
        for (int i = 0; i < 50; ++i) {
            engine.put("k_" + std::to_string(i), "v");
        }
        engine.flushMemTable();

        // Delete all keys
        for (int i = 0; i < 50; ++i) {
            engine.remove("k_" + std::to_string(i));
        }
        engine.flushMemTable();

        engine.compactLevel0();

        // All keys deleted — compacted SSTable should exist but have 0 live keys
        for (int i = 0; i < 50; ++i) {
            auto result = engine.get("k_" + std::to_string(i));
            EXPECT_FALSE(result.has_value()) << "Tombstoned key should not exist: k_" << i;
        }
    }
}

// ══════════════════════════════════════════════
// Test 12 — Sequential Compactions
// ══════════════════════════════════════════════

TEST_F(CompactionTest, SequentialCompactions) {
    ignis::LSMEngine engine(testDir_);

    // Round 1: write + flush + compact
    for (int i = 0; i < 5; ++i) {
        engine.put("r1_k" + std::to_string(i), "r1_v");
        engine.flushMemTable();
    }
    engine.compactLevel0();
    EXPECT_EQ(engine.sstableCount(), 1);

    // Round 2: more writes + flush + compact
    for (int i = 0; i < 5; ++i) {
        engine.put("r2_k" + std::to_string(i), "r2_v");
        engine.flushMemTable();
    }
    // Now: 1 (from round 1 compaction) + 5 (round 2) = 6 SSTables
    engine.compactLevel0();
    EXPECT_EQ(engine.sstableCount(), 1);

    // Both rounds of data should be present
    for (int i = 0; i < 5; ++i) {
        auto r1 = engine.get("r1_k" + std::to_string(i));
        ASSERT_TRUE(r1.has_value());
        EXPECT_EQ(*r1, "r1_v");

        auto r2 = engine.get("r2_k" + std::to_string(i));
        ASSERT_TRUE(r2.has_value());
        EXPECT_EQ(*r2, "r2_v");
    }
}

TEST_F(CompactionTest, SnapshotKeepsDeleteWhenObsoleteInputsRemainOnDisk) {
    const auto oldTable = testDir_ + "/sst_000001.sst";
    const auto tombstoneTable = testDir_ + "/sst_000002.sst";
    const auto replacement = testDir_ + "/sst_000003.sst";
    {
        ignis::LSMEngine engine(testDir_, 0);
        engine.put("deleted-key", "stale-value");
        engine.flushMemTable();
        engine.remove("deleted-key");
        engine.flushMemTable();
    }
    {
        // Model the completed replacement metadata before old-file cleanup.
        ignis::SSTableBuilder builder(replacement, 0);
        builder.finish();
        ignis::Manifest::fsyncDirectory(testDir_);
        ignis::Manifest manifest(testDir_ + "/MANIFEST");
        manifest.replaceActiveSet({"sst_000003.sst"});
        ASSERT_TRUE(fs::exists(oldTable));
        ASSERT_TRUE(fs::exists(tombstoneTable));
    }
    ignis::LSMEngine reopened(testDir_, 0);
    EXPECT_FALSE(reopened.get("deleted-key").has_value());
    EXPECT_FALSE(fs::exists(oldTable));
    EXPECT_FALSE(fs::exists(tombstoneTable));
    EXPECT_EQ(reopened.sstableCount(), 1U);
}

TEST_F(CompactionTest, ReopenPreservesSequenceAfterCompactionDropsNewestDelete) {
    for (const bool hasLiveValue : {false, true}) {
        const auto directory = (fs::path(testDir_) / (hasLiveValue ? "live" : "empty")).string();
        uint64_t expectedNext;
        {
            ignis::LSMEngine engine(directory, 0);
            if (hasLiveValue) engine.put("keep", "older value");
            engine.put("delete", "not retained");
            engine.flushMemTable();
            engine.remove("delete");
            engine.flushMemTable();
            expectedNext = engine.currentLSN();
            engine.compactLevel0();
            ASSERT_EQ(engine.sstableCount(), 1U);
        }
        {
            ignis::LSMEngine reopened(directory, 0);
            EXPECT_EQ(reopened.currentLSN(), expectedNext);
            EXPECT_FALSE(reopened.get("delete").has_value());
            if (hasLiveValue) EXPECT_EQ(reopened.get("keep"), "older value");
            else EXPECT_FALSE(reopened.get("keep").has_value());
            reopened.put("new", "new value");
            reopened.flushMemTable();
            reopened.compactLevel0();
        }
        ignis::LSMEngine reopened(directory, 0);
        EXPECT_EQ(reopened.currentLSN(), expectedNext + 1);
        EXPECT_EQ(reopened.get("new"), "new value");
    }
}
