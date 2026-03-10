#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace ignis {

// ══════════════════════════════════════════════
// Bloom Filter
// ══════════════════════════════════════════════
//
// Parameters:
//   Bits per key:    10
//   Hash functions:  7
//   Target FPR:      ~1%
//
// Double hashing: h1(k) + i*h2(k) mod m
//   h1 = FNV-1a 32-bit
//   h2 = DJB2 variant (seed-mixed)
//
// Storage: packed bit array (ceiling(m/8) bytes)
// ══════════════════════════════════════════════

class BloomFilter {
public:
    static constexpr uint32_t kBitsPerKey  = 10;
    static constexpr uint32_t kNumHashes   = 7;

    // Construct filter for expected `numKeys` entries
    explicit BloomFilter(uint64_t numKeys);

    // Construct from raw bit array (loaded from file)
    BloomFilter(std::vector<uint8_t> bits, uint64_t numBits);

    // Non-copyable
    BloomFilter(const BloomFilter&) = delete;
    BloomFilter& operator=(const BloomFilter&) = delete;

    // Movable
    BloomFilter(BloomFilter&&) noexcept = default;
    BloomFilter& operator=(BloomFilter&&) noexcept = default;

    // ── Operations ──

    // Add a key to the filter
    void add(std::string_view key);

    // Returns false if key is DEFINITELY absent
    // Returns true if key is POSSIBLY present (may be false positive)
    [[nodiscard]] bool mightContain(std::string_view key) const;

    // ── Serialization ──

    // Raw bit array (for writing to disk)
    [[nodiscard]] const std::vector<uint8_t>& bits() const { return bits_; }
    [[nodiscard]] uint64_t numBits() const { return numBits_; }

    // Size of serialized form in bytes: 8 (numBits) + ceil(numBits/8)
    [[nodiscard]] size_t serializedSize() const { return 8 + bits_.size(); }

private:
    // Compute the k bit positions for a key
    void hashPositions(std::string_view key, uint32_t positions[]) const;

    // Hash functions
    static uint32_t fnv1a(std::string_view key);
    static uint32_t djb2(std::string_view key);

    std::vector<uint8_t> bits_;   // Packed bit array
    uint64_t numBits_;            // Logical number of bits (m)
};

}  // namespace ignis
