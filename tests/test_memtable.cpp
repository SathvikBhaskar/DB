#include <gtest/gtest.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "storage/memtable.h"

// ══════════════════════════════════════════════
// Test Fixture
// ══════════════════════════════════════════════

class MemTableTest : public ::testing::Test {
protected:
    void SetUp() override {
        spdlog::set_level(spdlog::level::warn);
    }

    ignis::MemTable mt_;
};

// ══════════════════════════════════════════════
// Test 1 — Basic Insert & Get (1000 keys)
// ══════════════════════════════════════════════

TEST_F(MemTableTest, BasicInsertAndGet1000) {
    constexpr int N = 1000;
    for (int i = 0; i < N; ++i) {
        std::string key = "key_" + std::to_string(i);
        std::string val = "val_" + std::to_string(i);
        mt_.put(key, val, static_cast<uint64_t>(i + 1));
    }

    EXPECT_EQ(mt_.size(), N);

    for (int i = 0; i < N; ++i) {
        std::string key = "key_" + std::to_string(i);
        auto result = mt_.get(key);
        ASSERT_TRUE(result.has_value()) << "Key not found: " << key;
        EXPECT_EQ(*result, "val_" + std::to_string(i));
    }
}

// ══════════════════════════════════════════════
// Test 2 — Sorted Order via Iterator
// ══════════════════════════════════════════════

TEST_F(MemTableTest, SortedOrder) {
    // Insert keys in random order
    std::vector<std::string> keys;
    for (int i = 0; i < 200; ++i) {
        keys.push_back("key_" + std::to_string(i));
    }

    std::mt19937 rng(42);
    std::shuffle(keys.begin(), keys.end(), rng);

    uint64_t lsn = 1;
    for (const auto& key : keys) {
        mt_.put(key, "v", lsn++);
    }

    // Iterate and verify lexicographic order
    auto it = mt_.iterator();
    std::string prev;
    int count = 0;
    while (it.valid()) {
        if (!prev.empty()) {
            EXPECT_LT(prev, it.key())
                << "Order violation: '" << prev << "' >= '" << it.key() << "'";
        }
        prev = it.key();
        it.next();
        ++count;
    }
    EXPECT_EQ(count, 200);
}

// ══════════════════════════════════════════════
// Test 3 — Overwrite: Lower LSN Ignored
// ══════════════════════════════════════════════

TEST_F(MemTableTest, OverwriteLowerLSNIgnored) {
    mt_.put("K", "first_value", 10);
    mt_.put("K", "second_value", 5);  // Lower LSN → MUST be ignored

    auto result = mt_.get("K");
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(*result, "first_value") << "Lower LSN should NOT overwrite";

    auto rec = mt_.getRecord("K");
    ASSERT_TRUE(rec.has_value());
    EXPECT_EQ(rec->lsn, 10) << "LSN should remain 10";
}

// ══════════════════════════════════════════════
// Test 4 — Overwrite: Higher LSN Wins
// ══════════════════════════════════════════════

TEST_F(MemTableTest, OverwriteHigherLSNWins) {
    mt_.put("K", "old_value", 10);
    mt_.put("K", "new_value", 20);  // Higher LSN → MUST overwrite

    auto result = mt_.get("K");
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(*result, "new_value") << "Higher LSN should overwrite";

    auto rec = mt_.getRecord("K");
    ASSERT_TRUE(rec.has_value());
    EXPECT_EQ(rec->lsn, 20);
}

// ══════════════════════════════════════════════
// Test 5 — Tombstone: Delete Returns Null
// ══════════════════════════════════════════════

TEST_F(MemTableTest, TombstoneReturnsNull) {
    mt_.put("K", "value", 10);

    auto before = mt_.get("K");
    ASSERT_TRUE(before.has_value());

    mt_.remove("K", 20);

    auto after = mt_.get("K");
    EXPECT_FALSE(after.has_value()) << "Tombstoned key should return nullopt";

    // But getRecord should still find it (as tombstone)
    auto rec = mt_.getRecord("K");
    ASSERT_TRUE(rec.has_value());
    EXPECT_TRUE(rec->tombstone);
    EXPECT_EQ(rec->lsn, 20);
}

// ══════════════════════════════════════════════
// Test 6 — Tombstone With Lower LSN Ignored
// ══════════════════════════════════════════════

TEST_F(MemTableTest, TombstoneLowerLSNIgnored) {
    mt_.put("K", "value", 10);
    mt_.remove("K", 5);  // Lower LSN delete → MUST be ignored

    auto result = mt_.get("K");
    ASSERT_TRUE(result.has_value()) << "Lower-LSN delete should NOT tombstone";
    EXPECT_EQ(*result, "value");

    auto rec = mt_.getRecord("K");
    ASSERT_TRUE(rec.has_value());
    EXPECT_FALSE(rec->tombstone);
    EXPECT_EQ(rec->lsn, 10);
}

// ══════════════════════════════════════════════
// Test 7 — High Volume: 100k inserts, no crash
// ══════════════════════════════════════════════

TEST_F(MemTableTest, HighVolume100K) {
    constexpr int N = 100'000;

    auto start = std::chrono::steady_clock::now();

    for (int i = 0; i < N; ++i) {
        mt_.put("key_" + std::to_string(i), "val_" + std::to_string(i),
                static_cast<uint64_t>(i + 1));
    }

    auto end = std::chrono::steady_clock::now();
    double secs = std::chrono::duration<double>(end - start).count();
    double opsPerSec = N / secs;

    EXPECT_EQ(mt_.size(), N);
    EXPECT_GT(opsPerSec, 100'000)
        << "Insert throughput too low: " << opsPerSec << " ops/sec";

    // Spot check
    for (int i = 0; i < N; i += 1000) {
        auto result = mt_.get("key_" + std::to_string(i));
        EXPECT_TRUE(result.has_value()) << "Missing key at i=" << i;
    }

    spdlog::warn("MemTable: 100k inserts in {:.3f}s ({:.0f} ops/sec)", secs, opsPerSec);
}

// ══════════════════════════════════════════════
// Test 8 — Empty MemTable
// ══════════════════════════════════════════════

TEST_F(MemTableTest, EmptyMemTable) {
    EXPECT_TRUE(mt_.empty());
    EXPECT_EQ(mt_.size(), 0);

    auto result = mt_.get("nonexistent");
    EXPECT_FALSE(result.has_value());

    auto it = mt_.iterator();
    EXPECT_FALSE(it.valid());
}

// ══════════════════════════════════════════════
// Test 9 — Very Long Keys (64KB)
// ══════════════════════════════════════════════

TEST_F(MemTableTest, VeryLongKeys) {
    std::string longKey(64 * 1024, 'K');
    std::string longValue(64 * 1024, 'V');

    mt_.put(longKey, longValue, 1);

    auto result = mt_.get(longKey);
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(*result, longValue);
    EXPECT_EQ(result->size(), 64 * 1024);
}

// ══════════════════════════════════════════════
// Test 10 — Random Insert/Delete Mix
// ══════════════════════════════════════════════

TEST_F(MemTableTest, RandomInsertDeleteMix) {
    std::mt19937 rng(12345);
    std::uniform_int_distribution<int> keyDist(0, 999);
    std::uniform_int_distribution<int> opDist(0, 2);  // 0,1 = PUT, 2 = DELETE

    // Track expected state
    std::map<std::string, std::pair<std::string, uint64_t>> expected;  // key → {value, lsn}
    std::set<std::string> tombstoned;

    for (uint64_t lsn = 1; lsn <= 5000; ++lsn) {
        std::string key = "k_" + std::to_string(keyDist(rng));
        int op = opDist(rng);

        if (op <= 1) {
            // PUT
            std::string val = "v_" + std::to_string(lsn);
            mt_.put(key, val, lsn);

            auto it = expected.find(key);
            if (it == expected.end() || lsn > it->second.second) {
                expected[key] = {val, lsn};
                tombstoned.erase(key);
            }
        } else {
            // DELETE
            mt_.remove(key, lsn);

            auto it = expected.find(key);
            if (it == expected.end() || lsn > it->second.second) {
                expected[key] = {"", lsn};
                tombstoned.insert(key);
            }
        }
    }

    // Verify
    for (const auto& [key, pair] : expected) {
        auto result = mt_.get(key);
        if (tombstoned.count(key)) {
            EXPECT_FALSE(result.has_value())
                << "Key '" << key << "' should be tombstoned";
        } else {
            ASSERT_TRUE(result.has_value())
                << "Key '" << key << "' should exist";
            EXPECT_EQ(*result, pair.first);
        }
    }
}

// ══════════════════════════════════════════════
// Test 11 — Size Tracking
// ══════════════════════════════════════════════

TEST_F(MemTableTest, SizeTracking) {
    EXPECT_EQ(mt_.size(), 0);

    mt_.put("a", "1", 1);
    EXPECT_EQ(mt_.size(), 1);

    mt_.put("b", "2", 2);
    EXPECT_EQ(mt_.size(), 2);

    // Overwrite doesn't increase size
    mt_.put("a", "3", 3);
    EXPECT_EQ(mt_.size(), 2);

    // Tombstone of existing doesn't increase size
    mt_.remove("a", 4);
    EXPECT_EQ(mt_.size(), 2);

    // Tombstone of new key increases size
    mt_.remove("c", 5);
    EXPECT_EQ(mt_.size(), 3);
}

// ══════════════════════════════════════════════
// Test 12 — Clear Resets Everything
// ══════════════════════════════════════════════

TEST_F(MemTableTest, ClearResetsEverything) {
    for (int i = 0; i < 100; ++i) {
        mt_.put("key_" + std::to_string(i), "v", static_cast<uint64_t>(i + 1));
    }
    EXPECT_EQ(mt_.size(), 100);
    EXPECT_GT(mt_.approximateMemoryUsage(), 0);

    mt_.clear();

    EXPECT_EQ(mt_.size(), 0);
    EXPECT_EQ(mt_.approximateMemoryUsage(), 0);
    EXPECT_TRUE(mt_.empty());

    // Can still insert after clear
    mt_.put("after_clear", "works", 1);
    auto result = mt_.get("after_clear");
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(*result, "works");
}

// ══════════════════════════════════════════════
// Test 13 — Iterator Includes Tombstones
// ══════════════════════════════════════════════

TEST_F(MemTableTest, IteratorIncludesTombstones) {
    mt_.put("a", "1", 1);
    mt_.put("b", "2", 2);
    mt_.put("c", "3", 3);
    mt_.remove("b", 4);  // Tombstone b

    auto it = mt_.iterator();
    int count = 0;
    bool foundTombstone = false;

    while (it.valid()) {
        if (it.key() == "b") {
            EXPECT_TRUE(it.isTombstone());
            foundTombstone = true;
        }
        it.next();
        ++count;
    }

    EXPECT_EQ(count, 3) << "Iterator should include tombstoned entries";
    EXPECT_TRUE(foundTombstone);
}

// ══════════════════════════════════════════════
// Test 14 — Read Throughput Benchmark
// ══════════════════════════════════════════════

TEST_F(MemTableTest, ReadThroughput) {
    constexpr int N = 100'000;

    // Populate
    for (int i = 0; i < N; ++i) {
        mt_.put("key_" + std::to_string(i), "val", static_cast<uint64_t>(i + 1));
    }

    // Benchmark reads
    auto start = std::chrono::steady_clock::now();

    for (int i = 0; i < N; ++i) {
        auto result = mt_.get("key_" + std::to_string(i));
        ASSERT_TRUE(result.has_value());
    }

    auto end = std::chrono::steady_clock::now();
    double secs = std::chrono::duration<double>(end - start).count();
    double opsPerSec = N / secs;

    EXPECT_GT(opsPerSec, 200'000)
        << "Read throughput too low: " << opsPerSec << " ops/sec";

    spdlog::warn("MemTable: 100k reads in {:.3f}s ({:.0f} ops/sec)", secs, opsPerSec);
}
