#include "manifest.h"

#include <spdlog/spdlog.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <utility>
#include <vector>

// POSIX
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ignis {

// ══════════════════════════════════════════════
// CRC32 (same implementation used in WAL)
// ══════════════════════════════════════════════

namespace {

static constexpr uint32_t crc32_table[] = {
    0x00000000, 0x77073096, 0xEE0E612C, 0x990951BA, 0x076DC419, 0x706AF48F,
    0xE963A535, 0x9E6495A3, 0x0EDB8832, 0x79DCB8A4, 0xE0D5E91B, 0x97D2D988,
    0x09B64C2B, 0x7EB17CBB, 0xE7B82D09, 0x90BF1D91, 0x1DB71064, 0x6AB020F2,
    0xF3B97148, 0x84BE41DE, 0x1ADAD47D, 0x6DDDE4EB, 0xF4D4B551, 0x83D385C7,
    0x136C9856, 0x646BA8C0, 0xFD62F97A, 0x8A65C9EC, 0x14015C4F, 0x63066CD9,
    0xFA0F3D63, 0x8D080DF5, 0x4DB26158, 0x3AB551CE, 0xA3BC0074, 0xD4BB30E2,
    0x4ADFA541, 0x3DD895D7, 0xA4D1C46D, 0xD3D6F4DB, 0x4369E96A, 0x346ED9FC,
    0xAD678846, 0xDA60B8D0, 0x44042D73, 0x33031DE5, 0xAA0A4C5F, 0xDD0D7822,
    0x3B6E20C8, 0x4C69105E, 0xD56041E4, 0xA2677172, 0x3C03E4D1, 0x4B04D447,
    0xD20D85FD, 0xA50AB56B, 0x35B5A8FA, 0x42B2986C, 0xDBBBB9D6, 0xACBCB9C0,
    0x32D86CE3, 0x45DF5C75, 0xDCD60DCF, 0xABD13D59, 0x26D930AC, 0x50DE003A,
    0xC8D75180, 0xBFD06116, 0x21B4F0B5, 0x56B3C423, 0xCFBA9599, 0xB8BDA50F,
    0x2802B89E, 0x5F058808, 0xC60CD9B2, 0xB10BE924, 0x2F6F7C87, 0x58684C11,
    0xC1611DAB, 0xB6662D3D, 0x76DC4190, 0x01DB7106, 0x98D220BC, 0xEFD5102A,
    0x71B18589, 0x06B6B51F, 0x9FBFE4A5, 0xE8B8D433, 0x7807C9A2, 0x0F00F934,
    0x9609A88E, 0xE10E9818, 0x7F6A0863, 0x086D3D2D, 0x91646C97, 0xE6635C01,
    0x6B6B51F4, 0x1C6C6162, 0x856530D8, 0xF262004E, 0x6C0695ED, 0x1B01A57B,
    0x8208F4C1, 0xF50FC457, 0x65B0D9C6, 0x12B7E950, 0x8BBEB8EA, 0xFCB9887C,
    0x62DD1DDF, 0x15DA2D49, 0x8CD37CF3, 0xFBD44C65, 0x4DB26158, 0x3AB551CE,
    0xA3BC0074, 0xD4BB30E2, 0x4ADFA541, 0x3DD895D7, 0xA4D1C46D, 0xD3D6F4DB,
    0x4369E96A, 0x346ED9FC, 0xAD678846, 0xDA60B8D0, 0x44042D73, 0x33031DE5,
    0xAA0A4C5F, 0xDD0D7822, 0x3B6E20C8, 0x4C69105E, 0xD56041E4, 0xA2677172,
    0x3C03E4D1, 0x4B04D447, 0xD20D85FD, 0xA50AB56B, 0x35B5A8FA, 0x42B2986C,
    0xDBBBB9D6, 0xACBCB9C0, 0x32D86CE3, 0x45DF5C75, 0xDCD60DCF, 0xABD13D59,
    0x26D930AC, 0x50DE003A, 0xC8D75180, 0xBFD06116, 0x21B4F0B5, 0x56B3C423,
    0xCFBA9599, 0xB8BDA50F, 0x2802B89E, 0x5F058808, 0xC60CD9B2, 0xB10BE924,
    0x2F6F7C87, 0x58684C11, 0xC1611DAB, 0xB6662D3D, 0x76DC4190, 0x01DB7106,
    0x98D220BC, 0xEFD5102A, 0x71B18589, 0x06B6B51F, 0x9FBFE4A5, 0xE8B8D433,
    0x7807C9A2, 0x0F00F934, 0x9609A88E, 0xE10E9818, 0x7F6A0863, 0x086D3D2D,
    0x91646C97, 0xE6635C01, 0x6B6B51F4, 0x1C6C6162, 0x856530D8, 0xF262004E,
    0x6C0695ED, 0x1B01A57B, 0x8208F4C1, 0xF50FC457, 0x65B0D9C6, 0x12B7E950,
    0x8BBEB8EA, 0xFCB9887C, 0x62DD1DDF, 0x15DA2D49, 0x8CD37CF3, 0xFBD44C65,
    0x4DB26158, 0x3AB551CE, 0xA3BC0074, 0xD4BB30E2, 0x4ADFA541, 0x3DD895D7,
    0xA4D1C46D, 0xD3D6F4DB, 0x4369E96A, 0x346ED9FC, 0xAD678846, 0xDA60B8D0,
    0x44042D73, 0x33031DE5, 0xAA0A4C5F, 0xDD0D7822, 0x3B6E20C8, 0x4C69105E,
    0xD56041E4, 0xA2677172, 0x3C03E4D1, 0x4B04D447, 0xD20D85FD, 0xA50AB56B,
    0x35B5A8FA, 0x42B2986C, 0xDBBBB9D6, 0xACBCB9C0, 0x32D86CE3, 0x45DF5C75,
    0xDCD60DCF, 0xABD13D59, 0x26D930AC, 0x50DE003A, 0xC8D75180, 0xBFD06116,
    0x21B4F0B5, 0x56B3C423, 0xCFBA9599, 0xB8BDA50F, 0x2802B89E, 0x5F058808,
    0xC60CD9B2, 0xB10BE924, 0x2F6F7C87, 0x58684C11, 0xC1611DAB, 0xB6662D3D,
    0x76DC4190, 0x01DB7106, 0x98D220BC, 0xEFD5102A, 0x71B18589, 0x06B6B51F,
    0x9FBFE4A5, 0xE8B8D433, 0x7807C9A2, 0x0F00F934, 0x9609A88E, 0xE10E9818,
    0x7F6A0863, 0x086D3D2D, 0x91646C97, 0xE6635C01
};

uint32_t crc32(const uint8_t* data, size_t len) {
    uint32_t crc = 0xFFFFFFFF;
    for (size_t i = 0; i < len; ++i) {
        crc = crc32_table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFF;
}

template <typename T>
void writeLE(uint8_t* buf, T val) {
    std::memcpy(buf, &val, sizeof(T));
}

template <typename T>
T readLE(const uint8_t* buf) {
    T val;
    std::memcpy(&val, buf, sizeof(T));
    return val;
}

void writeToFd(int fd, const void* data, size_t len) {
    const uint8_t* ptr = static_cast<const uint8_t*>(data);
    size_t written = 0;
    while (written < len) {
        ssize_t n = ::write(fd, ptr + written, len - written);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) throw std::runtime_error("Manifest: write failed");
        written += static_cast<size_t>(n);
    }
}

void syncFd(int fd, const char* description) {
    int result;
    do { result = ::fsync(fd); } while (result < 0 && errno == EINTR);
    if (result < 0) {
        throw std::runtime_error(std::string(description) + ": " + std::strerror(errno));
    }
}

// Minimum record size: magic(4) + type(1) + nameLen(4) + CRC(4) = 13
static constexpr size_t kMinRecordSize = 13;

}  // namespace

// ══════════════════════════════════════════════
// Construction
// ══════════════════════════════════════════════

Manifest::Manifest(const std::string& path) : path_(path) {
    // Replay existing manifest to build active set
    if (std::filesystem::exists(path)) {
        active_ = readManifest(path, true);
    }

    // Open for append
    fd_ = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd_ < 0) {
        throw std::runtime_error("Manifest: cannot open " + path);
    }

    spdlog::info("Manifest: opened '{}' — {} active SSTables", path, active_.size());
}

Manifest::~Manifest() {
    if (fd_ >= 0) ::close(fd_);
}

// ══════════════════════════════════════════════
// CRC Computation
// ══════════════════════════════════════════════

uint32_t Manifest::computeCRC(RecordType type, std::string_view filename) {
    // CRC covers: magic(4) + type(1) + nameLen(4) + filename(N)
    size_t payloadSize = 4 + 1 + 4 + filename.size();
    std::vector<uint8_t> buf(payloadSize);
    uint8_t* p = buf.data();

    writeLE(p, kManifestMagic);                                  p += 4;
    *p = static_cast<uint8_t>(type);                             p += 1;
    writeLE(p, static_cast<uint32_t>(filename.size()));          p += 4;
    std::memcpy(p, filename.data(), filename.size());

    return crc32(buf.data(), buf.size());
}

// ══════════════════════════════════════════════
// Append Record
// ══════════════════════════════════════════════

void Manifest::appendRecord(RecordType type, std::string_view filename) {
    uint32_t crcVal = computeCRC(type, filename);

    // Build record: magic(4) + type(1) + nameLen(4) + filename(N) + CRC(4)
    size_t recordSize = kMinRecordSize + filename.size();
    std::vector<uint8_t> buf(recordSize);
    uint8_t* p = buf.data();

    writeLE(p, kManifestMagic);                                  p += 4;
    *p = static_cast<uint8_t>(type);                             p += 1;
    writeLE(p, static_cast<uint32_t>(filename.size()));          p += 4;
    std::memcpy(p, filename.data(), filename.size());            p += filename.size();
    writeLE(p, crcVal);

    writeToFd(fd_, buf.data(), buf.size());
    syncFd(fd_, "Manifest: file fsync failed");
}

// ══════════════════════════════════════════════
// Add / Remove SSTable
// ══════════════════════════════════════════════

void Manifest::addSSTable(std::string_view filename) {
    appendRecord(RecordType::ADD_SST, filename);
    active_.insert(std::string(filename));
    spdlog::debug("Manifest: ADD '{}'", filename);
}

void Manifest::removeSSTable(std::string_view filename) {
    appendRecord(RecordType::REMOVE_SST, filename);
    active_.erase(std::string(filename));
    spdlog::debug("Manifest: REMOVE '{}'", filename);
}

void Manifest::replaceActiveSet(const std::set<std::string>& filenames) {
    const auto parent = std::filesystem::path(path_).parent_path();
    const std::string directory = parent.empty() ? "." : parent.string();
    std::string temporary = path_ + ".tmp.XXXXXX";
    const int tempFd = ::mkstemp(temporary.data());
    if (tempFd < 0) {
        throw std::runtime_error("Manifest: cannot create snapshot: " +
                                 std::string(std::strerror(errno)));
    }
    ::close(tempFd);

    try {
        Manifest snapshot(temporary);
        for (const auto& filename : filenames) snapshot.addSSTable(filename);
        // An empty snapshot has no records to sync, but still needs a durable inode.
        if (filenames.empty()) syncFd(snapshot.fd_, "Manifest: snapshot fsync failed");
        if (::rename(temporary.c_str(), path_.c_str()) != 0) {
            throw std::runtime_error("Manifest: cannot publish snapshot: " +
                                     std::string(std::strerror(errno)));
        }
        // Keep the descriptor pointed at the new name, even if the directory sync fails.
        std::swap(fd_, snapshot.fd_);
        active_.swap(snapshot.active_);
        fsyncDirectory(directory);
    } catch (...) {
        ::unlink(temporary.c_str());
        throw;
    }
}

// ══════════════════════════════════════════════
// Replay
// ══════════════════════════════════════════════

std::set<std::string> Manifest::replay(const std::string& path) {
    return readManifest(path, false);
}

std::set<std::string> Manifest::readManifest(const std::string& path, bool strict) {
    std::set<std::string> active;
    struct ReadFd {
        int value;
        ~ReadFd() { if (value >= 0) ::close(value); }
    } fd{::open(path.c_str(), O_RDONLY | O_CLOEXEC)};
    if (fd.value < 0) {
        if (!strict && errno == ENOENT) return active;
        throw std::runtime_error("Manifest: cannot read " + path);
    }
    struct stat st {};
    if (::fstat(fd.value, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
        throw std::runtime_error("Manifest: cannot determine a regular file size for " + path);
    }
    std::vector<uint8_t> fileData(static_cast<size_t>(st.st_size));
    size_t totalRead = 0;
    while (totalRead < fileData.size()) {
        const ssize_t n = ::read(fd.value, fileData.data() + totalRead, fileData.size() - totalRead);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) throw std::runtime_error("Manifest: could not read the entire file " + path);
        totalRead += static_cast<size_t>(n);
    }

    size_t pos = 0;
    size_t totalSize = totalRead;
    int recordCount = 0;

    while (totalSize - pos >= kMinRecordSize) {
        const uint8_t* p = fileData.data() + pos;

        // Read magic
        uint32_t magic = readLE<uint32_t>(p); p += 4;
        if (magic != kManifestMagic) {
            spdlog::warn("Manifest: invalid magic at offset {} — stopping replay", pos);
            break;
        }

        // Read type
        auto type = static_cast<RecordType>(*p); p += 1;
        if (type != RecordType::ADD_SST && type != RecordType::REMOVE_SST) {
            spdlog::warn("Manifest: unknown record type {} at offset {}", 
                         static_cast<int>(type), pos);
            break;
        }

        // Read name length
        uint32_t nameLen = readLE<uint32_t>(p); p += 4;

        // Bounds check: need nameLen + 4 (CRC) more bytes
        if (nameLen > totalSize - pos - kMinRecordSize) {
            spdlog::warn("Manifest: truncated record at offset {} — stopping replay", pos);
            break;
        }

        // Read filename
        std::string filename(reinterpret_cast<const char*>(p), nameLen);
        p += nameLen;

        // Read CRC
        uint32_t storedCRC = readLE<uint32_t>(p);

        // Verify CRC
        uint32_t expectedCRC = computeCRC(type, filename);
        if (storedCRC != expectedCRC) {
            spdlog::warn("Manifest: CRC mismatch at offset {} (stored={:08X}, expected={:08X}) "
                         "— stopping replay", pos, storedCRC, expectedCRC);
            break;
        }

        // Apply record
        if (type == RecordType::ADD_SST) {
            active.insert(filename);
        } else {
            active.erase(filename);
        }

        ++recordCount;
        pos += kMinRecordSize + nameLen;
    }

    if (strict && pos != totalSize) {
        throw std::runtime_error("Manifest: invalid or incomplete metadata in " + path);
    }
    spdlog::info("Manifest: replayed {} records — {} active SSTables",
                 recordCount, active.size());
    return active;
}

// ══════════════════════════════════════════════
// Directory fsync
// ══════════════════════════════════════════════

void Manifest::fsyncDirectory(const std::string& dirPath) {
    const int dirfd = ::open(dirPath.c_str(), O_RDONLY | O_DIRECTORY);
    if (dirfd < 0) {
        throw std::runtime_error("Manifest: cannot open directory for fsync: " +
                                 std::string(std::strerror(errno)));
    }
    try {
        syncFd(dirfd, "Manifest: directory fsync failed");
    } catch (...) {
        ::close(dirfd);
        throw;
    }
    ::close(dirfd);
}

}  // namespace ignis
