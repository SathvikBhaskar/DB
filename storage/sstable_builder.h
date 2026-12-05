#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "storage/bloom.h"

namespace ignis {

// ══════════════════════════════════════════════
// SSTableBuilder — Writes sorted entries to an SSTable file
// ══════════════════════════════════════════════
//
// Keys MUST be added in sorted lexicographic order.
// Internally accumulates index and bloom filter.
//
// Usage:
//   SSTableBuilder builder(path, estimatedEntryCount);
//   while (it.valid()) {
//       builder.add(it.key(), it.value(), it.lsn(), it.isTombstone());
//       it.next();
//   }
//   builder.finish();
// ══════════════════════════════════════════════

class SSTableBuilder {
public:
    // path: output file path
    // expectedEntries: hint for bloom filter sizing (use memtable.size())
    // inheritedMaxLSN: retain the sequence watermark of compacted input tables.
    explicit SSTableBuilder(const std::string& path, uint64_t expectedEntries = 1000,
                            uint64_t inheritedMaxLSN = 0);
    ~SSTableBuilder();

    SSTableBuilder(const SSTableBuilder&) = delete;
    SSTableBuilder& operator=(const SSTableBuilder&) = delete;

    // Add an entry in strictly ascending key order, before finish().
    void add(std::string_view key, std::string_view value, uint64_t lsn, bool tombstone);

    // Finalize: write index, bloom block, header, fsync
    void finish();

    [[nodiscard]] uint64_t entryCount() const { return entryCount_; }
    [[nodiscard]] const std::string& path() const { return path_; }

private:
    struct IndexEntry {
        std::string key;
        uint64_t offset;
    };

    std::string path_;
    int fd_ = -1;
    uint64_t entryCount_ = 0;
    uint64_t currentOffset_ = 0;
    std::vector<IndexEntry> index_;
    BloomFilter bloom_;
    uint64_t maxLSN_ = 0;
    bool finished_ = false;
};

}  // namespace ignis
