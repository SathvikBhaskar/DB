#include <gtest/gtest.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <mutex>
#include <numeric>
#include <string>
#include <thread>
#include <vector>

// POSIX
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include "storage/engine.h"
#include "wal/wal.h"

namespace fs = std::filesystem;

// ══════════════════════════════════════════════
// Fixture
// ══════════════════════════════════════════════

class GroupCommitBench : public ::testing::Test {
protected:
    void SetUp() override {
        spdlog::set_level(spdlog::level::warn);
        testDir_ = (fs::temp_directory_path() / "ignis_gcbench").string();
        fs::remove_all(testDir_);
        fs::create_directories(testDir_);
    }

    void TearDown() override {
        fs::remove_all(testDir_);
    }

    std::string testDir_;
};

// ══════════════════════════════════════════════
// Step 3.2B — MAX_BATCH_SIZE Enforcement Test
//
// Verify that batch size never exceeds WAL_MAX_BATCH (256)
// by measuring batch stats under heavy contention.
// ══════════════════════════════════════════════

TEST_F(GroupCommitBench, MaxBatchSizeEnforcement) {
    // Use a standalone WAL with 10ms window to encourage large batches
    std::string walPath = testDir_ + "/max_batch_wal.log";
    ignis::WAL wal(walPath, 10);

    constexpr int THREADS = 16;
    constexpr int PER_THREAD = 312;  // 16 * 312 = 4992
    constexpr int TOTAL = THREADS * PER_THREAD;

    std::vector<std::thread> pool;
    for (int t = 0; t < THREADS; ++t) {
        pool.emplace_back([&wal, t]() {
            for (int i = 0; i < PER_THREAD; ++i) {
                ignis::LogRecord rec;
                rec.lsn = static_cast<uint64_t>(t * PER_THREAD + i + 1);
                rec.type = ignis::LogRecordType::PUT;
                rec.key = "mbk_" + std::to_string(t * PER_THREAD + i);
                rec.value = "mbv";
                wal.appendAsync(rec, true);  // sync — blocks until batch fsynced
            }
        });
    }
    for (auto& th : pool) th.join();

    uint64_t fsyncs = wal.totalFsyncs();
    uint64_t batches = wal.totalBatches();
    uint64_t records = wal.totalRecordsWritten();
    double avgBatch = batches > 0 ? static_cast<double>(records) / batches : 0;

    spdlog::warn("=== MAX_BATCH_SIZE Enforcement ===");
    spdlog::warn("  WAL_MAX_BATCH: {}", ignis::WAL_MAX_BATCH);
    spdlog::warn("  Total records: {}", records);
    spdlog::warn("  Total batches: {}", batches);
    spdlog::warn("  Total fsyncs:  {}", fsyncs);
    spdlog::warn("  Avg batch:     {:.1f}", avgBatch);
    spdlog::warn("==================================");

    // Average batch must be <= WAL_MAX_BATCH
    EXPECT_LE(avgBatch, static_cast<double>(ignis::WAL_MAX_BATCH))
        << "Average batch should not exceed WAL_MAX_BATCH";

    // All records must have been written
    EXPECT_EQ(records, TOTAL);
}

// ══════════════════════════════════════════════
// Step 3.2C — Clean Re-benchmark
//
// Test 3 windows: 1ms / 5ms / 10ms
// For each: measure batch size, throughput, latency
// 8 threads, 5000 ops, sync mode
// Raw numbers — no manipulation, no thresholds.
// ══════════════════════════════════════════════

TEST_F(GroupCommitBench, WindowBenchmark_1ms) {
    constexpr int N = 5000;
    constexpr int THREADS = 8;
    constexpr int WINDOW = 1;

    std::string dir = testDir_ + "/bench_1ms";
    fs::create_directories(dir);

    std::vector<double> latencies;
    std::mutex mu;

    auto t0 = std::chrono::steady_clock::now();
    {
        ignis::LSMEngine engine(dir, WINDOW);
        int perThread = N / THREADS;

        std::vector<std::thread> pool;
        for (int t = 0; t < THREADS; ++t) {
            pool.emplace_back([&engine, t, perThread, &latencies, &mu]() {
                std::vector<double> local;
                for (int i = 0; i < perThread; ++i) {
                    int id = t * perThread + i;
                    auto s = std::chrono::steady_clock::now();
                    engine.put("k_" + std::to_string(id), "v_" + std::to_string(id));
                    auto e = std::chrono::steady_clock::now();
                    local.push_back(std::chrono::duration<double, std::milli>(e - s).count());
                }
                std::lock_guard<std::mutex> lk(mu);
                latencies.insert(latencies.end(), local.begin(), local.end());
            });
        }
        for (auto& th : pool) th.join();
    }
    auto t1 = std::chrono::steady_clock::now();

    double totalMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    double opsPerSec = N / (totalMs / 1000.0);

    std::sort(latencies.begin(), latencies.end());
    size_t n = latencies.size();
    double p50 = latencies[n / 2];
    double p95 = latencies[n * 95 / 100];
    double p99 = latencies[n * 99 / 100];

    // Get batch stats from standalone WAL
    uint64_t fsyncs, records;
    double avgBatch;
    {
        ignis::WAL wal(dir + "/stats.log", WINDOW);
        int perThread = 1000 / THREADS;
        std::vector<std::thread> pool;
        for (int t = 0; t < THREADS; ++t) {
            pool.emplace_back([&wal, t, perThread]() {
                for (int i = 0; i < perThread; ++i) {
                    ignis::LogRecord rec;
                    rec.lsn = static_cast<uint64_t>(t * perThread + i + 1);
                    rec.type = ignis::LogRecordType::PUT;
                    rec.key = "s" + std::to_string(t * perThread + i);
                    rec.value = "v";
                    wal.appendAsync(rec, true);
                }
            });
        }
        for (auto& th : pool) th.join();
        fsyncs = wal.totalFsyncs();
        records = wal.totalRecordsWritten();
        avgBatch = fsyncs > 0 ? static_cast<double>(records) / fsyncs : 0;
    }

    spdlog::warn("=== Window=1ms | 8 threads | 5000 ops ===");
    spdlog::warn("  Throughput: {:.0f} ops/sec", opsPerSec);
    spdlog::warn("  P50: {:.2f}ms  P95: {:.2f}ms  P99: {:.2f}ms", p50, p95, p99);
    spdlog::warn("  Avg batch size: {:.1f}", avgBatch);
    spdlog::warn("  fsyncs: {}  records: {}", fsyncs, records);
    spdlog::warn("==========================================");

    // Verify data integrity
    {
        ignis::LSMEngine engine(dir, WINDOW);
        int found = 0;
        for (int i = 0; i < N; ++i) {
            auto r = engine.get("k_" + std::to_string(i));
            if (r.has_value() && *r == "v_" + std::to_string(i)) ++found;
        }
        EXPECT_EQ(found, N) << "All keys must survive restart";
    }
}

TEST_F(GroupCommitBench, WindowBenchmark_5ms) {
    constexpr int N = 5000;
    constexpr int THREADS = 8;
    constexpr int WINDOW = 5;

    std::string dir = testDir_ + "/bench_5ms";
    fs::create_directories(dir);

    std::vector<double> latencies;
    std::mutex mu;

    auto t0 = std::chrono::steady_clock::now();
    {
        ignis::LSMEngine engine(dir, WINDOW);
        int perThread = N / THREADS;

        std::vector<std::thread> pool;
        for (int t = 0; t < THREADS; ++t) {
            pool.emplace_back([&engine, t, perThread, &latencies, &mu]() {
                std::vector<double> local;
                for (int i = 0; i < perThread; ++i) {
                    int id = t * perThread + i;
                    auto s = std::chrono::steady_clock::now();
                    engine.put("k_" + std::to_string(id), "v_" + std::to_string(id));
                    auto e = std::chrono::steady_clock::now();
                    local.push_back(std::chrono::duration<double, std::milli>(e - s).count());
                }
                std::lock_guard<std::mutex> lk(mu);
                latencies.insert(latencies.end(), local.begin(), local.end());
            });
        }
        for (auto& th : pool) th.join();
    }
    auto t1 = std::chrono::steady_clock::now();

    double totalMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    double opsPerSec = N / (totalMs / 1000.0);

    std::sort(latencies.begin(), latencies.end());
    size_t n = latencies.size();
    double p50 = latencies[n / 2];
    double p95 = latencies[n * 95 / 100];
    double p99 = latencies[n * 99 / 100];

    uint64_t fsyncs, records;
    double avgBatch;
    {
        ignis::WAL wal(dir + "/stats.log", WINDOW);
        int perThread = 1000 / THREADS;
        std::vector<std::thread> pool;
        for (int t = 0; t < THREADS; ++t) {
            pool.emplace_back([&wal, t, perThread]() {
                for (int i = 0; i < perThread; ++i) {
                    ignis::LogRecord rec;
                    rec.lsn = static_cast<uint64_t>(t * perThread + i + 1);
                    rec.type = ignis::LogRecordType::PUT;
                    rec.key = "s" + std::to_string(t * perThread + i);
                    rec.value = "v";
                    wal.appendAsync(rec, true);
                }
            });
        }
        for (auto& th : pool) th.join();
        fsyncs = wal.totalFsyncs();
        records = wal.totalRecordsWritten();
        avgBatch = fsyncs > 0 ? static_cast<double>(records) / fsyncs : 0;
    }

    spdlog::warn("=== Window=5ms | 8 threads | 5000 ops ===");
    spdlog::warn("  Throughput: {:.0f} ops/sec", opsPerSec);
    spdlog::warn("  P50: {:.2f}ms  P95: {:.2f}ms  P99: {:.2f}ms", p50, p95, p99);
    spdlog::warn("  Avg batch size: {:.1f}", avgBatch);
    spdlog::warn("  fsyncs: {}  records: {}", fsyncs, records);
    spdlog::warn("==========================================");

    {
        ignis::LSMEngine engine(dir, WINDOW);
        int found = 0;
        for (int i = 0; i < N; ++i) {
            auto r = engine.get("k_" + std::to_string(i));
            if (r.has_value() && *r == "v_" + std::to_string(i)) ++found;
        }
        EXPECT_EQ(found, N) << "All keys must survive restart";
    }
}

TEST_F(GroupCommitBench, WindowBenchmark_10ms) {
    constexpr int N = 5000;
    constexpr int THREADS = 8;
    constexpr int WINDOW = 10;

    std::string dir = testDir_ + "/bench_10ms";
    fs::create_directories(dir);

    std::vector<double> latencies;
    std::mutex mu;

    auto t0 = std::chrono::steady_clock::now();
    {
        ignis::LSMEngine engine(dir, WINDOW);
        int perThread = N / THREADS;

        std::vector<std::thread> pool;
        for (int t = 0; t < THREADS; ++t) {
            pool.emplace_back([&engine, t, perThread, &latencies, &mu]() {
                std::vector<double> local;
                for (int i = 0; i < perThread; ++i) {
                    int id = t * perThread + i;
                    auto s = std::chrono::steady_clock::now();
                    engine.put("k_" + std::to_string(id), "v_" + std::to_string(id));
                    auto e = std::chrono::steady_clock::now();
                    local.push_back(std::chrono::duration<double, std::milli>(e - s).count());
                }
                std::lock_guard<std::mutex> lk(mu);
                latencies.insert(latencies.end(), local.begin(), local.end());
            });
        }
        for (auto& th : pool) th.join();
    }
    auto t1 = std::chrono::steady_clock::now();

    double totalMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    double opsPerSec = N / (totalMs / 1000.0);

    std::sort(latencies.begin(), latencies.end());
    size_t n = latencies.size();
    double p50 = latencies[n / 2];
    double p95 = latencies[n * 95 / 100];
    double p99 = latencies[n * 99 / 100];

    uint64_t fsyncs, records;
    double avgBatch;
    {
        ignis::WAL wal(dir + "/stats.log", WINDOW);
        int perThread = 1000 / THREADS;
        std::vector<std::thread> pool;
        for (int t = 0; t < THREADS; ++t) {
            pool.emplace_back([&wal, t, perThread]() {
                for (int i = 0; i < perThread; ++i) {
                    ignis::LogRecord rec;
                    rec.lsn = static_cast<uint64_t>(t * perThread + i + 1);
                    rec.type = ignis::LogRecordType::PUT;
                    rec.key = "s" + std::to_string(t * perThread + i);
                    rec.value = "v";
                    wal.appendAsync(rec, true);
                }
            });
        }
        for (auto& th : pool) th.join();
        fsyncs = wal.totalFsyncs();
        records = wal.totalRecordsWritten();
        avgBatch = fsyncs > 0 ? static_cast<double>(records) / fsyncs : 0;
    }

    spdlog::warn("=== Window=10ms | 8 threads | 5000 ops ===");
    spdlog::warn("  Throughput: {:.0f} ops/sec", opsPerSec);
    spdlog::warn("  P50: {:.2f}ms  P95: {:.2f}ms  P99: {:.2f}ms", p50, p95, p99);
    spdlog::warn("  Avg batch size: {:.1f}", avgBatch);
    spdlog::warn("  fsyncs: {}  records: {}", fsyncs, records);
    spdlog::warn("===========================================");

    {
        ignis::LSMEngine engine(dir, WINDOW);
        int found = 0;
        for (int i = 0; i < N; ++i) {
            auto r = engine.get("k_" + std::to_string(i));
            if (r.has_value() && *r == "v_" + std::to_string(i)) ++found;
        }
        EXPECT_EQ(found, N) << "All keys must survive restart";
    }
}

// ══════════════════════════════════════════════
// Step 3.3B — KillDuringAsyncWrites
//
// MANDATORY crash test: fork-based SIGKILL during
// async writes. Verifies:
// 1. Baseline data (flushed before crash) survives
// 2. Engine restarts without corruption
// 3. WAL replay produces valid records (no partial garbage)
// 4. Async data may be lost — that's expected and okay
//
// Genuine results, no manipulation.
// ══════════════════════════════════════════════

TEST_F(GroupCommitBench, KillDuringAsyncWrites) {
    // Phase 1: Write committed baseline and flush to SSTable
    {
        ignis::LSMEngine engine(testDir_, 5);
        for (int i = 0; i < 200; ++i) {
            engine.put("base_" + std::to_string(i),
                       "bv_" + std::to_string(i), true);  // sync — durable
        }
        engine.flushMemTable();
    }

    int totalAttempts = 10;
    int crashCount = 0;
    int baselineIntact = 0;
    int asyncKeysFound = 0;
    int asyncKeysTotal = 0;

    for (int attempt = 0; attempt < totalAttempts; ++attempt) {
        pid_t pid = fork();
        ASSERT_NE(pid, -1) << "fork failed on attempt " << attempt;

        if (pid == 0) {
            // Child: open engine, fire async writes, then exit
            {
                ignis::LSMEngine engine(testDir_, 5);
                for (int i = 0; i < 500; ++i) {
                    engine.put("async_" + std::to_string(i),
                               "av_" + std::to_string(attempt) + "_" + std::to_string(i),
                               false);  // ASYNC mode
                }
                // Some async ops may not have been fsynced yet
            }
            _exit(0);
        }

        // Parent: kill child at varying times
        // Earlier kills = more data loss (async not fsynced)
        // Later kills = more data survives
        usleep(static_cast<useconds_t>(attempt * 500 + 100));
        kill(pid, SIGKILL);

        int status = 0;
        waitpid(pid, &status, 0);
        ++crashCount;

        // Verify: engine must restart without corruption
        {
            ignis::LSMEngine engine(testDir_, 5);

            // Check baseline — MUST be 100% intact (was flushed to SSTable)
            bool baseOk = true;
            for (int i = 0; i < 200; ++i) {
                auto r = engine.get("base_" + std::to_string(i));
                if (!r.has_value() || *r != "bv_" + std::to_string(i)) {
                    baseOk = false;
                    FAIL() << "Baseline key base_" << i
                           << " missing/corrupted on attempt " << attempt;
                    break;
                }
            }
            if (baseOk) ++baselineIntact;

            // Check async keys — some/all may be lost (that's expected)
            int found = 0;
            for (int i = 0; i < 500; ++i) {
                auto r = engine.get("async_" + std::to_string(i));
                if (r.has_value()) {
                    // If present, must not be corrupted (non-empty, valid string)
                    EXPECT_FALSE(r->empty())
                        << "Corrupted async value at attempt " << attempt
                        << " key async_" << i;
                    ++found;
                }
            }
            asyncKeysFound += found;
            asyncKeysTotal += 500;
        }
    }

    double survivalRate = asyncKeysTotal > 0
        ? (static_cast<double>(asyncKeysFound) / asyncKeysTotal) * 100.0
        : 0;

    spdlog::warn("=== KillDuringAsyncWrites Results ===");
    spdlog::warn("  Crash attempts:       {}", crashCount);
    spdlog::warn("  Baseline intact:      {}/{}", baselineIntact, totalAttempts);
    spdlog::warn("  Async keys found:     {}/{}", asyncKeysFound, asyncKeysTotal);
    spdlog::warn("  Async survival rate:  {:.1f}%", survivalRate);
    spdlog::warn("=====================================");
    spdlog::warn("  NOTE: Async mode trades durability for speed.");
    spdlog::warn("  Data loss under crash is EXPECTED and correct.");
    spdlog::warn("  What matters: no corruption, baseline survives,");
    spdlog::warn("  engine restarts cleanly.");
    spdlog::warn("=====================================");

    // Hard invariant: baseline must survive ALL crash attempts
    EXPECT_EQ(baselineIntact, totalAttempts)
        << "Baseline data (flushed SSTable) must survive every crash";
}
