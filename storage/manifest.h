#pragma once

#include <cstdint>
#include <functional>
#include <set>
#include <string>
#include <string_view>

namespace ignis {

// ══════════════════════════════════════════════
// Manifest — Append-only binary metadata log
// ══════════════════════════════════════════════
//
// Records active SSTables. Authoritative source of truth
// for which SSTables exist. Opening the manifest requires a complete valid log.
//
// Record format:
//   | Magic    (4B) = 0xCAFEFACE     |
//   | Type     (1B)                  |
//   | NameLen  (4B)                  |
//   | Filename (NameLen bytes)       |
//   | CRC32    (4B)                  |
//
// Types:
//   1 = ADD_SST    — SSTable added (after flush or compaction)
//   2 = REMOVE_SST — SSTable removed (after compaction)
//
// Recovery:
//   The constructor rejects a corrupt or incomplete manifest. The read-only
//   diagnostic replay can inspect its valid prefix without writing anything.
// ══════════════════════════════════════════════

class Manifest {
public:
    static constexpr uint32_t kManifestMagic = 0xCAFEFACE;

    enum class RecordType : uint8_t {
        ADD_SST    = 1,
        REMOVE_SST = 2,
    };

    // Open or create manifest at `path`
    explicit Manifest(const std::string& path);
    ~Manifest();

    Manifest(const Manifest&) = delete;
    Manifest& operator=(const Manifest&) = delete;

    // ── Write Operations ──

    // Record that an SSTable was added. Appends + fsyncs.
    void addSSTable(std::string_view filename);

    // Record that an SSTable was removed. Appends + fsyncs.
    void removeSSTable(std::string_view filename);

    // Atomically publish a full active-set snapshot, using the existing record format.
    void replaceActiveSet(const std::set<std::string>& filenames);

    // ── Read Operations ──

    // Read-only diagnostic replay of the valid prefix, not for opening a database.
    // Static: can be called without holding the manifest open.
    [[nodiscard]] static std::set<std::string> replay(const std::string& path);

    // Get the current in-memory active set (maintained during writes)
    [[nodiscard]] const std::set<std::string>& activeSet() const { return active_; }

    // ── Utilities ──

    // fsync the parent directory of a given file path.
    // Required after creating or deleting files for durability.
    static void fsyncDirectory(const std::string& dirPath);

    [[nodiscard]] const std::string& path() const { return path_; }

private:
    static std::set<std::string> readManifest(const std::string& path, bool strict);
    void appendRecord(RecordType type, std::string_view filename);

    // CRC32 over the record bytes (excluding the CRC field itself)
    static uint32_t computeCRC(RecordType type, std::string_view filename);

    std::string path_;
    int fd_ = -1;
    std::set<std::string> active_;  // Maintained during appends
};

}  // namespace ignis
