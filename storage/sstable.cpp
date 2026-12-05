#include "sstable.h"

#include <limits>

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

    if (fileData_.size() < kSSTableLegacyHeaderSize) {
        throw std::runtime_error("SSTableReader: file too small for header: " + path);
    }

    // Parse the common v2/v3 header prefix.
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
    if (header_.version != kSSTableVersion && header_.version != kSSTableLegacyVersion) {
        throw std::runtime_error("SSTableReader: unsupported version " +
                                 std::to_string(header_.version) + " in: " + path);
    }

    if (fileData_.size() < headerSize()) {
        throw std::runtime_error("SSTableReader: truncated versioned header in " + path_);
    }
    header_.maxLSN = header_.version == kSSTableVersion
        ? readLE<uint64_t>(fileData_.data() + kSSTableLegacyHeaderSize) : 0;
    if (header_.indexOffset < headerSize() ||
        header_.bloomOffset < header_.indexOffset || header_.bloomOffset > fileData_.size()) {
        throw std::runtime_error("SSTableReader: invalid block boundaries in " + path_);
    }
    loadIndex();
    if (header_.version == kSSTableVersion) {
        if (header_.maxLSN < maxLSN_ || header_.maxLSN == std::numeric_limits<uint64_t>::max()) {
            throw std::runtime_error("SSTableReader: invalid sequence watermark in " + path_);
        }
        maxLSN_ = header_.maxLSN;
    }
    loadBloom();
    for (const auto& item : index_) {
        if (!bloom_->mightContain(item.key)) {
            throw std::runtime_error("SSTableReader: bloom filter does not match index in " + path_);
        }
    }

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

size_t SSTableReader::headerSize() const {
    return header_.version == kSSTableVersion ? kSSTableHeaderSize : kSSTableLegacyHeaderSize;
}

void SSTableReader::loadIndex() {
    constexpr size_t indexEntryHeader = 4 + 8;
    constexpr size_t dataEntryHeader = 4 + 4 + 8 + 1;
    const auto end = static_cast<size_t>(header_.bloomOffset);
    size_t pos = static_cast<size_t>(header_.indexOffset);
    size_t dataPos = headerSize();
    if (header_.entryCount > (end - pos) / indexEntryHeader ||
        header_.entryCount > (pos - dataPos) / dataEntryHeader) {
        throw std::runtime_error("SSTableReader: invalid entry count in " + path_);
    }
    index_.reserve(static_cast<size_t>(header_.entryCount));
    for (uint64_t i = 0; i < header_.entryCount; ++i) {
        if (end - pos < indexEntryHeader) {
            throw std::runtime_error("SSTableReader: truncated index in " + path_);
        }
        const uint32_t keySize = readLE<uint32_t>(fileData_.data() + pos);
        pos += 4;
        if (keySize > end - pos - 8) {
            throw std::runtime_error("SSTableReader: truncated index key in " + path_);
        }
        std::string key(reinterpret_cast<const char*>(fileData_.data() + pos), keySize);
        pos += keySize;
        const uint64_t offset = readLE<uint64_t>(fileData_.data() + pos);
        pos += 8;
        if (offset != dataPos || (!index_.empty() && index_.back().key >= key)) {
            throw std::runtime_error("SSTableReader: invalid index ordering or position in " + path_);
        }
        const auto entry = readEntry(offset);
        if (entry.key != key) {
            throw std::runtime_error("SSTableReader: index key does not match data in " + path_);
        }
        dataPos += dataEntryHeader + entry.key.size() + entry.value.size();
        if (entry.lsn > maxLSN_) maxLSN_ = entry.lsn;
        index_.push_back({std::move(key), offset});
    }
    if (pos != end || dataPos != header_.indexOffset) {
        throw std::runtime_error("SSTableReader: unused bytes in a table block in " + path_);
    }
}

// ══════════════════════════════════════════════
// Load Bloom Block
// ══════════════════════════════════════════════

void SSTableReader::loadBloom() {
    size_t pos = static_cast<size_t>(header_.bloomOffset);
    if (fileData_.size() - pos < 8) {
        throw std::runtime_error("SSTableReader: truncated bloom block in " + path_);
    }
    const uint64_t numBits = readLE<uint64_t>(fileData_.data() + pos);
    pos += 8;
    if (numBits < 64 || numBits > std::numeric_limits<uint32_t>::max() ||
        numBits % 8 != 0 || numBits / 8 != fileData_.size() - pos) {
        throw std::runtime_error("SSTableReader: invalid bloom size in " + path_);
    }
    std::vector<uint8_t> bits(fileData_.begin() + static_cast<ptrdiff_t>(pos), fileData_.end());
    bloom_ = std::make_unique<BloomFilter>(std::move(bits), numBits);
}

// ══════════════════════════════════════════════
// Read Entry at offset
// ══════════════════════════════════════════════

SSTableEntry SSTableReader::readEntry(uint64_t offset) const {
    constexpr size_t entryHeader = 4 + 4 + 8 + 1;
    const auto end = static_cast<size_t>(header_.indexOffset);
    if (offset < headerSize() || offset > end || end - offset < entryHeader) {
        throw std::runtime_error("SSTableReader: invalid data entry offset in " + path_);
    }
    const auto pos = static_cast<size_t>(offset);
    const uint8_t* data = fileData_.data() + pos;
    const uint32_t keySize = readLE<uint32_t>(data);
    const uint32_t valSize = readLE<uint32_t>(data + 4);
    const uint64_t lsn = readLE<uint64_t>(data + 8);
    const uint8_t tomb = data[16];
    const size_t payloadRoom = end - pos - entryHeader;
    if (tomb > 1 || lsn == std::numeric_limits<uint64_t>::max() ||
        keySize > payloadRoom || valSize > payloadRoom - keySize) {
        throw std::runtime_error("SSTableReader: invalid or truncated data entry in " + path_);
    }
    const char* bytes = reinterpret_cast<const char*>(data + entryHeader);
    return {std::string(bytes, keySize), std::string(bytes + keySize, valSize), lsn, tomb != 0};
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
