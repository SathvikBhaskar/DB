#include "sstable_builder.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <limits>
#include <stdexcept>

#include "storage/bloom.h"
#include "storage/sstable.h"

// POSIX
#include <fcntl.h>
#include <unistd.h>

namespace ignis {

// ══════════════════════════════════════════════
// Helpers
// ══════════════════════════════════════════════

namespace {

template <typename T>
void writeLE(uint8_t* buf, T val) {
    std::memcpy(buf, &val, sizeof(T));
}

void writeToFd(int fd, const void* data, size_t len) {
    const uint8_t* ptr = static_cast<const uint8_t*>(data);
    size_t written = 0;
    while (written < len) {
        ssize_t n = ::write(fd, ptr + written, len - written);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) throw std::runtime_error("SSTableBuilder: write failed");
        written += static_cast<size_t>(n);
    }
}

}  // namespace

// ══════════════════════════════════════════════
// SSTableBuilder
// ══════════════════════════════════════════════

SSTableBuilder::SSTableBuilder(const std::string& path, uint64_t expectedEntries,
                               uint64_t inheritedMaxLSN)
    : path_(path), bloom_(expectedEntries > 0 ? expectedEntries : 1), maxLSN_(inheritedMaxLSN) {
    if (maxLSN_ == std::numeric_limits<uint64_t>::max()) {
        throw std::invalid_argument("SSTableBuilder: invalid inherited sequence");
    }
    fd_ = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd_ < 0) throw std::runtime_error("SSTableBuilder: cannot create file: " + path);

    // Write placeholder header (v3: 48 bytes)
    uint8_t zeros[kSSTableHeaderSize] = {};
    try {
        writeToFd(fd_, zeros, kSSTableHeaderSize);
    } catch (...) {
        ::close(fd_);
        throw;
    }
    currentOffset_ = kSSTableHeaderSize;
}

SSTableBuilder::~SSTableBuilder() {
    if (fd_ >= 0) ::close(fd_);
}

// ──────────────────────────────────────────────
// Add Entry
// ──────────────────────────────────────────────

void SSTableBuilder::add(std::string_view key, std::string_view value,
                          uint64_t lsn, bool tombstone) {
    if (finished_) throw std::logic_error("SSTableBuilder: table is already finished");
    if (lsn == std::numeric_limits<uint64_t>::max()) {
        throw std::invalid_argument("SSTableBuilder: invalid entry sequence");
    }
    if (!index_.empty() && index_.back().key >= key) {
        throw std::invalid_argument("SSTableBuilder: keys must be unique and ascending");
    }

    // Record offset for index
    index_.push_back({std::string(key), currentOffset_});

    // Add to bloom
    bloom_.add(key);

    // Serialize data entry
    uint32_t keySize = static_cast<uint32_t>(key.size());
    uint32_t valSize = static_cast<uint32_t>(value.size());

    size_t entrySize = 4 + 4 + 8 + 1 + key.size() + value.size();
    std::vector<uint8_t> buf(entrySize);
    uint8_t* p = buf.data();

    writeLE(p, keySize);                                      p += 4;
    writeLE(p, valSize);                                      p += 4;
    writeLE(p, lsn);                                          p += 8;
    *p = tombstone ? 1 : 0;                                   p += 1;
    std::memcpy(p, key.data(), key.size());                   p += key.size();
    std::memcpy(p, value.data(), value.size());

    writeToFd(fd_, buf.data(), buf.size());
    currentOffset_ += entrySize;
    ++entryCount_;
    maxLSN_ = std::max(maxLSN_, lsn);
}

// ──────────────────────────────────────────────
// Finish: write index → bloom → seek back → write header → fsync
// ──────────────────────────────────────────────

void SSTableBuilder::finish() {
    if (finished_) return;
    finished_ = true;

    // ── Write Index Block ──
    uint64_t indexOffset = currentOffset_;

    for (const auto& idx : index_) {
        uint32_t keySize = static_cast<uint32_t>(idx.key.size());
        size_t entrySize = 4 + idx.key.size() + 8;
        std::vector<uint8_t> buf(entrySize);
        uint8_t* p = buf.data();

        writeLE(p, keySize);                                   p += 4;
        std::memcpy(p, idx.key.data(), idx.key.size());        p += idx.key.size();
        writeLE(p, idx.offset);

        writeToFd(fd_, buf.data(), buf.size());
    }

    // ── Write Bloom Block ──
    uint64_t bloomOffset = indexOffset;
    for (const auto& idx : index_) {
        bloomOffset += 4 + idx.key.size() + 8;
    }

    {
        // Write numBits (8B) then bit array
        uint64_t numBits = bloom_.numBits();
        uint8_t numBitsBuf[8];
        writeLE(numBitsBuf, numBits);
        writeToFd(fd_, numBitsBuf, 8);

        const auto& bits = bloom_.bits();
        writeToFd(fd_, bits.data(), bits.size());
    }

    // ── Seek back and overwrite header (v3: 48 bytes) ──
    if (::lseek(fd_, 0, SEEK_SET) < 0) {
        throw std::runtime_error("SSTableBuilder: lseek failed");
    }

    uint8_t header[kSSTableHeaderSize] = {};
    uint8_t* h = header;

    writeLE(h, kSSTableMagic);              h += 8;
    writeLE(h, kSSTableVersion);            h += 4;
    writeLE(h, entryCount_);               h += 8;
    writeLE(h, indexOffset);               h += 8;
    writeLE(h, bloomOffset);               h += 8;
    writeLE<uint32_t>(h, 0);               h += 4;
    writeLE(h, maxLSN_);

    writeToFd(fd_, header, kSSTableHeaderSize);

    // ── fsync ──
    int syncResult;
    do { syncResult = ::fsync(fd_); } while (syncResult < 0 && errno == EINTR);
    if (syncResult < 0) {
        throw std::runtime_error("SSTableBuilder: fsync failed: " +
                                 std::string(std::strerror(errno)));
    }

    spdlog::debug("SSTableBuilder: finished '{}' — {} entries, indexOffset={}, bloomOffset={}",
                  path_, entryCount_, indexOffset, bloomOffset);
}

}  // namespace ignis
