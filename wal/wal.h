#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace ignis {

// ──────────────────────────────────────────────
// WAL Record Format (Binary, Little Endian)
// ──────────────────────────────────────────────
// | Magic    (4B) | 0xDEADBEEF
// | LSN      (8B) | Monotonically increasing
// | Type     (1B) | 1=PUT, 2=DELETE
// | KeySize  (4B) |
// | ValSize  (4B) |
// | Key      (var)|
// | Value    (var)|
// | CRC32    (4B) | Over all preceding bytes of this record
// ──────────────────────────────────────────────

static constexpr uint32_t kWALMagic = 0xDEADBEEF;

// Fixed-size header portion: Magic(4) + LSN(8) + Type(1) + KeySize(4) + ValSize(4) = 21 bytes
static constexpr size_t kWALHeaderSize = 21;

// CRC trailer size
static constexpr size_t kWALCRCSize = 4;

enum class LogRecordType : uint8_t {
    PUT = 1,
    DELETE = 2,
};

struct LogRecord {
    uint64_t lsn;
    LogRecordType type;
    std::string key;
    std::string value;  // Empty for DELETE records
};

// ──────────────────────────────────────────────
// CRC32 Utility (CRC-32/ISO-HDLC, same as zlib)
// ──────────────────────────────────────────────
class CRC32 {
public:
    CRC32();

    void update(const void* data, size_t len);
    void update(uint8_t byte);
    [[nodiscard]] uint32_t finalize() const;
    void reset();

    // Convenience: compute CRC over a single buffer
    static uint32_t compute(const void* data, size_t len);

private:
    uint32_t crc_;
    static uint32_t table_[256];
    static bool table_initialized_;
    static void initTable();
};

// ──────────────────────────────────────────────
// WAL — Append-Only Write-Ahead Log
// ──────────────────────────────────────────────
class WAL {
public:
    // Opens or creates the WAL file at `path`.
    explicit WAL(const std::string& path);
    ~WAL();

    // Non-copyable, non-movable (owns file descriptor)
    WAL(const WAL&) = delete;
    WAL& operator=(const WAL&) = delete;
    WAL(WAL&&) = delete;
    WAL& operator=(WAL&&) = delete;

    // ── Write Operations ──

    // Append a PUT record. Caller must provide a monotonically increasing LSN.
    void appendPut(uint64_t lsn, std::string_view key, std::string_view value);

    // Append a DELETE record (tombstone).
    void appendDelete(uint64_t lsn, std::string_view key);

    // Force fsync. Ensures all buffered data is written to durable storage.
    void flush();

    // ── Recovery ──

    // Replay all valid records from the WAL file.
    // Stops at first corrupted or incomplete record (crash truncation).
    // Returns the number of valid records replayed.
    size_t replay(const std::function<void(const LogRecord&)>& callback);

    // ── Accessors ──

    [[nodiscard]] const std::string& path() const { return path_; }
    [[nodiscard]] size_t fileSize() const;

    // Truncate the WAL file (used after snapshot installation).
    void truncate();

private:
    // Serialize and write a single record. Calls flush() internally (immediate fsync).
    void appendRecord(uint64_t lsn, LogRecordType type, std::string_view key, std::string_view value);

    // Serialize a record into a byte buffer (including magic, CRC).
    static std::vector<uint8_t> serializeRecord(uint64_t lsn, LogRecordType type,
                                                 std::string_view key, std::string_view value);

    // Attempt to read one record from buffer at `offset`.
    // Returns true if a valid record was read; updates offset.
    // Returns false on corruption or incomplete data (replay should stop).
    static bool deserializeRecord(const std::vector<uint8_t>& data, size_t& offset, LogRecord& record);

    std::string path_;
    int fd_;  // File descriptor (POSIX)
};

}  // namespace ignis
