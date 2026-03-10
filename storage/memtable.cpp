#include "memtable.h"

#include <cassert>
#include <cstring>
#include <new>
#include <utility>

namespace ignis {

// ══════════════════════════════════════════════
// SkipNode Implementation
// ══════════════════════════════════════════════

SkipNode::SkipNode(int h, std::string_view k, std::string_view v, uint64_t l, bool t)
    : key(k), value(v), lsn(l), tombstone(t), height(h), forward(new SkipNode*[h]()) {}

SkipNode* SkipNode::create(int height, std::string_view key, std::string_view value,
                            uint64_t lsn, bool tombstone) {
    return new SkipNode(height, key, value, lsn, tombstone);
}

void SkipNode::destroy(SkipNode* node) {
    if (node) {
        delete[] node->forward;
        delete node;
    }
}

// ══════════════════════════════════════════════
// MemTableIterator Implementation
// ══════════════════════════════════════════════

MemTableIterator::MemTableIterator(const SkipNode* node) : current_(node) {}

bool MemTableIterator::valid() const {
    return current_ != nullptr;
}

void MemTableIterator::next() {
    if (current_) {
        current_ = current_->forward[0];
    }
}

const std::string& MemTableIterator::key() const {
    return current_->key;
}

const std::string& MemTableIterator::value() const {
    return current_->value;
}

uint64_t MemTableIterator::lsn() const {
    return current_->lsn;
}

bool MemTableIterator::isTombstone() const {
    return current_->tombstone;
}

MemTableRecord MemTableIterator::record() const {
    return {current_->key, current_->value, current_->lsn, current_->tombstone};
}

// ══════════════════════════════════════════════
// MemTable Implementation
// ══════════════════════════════════════════════

MemTable::MemTable()
    : head_(SkipNode::create(kMaxLevel, "", "", 0, false)),
      currentLevel_(1),
      size_(0),
      memoryUsage_(0),
      rng_(std::random_device{}()),
      coinFlip_(0, 1) {}

MemTable::~MemTable() {
    clear();
    SkipNode::destroy(head_);
}

MemTable::MemTable(MemTable&& other) noexcept
    : head_(other.head_),
      currentLevel_(other.currentLevel_),
      size_(other.size_),
      memoryUsage_(other.memoryUsage_),
      rng_(std::move(other.rng_)),
      coinFlip_(other.coinFlip_) {
    // Create a new empty head for the moved-from object
    other.head_ = SkipNode::create(kMaxLevel, "", "", 0, false);
    other.currentLevel_ = 1;
    other.size_ = 0;
    other.memoryUsage_ = 0;
}

MemTable& MemTable::operator=(MemTable&& other) noexcept {
    if (this != &other) {
        // Clean up current
        clear();
        SkipNode::destroy(head_);

        // Steal
        head_ = other.head_;
        currentLevel_ = other.currentLevel_;
        size_ = other.size_;
        memoryUsage_ = other.memoryUsage_;
        rng_ = std::move(other.rng_);
        coinFlip_ = other.coinFlip_;

        // Reset moved-from
        other.head_ = SkipNode::create(kMaxLevel, "", "", 0, false);
        other.currentLevel_ = 1;
        other.size_ = 0;
        other.memoryUsage_ = 0;
    }
    return *this;
}

// ──────────────────────────────────────────────
// Random Level Generator
// ──────────────────────────────────────────────

int MemTable::randomLevel() {
    int level = 1;
    while (coinFlip_(rng_) == 1 && level < kMaxLevel) {
        ++level;
    }
    return level;
}

// ──────────────────────────────────────────────
// Find Node (core skip list traversal)
// ──────────────────────────────────────────────

SkipNode* MemTable::findNode(std::string_view key, SkipNode* update[]) const {
    SkipNode* current = head_;

    // Traverse from highest level down to level 0
    for (int i = currentLevel_ - 1; i >= 0; --i) {
        while (current->forward[i] != nullptr && current->forward[i]->key < key) {
            current = current->forward[i];
        }
        if (update) {
            update[i] = current;
        }
    }

    // Move to candidate node at level 0
    current = current->forward[0];

    if (current != nullptr && current->key == key) {
        return current;
    }
    return nullptr;
}

// ──────────────────────────────────────────────
// Put (Insert / Overwrite)
// ──────────────────────────────────────────────

void MemTable::put(std::string_view key, std::string_view value, uint64_t lsn) {
    SkipNode* update[kMaxLevel];
    std::memset(update, 0, sizeof(update));

    SkipNode* existing = findNode(key, update);

    if (existing != nullptr) {
        // Key exists — only overwrite if new LSN is higher
        if (lsn > existing->lsn) {
            // Adjust memory usage
            memoryUsage_ -= existing->value.size();
            memoryUsage_ += value.size();

            existing->value = std::string(value);
            existing->lsn = lsn;
            existing->tombstone = false;
        }
        // Lower or equal LSN → ignore (existing wins)
        return;
    }

    // Key doesn't exist — insert new node
    int newLevel = randomLevel();

    // If new level exceeds current max, update the upper levels
    if (newLevel > currentLevel_) {
        for (int i = currentLevel_; i < newLevel; ++i) {
            update[i] = head_;
        }
        currentLevel_ = newLevel;
    }

    SkipNode* newNode = SkipNode::create(newLevel, key, value, lsn, false);

    // Wire up forward pointers at each level
    for (int i = 0; i < newLevel; ++i) {
        newNode->forward[i] = update[i]->forward[i];
        update[i]->forward[i] = newNode;
    }

    ++size_;
    memoryUsage_ += key.size() + value.size() + sizeof(SkipNode) +
                    sizeof(SkipNode*) * static_cast<size_t>(newLevel);
}

// ──────────────────────────────────────────────
// Remove (Tombstone Insert)
// ──────────────────────────────────────────────

void MemTable::remove(std::string_view key, uint64_t lsn) {
    SkipNode* update[kMaxLevel];
    std::memset(update, 0, sizeof(update));

    SkipNode* existing = findNode(key, update);

    if (existing != nullptr) {
        // Key exists — only tombstone if new LSN is higher
        if (lsn > existing->lsn) {
            memoryUsage_ -= existing->value.size();

            existing->value.clear();
            existing->lsn = lsn;
            existing->tombstone = true;
        }
        return;
    }

    // Key doesn't exist yet — create tombstone node
    int newLevel = randomLevel();

    if (newLevel > currentLevel_) {
        for (int i = currentLevel_; i < newLevel; ++i) {
            update[i] = head_;
        }
        currentLevel_ = newLevel;
    }

    SkipNode* newNode = SkipNode::create(newLevel, key, "", lsn, true);

    for (int i = 0; i < newLevel; ++i) {
        newNode->forward[i] = update[i]->forward[i];
        update[i]->forward[i] = newNode;
    }

    ++size_;
    memoryUsage_ += key.size() + sizeof(SkipNode) +
                    sizeof(SkipNode*) * static_cast<size_t>(newLevel);
}

// ──────────────────────────────────────────────
// Get
// ──────────────────────────────────────────────

std::optional<std::string> MemTable::get(std::string_view key) const {
    SkipNode* node = findNode(key, nullptr);
    if (node == nullptr || node->tombstone) {
        return std::nullopt;
    }
    return node->value;
}

std::optional<MemTableRecord> MemTable::getRecord(std::string_view key) const {
    SkipNode* node = findNode(key, nullptr);
    if (node == nullptr) {
        return std::nullopt;
    }
    return MemTableRecord{node->key, node->value, node->lsn, node->tombstone};
}

// ──────────────────────────────────────────────
// Iterator
// ──────────────────────────────────────────────

MemTableIterator MemTable::iterator() const {
    return MemTableIterator(head_->forward[0]);
}

// ──────────────────────────────────────────────
// Clear
// ──────────────────────────────────────────────

void MemTable::clear() {
    SkipNode* current = head_->forward[0];
    while (current != nullptr) {
        SkipNode* next = current->forward[0];
        SkipNode::destroy(current);
        current = next;
    }

    // Reset head's forward pointers
    for (int i = 0; i < kMaxLevel; ++i) {
        head_->forward[i] = nullptr;
    }

    currentLevel_ = 1;
    size_ = 0;
    memoryUsage_ = 0;
}

}  // namespace ignis
