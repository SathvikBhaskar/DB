#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "storage/bloom.h"

namespace ignis {

// ══════════════════════════════════════════════
// SSTable On-Disk Format (Version 2)
// ══════════════════════════════════════════════
//
// Layout:
//   | Header (40B)          |
//   | Data Block (entries)  |
//   | Index Block           |
//   | Bloom Block           |
//
// Header (48 bytes in v3; 40 bytes in v2):
//   Magic       (8B) = "SSTABLE\0"
//   Version     (4B) = 3 (readers also accept 2)
//   EntryCount  (8B)
//   IndexOffset (8B)
//   BloomOffset (8B)
//   Reserved    (4B) = 0
//   MaxLSN      (8B, v3 only) = highest sequence persisted by this table,
//               including records discarded by compaction.
//
// Data Block entry:
//   KeySize    (4B)
//   ValueSize  (4B)
//   LSN        (8B)
//   Tombstone  (1B)
//   Key        (var)
//   Value      (var)
//
// Index Block entry:
//   KeySize    (4B)
//   Key        (var)
//   Offset     (8B)
//
// Bloom Block:
//   NumBits    (8B)
//   BitArray   (ceil(NumBits/8) bytes)
// ══════════════════════════════════════════════

static constexpr uint64_t kSSTableMagic    = 0x0053535441424C45ULL;
static constexpr uint32_t kSSTableLegacyVersion = 2;
static constexpr uint32_t kSSTableVersion = 3;
static constexpr size_t kSSTableLegacyHeaderSize = 40;
static constexpr size_t kSSTableHeaderSize = 48;

struct SSTableHeader {
    uint64_t magic;
    uint32_t version;
    uint64_t entryCount;
    uint64_t indexOffset;
    uint64_t bloomOffset;
    uint32_t reserved;
    uint64_t maxLSN;
};

// ──────────────────────────────────────────────
// SSTable Entry (in-memory)
// ──────────────────────────────────────────────

struct SSTableEntry {
    std::string key;
    std::string value;
    uint64_t lsn;
    bool tombstone;
};

// ──────────────────────────────────────────────
// SSTable Index Entry (in-memory)
// ──────────────────────────────────────────────

struct SSTableIndexEntry {
    std::string key;
    uint64_t offset;
};

// ──────────────────────────────────────────────
// SSTableReader
// ──────────────────────────────────────────────

class SSTableReader {
public:
    explicit SSTableReader(const std::string& path);

    SSTableReader(const SSTableReader&) = delete;
    SSTableReader& operator=(const SSTableReader&) = delete;

    SSTableReader(SSTableReader&&) noexcept;
    SSTableReader& operator=(SSTableReader&&) noexcept;

    // Bloom-gated lookup:
    //   1. Bloom check — if definitely absent, return nullopt (NO disk read)
    //   2. Binary search index
    //   3. Read data entry only if index matched
    [[nodiscard]] std::optional<SSTableEntry> get(std::string_view key) const;

    // Raw bloom check (for testing)
    [[nodiscard]] bool bloomMightContain(std::string_view key) const;

    // ── Sequential Iteration (for compaction) ──

    // Read the i-th entry (0-indexed). Uses the index for O(1) lookup.
    [[nodiscard]] SSTableEntry readEntryAt(size_t i) const;

    // ── Stats ──
    [[nodiscard]] const std::string& path() const { return path_; }
    [[nodiscard]] uint64_t entryCount() const { return header_.entryCount; }
    [[nodiscard]] uint64_t maxLSN() const { return maxLSN_; }

private:
    [[nodiscard]] size_t headerSize() const;
    void loadIndex();
    void loadBloom();
    [[nodiscard]] SSTableEntry readEntry(uint64_t offset) const;

    std::string path_;
    SSTableHeader header_;
    std::vector<SSTableIndexEntry> index_;
    std::unique_ptr<BloomFilter> bloom_;
    uint64_t maxLSN_ = 0;
    std::vector<uint8_t> fileData_;
};

}  // namespace ignis
