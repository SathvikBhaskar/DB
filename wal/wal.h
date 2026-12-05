#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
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
static constexpr uint32_t kMaxKeySize = 64U * 1024;
static constexpr uint32_t kMaxValueSize = 64U * 1024 * 1024;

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
    static void initTable();
};

// ──────────────────────────────────────────────
// Group Commit: Pending Operation
// ──────────────────────────────────────────────
struct PendingOp {
    LogRecord record;
    std::promise<void> done;  // signaled after batch fsync
};

// ──────────────────────────────────────────────
// WAL — Append-Only Write-Ahead Log
//
// Group commit model:
//   Producers enqueue → Worker thread batches writes → single fsync → notify all
//   Batching amortizes fsync for callers of the WAL.
// ──────────────────────────────────────────────

// Group commit tuning defaults
static constexpr size_t WAL_MAX_BATCH = 256;
static constexpr int WAL_DEFAULT_BATCH_WINDOW_MS = 1;

class WAL {
public:
    // Opens or creates the WAL file at `path`.
    // batchWindowMs: accumulation window for group commit (higher = more batching, higher latency)
    using SyncFile = std::function<void(int)>;  // Optional I/O hook for deterministic tests.
    explicit WAL(const std::string& path, int batchWindowMs = WAL_DEFAULT_BATCH_WINDOW_MS,
                 SyncFile syncFile = {});
    ~WAL();

    // Non-copyable, non-movable (owns file descriptor + thread)
    WAL(const WAL&) = delete;
    WAL& operator=(const WAL&) = delete;
    WAL(WAL&&) = delete;
    WAL& operator=(WAL&&) = delete;

    // ── Write Operations ──

    // Group-commit append: enqueues the record for batched write + fsync.
    // If sync=true (default), blocks until the batch containing this record is fsynced.
    // If sync=false, returns immediately (async mode — risk: last few ms of data lost on crash).
    void appendAsync(const LogRecord& rec, bool sync = true);

    // Convenience wrappers (sync mode, backward-compatible)
    void appendPut(uint64_t lsn, std::string_view key, std::string_view value);
    void appendDelete(uint64_t lsn, std::string_view key);

    // Wait for queued and in-flight writes and report any background I/O error.
    void flush();

    // ── Recovery ──

    // Diagnostic, read-only replay of the valid prefix. Do not use on engine startup.
    size_t replay(const std::function<void(const LogRecord&)>& callback);

    // Startup replay: reject corrupt records, repair and sync a torn final record.
    size_t recover(const std::function<void(const LogRecord&)>& callback);

    // ── Accessors ──

    [[nodiscard]] const std::string& path() const { return path_; }
    [[nodiscard]] size_t fileSize() const;

    // Truncate the WAL file (used after memtable flush).
    void truncate();

    // ── Stats (for testing/benchmarking) ──

    [[nodiscard]] uint64_t totalFsyncs() const { return totalFsyncs_.load(std::memory_order_relaxed); }
    [[nodiscard]] uint64_t totalBatches() const { return totalBatches_.load(std::memory_order_relaxed); }
    [[nodiscard]] uint64_t totalRecordsWritten() const { return totalRecordsWritten_.load(std::memory_order_relaxed); }

private:
    // Worker thread loop — collects batches, writes, fsyncs, notifies
    void workerLoop();

    // Write a single serialized record to fd_ (no fsync)
    void writeRecord(const LogRecord& rec);
    void waitForIdle(std::unique_lock<std::mutex>& lock);

    // Serialize a record into a byte buffer (including magic, CRC).
    static std::vector<uint8_t> serializeRecord(uint64_t lsn, LogRecordType type,
                                                 std::string_view key, std::string_view value);

    enum class Decode { Complete, Torn, Corrupt };
    static Decode deserializeRecord(const std::vector<uint8_t>& data, size_t& offset,
                                    LogRecord& record);
    size_t replayImpl(const std::function<void(const LogRecord&)>& callback, bool strict);

    std::string path_;
    int fd_;  // File descriptor (POSIX)
    int batchWindowMs_;
    SyncFile syncFile_;  // Accumulation window for group commit

    // ── Group commit machinery ──
    std::mutex mtx_;
    std::condition_variable cv_;
    std::condition_variable drained_;
    std::deque<std::shared_ptr<PendingOp>> queue_;
    bool stop_ = false;
    bool writing_ = false;
    std::exception_ptr failure_;
    std::thread worker_;

    // ── Stats ──
    std::atomic<uint64_t> totalFsyncs_{0};
    std::atomic<uint64_t> totalBatches_{0};
    std::atomic<uint64_t> totalRecordsWritten_{0};
};

}  // namespace ignis
