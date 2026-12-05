#include "engine.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <queue>
#include <regex>
#include <stdexcept>

#include "storage/sstable_builder.h"

namespace fs = std::filesystem;

namespace ignis {

namespace {
std::string prepareDataDirectory(const std::string& path) {
    fs::create_directories(path);
    return path;
}
}  // namespace

// ══════════════════════════════════════════════
// Construction / Destruction
// ══════════════════════════════════════════════

LSMEngine::LSMEngine(const std::string& dataDir, int batchWindowMs)
    : dataDir_(prepareDataDirectory(dataDir)),
      wal_(dataDir_ + "/wal.log", batchWindowMs),
      memtable_(),
      nextLSN_(1) {
    // Step 1: Load SSTables (manifest-first, directory-scan fallback)
    loadSSTables();

    // Step 2: Clean stray files not tracked by manifest
    cleanStrayFiles();

    // Step 3: Replay WAL (rebuilds memtable with entries not yet flushed)
    recover();

    spdlog::info("LSMEngine: initialized at '{}', nextLSN={}, {} SSTables",
                 dataDir_, nextLSN_.load(), sstables_.size());
}

LSMEngine::~LSMEngine() {
    spdlog::info("LSMEngine: shutting down, {} entries in memtable, {} SSTables",
                 memtable_.size(), sstables_.size());
}

// ══════════════════════════════════════════════
// Write Path
//   sync=true:  WAL append → wait for fsync → MemTable insert → maybe flush
//   sync=false: WAL enqueue (no wait) → MemTable insert → maybe flush
// ══════════════════════════════════════════════

void LSMEngine::put(std::string_view key, std::string_view value, bool sync) {
    std::lock_guard guard(mutex_);
    requireUsable();
    uint64_t lsn = nextLSN_.fetch_add(1, std::memory_order_relaxed);

    LogRecord rec;
    rec.lsn = lsn;
    rec.type = LogRecordType::PUT;
    rec.key = std::string(key);
    rec.value = std::string(value);
    wal_.appendAsync(rec, sync);

    memtable_.put(key, value, lsn);
    maybeFlush();
}

void LSMEngine::remove(std::string_view key, bool sync) {
    std::lock_guard guard(mutex_);
    requireUsable();
    uint64_t lsn = nextLSN_.fetch_add(1, std::memory_order_relaxed);

    LogRecord rec;
    rec.lsn = lsn;
    rec.type = LogRecordType::DELETE;
    rec.key = std::string(key);
    rec.value.clear();
    wal_.appendAsync(rec, sync);

    memtable_.remove(key, lsn);
    maybeFlush();
}

// ══════════════════════════════════════════════
// Read Path: MemTable → SSTables (newest-first)
// ══════════════════════════════════════════════

std::optional<std::string> LSMEngine::get(std::string_view key) const {
    std::lock_guard guard(mutex_);
    requireUsable();
    // 1. Check MemTable first
    auto memRec = memtable_.getRecord(key);
    if (memRec.has_value()) {
        if (memRec->tombstone) return std::nullopt;
        return memRec->value;
    }

    // 2. Search SSTables newest-first
    for (const auto& sst : sstables_) {
        auto entry = sst->get(key);
        if (entry.has_value()) {
            if (entry->tombstone) return std::nullopt;
            return entry->value;
        }
    }

    return std::nullopt;
}

// ══════════════════════════════════════════════
// Flush: MemTable → SSTable (with manifest + dir fsync)
// ══════════════════════════════════════════════

void LSMEngine::maybeFlush() {
    if (memtable_.approximateMemoryUsage() >= MEMTABLE_FLUSH_THRESHOLD) {
        flushMemTableLocked();
    }
}

void LSMEngine::requireUsable() const {
    if (maintenanceFailed_) {
        throw std::runtime_error("LSMEngine: maintenance failed; close and reopen the store");
    }
}

size_t LSMEngine::memtableSize() const {
    std::lock_guard guard(mutex_);
    return memtable_.size();
}

size_t LSMEngine::sstableCount() const {
    std::lock_guard guard(mutex_);
    return sstables_.size();
}

void LSMEngine::flushMemTable() {
    std::lock_guard guard(mutex_);
    requireUsable();
    flushMemTableLocked();
}

void LSMEngine::flushMemTableLocked() try {
    if (memtable_.empty()) return;

    // A failed or still-active WAL batch must not be silently bypassed by a flush.
    wal_.flush();

    std::string path = nextSSTablePath();
    std::string filename = fs::path(path).filename().string();

    spdlog::info("LSMEngine: flushing memtable ({} entries, ~{} bytes) → {}",
                 memtable_.size(), memtable_.approximateMemoryUsage(), filename);

    // ── Step 1: Write SSTable file → fsync (inside builder.finish()) ──
    {
        SSTableBuilder builder(path, memtable_.size());
        auto it = memtable_.iterator();
        while (it.valid()) {
            builder.add(it.key(), it.value(), it.lsn(), it.isTombstone());
            it.next();
        }
        builder.finish();
    }

    // ── Step 2: fsync directory (new file durable) ──
    Manifest::fsyncDirectory(dataDir_);

    // Validate the new table before publishing the complete active set.
    auto reader = std::make_unique<SSTableReader>(path);
    auto updated = manifest_->activeSet();
    updated.insert(filename);
    manifest_->replaceActiveSet(updated);

    // Insert at front (newest-first order)
    sstables_.insert(sstables_.begin(), std::move(reader));

    // ── Step 5: Clear MemTable + truncate WAL ──
    memtable_.clear();
    wal_.truncate();

    spdlog::info("LSMEngine: flush complete — now {} SSTables", sstables_.size());

    // ── Step 6: Maybe trigger compaction ──
    maybeCompact();
} catch (...) {
    maintenanceFailed_ = true;
    throw;
}

// ══════════════════════════════════════════════
// Compaction Trigger
// ══════════════════════════════════════════════

void LSMEngine::maybeCompact() {
    if (sstables_.size() > L0_COMPACTION_THRESHOLD) {
        compactLevel0Locked();
    }
}

// ══════════════════════════════════════════════
// Level-0 Compaction: Multi-Way Merge
// ══════════════════════════════════════════════
//
// Algorithm:
//   1. Min-heap keyed on (key ASC, LSN DESC)
//   2. For each unique key, keep only the highest-LSN entry
//   3. If highest-LSN entry is a tombstone → drop completely
//   4. Write survivors to new SSTable via builder
//
// Crash-Safe Protocol:
//   1. Write and sync the new SSTable and its directory entry.
//   2. Atomically replace the manifest with the complete new active set.
//   3. Only then remove the obsolete inputs.
// ══════════════════════════════════════════════

void LSMEngine::compactLevel0() {
    std::lock_guard guard(mutex_);
    requireUsable();
    compactLevel0Locked();
}

void LSMEngine::compactLevel0Locked() try {
    if (sstables_.size() < 2) return;

    size_t inputCount = sstables_.size();

    spdlog::info("LSMEngine: compaction triggered — merging {} L0 SSTables", inputCount);

    // ── Heap node for multi-way merge ──
    struct HeapNode {
        std::string key;
        std::string value;
        uint64_t lsn;
        bool tombstone;
        size_t tableIndex;   // which SSTable this came from
        size_t entryIndex;   // next entry index in that SSTable
    };

    // Comparator: smallest key first; for equal keys, highest LSN first
    auto cmp = [](const HeapNode& a, const HeapNode& b) {
        int c = a.key.compare(b.key);
        if (c != 0) return c > 0;       // min-heap by key (ascending)
        return a.lsn < b.lsn;           // higher LSN first for same key
    };

    std::priority_queue<HeapNode, std::vector<HeapNode>, decltype(cmp)> heap(cmp);

    // ── Seed heap with first entry from each SSTable ──
    // SSTables are newest-first in sstables_, but we iterate all
    for (size_t t = 0; t < inputCount; ++t) {
        if (sstables_[t]->entryCount() > 0) {
            SSTableEntry entry = sstables_[t]->readEntryAt(0);
            heap.push({
                std::move(entry.key),
                std::move(entry.value),
                entry.lsn,
                entry.tombstone,
                t,
                1  // next entry index = 1
            });
        }
    }

    // ── Count total entries for bloom pre-sizing ──
    uint64_t totalEntries = 0;
    for (const auto& sst : sstables_) {
        totalEntries += sst->entryCount();
    }

    // ── Build output SSTable ──
    std::string outputPath = nextSSTablePath();
    std::string outputFilename = fs::path(outputPath).filename().string();

    SSTableBuilder builder(outputPath, totalEntries);

    std::string lastKey;
    bool firstKey = true;
    size_t writtenEntries = 0;
    size_t droppedVersions = 0;
    size_t droppedTombstones = 0;

    while (!heap.empty()) {
        HeapNode top = heap.top();
        heap.pop();

        // Advance the source SSTable cursor
        size_t ti = top.tableIndex;
        size_t ni = top.entryIndex;
        if (ni < sstables_[ti]->entryCount()) {
            SSTableEntry nextEntry = sstables_[ti]->readEntryAt(ni);
            heap.push({
                std::move(nextEntry.key),
                std::move(nextEntry.value),
                nextEntry.lsn,
                nextEntry.tombstone,
                ti,
                ni + 1
            });
        }

        // ── Dedup: for identical keys, keep only the first (highest LSN) ──
        if (!firstKey && top.key == lastKey) {
            ++droppedVersions;
            continue;  // Skip older version
        }

        lastKey = top.key;
        firstKey = false;

        // ── Tombstone cleanup: highest-LSN tombstone → drop entirely ──
        if (top.tombstone) {
            ++droppedTombstones;
            continue;
        }

        // ── Emit to output SSTable ──
        builder.add(top.key, top.value, top.lsn, false);
        ++writtenEntries;
    }

    builder.finish();

    // ── Crash-Safe Protocol ──

    // Step 1: fsync directory (new SSTable file is durable)
    Manifest::fsyncDirectory(dataDir_);

    // Prepare all in-memory state before publishing. The old manifest remains
    // authoritative until the rename; its tables are kept until the directory is synced.
    std::vector<std::string> oldPaths;
    for (const auto& sst : sstables_) oldPaths.push_back(sst->path());
    std::vector<std::unique_ptr<SSTableReader>> replacement;
    replacement.push_back(std::make_unique<SSTableReader>(outputPath));
    manifest_->replaceActiveSet({outputFilename});
    sstables_.swap(replacement);

    // Step 4: Delete old SSTable files
    for (const auto& oldPath : oldPaths) {
        fs::remove(oldPath);
    }

    // Step 5: fsync directory (deletions durable)
    Manifest::fsyncDirectory(dataDir_);

    spdlog::info("LSMEngine: compaction complete — {} inputs → 1 output "
                 "({} entries written, {} versions dropped, {} tombstones cleaned)",
                 inputCount, writtenEntries, droppedVersions, droppedTombstones);
} catch (...) {
    maintenanceFailed_ = true;
    throw;
}

// ══════════════════════════════════════════════
// SSTable Path Generation
// ══════════════════════════════════════════════

std::string LSMEngine::nextSSTablePath() {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "sst_%06u.sst", nextSSTableGen_++);
    return dataDir_ + "/" + buf;
}

// ══════════════════════════════════════════════
// Load SSTables: Manifest-First, Directory Fallback
// ══════════════════════════════════════════════

void LSMEngine::loadSSTables() {
    std::string manifestPath = dataDir_ + "/MANIFEST";

    if (fs::exists(manifestPath)) {
        // ── Primary: Manifest replay ──
        spdlog::info("LSMEngine: found MANIFEST — replaying for active SSTables");
        manifest_ = std::make_unique<Manifest>(manifestPath);

        const auto& activeSet = manifest_->activeSet();

        // Extract generation numbers and sort descending (newest first)
        std::vector<std::pair<uint32_t, std::string>> sstFiles;
        std::regex sstPattern(R"(sst_(\d{6})\.sst)");

        for (const auto& filename : activeSet) {
            std::smatch match;
            if (std::regex_match(filename, match, sstPattern)) {
                uint32_t gen = static_cast<uint32_t>(std::stoul(match[1].str()));
                sstFiles.push_back({gen, dataDir_ + "/" + filename});

                if (gen >= nextSSTableGen_) {
                    nextSSTableGen_ = gen + 1;
                }
            }
        }

        // Sort newest-first
        std::sort(sstFiles.begin(), sstFiles.end(),
                  [](const auto& a, const auto& b) { return a.first > b.first; });

        for (const auto& [gen, path] : sstFiles) {
            try {
                auto reader = std::make_unique<SSTableReader>(path);
                spdlog::info("LSMEngine: [manifest] loaded SSTable gen={} — {} entries, maxLSN={}",
                             gen, reader->entryCount(), reader->maxLSN());

                uint64_t maxLSN = reader->maxLSN();
                uint64_t expected = nextLSN_.load(std::memory_order_relaxed);
                while (maxLSN + 1 > expected) {
                    if (nextLSN_.compare_exchange_weak(expected, maxLSN + 1,
                                                        std::memory_order_relaxed)) {
                        break;
                    }
                }

                sstables_.push_back(std::move(reader));
            } catch (const std::exception& e) {
                spdlog::error("LSMEngine: failed to load SSTable '{}': {}", path, e.what());
            }
        }
    } else {
        // ── Fallback: Directory scan (legacy / first boot) ──
        spdlog::info("LSMEngine: no MANIFEST found — falling back to directory scan");
        loadSSTablesFromDirectory();

        // Create new manifest and seed with discovered SSTables
        manifest_ = std::make_unique<Manifest>(manifestPath);
        for (const auto& sst : sstables_) {
            std::string filename = fs::path(sst->path()).filename().string();
            manifest_->addSSTable(filename);
        }
        if (!sstables_.empty()) {
            Manifest::fsyncDirectory(dataDir_);
        }
    }

    spdlog::info("LSMEngine: loaded {} SSTables, nextSSTableGen={}",
                 sstables_.size(), nextSSTableGen_);
}

// ══════════════════════════════════════════════
// Fallback: Directory Scan (identical to old logic)
// ══════════════════════════════════════════════

void LSMEngine::loadSSTablesFromDirectory() {
    std::vector<std::pair<uint32_t, std::string>> sstFiles;

    if (!fs::exists(dataDir_)) return;

    std::regex sstPattern(R"(sst_(\d{6})\.sst)");
    for (const auto& entry : fs::directory_iterator(dataDir_)) {
        if (!entry.is_regular_file()) continue;
        std::string filename = entry.path().filename().string();
        std::smatch match;
        if (std::regex_match(filename, match, sstPattern)) {
            uint32_t gen = static_cast<uint32_t>(std::stoul(match[1].str()));
            sstFiles.push_back({gen, entry.path().string()});

            if (gen >= nextSSTableGen_) {
                nextSSTableGen_ = gen + 1;
            }
        }
    }

    std::sort(sstFiles.begin(), sstFiles.end(),
              [](const auto& a, const auto& b) { return a.first > b.first; });

    for (const auto& [gen, path] : sstFiles) {
        try {
            auto reader = std::make_unique<SSTableReader>(path);
            spdlog::info("LSMEngine: [dirscan] loaded SSTable gen={} — {} entries, maxLSN={}",
                         gen, reader->entryCount(), reader->maxLSN());

            uint64_t maxLSN = reader->maxLSN();
            uint64_t expected = nextLSN_.load(std::memory_order_relaxed);
            while (maxLSN + 1 > expected) {
                if (nextLSN_.compare_exchange_weak(expected, maxLSN + 1,
                                                    std::memory_order_relaxed)) {
                    break;
                }
            }

            sstables_.push_back(std::move(reader));
        } catch (const std::exception& e) {
            spdlog::error("LSMEngine: failed to load SSTable '{}': {}", path, e.what());
        }
    }
}

// ══════════════════════════════════════════════
// Stray File Cleanup
// ══════════════════════════════════════════════

void LSMEngine::cleanStrayFiles() {
    if (!manifest_) return;

    const auto& activeSet = manifest_->activeSet();
    std::regex sstPattern(R"(sst_(\d{6})\.sst)");

    for (const auto& entry : fs::directory_iterator(dataDir_)) {
        if (!entry.is_regular_file()) continue;
        std::string filename = entry.path().filename().string();

        std::smatch match;
        if (std::regex_match(filename, match, sstPattern)) {
            if (activeSet.find(filename) == activeSet.end()) {
                spdlog::warn("LSMEngine: deleting stray SSTable not in manifest: {}", filename);
                fs::remove(entry.path());
            }
        }
    }

    Manifest::fsyncDirectory(dataDir_);
}

// ══════════════════════════════════════════════
// Recovery: Replay WAL → Rebuild MemTable
// ══════════════════════════════════════════════

void LSMEngine::recover() {
    std::lock_guard guard(mutex_);
    requireUsable();
    spdlog::info("LSMEngine: starting recovery from WAL...");

    size_t count = wal_.replay([this](const LogRecord& rec) {
        if (rec.type == LogRecordType::PUT) {
            memtable_.put(rec.key, rec.value, rec.lsn);
        } else {
            memtable_.remove(rec.key, rec.lsn);
        }

        uint64_t expected = nextLSN_.load(std::memory_order_relaxed);
        while (rec.lsn + 1 > expected) {
            if (nextLSN_.compare_exchange_weak(expected, rec.lsn + 1,
                                                std::memory_order_relaxed)) {
                break;
            }
        }
    });

    spdlog::info("LSMEngine: recovery complete — {} records replayed, nextLSN={}",
                 count, nextLSN_.load());
}

}  // namespace ignis
