#include <gtest/gtest.h>
#include <spdlog/spdlog.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "storage/bloom.h"
#include "storage/engine.h"
#include "storage/sstable.h"
#include "storage/sstable_builder.h"

namespace fs = std::filesystem;

// ══════════════════════════════════════════════
// Test Fixture
// ══════════════════════════════════════════════

class BloomTest : public ::testing::Test {
protected:
    void SetUp() override {
        spdlog::set_level(spdlog::level::warn);
        testDir_ = (fs::temp_directory_path() / "ignis_bloom_test").string();
        fs::remove_all(testDir_);
        fs::create_directories(testDir_);
    }

    void TearDown() override {
        fs::remove_all(testDir_);
    }

    std::string testDir_;
};

// ══════════════════════════════════════════════
// Test 1 — Bloom Basic: All Inserted Keys Return True
// ══════════════════════════════════════════════

TEST_F(BloomTest, AllInsertedKeysPresent) {
    constexpr int N = 1000;
    ignis::BloomFilter bloom(N);

    std::vector<std::string> keys;
    for (int i = 0; i < N; ++i) {
        keys.push_back("bloom_key_" + std::to_string(i));
        bloom.add(keys.back());
    }

    // ALL inserted keys MUST return true
    for (const auto& key : keys) {
        EXPECT_TRUE(bloom.mightContain(key))
            << "Inserted key must always return true: " << key;
    }
}

// ══════════════════════════════════════════════
// Test 2 — Negative Lookup: ~99% Rejection Rate
// ══════════════════════════════════════════════

TEST_F(BloomTest, NegativeLookupRejection) {
    constexpr int N = 10000;
    ignis::BloomFilter bloom(N);

    // Insert keys with prefix "IN_"
    for (int i = 0; i < N; ++i) {
        bloom.add("IN_" + std::to_string(i));
    }

    // Query keys with prefix "OUT_" — these were never inserted
    int falsePositives = 0;
    constexpr int QUERIES = 10000;
    for (int i = 0; i < QUERIES; ++i) {
        if (bloom.mightContain("OUT_" + std::to_string(i))) {
            ++falsePositives;
        }
    }

    double fpr = static_cast<double>(falsePositives) / QUERIES * 100.0;
    spdlog::warn("Bloom FPR: {}/{} = {:.2f}%", falsePositives, QUERIES, fpr);

    // Target: <5% false positive rate (10 bits/key, 7 hashes → theoretical ~1%)
    EXPECT_LT(fpr, 5.0)
        << "False positive rate too high: " << fpr << "%";
    EXPECT_GT(falsePositives, 0)
        << "Zero false positives is suspicious — bloom may be overfitted";
}

// ══════════════════════════════════════════════
// Test 3 — Bloom Persists Through SSTable Restart
// ══════════════════════════════════════════════

TEST_F(BloomTest, BloomPersistsThroughRestart) {
    // Write, flush, restart
    {
        ignis::LSMEngine engine(testDir_);
        for (int i = 0; i < 200; ++i) {
            engine.put("k_" + std::to_string(i), "v_" + std::to_string(i));
        }
        engine.flushMemTable();
    }

    // Restart and verify bloom is functional
    {
        ignis::LSMEngine engine(testDir_);
        EXPECT_EQ(engine.sstableCount(), 1);

        // Inserted keys must be found
        for (int i = 0; i < 200; ++i) {
            auto result = engine.get("k_" + std::to_string(i));
            ASSERT_TRUE(result.has_value()) << "Key must exist after restart: k_" << i;
        }

        // Non-existent keys should return nullopt (bloom skips them)
        for (int i = 1000; i < 1100; ++i) {
            auto result = engine.get("k_" + std::to_string(i));
            EXPECT_FALSE(result.has_value());
        }
    }
}

// ══════════════════════════════════════════════
// Test 4 — False Positive Exists (Not Overfitted)
// ══════════════════════════════════════════════

TEST_F(BloomTest, FalsePositivesExist) {
    constexpr int N = 100;
    ignis::BloomFilter bloom(N);

    for (int i = 0; i < N; ++i) {
        bloom.add("present_" + std::to_string(i));
    }

    // Query a large number of absent keys
    int falsePositives = 0;
    for (int i = 0; i < 100000; ++i) {
        if (bloom.mightContain("absent_" + std::to_string(i))) {
            ++falsePositives;
        }
    }

    double fpr = static_cast<double>(falsePositives) / 100000.0 * 100.0;
    spdlog::warn("Bloom FPR (100 keys): {}/100000 = {:.2f}%", falsePositives, fpr);

    EXPECT_GT(falsePositives, 0)
        << "Zero false positives with 100k queries — bloom is overfitted or broken";
    EXPECT_LT(fpr, 5.0)
        << "FPR too high: " << fpr << "%";
}

// ══════════════════════════════════════════════
// Test 5 — Multiple SSTables Negative Path
// ══════════════════════════════════════════════

TEST_F(BloomTest, MultipleSSTsNegativePath) {
    // Create 4 SSTables with distinct key ranges (under compaction threshold)
    {
        ignis::LSMEngine engine(testDir_);
        for (int batch = 0; batch < 4; ++batch) {
            for (int i = 0; i < 100; ++i) {
                int id = batch * 100 + i;
                engine.put("key_" + std::to_string(id), "val");
            }
            engine.flushMemTable();
        }
    }

    // Query missing keys — bloom should reject from all SSTables
    {
        ignis::LSMEngine engine(testDir_);
        EXPECT_EQ(engine.sstableCount(), 4);

        auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < 10000; ++i) {
            auto result = engine.get("MISSING_" + std::to_string(i));
            EXPECT_FALSE(result.has_value());
        }
        auto end = std::chrono::steady_clock::now();
        double us = std::chrono::duration<double, std::micro>(end - start).count();
        double perLookup = us / 10000.0;

        spdlog::warn("Negative lookup: 10k queries across 4 SSTables in {:.0f}µs ({:.1f}µs/query)",
                     us, perLookup);
    }
}

// ══════════════════════════════════════════════
// Test 6 — Performance: Negative Lookup Latency
// ══════════════════════════════════════════════

TEST_F(BloomTest, NegativeLookupPerformance) {
    // Create 4 SSTables (under compaction threshold)
    {
        ignis::LSMEngine engine(testDir_);
        for (int batch = 0; batch < 4; ++batch) {
            for (int i = 0; i < 50; ++i) {
                int id = batch * 50 + i;
                engine.put("k_" + std::to_string(id), "v");
            }
            engine.flushMemTable();
        }
    }

    {
        ignis::LSMEngine engine(testDir_);
        EXPECT_EQ(engine.sstableCount(), 4);

        // Warm up
        for (int i = 0; i < 100; ++i) {
            (void)engine.get("NONEXISTENT_" + std::to_string(i));
        }

        // Benchmark
        constexpr int QUERIES = 50000;
        auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < QUERIES; ++i) {
            (void)engine.get("ABSENT_" + std::to_string(i));
        }
        auto end = std::chrono::steady_clock::now();

        double us = std::chrono::duration<double, std::micro>(end - start).count();
        double perQuery = us / QUERIES;

        spdlog::warn("Bloom negative lookup: {:.1f}µs/query across 4 SSTables", perQuery);

        // With bloom, negative lookups should be very fast
        // Even on WSL2: <100µs/query across 20 SSTables
        EXPECT_LT(perQuery, 100.0)
            << "Negative lookup latency too high: " << perQuery << "µs/query";
    }
}

// ══════════════════════════════════════════════
// Test 7 — SSTable Builder Bloom Integration
// ══════════════════════════════════════════════

TEST_F(BloomTest, SSTableBuilderBloomIntegration) {
    std::string path = testDir_ + "/bloom_test.sst";

    // The builder requires ascending keys, just like input from the memtable.
    {
        ignis::SSTableBuilder builder(path, 5);
        builder.add("alpha", "a", 1, false);
        builder.add("beta",  "b", 2, false);
        builder.add("delta", "d", 3, false);
        builder.add("epsilon", "e", 4, false);
        builder.add("gamma", "g", 5, false);
        builder.finish();
    }

    // Read and check bloom
    ignis::SSTableReader reader(path);

    // All inserted keys should pass bloom
    EXPECT_TRUE(reader.bloomMightContain("alpha"));
    EXPECT_TRUE(reader.bloomMightContain("beta"));
    EXPECT_TRUE(reader.bloomMightContain("gamma"));

    // Non-existent keys — most should be rejected by bloom
    int rejected = 0;
    for (int i = 0; i < 100; ++i) {
        if (!reader.bloomMightContain("absent_" + std::to_string(i))) {
            ++rejected;
        }
    }
    EXPECT_GT(rejected, 80) << "Bloom should reject most absent keys";
}

// ══════════════════════════════════════════════
// Test 8 — Bloom Serialization Round-Trip
// ══════════════════════════════════════════════

TEST_F(BloomTest, BloomSerializationRoundTrip) {
    constexpr int N = 500;
    ignis::BloomFilter original(N);

    std::vector<std::string> keys;
    for (int i = 0; i < N; ++i) {
        keys.push_back("ser_" + std::to_string(i));
        original.add(keys.back());
    }

    // Serialize → deserialize
    auto bits = original.bits();
    auto numBits = original.numBits();

    ignis::BloomFilter restored(std::vector<uint8_t>(bits), numBits);

    // All original keys must still be present in restored filter
    for (const auto& key : keys) {
        EXPECT_TRUE(restored.mightContain(key))
            << "Key must survive serialization round-trip: " << key;
    }
}

// ══════════════════════════════════════════════
// Test 9 — Bloom With Very Large Key Set
// ══════════════════════════════════════════════

TEST_F(BloomTest, LargeKeySet) {
    constexpr int N = 100000;
    ignis::BloomFilter bloom(N);

    for (int i = 0; i < N; ++i) {
        bloom.add("big_" + std::to_string(i));
    }

    // All inserted keys must return true
    for (int i = 0; i < N; i += 100) {
        EXPECT_TRUE(bloom.mightContain("big_" + std::to_string(i)));
    }

    // Measure FPR
    int fp = 0;
    constexpr int QUERIES = 100000;
    for (int i = 0; i < QUERIES; ++i) {
        if (bloom.mightContain("miss_" + std::to_string(i))) ++fp;
    }

    double fpr = static_cast<double>(fp) / QUERIES * 100.0;
    spdlog::warn("Bloom FPR (100k keys): {:.2f}%", fpr);
    EXPECT_LT(fpr, 5.0);
}

// ══════════════════════════════════════════════
// Test 10 — Engine Shadowing Still Works With Bloom
// ══════════════════════════════════════════════

TEST_F(BloomTest, EngineShadowingWithBloom) {
    ignis::LSMEngine engine(testDir_);

    // SSTable 1: K=v1
    engine.put("K", "v1");
    engine.flushMemTable();

    // SSTable 2: K=v2 (shadows)
    engine.put("K", "v2");
    engine.flushMemTable();

    // SSTable 3: delete K
    engine.remove("K");
    engine.flushMemTable();

    // K should be deleted (tombstone in newest SSTable)
    auto result = engine.get("K");
    EXPECT_FALSE(result.has_value()) << "Tombstone must still work with bloom filters";

    // New put after tombstone
    engine.put("K", "v3");
    engine.flushMemTable();

    auto result2 = engine.get("K");
    ASSERT_TRUE(result2.has_value());
    EXPECT_EQ(*result2, "v3");
}
