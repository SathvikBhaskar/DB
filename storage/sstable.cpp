#include "sstable.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstring>
#include <fstream>
#include <stdexcept>

namespace ignis {

// ══════════════════════════════════════════════
// Helpers
// ══════════════════════════════════════════════

namespace {

template <typename T>
T readLE(const uint8_t* buf) {
    T val;
    std::memcpy(&val, buf, sizeof(T));
    return val;
}

}  // namespace

// ══════════════════════════════════════════════
// SSTableReader constructor
// ══════════════════════════════════════════════

SSTableReader::SSTableReader(const std::string& path) : path_(path) {
    std::ifstream file(path, std::ios::binary);
    if (!file.is_open()) {
        throw std::runtime_error("SSTableReader: cannot open file: " + path);
    }

    fileData_.assign(std::istreambuf_iterator<char>(file),
                     std::istreambuf_iterator<char>());

    if (fileData_.size() < kSSTableHeaderSize) {
        throw std::runtime_error("SSTableReader: file too small for header: " + path);
    }

    // Parse header (v2: 40 bytes)
    const uint8_t* h = fileData_.data();
    header_.magic       = readLE<uint64_t>(h);      h += 8;
    header_.version     = readLE<uint32_t>(h);      h += 4;
    header_.entryCount  = readLE<uint64_t>(h);      h += 8;
    header_.indexOffset = readLE<uint64_t>(h);      h += 8;
    header_.bloomOffset = readLE<uint64_t>(h);      h += 8;
    header_.reserved    = readLE<uint32_t>(h);

    if (header_.magic != kSSTableMagic) {
        throw std::runtime_error("SSTableReader: invalid magic in file: " + path);
    }
    if (header_.version != kSSTableVersion) {
        throw std::runtime_error("SSTableReader: unsupported version " +
                                 std::to_string(header_.version) + " in: " + path);
    }

    loadIndex();
    loadBloom();

    spdlog::debug("SSTableReader: opened '{}' — {} entries, maxLSN={}",
                  path, header_.entryCount, maxLSN_);
}

SSTableReader::SSTableReader(SSTableReader&& other) noexcept
    : path_(std::move(other.path_)),
      header_(other.header_),
      index_(std::move(other.index_)),
      bloom_(std::move(other.bloom_)),
      maxLSN_(other.maxLSN_),
      fileData_(std::move(other.fileData_)) {
    other.header_ = {};
    other.maxLSN_ = 0;
}

SSTableReader& SSTableReader::operator=(SSTableReader&& other) noexcept {
    if (this != &other) {
        path_     = std::move(other.path_);
        header_   = other.header_;
        index_    = std::move(other.index_);
        bloom_    = std::move(other.bloom_);
        maxLSN_   = other.maxLSN_;
        fileData_ = std::move(other.fileData_);
        other.header_ = {};
        other.maxLSN_ = 0;
    }
    return *this;
}

// ══════════════════════════════════════════════
// Load Index Block
// ══════════════════════════════════════════════

void SSTableReader::loadIndex() {
    index_.clear();
    index_.reserve(header_.entryCount);

    size_t pos = static_cast<size_t>(header_.indexOffset);

    for (uint64_t i = 0; i < header_.entryCount; ++i) {
        if (pos + 4 > fileData_.size()) break;
        uint32_t keySize = readLE<uint32_t>(fileData_.data() + pos); pos += 4;
        if (pos + keySize + 8 > fileData_.size()) break;
        std::string key(reinterpret_cast<const char*>(fileData_.data() + pos), keySize);
        pos += keySize;
        uint64_t offset = readLE<uint64_t>(fileData_.data() + pos); pos += 8;
        index_.push_back({std::move(key), offset});
    }

    // Track maxLSN
    maxLSN_ = 0;
    for (const auto& idx : index_) {
        SSTableEntry entry = readEntry(idx.offset);
        if (entry.lsn > maxLSN_) maxLSN_ = entry.lsn;
    }
}

// ══════════════════════════════════════════════
// Load Bloom Block
// ══════════════════════════════════════════════

void SSTableReader::loadBloom() {
    size_t pos = static_cast<size_t>(header_.bloomOffset);
    if (pos + 8 > fileData_.size()) {
        spdlog::warn("SSTableReader: bloom block missing or truncated in '{}'", path_);
        // Create an always-returning-true bloom (degenerate, never rejects)
        bloom_ = std::make_unique<BloomFilter>(std::vector<uint8_t>{}, uint64_t{0});
        return;
    }

    uint64_t numBits = readLE<uint64_t>(fileData_.data() + pos); pos += 8;
    size_t byteCount = (numBits + 7) / 8;

    if (pos + byteCount > fileData_.size()) {
        spdlog::warn("SSTableReader: bloom block truncated in '{}'", path_);
        bloom_ = std::make_unique<BloomFilter>(std::vector<uint8_t>{}, uint64_t{0});
        return;
    }

    std::vector<uint8_t> bits(fileData_.data() + pos,
                              fileData_.data() + pos + byteCount);
    bloom_ = std::make_unique<BloomFilter>(std::move(bits), numBits);
}

// ══════════════════════════════════════════════
// Read Entry at offset
// ══════════════════════════════════════════════

SSTableEntry SSTableReader::readEntry(uint64_t offset) const {
    size_t pos = static_cast<size_t>(offset);
    const uint8_t* data = fileData_.data();

    uint32_t keySize = readLE<uint32_t>(data + pos); pos += 4;
    uint32_t valSize = readLE<uint32_t>(data + pos); pos += 4;
    uint64_t lsn     = readLE<uint64_t>(data + pos); pos += 8;
    uint8_t  tomb    = data[pos];                     pos += 1;

    std::string key(reinterpret_cast<const char*>(data + pos), keySize);   pos += keySize;
    std::string value(reinterpret_cast<const char*>(data + pos), valSize);

    return {std::move(key), std::move(value), lsn, tomb != 0};
}

// ══════════════════════════════════════════════
// Bloom-gated Get
// ══════════════════════════════════════════════

bool SSTableReader::bloomMightContain(std::string_view key) const {
    if (!bloom_) return true;
    return bloom_->mightContain(key);
}

std::optional<SSTableEntry> SSTableReader::get(std::string_view key) const {
    // ① Bloom check — if definitely absent, skip disk entirely
    if (bloom_ && !bloom_->mightContain(key)) {
        return std::nullopt;
    }

    // ② Binary search in index
    if (index_.empty()) return std::nullopt;

    int lo = 0;
    int hi = static_cast<int>(index_.size()) - 1;

    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        int cmp = index_[mid].key.compare(std::string(key));
        if (cmp == 0) {
            return readEntry(index_[mid].offset);
        } else if (cmp < 0) {
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }

    return std::nullopt;
}

// ══════════════════════════════════════════════
// Sequential Entry Access (for compaction)
// ══════════════════════════════════════════════

SSTableEntry SSTableReader::readEntryAt(size_t i) const {
    return readEntry(index_.at(i).offset);
}

}  // namespace ignis
