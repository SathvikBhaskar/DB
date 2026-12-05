#include "wal.h"

#include <spdlog/spdlog.h>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <stdexcept>
#include <utility>

// POSIX I/O
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ignis {

// ══════════════════════════════════════════════
// CRC32 Implementation (CRC-32/ISO-HDLC)
// ══════════════════════════════════════════════

uint32_t CRC32::table_[256] = {};

void CRC32::initTable() {
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t crc = i;
        for (int j = 0; j < 8; ++j) {
            if (crc & 1) {
                crc = (crc >> 1) ^ 0xEDB88320;
            } else {
                crc >>= 1;
            }
        }
        table_[i] = crc;
    }
}

CRC32::CRC32() : crc_(0xFFFFFFFF) {
    static std::once_flag initialized;
    std::call_once(initialized, &CRC32::initTable);
}

void CRC32::update(const void* data, size_t len) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < len; ++i) {
        crc_ = table_[(crc_ ^ bytes[i]) & 0xFF] ^ (crc_ >> 8);
    }
}

void CRC32::update(uint8_t byte) {
    crc_ = table_[(crc_ ^ byte) & 0xFF] ^ (crc_ >> 8);
}

uint32_t CRC32::finalize() const {
    return crc_ ^ 0xFFFFFFFF;
}

void CRC32::reset() {
    crc_ = 0xFFFFFFFF;
}

uint32_t CRC32::compute(const void* data, size_t len) {
    CRC32 crc;
    crc.update(data, len);
    return crc.finalize();
}

// ══════════════════════════════════════════════
// Serialization Helpers (Little Endian)
// ══════════════════════════════════════════════

namespace {

void writeU32(std::vector<uint8_t>& buf, uint32_t val) {
    buf.push_back(static_cast<uint8_t>(val & 0xFF));
    buf.push_back(static_cast<uint8_t>((val >> 8) & 0xFF));
    buf.push_back(static_cast<uint8_t>((val >> 16) & 0xFF));
    buf.push_back(static_cast<uint8_t>((val >> 24) & 0xFF));
}

void writeU64(std::vector<uint8_t>& buf, uint64_t val) {
    for (int i = 0; i < 8; ++i) {
        buf.push_back(static_cast<uint8_t>((val >> (i * 8)) & 0xFF));
    }
}

void writeU8(std::vector<uint8_t>& buf, uint8_t val) {
    buf.push_back(val);
}

void writeBytes(std::vector<uint8_t>& buf, std::string_view data) {
    buf.insert(buf.end(), data.begin(), data.end());
}

uint32_t readU32(const std::vector<uint8_t>& buf, size_t offset) {
    return static_cast<uint32_t>(buf[offset]) |
           (static_cast<uint32_t>(buf[offset + 1]) << 8) |
           (static_cast<uint32_t>(buf[offset + 2]) << 16) |
           (static_cast<uint32_t>(buf[offset + 3]) << 24);
}

uint64_t readU64(const std::vector<uint8_t>& buf, size_t offset) {
    uint64_t val = 0;
    for (int i = 0; i < 8; ++i) {
        val |= static_cast<uint64_t>(buf[offset + i]) << (i * 8);
    }
    return val;
}

void syncFd(int fd) {
    int result;
    do { result = ::fsync(fd); } while (result < 0 && errno == EINTR);
    if (result < 0) {
        throw std::runtime_error("WAL: fsync failed: " + std::string(std::strerror(errno)));
    }
}

}  // anonymous namespace

// ══════════════════════════════════════════════
// WAL Implementation
// ══════════════════════════════════════════════

WAL::WAL(const std::string& path, int batchWindowMs, SyncFile syncFile)
    : path_(path), fd_(-1), batchWindowMs_(batchWindowMs),
      syncFile_(syncFile ? std::move(syncFile) : SyncFile(syncFd)) {
    fd_ = ::open(path.c_str(), O_CREAT | O_RDWR | O_APPEND, 0644);
    if (fd_ < 0) {
        throw std::runtime_error("WAL: failed to open file '" + path + "': " + std::strerror(errno));
    }
    spdlog::info("WAL: opened '{}' (fd={}, batchWindow={}ms)", path, fd_, batchWindowMs_);

    // Start the group commit worker thread
    try {
        worker_ = std::thread(&WAL::workerLoop, this);
    } catch (...) {
        ::close(fd_);
        throw;
    }
    spdlog::info("WAL: group commit worker started");
}

WAL::~WAL() {
    // Signal worker to stop and wait for it to drain
    {
        std::lock_guard<std::mutex> lock(mtx_);
        stop_ = true;
    }
    cv_.notify_all();

    if (worker_.joinable()) {
        worker_.join();
    }

    if (fd_ >= 0) {
        ::close(fd_);
        spdlog::info("WAL: closed '{}' (fsyncs={}, batches={}, records={})",
                     path_, totalFsyncs_.load(), totalBatches_.load(), totalRecordsWritten_.load());
    }
}

// ══════════════════════════════════════════════
// Group Commit: appendAsync
// ══════════════════════════════════════════════

void WAL::appendAsync(const LogRecord& rec, bool sync) {
    auto op = std::make_shared<PendingOp>();
    op->record = rec;

    std::future<void> fut;
    if (sync) {
        fut = op->done.get_future();
    }

    {
        std::lock_guard<std::mutex> lock(mtx_);
        if (failure_) std::rethrow_exception(failure_);
        queue_.push_back(op);
    }
    cv_.notify_one();

    if (sync) {
        fut.get();  // Wait for fsync and propagate the worker's I/O error.
    }
}

// Convenience wrappers (backward-compatible, sync mode)
void WAL::appendPut(uint64_t lsn, std::string_view key, std::string_view value) {
    LogRecord rec;
    rec.lsn = lsn;
    rec.type = LogRecordType::PUT;
    rec.key = std::string(key);
    rec.value = std::string(value);
    appendAsync(rec, true);
}

void WAL::appendDelete(uint64_t lsn, std::string_view key) {
    LogRecord rec;
    rec.lsn = lsn;
    rec.type = LogRecordType::DELETE;
    rec.key = std::string(key);
    rec.value.clear();
    appendAsync(rec, true);
}

// ══════════════════════════════════════════════
// Group Commit: Worker Thread Loop
//
// Collects a batch of pending ops, writes all records,
// does a single fsync, then notifies all producers.
// ══════════════════════════════════════════════

void WAL::workerLoop() {
    while (true) {
        std::vector<std::shared_ptr<PendingOp>> batch;

        // ── Phase 1: Collect batch with accumulation window ──
        {
            std::unique_lock<std::mutex> lock(mtx_);

            // Wait until there's at least one item
            cv_.wait(lock, [this] {
                return !queue_.empty() || stop_;
            });

            if (stop_ && queue_.empty()) {
                break;
            }

            writing_ = true;
            // Drain whatever is currently in the queue
            while (!queue_.empty() && batch.size() < WAL_MAX_BATCH) {
                batch.push_back(std::move(queue_.front()));
                queue_.pop_front();
            }

            // ── Accumulation window ──
            // If batch is small, wait briefly for more items to arrive.
            // This is the key to high throughput: concurrent producers
            // will enqueue during this window, amortizing the fsync cost.
            if (batch.size() < WAL_MAX_BATCH) {
                auto deadline = std::chrono::steady_clock::now() +
                                std::chrono::milliseconds(batchWindowMs_);

                while (batch.size() < WAL_MAX_BATCH) {
                    auto status = cv_.wait_until(lock, deadline, [this] {
                        return !queue_.empty() || stop_;
                    });

                    // Drain new arrivals
                    while (!queue_.empty() && batch.size() < WAL_MAX_BATCH) {
                        batch.push_back(std::move(queue_.front()));
                        queue_.pop_front();
                    }

                    if (!status) break;  // Timeout — flush what we have
                    if (stop_) break;
                }
            }
        }

        try {
            for (const auto& op : batch) writeRecord(op->record);
            syncFile_(fd_);
        } catch (...) {
            const auto error = std::current_exception();
            std::deque<std::shared_ptr<PendingOp>> abandoned;
            {
                std::lock_guard<std::mutex> lock(mtx_);
                failure_ = error;
                writing_ = false;
                abandoned.swap(queue_);
            }
            for (const auto& op : batch) op->done.set_exception(error);
            for (const auto& op : abandoned) op->done.set_exception(error);
            drained_.notify_all();
            spdlog::error("WAL: background write or sync failed; reopen required");
            return;
        }

        totalFsyncs_.fetch_add(1, std::memory_order_relaxed);
        totalBatches_.fetch_add(1, std::memory_order_relaxed);
        totalRecordsWritten_.fetch_add(batch.size(), std::memory_order_relaxed);

        for (const auto& op : batch) op->done.set_value();
        {
            std::lock_guard<std::mutex> lock(mtx_);
            writing_ = false;
        }
        drained_.notify_all();
    }

    spdlog::info("WAL: worker thread exiting");
}

// ══════════════════════════════════════════════
// Write a single record to fd_ (NO fsync)
// ══════════════════════════════════════════════

void WAL::writeRecord(const LogRecord& rec) {
    auto buf = serializeRecord(rec.lsn, rec.type, rec.key, rec.value);

    size_t written = 0;
    while (written < buf.size()) {
        const ssize_t count = ::write(fd_, buf.data() + written, buf.size() - written);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) {
            throw std::runtime_error("WAL: write failed: " + std::string(std::strerror(errno)));
        }
        written += static_cast<size_t>(count);
    }

    spdlog::debug("WAL: wrote LSN={} type={} key='{}' ({} bytes)", rec.lsn,
                  static_cast<int>(rec.type), rec.key, buf.size());
}

void WAL::waitForIdle(std::unique_lock<std::mutex>& lock) {
    drained_.wait(lock, [this] { return failure_ || (queue_.empty() && !writing_); });
    if (failure_) std::rethrow_exception(failure_);
}

void WAL::flush() {
    std::unique_lock<std::mutex> lock(mtx_);
    waitForIdle(lock);
}

void WAL::truncate() {
    std::unique_lock<std::mutex> lock(mtx_);
    waitForIdle(lock);
    try {
        if (::ftruncate(fd_, 0) != 0) {
            throw std::runtime_error("WAL: truncate failed: " + std::string(std::strerror(errno)));
        }
        syncFile_(fd_);
    } catch (...) {
        failure_ = std::current_exception();
        drained_.notify_all();
        throw;
    }
    spdlog::info("WAL: truncated '{}'", path_);
}

size_t WAL::fileSize() const {
    struct stat st {};
    if (::fstat(fd_, &st) != 0) {
        throw std::runtime_error("WAL: fstat failed: " + std::string(std::strerror(errno)));
    }
    return static_cast<size_t>(st.st_size);
}

// ──────────────────────────────────────────────
// Serialization
// ──────────────────────────────────────────────

std::vector<uint8_t> WAL::serializeRecord(uint64_t lsn, LogRecordType type,
                                           std::string_view key, std::string_view value) {
    std::vector<uint8_t> buf;
    buf.reserve(kWALHeaderSize + key.size() + value.size() + kWALCRCSize);

    writeU32(buf, kWALMagic);
    writeU64(buf, lsn);
    writeU8(buf, static_cast<uint8_t>(type));
    writeU32(buf, static_cast<uint32_t>(key.size()));
    writeU32(buf, static_cast<uint32_t>(value.size()));
    writeBytes(buf, key);
    writeBytes(buf, value);

    uint32_t crc = CRC32::compute(buf.data(), buf.size());
    writeU32(buf, crc);

    return buf;
}

// ──────────────────────────────────────────────
// Recovery Path
// ──────────────────────────────────────────────

size_t WAL::replay(const std::function<void(const LogRecord&)>& callback) {
    std::unique_lock<std::mutex> lock(mtx_);
    waitForIdle(lock);
    size_t fsize = fileSize();
    if (fsize == 0) {
        spdlog::info("WAL: replay — file is empty, nothing to replay");
        return 0;
    }

    std::vector<uint8_t> data(fsize);

    ssize_t bytesRead = ::pread(fd_, data.data(), fsize, 0);
    if (bytesRead < 0) {
        throw std::runtime_error("WAL: pread failed: " + std::string(std::strerror(errno)));
    }
    data.resize(static_cast<size_t>(bytesRead));
    lock.unlock();

    size_t offset = 0;
    size_t count = 0;

    while (offset < data.size()) {
        LogRecord record{};
        if (!deserializeRecord(data, offset, record)) {
            spdlog::warn("WAL: replay — stopping at offset {} (corrupted/incomplete record), "
                         "{} valid records recovered",
                         offset, count);
            break;
        }
        callback(record);
        ++count;
    }

    spdlog::info("WAL: replay — recovered {} records from '{}'", count, path_);
    return count;
}

bool WAL::deserializeRecord(const std::vector<uint8_t>& data, size_t& offset, LogRecord& record) {
    const size_t startOffset = offset;

    if (offset + kWALHeaderSize > data.size()) {
        return false;
    }

    uint32_t magic = readU32(data, offset);
    if (magic != kWALMagic) {
        spdlog::warn("WAL: bad magic 0x{:08X} at offset {}", magic, offset);
        return false;
    }
    offset += 4;

    record.lsn = readU64(data, offset);
    offset += 8;

    uint8_t rawType = data[offset];
    if (rawType != static_cast<uint8_t>(LogRecordType::PUT) &&
        rawType != static_cast<uint8_t>(LogRecordType::DELETE)) {
        spdlog::warn("WAL: invalid record type {} at offset {}", rawType, startOffset);
        return false;
    }
    record.type = static_cast<LogRecordType>(rawType);
    offset += 1;

    uint32_t keySize = readU32(data, offset);
    offset += 4;
    uint32_t valSize = readU32(data, offset);
    offset += 4;

    static constexpr uint32_t kMaxKeySize = 64 * 1024;
    static constexpr uint32_t kMaxValSize = 64 * 1024 * 1024;
    if (keySize > kMaxKeySize || valSize > kMaxValSize) {
        spdlog::warn("WAL: suspicious sizes key={} val={} at offset {}", keySize, valSize,
                     startOffset);
        return false;
    }

    size_t recordDataSize = static_cast<size_t>(keySize) + static_cast<size_t>(valSize);
    if (offset + recordDataSize + kWALCRCSize > data.size()) {
        offset = startOffset;
        return false;
    }

    record.key.assign(reinterpret_cast<const char*>(data.data() + offset), keySize);
    offset += keySize;

    if (valSize > 0) {
        record.value.assign(reinterpret_cast<const char*>(data.data() + offset), valSize);
    } else {
        record.value.clear();
    }
    offset += valSize;

    uint32_t storedCRC = readU32(data, offset);

    size_t crcDataLen = offset - startOffset;
    uint32_t computedCRC = CRC32::compute(data.data() + startOffset, crcDataLen);

    if (storedCRC != computedCRC) {
        spdlog::warn("WAL: CRC mismatch at offset {} (stored=0x{:08X}, computed=0x{:08X})",
                     startOffset, storedCRC, computedCRC);
        offset = startOffset;
        return false;
    }

    offset += kWALCRCSize;
    return true;
}

}  // namespace ignis
