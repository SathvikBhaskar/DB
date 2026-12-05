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

#include "storage/engine.h"
#include "wal/wal.h"

namespace fs = std::filesystem;

// ══════════════════════════════════════════════
// Test Fixture
// ══════════════════════════════════════════════

class OptimizeTest : public ::testing::Test {
protected:
    void SetUp() override {
        spdlog::set_level(spdlog::level::warn);
        testDir_ = (fs::temp_directory_path() / "ignis_optimize_test").string();
        fs::remove_all(testDir_);
        fs::create_directories(testDir_);
    }

    void TearDown() override {
        fs::remove_all(testDir_);
    }

    std::string testDir_;

    struct BenchResult {
        int windowMs;
        int threads;
        bool sync;
        double opsPerSec;
        double p50Ms;
        double p95Ms;
        double p99Ms;
        double avgBatchSize;
        uint64_t fsyncs;
    };

    // Run a throughput + latency benchmark with given params
    BenchResult runBenchmark(int windowMs, int threads, int totalOps, bool sync) {
        std::string dir = testDir_ + "/bench_w" + std::to_string(windowMs) +
                          "_t" + std::to_string(threads) +
                          "_s" + std::to_string(sync);
        fs::remove_all(dir);
        fs::create_directories(dir);

        std::vector<double> allLatencies;
        std::mutex latMu;
        double totalMs = 0;
        uint64_t fsyncs = 0;
        uint64_t records = 0;
        {
            // Measure the WAL layer: engine calls deliberately serialize.
            ignis::WAL wal(dir + "/benchmark.log", windowMs);
            const auto start = std::chrono::steady_clock::now();
            const int perThread = totalOps / threads;
            std::vector<std::thread> pool;
            for (int t = 0; t < threads; ++t) {
                pool.emplace_back([&, t] {
                    std::vector<double> local;
                    local.reserve(perThread);
                    for (int i = 0; i < perThread; ++i) {
                        const int id = t * perThread + i;
                        ignis::LogRecord record{
                            static_cast<uint64_t>(id + 1), ignis::LogRecordType::PUT,
                            "k_" + std::to_string(id), "v_" + std::to_string(id)
                        };
                        const auto started = std::chrono::steady_clock::now();
                        wal.appendAsync(record, sync);
                        local.push_back(std::chrono::duration<double, std::milli>(
                            std::chrono::steady_clock::now() - started).count());
                    }
                    std::lock_guard lock(latMu);
                    allLatencies.insert(allLatencies.end(), local.begin(), local.end());
                });
            }
            for (auto& thread : pool) thread.join();
            wal.flush();
            totalMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - start).count();
            fsyncs = wal.totalFsyncs();
            records = wal.totalRecordsWritten();
            EXPECT_EQ(records, static_cast<uint64_t>(threads * perThread));
        }

        std::sort(allLatencies.begin(), allLatencies.end());
        const size_t n = allLatencies.size();
        BenchResult r{};
        r.windowMs = windowMs;
        r.threads = threads;
        r.sync = sync;
        r.opsPerSec = static_cast<double>(records) / (totalMs / 1000.0);
        r.p50Ms = n > 0 ? allLatencies[n / 2] : 0;
        r.p95Ms = n > 0 ? allLatencies[n * 95 / 100] : 0;
        r.p99Ms = n > 0 ? allLatencies[n * 99 / 100] : 0;
        r.fsyncs = fsyncs;
        r.avgBatchSize = fsyncs > 0 ? static_cast<double>(records) / fsyncs : 0;

        fs::remove_all(dir);
        return r;
    }
};

// ══════════════════════════════════════════════
// Test 1 — Batch Window Sweep (Throughput vs Window)
//
// Sweeps: 1ms, 2ms, 5ms, 10ms batch windows
// Reports throughput and latency at each setting
// ══════════════════════════════════════════════

TEST_F(OptimizeTest, BatchWindowSweep) {
    constexpr int TOTAL_OPS = 5000;
    constexpr int THREADS = 8;
    const std::vector<int> windows = {1, 2, 5, 10};

    std::vector<BenchResult> results;

    for (int w : windows) {
        auto r = runBenchmark(w, THREADS, TOTAL_OPS, true);
        results.push_back(r);
    }

    // Print comparison table
    spdlog::warn("=== Throughput vs Batch Window (sync mode, 8 threads) ===");
    spdlog::warn("  Window(ms) | ops/sec  | P50(ms) | P95(ms) | P99(ms) | AvgBatch");
    spdlog::warn("  -----------+----------+---------+---------+---------+---------");

    for (const auto& r : results) {
        spdlog::warn("  {:>7}ms  | {:>7.0f}  | {:>6.2f}  | {:>6.2f}  | {:>6.2f}  | {:>6.1f}",
                     r.windowMs, r.opsPerSec, r.p50Ms, r.p95Ms, r.p99Ms, r.avgBatchSize);
    }

    spdlog::warn("  =============================================================");

    // Informational: on native Linux, larger windows yield better throughput.
    // On WSL2, fsync variance makes cross-window comparison unreliable.
    // The key insight: all window sizes work, larger windows trade latency for batch size.
}

// ══════════════════════════════════════════════
// Test 2 — Async Mode Throughput
//
// Compare sync vs async mode:
//   sync=true:  waits for fsync
//   sync=false: fire-and-forget (much faster)
// ══════════════════════════════════════════════

TEST_F(OptimizeTest, AsyncModeThroughput) {
    constexpr int TOTAL_OPS = 10000;
    constexpr int THREADS = 8;
    constexpr int WINDOW_MS = 5;

    auto syncResult = runBenchmark(WINDOW_MS, THREADS, TOTAL_OPS, true);
    auto asyncResult = runBenchmark(WINDOW_MS, THREADS, TOTAL_OPS, false);

    spdlog::warn("=== Sync vs Async Mode (5ms window, 8 threads) ===");
    spdlog::warn("  Mode    | ops/sec  | P50(ms) | P99(ms) | Speedup");
    spdlog::warn("  --------+----------+---------+---------+--------");
    spdlog::warn("  Sync    | {:>7.0f}  | {:>6.2f}  | {:>6.2f}  | 1.0x",
                 syncResult.opsPerSec, syncResult.p50Ms, syncResult.p99Ms);

    double speedup = asyncResult.opsPerSec / syncResult.opsPerSec;
    spdlog::warn("  Async   | {:>7.0f}  | {:>6.2f}  | {:>6.2f}  | {:.1f}x",
                 asyncResult.opsPerSec, asyncResult.p50Ms, asyncResult.p99Ms, speedup);
    spdlog::warn("  ================================================");

    // Results are descriptive, not timing assertions. Acknowledgment semantics differ.
    EXPECT_GT(syncResult.fsyncs, 0U);
    EXPECT_GT(asyncResult.fsyncs, 0U);

    // Data integrity check after async writes
    {
        std::string dir = testDir_ + "/async_verify";
        fs::create_directories(dir);

        {
            ignis::LSMEngine engine(dir, WINDOW_MS);
            for (int i = 0; i < 1000; ++i) {
                engine.put("ak_" + std::to_string(i), "av_" + std::to_string(i), false);
            }
            // Engine destructor drains WAL worker
        }

        // Some data may be lost (async mode), but no corruption
        {
            ignis::LSMEngine engine(dir, WINDOW_MS);
            int found = 0;
            for (int i = 0; i < 1000; ++i) {
                auto result = engine.get("ak_" + std::to_string(i));
                if (result.has_value() && *result == "av_" + std::to_string(i)) {
                    ++found;
                }
            }
            spdlog::warn("Async data survival: {}/1000 keys after clean shutdown", found);
            // After clean shutdown, all data should be in WAL (worker drains)
            EXPECT_EQ(found, 1000) << "After clean shutdown, async data should survive";
        }

        fs::remove_all(dir);
    }
}

// ══════════════════════════════════════════════
// Test 3 — 5ms Window Default Benchmark
//
// Reports a 5ms WAL batch window without a hardware-specific threshold
// ══════════════════════════════════════════════

TEST_F(OptimizeTest, OptimizedWindowBenchmark) {
    constexpr int TOTAL_OPS = 10000;
    constexpr int THREADS = 8;
    constexpr int WINDOW_MS = 5;

    auto r = runBenchmark(WINDOW_MS, THREADS, TOTAL_OPS, true);

    spdlog::warn("═══ Optimized 5ms Window Benchmark ═══");
    spdlog::warn("  Throughput: {:.0f} ops/sec", r.opsPerSec);
    spdlog::warn("  P50: {:.2f}ms, P95: {:.2f}ms, P99: {:.2f}ms", r.p50Ms, r.p95Ms, r.p99Ms);
    spdlog::warn("  Avg batch size: {:.1f}", r.avgBatchSize);
    spdlog::warn("  fsync count: {}", r.fsyncs);
    spdlog::warn("══════════════════════════════════════");

    EXPECT_GT(r.fsyncs, 0U);
}

// ══════════════════════════════════════════════
// Test 4 — Async Durability (Clean Shutdown)
//
// Write async → clean shutdown → verify all data survives
// (WAL worker drains queue during destructor)
// ══════════════════════════════════════════════

TEST_F(OptimizeTest, AsyncDurabilityCleanShutdown) {
    constexpr int N = 2000;

    {
        ignis::LSMEngine engine(testDir_, 5);
        for (int i = 0; i < N; ++i) {
            engine.put("cs_" + std::to_string(i), "cv_" + std::to_string(i), false);
        }
        // Clean shutdown — destructor drains worker
    }

    // All keys must survive clean shutdown even in async mode
    {
        ignis::LSMEngine engine(testDir_, 5);
        int found = 0;
        for (int i = 0; i < N; ++i) {
            auto result = engine.get("cs_" + std::to_string(i));
            if (result.has_value() && *result == "cv_" + std::to_string(i)) {
                ++found;
            }
        }
        EXPECT_EQ(found, N) << "Clean shutdown must preserve all async data";
    }
}
