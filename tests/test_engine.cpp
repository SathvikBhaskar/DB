#include <gtest/gtest.h>
#include <spdlog/spdlog.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "storage/engine.h"
#include "wal/wal.h"

namespace fs = std::filesystem;

// ══════════════════════════════════════════════
// Test Fixture
// ══════════════════════════════════════════════

class EngineTest : public ::testing::Test {
protected:
    void SetUp() override {
        spdlog::set_level(spdlog::level::warn);
        testDir_ = (fs::temp_directory_path() / "ignis_engine_test").string();
        fs::remove_all(testDir_);
        fs::create_directories(testDir_);
    }

    void TearDown() override {
        fs::remove_all(testDir_);
    }

    std::string testDir_;
};

// ──────────────────────────────────────────────
// Helper: create and destroy engine (simulates restart)
// ──────────────────────────────────────────────

#define RESTART_ENGINE(var) \
    var.reset();            \
    var = std::make_unique<ignis::LSMEngine>(testDir_)

// ══════════════════════════════════════════════
// Test 1 — Basic Durability (100 keys survive restart)
// ══════════════════════════════════════════════

TEST_F(EngineTest, CreatesMissingDataDirectory) {
    const auto path = fs::path(testDir_) / "new" / "store";
    ignis::LSMEngine engine(path.string());
    engine.put("key", "value");
    const auto value = engine.get("key");
    ASSERT_TRUE(value.has_value());
    EXPECT_EQ(*value, "value");
}

TEST_F(EngineTest, BasicDurability100Keys) {
    // Write phase
    {
        ignis::LSMEngine engine(testDir_);
        for (int i = 0; i < 100; ++i) {
            engine.put("key_" + std::to_string(i), "val_" + std::to_string(i));
        }
    }  // Engine destroyed (simulates shutdown)

    // Recover and verify
    {
        ignis::LSMEngine engine(testDir_);
        for (int i = 0; i < 100; ++i) {
            auto result = engine.get("key_" + std::to_string(i));
            ASSERT_TRUE(result.has_value()) << "Key lost after restart: key_" << i;
            EXPECT_EQ(*result, "val_" + std::to_string(i));
        }
    }
}

// ══════════════════════════════════════════════
// Test 2 — Delete Durability
// ══════════════════════════════════════════════

TEST_F(EngineTest, DeleteDurability) {
    {
        ignis::LSMEngine engine(testDir_);
        engine.put("K", "alive");
        auto before = engine.get("K");
        ASSERT_TRUE(before.has_value());

        engine.remove("K");
        auto after = engine.get("K");
        EXPECT_FALSE(after.has_value());
    }

    // After restart — K must still be gone
    {
        ignis::LSMEngine engine(testDir_);
        auto result = engine.get("K");
        EXPECT_FALSE(result.has_value()) << "Deleted key must not reappear after restart";
    }
}

// ══════════════════════════════════════════════
// Test 3 — Crash After WAL Append, Before MemTable
// ══════════════════════════════════════════════

TEST_F(EngineTest, CrashAfterWALBeforeMemTable) {
    // Simulate: write WAL directly without touching memtable
    // This simulates a crash between WAL flush and memtable insert
    {
        std::string walPath = testDir_ + "/wal.log";
        ignis::WAL wal(walPath);
        wal.appendPut(1, "orphan_key", "orphan_value");
        // WAL flushed (fsync inside appendPut)
        // MemTable was never updated — simulates crash
    }

    // Recovery: must find the key via WAL replay
    {
        ignis::LSMEngine engine(testDir_);
        auto result = engine.get("orphan_key");
        ASSERT_TRUE(result.has_value())
            << "Key written to WAL must be recovered even if memtable was never updated";
        EXPECT_EQ(*result, "orphan_value");
    }
}

// ══════════════════════════════════════════════
// Test 4 — Simulated Crash Before WAL Flush
// ══════════════════════════════════════════════

TEST_F(EngineTest, CrashBeforeWALFlush) {
    // Write a partial record to WAL that is incomplete/corrupt
    // This simulates a crash DURING the write, before fsync completed
    {
        std::string walPath = testDir_ + "/wal.log";
        // Create the WAL file with a valid record first
        {
            ignis::WAL wal(walPath);
            wal.appendPut(1, "survived", "yes");
        }

        // Now append garbage (simulates partial write before crash)
        {
            std::ofstream file(walPath, std::ios::binary | std::ios::app);
            uint32_t magic = 0xDEADBEEF;
            file.write(reinterpret_cast<const char*>(&magic), 4);
            // Only magic written — rest of record is missing
            file.flush();
        }
    }

    // Recovery: must recover "survived" but NOT the partial write
    {
        ignis::LSMEngine engine(testDir_);

        auto good = engine.get("survived");
        ASSERT_TRUE(good.has_value());
        EXPECT_EQ(*good, "yes");

        // The partial record must not have created any other key
        // nextLSN should be 2 (one past the single valid record)
        EXPECT_EQ(engine.currentLSN(), 2);
    }
}

// ══════════════════════════════════════════════
// Test 5 — LSN Continuity Across Restarts
// ══════════════════════════════════════════════

TEST_F(EngineTest, LSNContinuityAcrossRestarts) {
    // Session 1: Insert 100 keys (LSN 1..100)
    {
        ignis::LSMEngine engine(testDir_);
        for (int i = 0; i < 100; ++i) {
            engine.put("s1_" + std::to_string(i), "v");
        }
        EXPECT_EQ(engine.currentLSN(), 101);
    }

    // Session 2: Insert 100 more (LSN 101..200)
    {
        ignis::LSMEngine engine(testDir_);
        EXPECT_EQ(engine.currentLSN(), 101)
            << "nextLSN must be restored from WAL on restart";

        for (int i = 0; i < 100; ++i) {
            engine.put("s2_" + std::to_string(i), "v");
        }
        EXPECT_EQ(engine.currentLSN(), 201);
    }

    // Session 3: Verify all 200 keys
    {
        ignis::LSMEngine engine(testDir_);
        EXPECT_EQ(engine.currentLSN(), 201);

        for (int i = 0; i < 100; ++i) {
            EXPECT_TRUE(engine.get("s1_" + std::to_string(i)).has_value());
            EXPECT_TRUE(engine.get("s2_" + std::to_string(i)).has_value());
        }
    }
}

// ══════════════════════════════════════════════
// Test 6 — Multi-Session Writes
// ══════════════════════════════════════════════

TEST_F(EngineTest, MultiSessionWrites) {
    // 4 sessions of 50 writes each
    for (int session = 0; session < 4; ++session) {
        ignis::LSMEngine engine(testDir_);
        for (int i = 0; i < 50; ++i) {
            int id = session * 50 + i;
            engine.put("key_" + std::to_string(id), "val_" + std::to_string(id));
        }
    }

    // Final verify: all 200 keys
    {
        ignis::LSMEngine engine(testDir_);
        EXPECT_EQ(engine.memtableSize(), 200);

        for (int i = 0; i < 200; ++i) {
            auto result = engine.get("key_" + std::to_string(i));
            ASSERT_TRUE(result.has_value()) << "Missing key_" << i;
            EXPECT_EQ(*result, "val_" + std::to_string(i));
        }
    }
}

// ══════════════════════════════════════════════
// Test 7 — Large Values (64KB)
// ══════════════════════════════════════════════

TEST_F(EngineTest, LargeValues) {
    std::string bigKey(1024, 'K');
    std::string bigVal(64 * 1024, 'V');

    {
        ignis::LSMEngine engine(testDir_);
        engine.put(bigKey, bigVal);
    }

    {
        ignis::LSMEngine engine(testDir_);
        auto result = engine.get(bigKey);
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(result->size(), 64 * 1024);
        EXPECT_EQ(*result, bigVal);
    }
}

// ══════════════════════════════════════════════
// Test 8 — Corrupted WAL Midway
// ══════════════════════════════════════════════

TEST_F(EngineTest, CorruptedWALMidway) {
    // Write 50 valid records
    {
        ignis::LSMEngine engine(testDir_);
        for (int i = 0; i < 50; ++i) {
            engine.put("key_" + std::to_string(i), "val_" + std::to_string(i));
        }
    }

    // Corrupt the WAL: flip bytes in the middle
    {
        std::string walPath = testDir_ + "/wal.log";
        std::vector<uint8_t> data;
        {
            std::ifstream file(walPath, std::ios::binary);
            data.assign(std::istreambuf_iterator<char>(file),
                        std::istreambuf_iterator<char>());
        }

        // Corrupt at ~60% into the file
        size_t corruptPos = data.size() * 6 / 10;
        data[corruptPos] ^= 0xFF;
        data[corruptPos + 1] ^= 0xFF;

        {
            std::ofstream file(walPath, std::ios::binary | std::ios::trunc);
            file.write(reinterpret_cast<const char*>(data.data()),
                       static_cast<std::streamsize>(data.size()));
            file.flush();
        }
    }

    // Opening for writes must refuse uncertain data, not expose a partial store.
    const auto size = fs::file_size(testDir_ + "/wal.log");
    EXPECT_THROW(ignis::LSMEngine engine(testDir_), std::runtime_error);
    EXPECT_EQ(fs::file_size(testDir_ + "/wal.log"), size);
}

// ══════════════════════════════════════════════
// Test 9 — Overwrite Survives Restart
// ══════════════════════════════════════════════

TEST_F(EngineTest, OverwriteSurvivesRestart) {
    {
        ignis::LSMEngine engine(testDir_);
        engine.put("K", "version1");
        engine.put("K", "version2");
        engine.put("K", "version3");

        auto result = engine.get("K");
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(*result, "version3");
    }

    {
        ignis::LSMEngine engine(testDir_);
        // WAL replay re-applies all 3. Higher LSN wins.
        auto result = engine.get("K");
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(*result, "version3");
    }
}

// ══════════════════════════════════════════════
// Test 10 — Restart Stress Test (50 rapid cycles)
// ══════════════════════════════════════════════

TEST_F(EngineTest, RestartStressTest) {
    std::mt19937 rng(42);
    std::uniform_int_distribution<int> keyDist(0, 199);
    std::uniform_int_distribution<int> opDist(0, 3);

    // Track expected state
    std::map<std::string, std::optional<std::string>> expected;

    for (int cycle = 0; cycle < 50; ++cycle) {
        ignis::LSMEngine engine(testDir_);

        // Do 20 random operations per cycle
        for (int op = 0; op < 20; ++op) {
            std::string key = "k_" + std::to_string(keyDist(rng));
            if (opDist(rng) == 0) {
                // DELETE
                engine.remove(key);
                expected[key] = std::nullopt;
            } else {
                // PUT
                std::string val = "c" + std::to_string(cycle) + "_" + std::to_string(op);
                engine.put(key, val);
                expected[key] = val;
            }
        }
    }

    // Final restart and full verification
    {
        ignis::LSMEngine engine(testDir_);

        for (const auto& [key, expectedVal] : expected) {
            auto result = engine.get(key);
            if (expectedVal.has_value()) {
                ASSERT_TRUE(result.has_value()) << "Key '" << key << "' should exist";
                EXPECT_EQ(*result, *expectedVal)
                    << "Value mismatch for key '" << key << "'";
            } else {
                EXPECT_FALSE(result.has_value())
                    << "Key '" << key << "' should be deleted";
            }
        }
    }
}

// ══════════════════════════════════════════════
// Test 11 — Write Throughput Benchmark
// ══════════════════════════════════════════════

TEST_F(EngineTest, WriteThroughput) {
    // NOTE: On WSL2 /mnt/c/ (NTFS), fsync is ~200x slower than native ext4.
    // Native ext4 target: ≥50k ops/sec. WSL2 NTFS reality: ~200 ops/sec.
    // We test with N=1000 and a low threshold to avoid test timeouts on WSL2.
    constexpr int N = 1'000;

    ignis::LSMEngine engine(testDir_);

    auto start = std::chrono::steady_clock::now();

    for (int i = 0; i < N; ++i) {
        engine.put("key_" + std::to_string(i), "val_" + std::to_string(i));
    }

    auto end = std::chrono::steady_clock::now();
    double secs = std::chrono::duration<double>(end - start).count();
    double opsPerSec = N / secs;

    // Low bar for WSL2 — on real Linux this should be 50k+
    EXPECT_GT(opsPerSec, 100)
        << "Durable write throughput critically low: " << opsPerSec << " ops/sec";

    spdlog::warn("LSMEngine: {} durable writes in {:.3f}s ({:.0f} ops/sec)", N, secs, opsPerSec);
}

TEST_F(EngineTest, ConcurrentCallsSurviveFlushAndReopen) {
    constexpr int threads = 4;
    constexpr int writes = 80;
    auto key = [](int t, int i) { return std::to_string(t) + ":" + std::to_string(i); };
    {
        ignis::LSMEngine engine(testDir_, 0);
        std::atomic<bool> start = false;
        std::atomic<int> errors = 0;
        std::vector<std::jthread> writers;
        for (int t = 0; t < threads; ++t) {
            writers.emplace_back([&, t] {
                start.wait(false);
                try {
                    for (int i = 0; i < writes; ++i) {
                        const auto id = key(t, i);
                        engine.put(id, id);
                        if (engine.get(id) != id) ++errors;
                        if (i % 3 == 0) engine.remove(id);
                    }
                } catch (...) {
                    ++errors;
                }
            });
        }
        start = true;
        start.notify_all();
        for (int i = 0; i < 8; ++i) engine.flushMemTable();
        writers.clear();
        EXPECT_EQ(errors.load(), 0);
        engine.flushMemTable();
    }

    ignis::LSMEngine reopened(testDir_, 0);
    for (int t = 0; t < threads; ++t) {
        for (int i = 0; i < writes; ++i) {
            const auto id = key(t, i);
            if (i % 3 == 0) EXPECT_FALSE(reopened.get(id).has_value()) << id;
            else EXPECT_EQ(reopened.get(id), id);
        }
    }
}

TEST_F(EngineTest, RepairedTailAcceptsWritesThatSurviveAnotherRestart) {
    const auto log = fs::path(testDir_) / "wal.log";
    {
        ignis::LSMEngine engine(testDir_, 0);
        engine.put("committed", "one");
        engine.put("last", "interrupted");
    }
    fs::resize_file(log, fs::file_size(log) - 1);
    {
        ignis::LSMEngine engine(testDir_, 0);
        EXPECT_EQ(engine.get("committed"), "one");
        EXPECT_FALSE(engine.get("last").has_value());
        engine.put("after-reopen", "two");
    }
    ignis::LSMEngine engine(testDir_, 0);
    EXPECT_EQ(engine.get("committed"), "one");
    EXPECT_EQ(engine.get("after-reopen"), "two");
}

TEST_F(EngineTest, RejectsOutOfRangeKeysWithoutPoisoningStore) {
    const std::string boundary(ignis::kMaxKeySize, 'x');
    {
        ignis::LSMEngine engine(testDir_, 0);
        engine.put(boundary, "within-limit");
        EXPECT_THROW(engine.put(boundary + 'x', "too-big"), std::length_error);
        engine.put("later", "still-valid");
    }
    ignis::LSMEngine engine(testDir_, 0);
    EXPECT_EQ(engine.get(boundary), "within-limit");
    EXPECT_EQ(engine.get("later"), "still-valid");
}

TEST_F(EngineTest, RefusesSecondOpenAndReleasesLockOnClose) {
    {
        ignis::LSMEngine engine(testDir_, 0);
        engine.put("shared", "one");
        EXPECT_THROW(ignis::LSMEngine sameDirectory(testDir_, 0), std::runtime_error);
    }
    ignis::LSMEngine reopened(testDir_, 0);
    EXPECT_EQ(reopened.get("shared"), "one");
}

TEST_F(EngineTest, MissingActiveTableDoesNotOpenPartialDatabase) {
    const auto table = fs::path(testDir_) / "sst_000001.sst";
    const auto backup = fs::path(testDir_) / "table.saved";
    {
        ignis::LSMEngine engine(testDir_, 0);
        engine.put("saved", "value");
        engine.flushMemTable();
    }
    fs::rename(table, backup);
    EXPECT_THROW(ignis::LSMEngine engine(testDir_), std::runtime_error);
    EXPECT_TRUE(fs::exists(backup));
    fs::rename(backup, table);
    ignis::LSMEngine reopened(testDir_, 0);
    EXPECT_EQ(reopened.get("saved"), "value");
}

TEST_F(EngineTest, OverwritesCheckpointTheWALAndReopenAtLatestValue) {
    const auto walPath = fs::path(testDir_) / "wal.log";
    const std::string chunk(4096, 'a');
    const auto writes = ignis::WAL_CHECKPOINT_THRESHOLD / chunk.size() + 20;
    {
        ignis::LSMEngine engine(testDir_, 0);
        for (size_t i = 0; i < writes; ++i) engine.put("same-key", chunk, false);
        EXPECT_GE(engine.sstableCount(), 1U);
        engine.put("same-key", "latest");
    }
    EXPECT_LT(fs::file_size(walPath), ignis::WAL_CHECKPOINT_THRESHOLD);
    ignis::LSMEngine reopened(testDir_, 0);
    EXPECT_EQ(reopened.get("same-key"), "latest");
}
