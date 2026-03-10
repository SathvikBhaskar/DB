#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <random>
#include <string>
#include <string_view>

namespace ignis {

// ══════════════════════════════════════════════
// Skip List MemTable
// ══════════════════════════════════════════════
// Custom skip list — no std::map, no shortcuts.
//
// Properties:
//   - Sorted by key (lexicographic)
//   - Higher LSN overwrites lower LSN
//   - DELETE inserts tombstone (no physical removal)
//   - Supports ordered iteration for SSTable flush
// ══════════════════════════════════════════════

static constexpr int kMaxLevel = 16;

// ──────────────────────────────────────────────
// Skip List Node
// ──────────────────────────────────────────────

struct SkipNode {
    std::string key;
    std::string value;
    uint64_t lsn;
    bool tombstone;
    int height;            // Number of levels (1-based)
    SkipNode** forward;    // Array of forward pointers (heap-allocated)

    // Factory: allocates node with `height` forward pointers
    static SkipNode* create(int height, std::string_view key, std::string_view value,
                            uint64_t lsn, bool tombstone);

    // Destroy: frees the node and its forward array
    static void destroy(SkipNode* node);

private:
    // Private constructor — use create()
    SkipNode(int h, std::string_view k, std::string_view v, uint64_t l, bool t);
};

// ──────────────────────────────────────────────
// MemTable Record (returned from get/iterator)
// ──────────────────────────────────────────────

struct MemTableRecord {
    std::string key;
    std::string value;
    uint64_t lsn;
    bool tombstone;
};

// ──────────────────────────────────────────────
// MemTable Iterator
// ──────────────────────────────────────────────

class MemTableIterator {
public:
    explicit MemTableIterator(const SkipNode* node);

    [[nodiscard]] bool valid() const;
    void next();

    [[nodiscard]] const std::string& key() const;
    [[nodiscard]] const std::string& value() const;
    [[nodiscard]] uint64_t lsn() const;
    [[nodiscard]] bool isTombstone() const;

    [[nodiscard]] MemTableRecord record() const;

private:
    const SkipNode* current_;
};

// ──────────────────────────────────────────────
// MemTable (Skip List)
// ──────────────────────────────────────────────

class MemTable {
public:
    MemTable();
    ~MemTable();

    // Non-copyable (owns heap nodes)
    MemTable(const MemTable&) = delete;
    MemTable& operator=(const MemTable&) = delete;

    // Movable
    MemTable(MemTable&& other) noexcept;
    MemTable& operator=(MemTable&& other) noexcept;

    // ── Write Operations ──

    // Insert or overwrite a key. Higher LSN always wins.
    void put(std::string_view key, std::string_view value, uint64_t lsn);

    // Insert a tombstone for key. Higher LSN always wins.
    void remove(std::string_view key, uint64_t lsn);

    // ── Read Operations ──

    // Get value for key.
    // Returns nullopt if key not found OR if key is tombstoned.
    [[nodiscard]] std::optional<std::string> get(std::string_view key) const;

    // Get full record for key (including tombstone info).
    // Returns nullopt if key not found.
    [[nodiscard]] std::optional<MemTableRecord> getRecord(std::string_view key) const;

    // ── Iteration ──

    // Returns an iterator starting at the first key.
    [[nodiscard]] MemTableIterator iterator() const;

    // ── Stats ──

    // Number of entries (including tombstones)
    [[nodiscard]] size_t size() const { return size_; }

    // Approximate memory usage in bytes
    [[nodiscard]] size_t approximateMemoryUsage() const { return memoryUsage_; }

    // Whether the table is empty
    [[nodiscard]] bool empty() const { return size_ == 0; }

    // Clear all entries and reset
    void clear();

private:
    // Find the node for `key`, returning nullptr if not found.
    // Fills `update` with predecessor nodes at each level (for insert).
    SkipNode* findNode(std::string_view key, SkipNode* update[]) const;

    // Generate a random level for a new node (geometric distribution)
    int randomLevel();

    SkipNode* head_;      // Sentinel head node
    int currentLevel_;    // Current max level in use (1-based)
    size_t size_;         // Number of entries
    size_t memoryUsage_;  // Approximate memory usage

    // RNG for level generation
    std::mt19937 rng_;
    std::uniform_int_distribution<int> coinFlip_;
};

}  // namespace ignis
