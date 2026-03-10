#include "bloom.h"

#include <cstring>

namespace ignis {

// ══════════════════════════════════════════════
// Hash Functions
// ══════════════════════════════════════════════

// FNV-1a 32-bit
uint32_t BloomFilter::fnv1a(std::string_view key) {
    uint32_t h = 2166136261u;
    for (unsigned char c : key) {
        h ^= static_cast<uint32_t>(c);
        h *= 16777619u;
    }
    return h;
}

// DJB2 with salt to get an independent hash
uint32_t BloomFilter::djb2(std::string_view key) {
    uint32_t h = 5381u;
    for (unsigned char c : key) {
        h = ((h << 5) + h) ^ static_cast<uint32_t>(c);
    }
    // Mix in a salt to make it independent of FNV-1a
    h ^= 0xDEAD1234u;
    h ^= (h >> 13);
    h *= 0x45D9F3Bu;
    h ^= (h >> 15);
    return h;
}

// ══════════════════════════════════════════════
// Construction
// ══════════════════════════════════════════════

BloomFilter::BloomFilter(uint64_t numKeys) {
    // m = n * bitsPerKey, rounded up to a byte boundary
    uint64_t rawBits = numKeys * kBitsPerKey;
    if (rawBits < 64) rawBits = 64;  // Minimum filter size

    // Round up to multiple of 8
    numBits_ = (rawBits + 7) & ~7ULL;
    bits_.assign(numBits_ / 8, 0);
}

BloomFilter::BloomFilter(std::vector<uint8_t> bits, uint64_t numBits)
    : bits_(std::move(bits)), numBits_(numBits) {}

// ══════════════════════════════════════════════
// Hash Positions
// ══════════════════════════════════════════════

void BloomFilter::hashPositions(std::string_view key, uint32_t positions[]) const {
    uint32_t h1 = fnv1a(key);
    uint32_t h2 = djb2(key);

    // Ensure h2 is odd (avoids degenerate cycles in double hashing)
    // by making it always odd
    h2 = h2 | 1u;

    uint32_t m = static_cast<uint32_t>(numBits_);
    for (uint32_t i = 0; i < kNumHashes; ++i) {
        positions[i] = (h1 + i * h2) % m;
    }
}

// ══════════════════════════════════════════════
// Add / MightContain
// ══════════════════════════════════════════════

void BloomFilter::add(std::string_view key) {
    uint32_t positions[kNumHashes];
    hashPositions(key, positions);

    for (uint32_t i = 0; i < kNumHashes; ++i) {
        uint32_t pos = positions[i];
        bits_[pos / 8] |= static_cast<uint8_t>(1u << (pos % 8));
    }
}

bool BloomFilter::mightContain(std::string_view key) const {
    uint32_t positions[kNumHashes];
    hashPositions(key, positions);

    for (uint32_t i = 0; i < kNumHashes; ++i) {
        uint32_t pos = positions[i];
        if ((bits_[pos / 8] & static_cast<uint8_t>(1u << (pos % 8))) == 0) {
            return false;  // Definitely absent
        }
    }
    return true;  // Possibly present
}

}  // namespace ignis
