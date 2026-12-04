#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace lsm {

// 64-bit hash of a key (FNV-1a followed by a murmur3 finalizer for avalanche).
uint64_t BloomHash(std::string_view key);

// Filter layout: bit array bytes, then one byte holding the probe count k.
// bits_per_key <= 0 yields an empty filter, which MayContain treats as "maybe".
std::string BuildBloomFilter(const std::vector<uint64_t>& key_hashes, int bits_per_key);

// False positives possible, false negatives never (for keys that were added).
bool BloomMayContain(std::string_view filter, uint64_t key_hash);

}  // namespace lsm
