#include <gtest/gtest.h>
#include <spdlog/spdlog.h>

#include <chrono>
#include <filesystem>
#include <map>
#include <random>
#include <string>
#include <vector>

// POSIX headers for fork/kill crash simulation
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include "storage/engine.h"
#include "storage/manifest.h"

namespace fs = std::filesystem;

// ══════════════════════════════════════════════
// Test Fixture
// ══════════════════════════════════════════════

class RecoveryTest : public ::testing::Test {
protected:
    void SetUp() override {
        spdlog::set_level(spdlog::level::warn);
        testDir_ = (fs::temp_directory_path() / "ignis_recovery_test").string();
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

    // Helper: total size of all files in dir
    uintmax_t totalDirSize() {
        uintmax_t total = 0;
        for (const auto& entry : fs::recursive_directory_iterator(testDir_)) {
            if (entry.is_regular_file()) {
                total += entry.file_size();
            }
        }
        return total;
    }
};

// ══════════════════════════════════════════════
// Test A — Kill During Flush
//
// Strategy:
//   1. Write 50k keys to engine (WAL + memtable, no flush)
//   2. Fork child → child calls flushMemTable() → parent kills mid-flush
//   3. Parent restarts engine → verifies all 50k keys recoverable
//   4. Repeat 10 times with different kill timings
//
// Why this works:
//   If child is killed before SSTable is fully written:
//     → Partial SSTable exists on disk but NOT in manifest
//     → WAL still has all 50k entries
//     → On restart: manifest replay ignores stray, WAL replays all keys
//   If child completes flush before being killed:
//     → SSTable is in manifest, WAL was truncated
//     → On restart: manifest loads SSTable, all keys present
// ══════════════════════════════════════════════

TEST_F(RecoveryTest, KillDuringFlush) {
    constexpr int NUM_KEYS = 50000;
    constexpr int CRASH_ATTEMPTS = 10;

    // Phase 1: Write 50k keys (all go to WAL + memtable, no flush yet)
    {
        ignis::LSMEngine engine(testDir_);
        for (int i = 0; i < NUM_KEYS; ++i) {
            engine.put("fkey_" + std::to_string(i), "fval_" + std::to_string(i));
        }
        // DO NOT flush — leave everything in WAL + memtable
        // Engine destructor does NOT flush, so WAL retains all entries
    }

    // Phase 2: Fork-based crash during flush
    for (int attempt = 0; attempt < CRASH_ATTEMPTS; ++attempt) {
        pid_t pid = fork();
        ASSERT_NE(pid, -1) << "fork() failed on attempt " << attempt;

        if (pid == 0) {
            // ── CHILD PROCESS ──
            // Open engine (replays WAL, rebuilds memtable), then flush
            {
                ignis::LSMEngine engine(testDir_);
                engine.flushMemTable();
            }
            _exit(0);
        }

        // ── PARENT PROCESS ──
        // Kill child after random delay to hit different crash points
        // Vary from 0µs to 5000µs
        usleep(static_cast<useconds_t>(attempt * 500));
        kill(pid, SIGKILL);

        int status = 0;
        waitpid(pid, &status, 0);

        // Verify: engine must restart without corruption
        {
            ignis::LSMEngine engine(testDir_);

            // All 50k keys must be recoverable
            int found = 0;
            for (int i = 0; i < NUM_KEYS; ++i) {
                auto result = engine.get("fkey_" + std::to_string(i));
                if (result.has_value() && *result == "fval_" + std::to_string(i)) {
                    ++found;
                }
            }

            // All keys must survive (from SSTable if flush completed, or WAL replay)
            EXPECT_EQ(found, NUM_KEYS)
                << "Attempt " << attempt << ": only " << found
                << "/" << NUM_KEYS << " keys recovered";
        }
    }
}

// ══════════════════════════════════════════════
// Test B — Kill During Compaction
//
// Strategy:
//   1. Create 4 SSTables (fully committed, under auto-compact threshold)
//   2. Fork child → child writes 5th SSTable (triggers auto-compaction)
//   3. Parent kills child during compaction merge
//   4. Parent restarts engine → verifies all data intact
//   5. Repeat 10 times
//
// Why this works:
//   Crash before manifest update:
//     → New compacted SSTable is stray → cleaned on restart
//     → Original 4+ SSTables still in manifest → data intact
//   Crash after manifest ADD but before REMOVE:
//     → New SSTable in manifest, old ones also still on disk
//     → On restart: manifest defines truth, old files are stray → cleaned
//   Crash after manifest update, before file delete:
//     → Same as above — manifest defines truth
// ══════════════════════════════════════════════

TEST_F(RecoveryTest, KillDuringCompaction) {
    constexpr int CRASH_ATTEMPTS = 10;
    constexpr int KEYS_PER_BATCH = 200;

    // Phase 1: Build baseline — 4 SSTables (at threshold, no auto-compact)
    {
        ignis::LSMEngine engine(testDir_);
        for (int batch = 0; batch < 4; ++batch) {
            for (int i = 0; i < KEYS_PER_BATCH; ++i) {
                std::string key = "ckey_" + std::to_string(batch * KEYS_PER_BATCH + i);
                engine.put(key, "cval_" + std::to_string(batch));
            }
            engine.flushMemTable();
        }
    }

    // Build oracle of expected data
    std::map<std::string, std::string> oracle;
    for (int batch = 0; batch < 4; ++batch) {
        for (int i = 0; i < KEYS_PER_BATCH; ++i) {
            std::string key = "ckey_" + std::to_string(batch * KEYS_PER_BATCH + i);
            oracle[key] = "cval_" + std::to_string(batch);
        }
    }

    // Phase 2: Fork-based crash during compaction
    for (int attempt = 0; attempt < CRASH_ATTEMPTS; ++attempt) {
        pid_t pid = fork();
        ASSERT_NE(pid, -1) << "fork() failed on attempt " << attempt;

        if (pid == 0) {
            // ── CHILD PROCESS ──
            // Add one more SSTable to exceed threshold → triggers compaction
            {
                ignis::LSMEngine engine(testDir_);
                for (int i = 0; i < KEYS_PER_BATCH; ++i) {
                    engine.put("cextra_" + std::to_string(i), "extra_val");
                }
                engine.flushMemTable();
                // maybeCompact() runs inside flushMemTable() — compaction starts here
            }
            _exit(0);
        }

        // ── PARENT PROCESS ──
        // Kill child at varying points
        usleep(static_cast<useconds_t>(attempt * 300 + 100));
        kill(pid, SIGKILL);

        int status = 0;
        waitpid(pid, &status, 0);

        // Verify: engine must restart, baseline data must be intact
        {
            ignis::LSMEngine engine(testDir_);

            // Manifest must be consistent
            EXPECT_GE(engine.sstableCount(), 1)
                << "Attempt " << attempt << ": no SSTables after restart!";

            // All baseline keys must exist
            int found = 0;
            for (const auto& [key, expected] : oracle) {
                auto result = engine.get(key);
                if (result.has_value() && *result == expected) {
                    ++found;
                }
            }

            EXPECT_EQ(found, static_cast<int>(oracle.size()))
                << "Attempt " << attempt << ": " << found
                << "/" << oracle.size() << " baseline keys survived";
        }
    }
}

// ══════════════════════════════════════════════
// Test C — Restart Stress Harness (100 cycles)
//
// Strategy:
//   1. Write a committed baseline of 1000 keys
//   2. Each cycle: fork child → random operations → parent kills randomly
//   3. After each kill, verify: engine starts, baseline data intact
//   4. 100 crash/restart cycles
//
// This proves the engine can survive arbitrary crash points
// across hundreds of consecutive restart cycles.
// ══════════════════════════════════════════════

TEST_F(RecoveryTest, RestartStressHarness) {
    constexpr int BASELINE_KEYS = 1000;
    constexpr int CYCLES = 100;

    // Phase 1: Write and FLUSH committed baseline (fully durable)
    {
        ignis::LSMEngine engine(testDir_);
        for (int i = 0; i < BASELINE_KEYS; ++i) {
            engine.put("base_" + std::to_string(i), "bval_" + std::to_string(i));
        }
        engine.flushMemTable();
    }

    // Phase 2: Crash/restart loop
    for (int cycle = 0; cycle < CYCLES; ++cycle) {
        pid_t pid = fork();
        ASSERT_NE(pid, -1) << "fork() failed on cycle " << cycle;

        if (pid == 0) {
            // ── CHILD PROCESS ──
            // Do random operations: puts, deletes, flushes
            {
                ignis::LSMEngine engine(testDir_);
                std::mt19937 rng(cycle * 31337);
                int ops = static_cast<int>(rng() % 50) + 10;

                for (int op = 0; op < ops; ++op) {
                    int action = static_cast<int>(rng() % 10);
                    int keyId = static_cast<int>(rng() % 500);
                    std::string key = "stress_" + std::to_string(keyId);

                    if (action < 6) {
                        // 60% PUT
                        engine.put(key, "sv_" + std::to_string(cycle) + "_" + std::to_string(op));
                    } else if (action < 8) {
                        // 20% DELETE
                        engine.remove(key);
                    } else {
                        // 20% FLUSH
                        engine.flushMemTable();
                    }
                }
            }
            _exit(0);
        }

        // ── PARENT PROCESS ──
        // Random kill timing: 0-2000µs
        usleep(static_cast<useconds_t>((cycle * 17) % 2000));
        kill(pid, SIGKILL);

        int status = 0;
        waitpid(pid, &status, 0);

        // Verify: baseline must be intact after every crash
        {
            ignis::LSMEngine engine(testDir_);

            // Spot-check 100 random baseline keys
            std::mt19937 rng(cycle);
            for (int check = 0; check < 100; ++check) {
                int i = static_cast<int>(rng() % BASELINE_KEYS);
                auto result = engine.get("base_" + std::to_string(i));
                ASSERT_TRUE(result.has_value())
                    << "Baseline key missing on cycle " << cycle << ": base_" << i;
                EXPECT_EQ(*result, "bval_" + std::to_string(i))
                    << "Baseline value corrupt on cycle " << cycle << ": base_" << i;
            }
        }
    }

    // Final verification: all baseline keys survive 100 crashes
    {
        ignis::LSMEngine engine(testDir_);
        int found = 0;
        for (int i = 0; i < BASELINE_KEYS; ++i) {
            auto result = engine.get("base_" + std::to_string(i));
            if (result.has_value() && *result == "bval_" + std::to_string(i)) {
                ++found;
            }
        }
        EXPECT_EQ(found, BASELINE_KEYS)
            << "After " << CYCLES << " crash cycles: "
            << found << "/" << BASELINE_KEYS << " baseline keys survived";
    }
}

// ══════════════════════════════════════════════
// Test D — Large Dataset Endurance (50k keys)
//
// Not a crash test — a scale test.
// Writes 50k unique keys, triggers multiple flushes + compactions,
// restarts engine, verifies all data, reports metrics.
// ══════════════════════════════════════════════

TEST_F(RecoveryTest, LargeDatasetEndurance) {
    constexpr int TOTAL_KEYS = 50000;
    constexpr int BATCH_SIZE = 2000;  // flush every 2000 keys

    // Oracle: track expected state
    std::map<std::string, std::string> oracle;

    // Phase 1: Write 50k keys with periodic flushes
    auto writeStart = std::chrono::steady_clock::now();
    {
        ignis::LSMEngine engine(testDir_);
        for (int i = 0; i < TOTAL_KEYS; ++i) {
            std::string key = "lkey_" + std::to_string(i);
            std::string val = "lval_" + std::to_string(i);
            engine.put(key, val);
            oracle[key] = val;

            if ((i + 1) % BATCH_SIZE == 0) {
                engine.flushMemTable();
            }
        }
        // Final flush
        engine.flushMemTable();
    }
    auto writeEnd = std::chrono::steady_clock::now();
    double writeMs = std::chrono::duration<double, std::milli>(writeEnd - writeStart).count();

    // Phase 2: Restart and verify
    auto recoveryStart = std::chrono::steady_clock::now();
    {
        ignis::LSMEngine engine(testDir_);
        auto recoveryEnd = std::chrono::steady_clock::now();
        double recoveryMs = std::chrono::duration<double, std::milli>(recoveryEnd - recoveryStart).count();

        size_t sstCount = engine.sstableCount();
        uintmax_t diskBytes = totalDirSize();

        spdlog::warn("═══ Large Dataset Endurance Report ═══");
        spdlog::warn("  Keys: {}", TOTAL_KEYS);
        spdlog::warn("  Write time: {:.1f}ms ({:.1f} ops/sec)",
                     writeMs, TOTAL_KEYS / (writeMs / 1000.0));
        spdlog::warn("  Recovery time: {:.1f}ms", recoveryMs);
        spdlog::warn("  SSTables after compaction: {}", sstCount);
        spdlog::warn("  Total disk usage: {:.1f} KB", diskBytes / 1024.0);
        spdlog::warn("══════════════════════════════════════");

        // Verify ALL keys against oracle
        int found = 0;
        int mismatched = 0;
        for (const auto& [key, expected] : oracle) {
            auto result = engine.get(key);
            if (result.has_value()) {
                if (*result == expected) {
                    ++found;
                } else {
                    ++mismatched;
                }
            }
        }

        EXPECT_EQ(found, TOTAL_KEYS)
            << "Keys found: " << found << "/" << TOTAL_KEYS
            << ", mismatched: " << mismatched;
        EXPECT_EQ(mismatched, 0) << "Data corruption detected!";
    }
}

// ══════════════════════════════════════════════
// Test E — WAL Truncation Recovery
//
// Strategy:
//   1. Write batch 1 → flush (goes to SSTable, WAL truncated)
//   2. Write batch 2 (WAL only, no flush)
//   3. Fork child → child flushes batch 2 → parent kills mid-flush
//   4. Restart → batch 1 from SSTable, batch 2 from WAL replay
// ══════════════════════════════════════════════

TEST_F(RecoveryTest, WALTruncationRecovery) {
    constexpr int BATCH1_KEYS = 500;
    constexpr int BATCH2_KEYS = 500;

    // Phase 1: Write batch 1 and flush (fully durable on disk)
    {
        ignis::LSMEngine engine(testDir_);
        for (int i = 0; i < BATCH1_KEYS; ++i) {
            engine.put("b1_" + std::to_string(i), "v1_" + std::to_string(i));
        }
        engine.flushMemTable();

        // Write batch 2 (WAL only, not flushed)
        for (int i = 0; i < BATCH2_KEYS; ++i) {
            engine.put("b2_" + std::to_string(i), "v2_" + std::to_string(i));
        }
        // Engine closes — batch 2 is in WAL only
    }

    // Phase 2: Fork child to flush batch 2, kill it
    for (int attempt = 0; attempt < 5; ++attempt) {
        pid_t pid = fork();
        ASSERT_NE(pid, -1);

        if (pid == 0) {
            {
                ignis::LSMEngine engine(testDir_);
                engine.flushMemTable();
            }
            _exit(0);
        }

        usleep(static_cast<useconds_t>(attempt * 200 + 50));
        kill(pid, SIGKILL);

        int status = 0;
        waitpid(pid, &status, 0);

        // Verify: both batches must be recoverable
        {
            ignis::LSMEngine engine(testDir_);

            // Batch 1 — always from SSTable
            for (int i = 0; i < BATCH1_KEYS; ++i) {
                auto result = engine.get("b1_" + std::to_string(i));
                ASSERT_TRUE(result.has_value())
                    << "Batch 1 key missing (attempt " << attempt << "): b1_" << i;
                EXPECT_EQ(*result, "v1_" + std::to_string(i));
            }

            // Batch 2 — from SSTable if flush succeeded, or WAL replay if not
            int b2Found = 0;
            for (int i = 0; i < BATCH2_KEYS; ++i) {
                auto result = engine.get("b2_" + std::to_string(i));
                if (result.has_value() && *result == "v2_" + std::to_string(i)) {
                    ++b2Found;
                }
            }
            EXPECT_EQ(b2Found, BATCH2_KEYS)
                << "Attempt " << attempt << ": batch 2 recovery — "
                << b2Found << "/" << BATCH2_KEYS;
        }
    }
}
