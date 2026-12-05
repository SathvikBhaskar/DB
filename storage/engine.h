#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "storage/manifest.h"
#include "storage/memtable.h"
#include "storage/sstable.h"
#include "wal/wal.h"

namespace ignis {

// ══════════════════════════════════════════════
// LSMEngine — Single-Node Durable KV Engine
// ══════════════════════════════════════════════
//
// Synchronous puts publish to the memtable only after WAL fsync.
// Async puts enqueue first; a successful return is not a durability guarantee.
//
// Read path:
//   MemTable → SSTables (newest-first)
//   Stop at first match. Tombstone → nullopt.
//
// Flush trigger:
//   When live memory or uncheckpointed WAL bytes reach a threshold.
//
// Compaction trigger:
//   When L0 SSTable count exceeds L0_COMPACTION_THRESHOLD.
//   Multi-way merge all L0 SSTables → one compacted SSTable.
//   Eliminates duplicate versions and tombstones.
//
// Recovery:
//   Replay MANIFEST → Load active SSTables → Replay WAL
//   Clean stray files not in manifest.
// ══════════════════════════════════════════════

// 4MB default flush threshold
static constexpr size_t MEMTABLE_FLUSH_THRESHOLD = 4 * 1024 * 1024;
static constexpr size_t WAL_CHECKPOINT_THRESHOLD = 16 * 1024 * 1024;

// Trigger L0 compaction when this many SSTables accumulate
static constexpr size_t L0_COMPACTION_THRESHOLD = 4;

class LSMEngine {
public:
    // Opens or creates engine at the given directory.
    // batchWindowMs: WAL group commit accumulation window (higher = more batching)
    explicit LSMEngine(const std::string& dataDir, int batchWindowMs = WAL_DEFAULT_BATCH_WINDOW_MS);
    ~LSMEngine();

    // Non-copyable, non-movable
    LSMEngine(const LSMEngine&) = delete;
    LSMEngine& operator=(const LSMEngine&) = delete;

    // ── Write Operations ──

    // PUT: WAL append → fsync → MemTable insert → maybe flush
    // If sync=false, WAL append is async (higher throughput, risk of last-ms data loss)
    void put(std::string_view key, std::string_view value, bool sync = true);

    // DELETE: WAL append → fsync → MemTable tombstone → maybe flush
    void remove(std::string_view key, bool sync = true);

    // ── Read Operations ──

    // GET: MemTable → SSTables (newest-first)
    [[nodiscard]] std::optional<std::string> get(std::string_view key) const;

    // ── Flush & Compaction ──

    // Force flush MemTable to a new SSTable.
    void flushMemTable();

    // Force L0 compaction — merges all SSTables into one.
    void compactLevel0();

    // ── Recovery ──

    void recover();

    // ── Stats ──

    [[nodiscard]] uint64_t currentLSN() const { return nextLSN_.load(std::memory_order_relaxed); }
    [[nodiscard]] size_t memtableSize() const;
    [[nodiscard]] size_t sstableCount() const;

private:
    void requireUsable() const;
    void flushMemTableLocked();
    void compactLevel0Locked();

    // Check if memtable should be flushed
    void maybeFlush();

    // Check if L0 compaction should run
    void maybeCompact();

    // Generate SSTable filename: sst_000001.sst, sst_000002.sst, ...
    [[nodiscard]] std::string nextSSTablePath();

    // Validate the manifest and every table it lists.
    void loadSSTables();

    // Delete stray SSTable files not in the manifest active set
    void cleanStrayFiles();

    // Serializes all calls on one instance, including maintenance and table reads.
    mutable std::mutex mutex_;
    bool maintenanceFailed_ = false;
    class DirectoryLock;
    std::string dataDir_;
    std::unique_ptr<DirectoryLock> directoryLock_;
    WAL wal_;
    MemTable memtable_;
    size_t uncheckpointedWalBytes_ = 0;  // Includes queued asynchronous records.
    std::atomic<uint64_t> nextLSN_{1};

    // Manifest — authoritative SSTable metadata
    std::unique_ptr<Manifest> manifest_;

    // SSTables ordered newest-first (highest maxLSN first)
    std::vector<std::unique_ptr<SSTableReader>> sstables_;

    // Generation counter for SSTable filenames
    uint32_t nextSSTableGen_ = 1;
};

}  // namespace ignis
