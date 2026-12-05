#include "storage/engine.h"

#include <spdlog/spdlog.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {

namespace fs = std::filesystem;

// The inspector takes no keys, values or commands from the network. All text
// serialized below is either a fixed sample or a validated SSTable name.
void capture(std::ostream& out, bool& first, std::string_view stage,
             const fs::path& directory, const ignis::LSMEngine& engine) {
    if (!first) out << ',';
    first = false;
    auto active = ignis::Manifest::replay((directory / "MANIFEST").string());
    if (active.size() != engine.sstableCount()) {
        throw std::runtime_error("Active table count differs from the manifest");
    }
    out << "{\"id\":" << std::quoted(stage)
        << ",\"nextLsn\":" << engine.currentLSN()
        << ",\"walBytes\":" << fs::file_size(directory / "wal.log")
        << ",\"manifestBytes\":" << fs::file_size(directory / "MANIFEST")
        << ",\"memtableEntries\":" << engine.memtableSize()
        << ",\"reads\":{";

    const std::vector<std::string_view> keys = stage == "crash"
        ? std::vector<std::string_view>{"ticket"}
        : std::vector<std::string_view>{"planet", "moon", "star"};
    bool firstKey = true;
    for (auto key : keys) {
        if (!firstKey) out << ',';
        firstKey = false;
        out << std::quoted(key) << ':';
        auto value = engine.get(key);
        if (value) out << std::quoted(*value);
        else out << "null";
    }

    out << "},\"tables\":[";
    bool firstTable = true;
    // Generation order is newest first, matching the engine's lookup order.
    for (auto it = active.rbegin(); it != active.rend(); ++it) {
        if (!firstTable) out << ',';
        firstTable = false;
        const auto path = directory / *it;
        ignis::SSTableReader reader(path.string());
        out << "{\"name\":" << std::quoted(*it)
            << ",\"bytes\":" << fs::file_size(path)
            << ",\"watermark\":" << reader.maxLSN()
            << ",\"absentProbeMaybe\":"
            << (reader.bloomMightContain("never_written") ? "true" : "false")
            << ",\"rows\":[";
        for (uint64_t i = 0; i < reader.entryCount(); ++i) {
            if (i != 0) out << ',';
            const auto row = reader.readEntryAt(i);
            out << "{\"key\":" << std::quoted(row.key) << ",\"lsn\":" << row.lsn
                << ",\"tombstone\":" << (row.tombstone ? "true" : "false")
                << ",\"value\":";
            if (row.tombstone) out << "null";
            else out << std::quoted(row.value);
            out << '}';
        }
        out << "]}";
    }
    out << "]}";
}

void abruptExitAfterWrite(const fs::path& directory) {
    // Called with no engine open and no WAL worker in the parent. The child
    // acknowledges a synchronous write and exits without C++ cleanup.
    const pid_t pid = fork();
    if (pid < 0) throw std::runtime_error("Could not create recovery test process");
    if (pid == 0) {
        try {
            ignis::LSMEngine writer(directory.string(), 0);
            writer.put("ticket", "confirmed");
            std::_Exit(0);
        } catch (...) {
            std::_Exit(1);
        }
    }
    int status = 0;
    pid_t waited;
    do {
        waited = waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        throw std::runtime_error("Recovery test writer did not acknowledge the write");
    }
}

std::string run(const fs::path& root) {
    const auto normal = root / "compaction";
    const auto crash = root / "process-exit";
    if (!fs::create_directory(normal) || !fs::create_directory(crash)) {
        throw std::runtime_error("Inspector requires fresh scratch directories");
    }
    std::ostringstream out;
    out << "{\"schema\":1,\"stages\":[";
    bool first = true;
    {
        ignis::LSMEngine engine(normal.string(), 0);
        capture(out, first, "empty", normal, engine);
        engine.put("planet", "Saturn");
        engine.put("moon", "Luna");
        capture(out, first, "write", normal, engine);
        engine.flushMemTable();
        capture(out, first, "flush", normal, engine);
        engine.put("planet", "Jupiter");
        engine.put("star", "Sol");
        capture(out, first, "overwrite", normal, engine);
        engine.flushMemTable();
        capture(out, first, "second-flush", normal, engine);
        engine.remove("moon");
        capture(out, first, "delete", normal, engine);
        engine.flushMemTable();
        capture(out, first, "before-compaction", normal, engine);
        engine.compactLevel0();
        capture(out, first, "compaction", normal, engine);
    }
    {
        const ignis::LSMEngine reopened(normal.string(), 0);
        capture(out, first, "reopen", normal, reopened);
    }
    abruptExitAfterWrite(crash);
    {
        const ignis::LSMEngine recovered(crash.string(), 0);
        capture(out, first, "crash", crash, recovered);
    }
    out << "]}\n";
    return out.str();
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "Usage: ignis-inspect <fresh scratch directory>\n";
        return 1;
    }
    if (std::string_view(argv[1]) == "--help") {
        std::cout << "Run the fixed Ignis Engine Inspector scenario.\n";
        return 0;
    }
    try {
        spdlog::set_level(spdlog::level::off);
        std::cout << run(argv[1]);
    } catch (const std::exception& e) {
        std::cerr << "ignis-inspect: " << e.what() << '\n';
        return 1;
    }
    return 0;
}
