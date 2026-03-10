#include "wal.h"

#include <spdlog/spdlog.h>

#include <cerrno>
#include <cstring>
#include <stdexcept>

// POSIX I/O
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ignis {

// ══════════════════════════════════════════════
// CRC32 Implementation (CRC-32/ISO-HDLC)
// ══════════════════════════════════════════════

uint32_t CRC32::table_[256] = {};
bool CRC32::table_initialized_ = false;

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
    table_initialized_ = true;
}

CRC32::CRC32() : crc_(0xFFFFFFFF) {
    if (!table_initialized_) {
        initTable();
    }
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

}  // anonymous namespace

// ══════════════════════════════════════════════
// WAL Implementation
// ══════════════════════════════════════════════

WAL::WAL(const std::string& path) : path_(path), fd_(-1) {
    // Open with O_CREAT | O_WRONLY | O_APPEND for writes.
    // We also need O_RDWR for replay reads.
    fd_ = ::open(path.c_str(), O_CREAT | O_RDWR | O_APPEND, 0644);
    if (fd_ < 0) {
        throw std::runtime_error("WAL: failed to open file '" + path + "': " + std::strerror(errno));
    }
    spdlog::info("WAL: opened '{}' (fd={})", path, fd_);
}

WAL::~WAL() {
    if (fd_ >= 0) {
        ::close(fd_);
        spdlog::info("WAL: closed '{}'", path_);
    }
}

void WAL::appendPut(uint64_t lsn, std::string_view key, std::string_view value) {
    appendRecord(lsn, LogRecordType::PUT, key, value);
}

void WAL::appendDelete(uint64_t lsn, std::string_view key) {
    appendRecord(lsn, LogRecordType::DELETE, key, "");
}

void WAL::flush() {
    if (::fsync(fd_) != 0) {
        throw std::runtime_error("WAL: fsync failed: " + std::string(std::strerror(errno)));
    }
}

void WAL::truncate() {
    if (::ftruncate(fd_, 0) != 0) {
        throw std::runtime_error("WAL: truncate failed: " + std::string(std::strerror(errno)));
    }
    // Reset the file offset to 0
    if (::lseek(fd_, 0, SEEK_SET) != 0) {
        throw std::runtime_error("WAL: lseek after truncate failed: " + std::string(std::strerror(errno)));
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
// Write Path
// ──────────────────────────────────────────────

void WAL::appendRecord(uint64_t lsn, LogRecordType type, std::string_view key,
                        std::string_view value) {
    auto buf = serializeRecord(lsn, type, key, value);

    // Single write call — atomic up to PIPE_BUF on Linux (4096 bytes).
    // For records larger than PIPE_BUF, O_APPEND still guarantees
    // that the write starts at EOF, but the write itself may not be
    // atomic. This is acceptable because we have CRC protection.
    ssize_t written = ::write(fd_, buf.data(), buf.size());
    if (written < 0 || static_cast<size_t>(written) != buf.size()) {
        throw std::runtime_error("WAL: write failed: " + std::string(std::strerror(errno)));
    }

    // Immediate fsync (durability before acknowledgement)
    flush();

    spdlog::debug("WAL: appended LSN={} type={} key='{}' ({} bytes)", lsn,
                  static_cast<int>(type), key, buf.size());
}

std::vector<uint8_t> WAL::serializeRecord(uint64_t lsn, LogRecordType type,
                                           std::string_view key, std::string_view value) {
    std::vector<uint8_t> buf;
    // Reserve estimated size: header(21) + key + value + crc(4)
    buf.reserve(kWALHeaderSize + key.size() + value.size() + kWALCRCSize);

    // Magic
    writeU32(buf, kWALMagic);

    // LSN
    writeU64(buf, lsn);

    // Type
    writeU8(buf, static_cast<uint8_t>(type));

    // Key size + value size
    writeU32(buf, static_cast<uint32_t>(key.size()));
    writeU32(buf, static_cast<uint32_t>(value.size()));

    // Key bytes + value bytes
    writeBytes(buf, key);
    writeBytes(buf, value);

    // CRC32 over everything written so far
    uint32_t crc = CRC32::compute(buf.data(), buf.size());
    writeU32(buf, crc);

    return buf;
}

// ──────────────────────────────────────────────
// Recovery Path
// ──────────────────────────────────────────────

size_t WAL::replay(const std::function<void(const LogRecord&)>& callback) {
    // Read entire file into memory for replay.
    // (For a real production system, you'd stream-read, but this is
    //  correct and safe for the dataset sizes we target.)
    size_t fsize = fileSize();
    if (fsize == 0) {
        spdlog::info("WAL: replay — file is empty, nothing to replay");
        return 0;
    }

    std::vector<uint8_t> data(fsize);

    // Read from the beginning
    ssize_t bytesRead = ::pread(fd_, data.data(), fsize, 0);
    if (bytesRead < 0) {
        throw std::runtime_error("WAL: pread failed: " + std::string(std::strerror(errno)));
    }
    data.resize(static_cast<size_t>(bytesRead));

    size_t offset = 0;
    size_t count = 0;

    while (offset < data.size()) {
        LogRecord record{};
        if (!deserializeRecord(data, offset, record)) {
            // Corrupted or incomplete record — stop here.
            // This handles crash truncation: we simply ignore the
            // partial tail and preserve all valid records before it.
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

    // Check: enough bytes for the fixed header?
    if (offset + kWALHeaderSize > data.size()) {
        return false;  // Incomplete header
    }

    // Read magic
    uint32_t magic = readU32(data, offset);
    if (magic != kWALMagic) {
        spdlog::warn("WAL: bad magic 0x{:08X} at offset {}", magic, offset);
        return false;
    }
    offset += 4;

    // Read LSN
    record.lsn = readU64(data, offset);
    offset += 8;

    // Read type
    uint8_t rawType = data[offset];
    if (rawType != static_cast<uint8_t>(LogRecordType::PUT) &&
        rawType != static_cast<uint8_t>(LogRecordType::DELETE)) {
        spdlog::warn("WAL: invalid record type {} at offset {}", rawType, startOffset);
        return false;
    }
    record.type = static_cast<LogRecordType>(rawType);
    offset += 1;

    // Read key size and value size
    uint32_t keySize = readU32(data, offset);
    offset += 4;
    uint32_t valSize = readU32(data, offset);
    offset += 4;

    // Sanity check sizes (prevent absurd allocations from corrupt data)
    static constexpr uint32_t kMaxKeySize = 64 * 1024;       // 64 KB
    static constexpr uint32_t kMaxValSize = 64 * 1024 * 1024; // 64 MB
    if (keySize > kMaxKeySize || valSize > kMaxValSize) {
        spdlog::warn("WAL: suspicious sizes key={} val={} at offset {}", keySize, valSize,
                     startOffset);
        return false;
    }

    // Check: enough bytes for key + value + CRC?
    size_t recordDataSize = static_cast<size_t>(keySize) + static_cast<size_t>(valSize);
    if (offset + recordDataSize + kWALCRCSize > data.size()) {
        offset = startOffset;  // Reset — incomplete record
        return false;
    }

    // Read key
    record.key.assign(reinterpret_cast<const char*>(data.data() + offset), keySize);
    offset += keySize;

    // Read value
    if (valSize > 0) {
        record.value.assign(reinterpret_cast<const char*>(data.data() + offset), valSize);
    } else {
        record.value.clear();
    }
    offset += valSize;

    // Read stored CRC
    uint32_t storedCRC = readU32(data, offset);

    // Compute CRC over everything from startOffset to just before the CRC field
    size_t crcDataLen = offset - startOffset;
    uint32_t computedCRC = CRC32::compute(data.data() + startOffset, crcDataLen);

    if (storedCRC != computedCRC) {
        spdlog::warn("WAL: CRC mismatch at offset {} (stored=0x{:08X}, computed=0x{:08X})",
                     startOffset, storedCRC, computedCRC);
        offset = startOffset;  // Reset — corrupted record
        return false;
    }

    offset += kWALCRCSize;  // Advance past CRC
    return true;
}

}  // namespace ignis
