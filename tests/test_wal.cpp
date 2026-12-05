#include <gtest/gtest.h>
#include <spdlog/spdlog.h>

#include <chrono>
#include <filesystem>
#include <future>
#include <stdexcept>
#include <unistd.h>
#include <fstream>
#include <string>
#include <vector>

#include "wal/wal.h"

namespace fs = std::filesystem;

// ══════════════════════════════════════════════
// Test Fixture
// ══════════════════════════════════════════════

class WALTest : public ::testing::Test {
protected:
    void SetUp() override {
        spdlog::set_level(spdlog::level::warn);  // Reduce noise in tests
        testDir_ = fs::temp_directory_path() / "ignis_wal_test";
        fs::create_directories(testDir_);
        walPath_ = (testDir_ / "test.wal").string();
    }

    void TearDown() override {
        fs::remove_all(testDir_);
    }

    std::string walPath_;
    fs::path testDir_;
};

// ══════════════════════════════════════════════
// Test 1 — Basic Append + Replay
// ══════════════════════════════════════════════

TEST_F(WALTest, AppendAndReplay100Records) {
    constexpr int NUM_RECORDS = 100;

    // Phase 1: Write records
    {
        ignis::WAL wal(walPath_);
        for (int i = 0; i < NUM_RECORDS; ++i) {
            std::string key = "key_" + std::to_string(i);
            std::string val = "value_" + std::to_string(i);
            if (i % 5 == 0) {
                wal.appendDelete(static_cast<uint64_t>(i), key);
            } else {
                wal.appendPut(static_cast<uint64_t>(i), key, val);
            }
        }
    }
    // WAL destructor closes the fd

    // Phase 2: Replay and verify
    {
        ignis::WAL wal(walPath_);
        std::vector<ignis::LogRecord> records;

        size_t count = wal.replay([&](const ignis::LogRecord& rec) {
            records.push_back(rec);
        });

        ASSERT_EQ(count, NUM_RECORDS);
        ASSERT_EQ(records.size(), NUM_RECORDS);

        for (int i = 0; i < NUM_RECORDS; ++i) {
            EXPECT_EQ(records[i].lsn, static_cast<uint64_t>(i))
                << "LSN mismatch at index " << i;
            EXPECT_EQ(records[i].key, "key_" + std::to_string(i))
                << "Key mismatch at index " << i;

            if (i % 5 == 0) {
                EXPECT_EQ(records[i].type, ignis::LogRecordType::DELETE)
                    << "Expected DELETE at index " << i;
                EXPECT_TRUE(records[i].value.empty())
                    << "DELETE should have empty value at index " << i;
            } else {
                EXPECT_EQ(records[i].type, ignis::LogRecordType::PUT)
                    << "Expected PUT at index " << i;
                EXPECT_EQ(records[i].value, "value_" + std::to_string(i))
                    << "Value mismatch at index " << i;
            }
        }
    }
}

// ══════════════════════════════════════════════
// Test 2 — LSN Continuity
// ══════════════════════════════════════════════

TEST_F(WALTest, LSNContinuity) {
    constexpr int N = 500;

    {
        ignis::WAL wal(walPath_);
        for (uint64_t lsn = 1; lsn <= N; ++lsn) {
            wal.appendPut(lsn, "k" + std::to_string(lsn), "v");
        }
    }

    {
        ignis::WAL wal(walPath_);
        uint64_t expectedLSN = 1;
        size_t count = wal.replay([&](const ignis::LogRecord& rec) {
            EXPECT_EQ(rec.lsn, expectedLSN) << "LSN gap at expected=" << expectedLSN;
            ++expectedLSN;
        });
        EXPECT_EQ(count, N);
    }
}

// ══════════════════════════════════════════════
// Test 3 — Crash Mid-Write (Truncated Record)
// ══════════════════════════════════════════════

TEST_F(WALTest, CrashMidWriteRecovery) {
    constexpr int VALID_RECORDS = 50;

    // Phase 1: Write 50 valid records
    {
        ignis::WAL wal(walPath_);
        for (int i = 0; i < VALID_RECORDS; ++i) {
            wal.appendPut(static_cast<uint64_t>(i),
                          "key_" + std::to_string(i),
                          "value_" + std::to_string(i));
        }
    }

    // Phase 2: Manually corrupt the tail by writing a partial record
    {
        std::ofstream file(walPath_, std::ios::binary | std::ios::app);
        ASSERT_TRUE(file.is_open());

        // Write a partial record — just the magic and part of the LSN
        uint32_t magic = 0xDEADBEEF;
        file.write(reinterpret_cast<const char*>(&magic), 4);
        uint32_t partialLSN = 0x12345678;
        file.write(reinterpret_cast<const char*>(&partialLSN), 4);
        // Stop here — incomplete header, no key/value/CRC
        file.flush();
    }

    // Phase 3: Replay — must recover exactly VALID_RECORDS, not crash
    {
        ignis::WAL wal(walPath_);
        std::vector<ignis::LogRecord> records;

        size_t count = wal.replay([&](const ignis::LogRecord& rec) {
            records.push_back(rec);
        });

        EXPECT_EQ(count, VALID_RECORDS)
            << "Should recover exactly " << VALID_RECORDS << " valid records, "
            << "ignoring the corrupted tail";
        ASSERT_EQ(records.size(), VALID_RECORDS);

        // Verify the valid records are intact
        for (int i = 0; i < VALID_RECORDS; ++i) {
            EXPECT_EQ(records[i].lsn, static_cast<uint64_t>(i));
            EXPECT_EQ(records[i].key, "key_" + std::to_string(i));
            EXPECT_EQ(records[i].value, "value_" + std::to_string(i));
        }
    }
}

// ══════════════════════════════════════════════
// Test 4 — CRC Corruption Mid-File
// ══════════════════════════════════════════════

TEST_F(WALTest, CRCCorruptionStopsReplay) {
    constexpr int TOTAL = 20;
    constexpr int CORRUPT_AT = 10;

    // Phase 1: Write records
    {
        ignis::WAL wal(walPath_);
        for (int i = 0; i < TOTAL; ++i) {
            wal.appendPut(static_cast<uint64_t>(i),
                          "key_" + std::to_string(i),
                          "value_" + std::to_string(i));
        }
    }

    // Phase 2: Corrupt a byte in the middle of the file
    // We need to find where the 10th record's CRC is and flip a bit.
    {
        // Read the file
        std::vector<uint8_t> data;
        {
            std::ifstream file(walPath_, std::ios::binary);
            data.assign(std::istreambuf_iterator<char>(file),
                        std::istreambuf_iterator<char>());
        }

        // Parse through to find the start of record CORRUPT_AT
        size_t offset = 0;
        for (int i = 0; i < CORRUPT_AT; ++i) {
            // Skip magic(4) + LSN(8) + type(1) + keySize(4) + valSize(4)
            offset += 4 + 8 + 1 + 4 + 4;
            // Read key size and value size from the right position
            std::string key = "key_" + std::to_string(i);
            std::string val = "value_" + std::to_string(i);
            offset += key.size() + val.size();
            offset += 4;  // CRC
        }

        // Now `offset` points to the start of record CORRUPT_AT
        // Flip a byte in the key area of this record
        size_t corruptOffset = offset + 21 + 2;  // Inside the key data
        ASSERT_LT(corruptOffset, data.size());
        data[corruptOffset] ^= 0xFF;

        // Write back
        {
            std::ofstream file(walPath_, std::ios::binary | std::ios::trunc);
            file.write(reinterpret_cast<const char*>(data.data()),
                       static_cast<std::streamsize>(data.size()));
            file.flush();
        }
    }

    // Phase 3: Replay — should stop at corruption point
    {
        ignis::WAL wal(walPath_);
        std::vector<ignis::LogRecord> records;

        size_t count = wal.replay([&](const ignis::LogRecord& rec) {
            records.push_back(rec);
        });

        // Should have exactly CORRUPT_AT valid records (0..9)
        EXPECT_EQ(count, CORRUPT_AT)
            << "Should stop at the corrupted record";
        ASSERT_EQ(records.size(), CORRUPT_AT);

        // All recovered records must be correct
        for (int i = 0; i < CORRUPT_AT; ++i) {
            EXPECT_EQ(records[i].lsn, static_cast<uint64_t>(i));
            EXPECT_EQ(records[i].key, "key_" + std::to_string(i));
        }
    }
}

// ══════════════════════════════════════════════
// Test 5 — Empty WAL Replay
// ══════════════════════════════════════════════

TEST_F(WALTest, EmptyWALReplay) {
    {
        ignis::WAL wal(walPath_);  // Creates empty file
        size_t count = wal.replay([](const ignis::LogRecord&) {
            FAIL() << "Should not replay any records from empty WAL";
        });
        EXPECT_EQ(count, 0);
    }
}

// ══════════════════════════════════════════════
// Test 6 — Large Keys and Values
// ══════════════════════════════════════════════

TEST_F(WALTest, LargeKeysAndValues) {
    std::string largeKey(1024, 'K');      // 1 KB key
    std::string largeValue(1024 * 64, 'V'); // 64 KB value

    {
        ignis::WAL wal(walPath_);
        wal.appendPut(1, largeKey, largeValue);
        wal.appendPut(2, "small", "tiny");
    }

    {
        ignis::WAL wal(walPath_);
        std::vector<ignis::LogRecord> records;

        size_t count = wal.replay([&](const ignis::LogRecord& rec) {
            records.push_back(rec);
        });

        ASSERT_EQ(count, 2);
        EXPECT_EQ(records[0].key, largeKey);
        EXPECT_EQ(records[0].value, largeValue);
        EXPECT_EQ(records[1].key, "small");
        EXPECT_EQ(records[1].value, "tiny");
    }
}

// ══════════════════════════════════════════════
// Test 7 — Truncate WAL
// ══════════════════════════════════════════════

TEST_F(WALTest, TruncateWAL) {
    {
        ignis::WAL wal(walPath_);
        for (int i = 0; i < 10; ++i) {
            wal.appendPut(i, "k" + std::to_string(i), "v");
        }
        EXPECT_GT(wal.fileSize(), 0);

        wal.truncate();
        EXPECT_EQ(wal.fileSize(), 0);

        // Replay after truncate should yield nothing
        size_t count = wal.replay([](const ignis::LogRecord&) {
            FAIL() << "Should not replay after truncate";
        });
        EXPECT_EQ(count, 0);
    }
}

// ══════════════════════════════════════════════
// Test 8 — CRC32 Unit Tests
// ══════════════════════════════════════════════

TEST_F(WALTest, CRC32KnownValues) {
    // CRC32 of empty string should be 0x00000000
    EXPECT_EQ(ignis::CRC32::compute("", 0), 0x00000000);

    // CRC32 of "123456789" should be 0xCBF43926 (standard test vector)
    const char* testStr = "123456789";
    uint32_t crc = ignis::CRC32::compute(testStr, 9);
    EXPECT_EQ(crc, 0xCBF43926) << "CRC32 of '123456789' should be 0xCBF43926";
}

TEST_F(WALTest, CRC32Incremental) {
    const char* data = "Hello, World!";
    size_t len = std::strlen(data);

    // Full computation
    uint32_t full = ignis::CRC32::compute(data, len);

    // Incremental computation (byte-by-byte)
    ignis::CRC32 crc;
    for (size_t i = 0; i < len; ++i) {
        crc.update(static_cast<uint8_t>(data[i]));
    }

    EXPECT_EQ(crc.finalize(), full);
}

// ══════════════════════════════════════════════
// Test 9 — Replay Preserves Record Order Across Reopen
// ══════════════════════════════════════════════

TEST_F(WALTest, MultipleWriteSessionsReplayAll) {
    // Session 1: Write records 0-9
    {
        ignis::WAL wal(walPath_);
        for (int i = 0; i < 10; ++i) {
            wal.appendPut(i, "session1_" + std::to_string(i), "v1");
        }
    }

    // Session 2: Reopen and append records 10-19
    {
        ignis::WAL wal(walPath_);
        for (int i = 10; i < 20; ++i) {
            wal.appendPut(i, "session2_" + std::to_string(i), "v2");
        }
    }

    // Replay all — should see 20 records in order
    {
        ignis::WAL wal(walPath_);
        std::vector<ignis::LogRecord> records;

        size_t count = wal.replay([&](const ignis::LogRecord& rec) {
            records.push_back(rec);
        });

        ASSERT_EQ(count, 20);
        for (int i = 0; i < 10; ++i) {
            EXPECT_EQ(records[i].key, "session1_" + std::to_string(i));
        }
        for (int i = 10; i < 20; ++i) {
            EXPECT_EQ(records[i].key, "session2_" + std::to_string(i));
        }
    }
}

TEST_F(WALTest, SynchronousWriteReportsSyncErrorAndPoisonsWAL) {
    ignis::WAL wal(walPath_, 0, [](int) { throw std::runtime_error("test sync failure"); });
    EXPECT_THROW(wal.appendPut(1, "one", "value"), std::runtime_error);
    EXPECT_THROW(wal.flush(), std::runtime_error);
    EXPECT_THROW(wal.appendPut(2, "two", "value"), std::runtime_error);
    EXPECT_THROW(wal.truncate(), std::runtime_error);
}

TEST_F(WALTest, FlushAndTruncateWaitForDequeuedBatch) {
    using namespace std::chrono_literals;
    for (bool truncate : {false, true}) {
        std::promise<void> started;
        auto syncing = started.get_future();
        std::promise<void> resume;
        auto gate = resume.get_future();
        bool first = true;
        ignis::WAL wal(walPath_ + std::to_string(truncate), 0, [&](int fd) {
            if (first) {
                first = false;
                started.set_value();
                gate.wait();
            }
            if (::fsync(fd) != 0) throw std::runtime_error("test fsync failed");
        });
        wal.appendAsync({1, ignis::LogRecordType::PUT, "key", "value"}, false);
        syncing.wait();
        std::promise<void> waiting;
        auto waitingFuture = waiting.get_future();
        auto maintenance = std::async(std::launch::async, [&] {
            waiting.set_value();
            if (truncate) wal.truncate();
            else wal.flush();
        });
        waitingFuture.wait();
        EXPECT_EQ(maintenance.wait_for(25ms), std::future_status::timeout);
        resume.set_value();
        maintenance.get();
        EXPECT_EQ(wal.totalRecordsWritten(), 1U);
        EXPECT_EQ(wal.fileSize() == 0, truncate);
    }
}
