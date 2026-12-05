#include <gtest/gtest.h>
#include <spdlog/spdlog.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "storage/engine.h"
#include "storage/manifest.h"
#include "storage/sstable_builder.h"

namespace fs = std::filesystem;

// ══════════════════════════════════════════════
// Test Fixture
// ══════════════════════════════════════════════

class ManifestTest : public ::testing::Test {
protected:
    void SetUp() override {
        spdlog::set_level(spdlog::level::warn);
        testDir_ = (fs::temp_directory_path() / "ignis_manifest_test").string();
        fs::remove_all(testDir_);
        fs::create_directories(testDir_);
    }

    void TearDown() override {
        fs::remove_all(testDir_);
    }

    std::string testDir_;
};

// ══════════════════════════════════════════════
// Test 1 — Add SST Persists Through Restart
// ══════════════════════════════════════════════

TEST_F(ManifestTest, AddSSTPersists) {
    std::string mPath = testDir_ + "/MANIFEST";

    {
        ignis::Manifest manifest(mPath);
        manifest.addSSTable("sst_000001.sst");
        manifest.addSSTable("sst_000002.sst");
        EXPECT_EQ(manifest.activeSet().size(), 2);
    }

    // Restart
    {
        auto active = ignis::Manifest::replay(mPath);
        EXPECT_EQ(active.size(), 2);
        EXPECT_TRUE(active.count("sst_000001.sst"));
        EXPECT_TRUE(active.count("sst_000002.sst"));
    }
}

// ══════════════════════════════════════════════
// Test 2 — Remove SST Persists Through Restart
// ══════════════════════════════════════════════

TEST_F(ManifestTest, RemoveSSTPersists) {
    std::string mPath = testDir_ + "/MANIFEST";

    {
        ignis::Manifest manifest(mPath);
        manifest.addSSTable("sst_000001.sst");
        manifest.addSSTable("sst_000002.sst");
        manifest.removeSSTable("sst_000001.sst");
    }

    // Restart — only sst_000002 should be active
    {
        auto active = ignis::Manifest::replay(mPath);
        EXPECT_EQ(active.size(), 1);
        EXPECT_FALSE(active.count("sst_000001.sst"));
        EXPECT_TRUE(active.count("sst_000002.sst"));
    }
}

// ══════════════════════════════════════════════
// Test 3 — Crash Mid Manifest Append (Truncated Record)
// ══════════════════════════════════════════════

TEST_F(ManifestTest, CrashMidAppendTruncated) {
    std::string mPath = testDir_ + "/MANIFEST";

    // Write one good record
    {
        ignis::Manifest manifest(mPath);
        manifest.addSSTable("sst_000001.sst");
    }

    // Simulate crash: append partial record (truncated)
    {
        std::ofstream file(mPath, std::ios::binary | std::ios::app);
        uint32_t magic = 0xCAFEFACE;
        uint8_t type = 1;
        file.write(reinterpret_cast<const char*>(&magic), 4);
        file.write(reinterpret_cast<const char*>(&type), 1);
        // Truncated — missing nameLen, filename, CRC
    }

    // Replay must recover the first good record and stop
    auto active = ignis::Manifest::replay(mPath);
    EXPECT_EQ(active.size(), 1);
    EXPECT_TRUE(active.count("sst_000001.sst"));
}

// ══════════════════════════════════════════════
// Test 4 — Corrupt CRC Stops Replay Safely
// ══════════════════════════════════════════════

TEST_F(ManifestTest, CorruptCRCStopsReplay) {
    std::string mPath = testDir_ + "/MANIFEST";

    // Write two good records
    {
        ignis::Manifest manifest(mPath);
        manifest.addSSTable("sst_000001.sst");
        manifest.addSSTable("sst_000002.sst");
    }

    // Corrupt CRC of second record
    // First record: magic(4) + type(1) + nameLen(4) + "sst_000001.sst"(14) + CRC(4) = 27 bytes
    // Second record starts at offset 27. Its CRC is at offset 27 + 4 + 1 + 4 + 14 = 50
    {
        std::fstream file(mPath, std::ios::binary | std::ios::in | std::ios::out);
        file.seekp(50);
        uint32_t badCRC = 0xDEADDEAD;
        file.write(reinterpret_cast<const char*>(&badCRC), 4);
    }

    // Replay: first record survives, second stops replay
    auto active = ignis::Manifest::replay(mPath);
    EXPECT_EQ(active.size(), 1);
    EXPECT_TRUE(active.count("sst_000001.sst"));
    EXPECT_FALSE(active.count("sst_000002.sst"));
}

// ══════════════════════════════════════════════
// Test 5 — Engine Stray File Cleanup
// ══════════════════════════════════════════════

TEST_F(ManifestTest, StrayFileCleanup) {
    // Phase 1: Create engine with one SSTable
    {
        ignis::LSMEngine engine(testDir_);
        engine.put("K", "V");
        engine.flushMemTable();
    }

    // Phase 2: Manually create a stray SSTable file not in manifest
    std::string strayPath = testDir_ + "/sst_000099.sst";
    {
        ignis::SSTableBuilder builder(strayPath, 1);
        builder.add("stray_key", "stray_val", 999, false);
        builder.finish();
    }
    ASSERT_TRUE(fs::exists(strayPath)) << "Stray file should exist before engine restart";

    // Phase 3: Restart engine — stray must be deleted
    {
        ignis::LSMEngine engine(testDir_);
        EXPECT_FALSE(fs::exists(strayPath)) << "Stray file must be deleted on startup";
        EXPECT_EQ(engine.sstableCount(), 1) << "Only manifest-tracked SSTable should remain";

        // Original data still accessible
        auto result = engine.get("K");
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(*result, "V");
    }
}

// ══════════════════════════════════════════════
// Test 6 — Manifest Created on First Boot (Legacy Migration)
// ══════════════════════════════════════════════

TEST_F(ManifestTest, ManifestCreatedOnFirstBoot) {
    std::string manifestPath = testDir_ + "/MANIFEST";

    // No manifest exists initially
    EXPECT_FALSE(fs::exists(manifestPath));

    {
        ignis::LSMEngine engine(testDir_);
        engine.put("K", "V");
        engine.flushMemTable();
    }

    // Manifest should now exist
    EXPECT_TRUE(fs::exists(manifestPath));

    // Manifest should track the SSTable
    auto active = ignis::Manifest::replay(manifestPath);
    EXPECT_EQ(active.size(), 1);
    EXPECT_TRUE(active.count("sst_000001.sst"));

    // Restart should work via manifest
    {
        ignis::LSMEngine engine(testDir_);
        auto result = engine.get("K");
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(*result, "V");
    }
}

// ══════════════════════════════════════════════
// Test 7 — Manifest Replay Determinism (Multiple Restarts)
// ══════════════════════════════════════════════

TEST_F(ManifestTest, ReplayDeterminism) {
    // Write and flush multiple times (4 = at threshold, no auto-compact)
    {
        ignis::LSMEngine engine(testDir_);
        for (int batch = 0; batch < 4; ++batch) {
            for (int i = 0; i < 10; ++i) {
                engine.put("k_" + std::to_string(batch * 10 + i), "v");
            }
            engine.flushMemTable();
        }
    }

    // Restart 3 times — each must yield identical active set and data
    for (int restart = 0; restart < 3; ++restart) {
        ignis::LSMEngine engine(testDir_);
        EXPECT_EQ(engine.sstableCount(), 4)
            << "Restart " << restart << " should have 4 SSTables";

        for (int i = 0; i < 40; ++i) {
            auto result = engine.get("k_" + std::to_string(i));
            ASSERT_TRUE(result.has_value())
                << "Key missing on restart " << restart << ": k_" << i;
        }
    }
}

// ══════════════════════════════════════════════
// Test 8 — High Volume (1000 ADD + REMOVE cycles)
// ══════════════════════════════════════════════

TEST_F(ManifestTest, HighVolume) {
    std::string mPath = testDir_ + "/MANIFEST";

    {
        ignis::Manifest manifest(mPath);

        // Add 1000 SSTables
        for (int i = 0; i < 1000; ++i) {
            char buf[32];
            std::snprintf(buf, sizeof(buf), "sst_%06d.sst", i);
            manifest.addSSTable(buf);
        }

        // Remove the first 500
        for (int i = 0; i < 500; ++i) {
            char buf[32];
            std::snprintf(buf, sizeof(buf), "sst_%06d.sst", i);
            manifest.removeSSTable(buf);
        }

        EXPECT_EQ(manifest.activeSet().size(), 500);
    }

    // Replay and verify
    auto active = ignis::Manifest::replay(mPath);
    EXPECT_EQ(active.size(), 500);

    for (int i = 0; i < 500; ++i) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "sst_%06d.sst", i);
        EXPECT_FALSE(active.count(buf)) << "Removed SSTable should not be active: " << buf;
    }

    for (int i = 500; i < 1000; ++i) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "sst_%06d.sst", i);
        EXPECT_TRUE(active.count(buf)) << "Active SSTable missing: " << buf;
    }
}

TEST_F(ManifestTest, SnapshotReplacesActiveSetAndLaterAppendsUseNewFile) {
    const std::string path = testDir_ + "/MANIFEST";
    ignis::Manifest manifest(path);
    manifest.addSSTable("sst_000001.sst");
    manifest.addSSTable("sst_000002.sst");

    manifest.replaceActiveSet({"sst_000003.sst"});
    const std::set<std::string> one{"sst_000003.sst"};
    EXPECT_EQ(manifest.activeSet(), one);
    EXPECT_EQ(ignis::Manifest::replay(path), one);

    manifest.addSSTable("sst_000004.sst");
    const std::set<std::string> two{"sst_000003.sst", "sst_000004.sst"};
    EXPECT_EQ(ignis::Manifest::replay(path), two);
    manifest.replaceActiveSet({});
    EXPECT_TRUE(ignis::Manifest::replay(path).empty());
}

TEST_F(ManifestTest, IncompleteMetadataDoesNotDeleteAnyTables) {
    {
        ignis::LSMEngine engine(testDir_, 0);
        engine.put("first", "one");
        engine.flushMemTable();
        engine.put("second", "two");
        engine.flushMemTable();
    }
    const fs::path directory(testDir_);
    const auto manifest = directory / "MANIFEST";
    fs::resize_file(manifest, fs::file_size(manifest) - 1);
    EXPECT_THROW(ignis::LSMEngine engine(testDir_), std::runtime_error);
    EXPECT_TRUE(fs::exists(directory / "sst_000001.sst"));
    EXPECT_TRUE(fs::exists(directory / "sst_000002.sst"));
}

TEST_F(ManifestTest, MissingManifestWithExistingTablesDoesNotGuess) {
    {
        ignis::LSMEngine engine(testDir_, 0);
        engine.put("first", "one");
        engine.flushMemTable();
    }
    const fs::path directory(testDir_);
    fs::rename(directory / "MANIFEST", directory / "manifest.saved");
    EXPECT_THROW(ignis::LSMEngine engine(testDir_), std::runtime_error);
    EXPECT_TRUE(fs::exists(directory / "sst_000001.sst"));
    EXPECT_FALSE(fs::exists(directory / "MANIFEST"));
}
