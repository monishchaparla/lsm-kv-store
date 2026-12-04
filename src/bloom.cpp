#include "bloom.h"

#include <algorithm>

namespace lsm {

uint64_t BloomHash(std::string_view key) {
  uint64_t h = 14695981039346656037ull;
  for (unsigned char c : key) {
    h ^= c;
    h *= 1099511628211ull;
  }
  h ^= h >> 33;
  h *= 0xff51afd7ed558ccdull;
  h ^= h >> 33;
  h *= 0xc4ceb9fe1a85ec53ull;
  h ^= h >> 33;
  return h;
}

std::string BuildBloomFilter(const std::vector<uint64_t>& key_hashes, int bits_per_key) {
  if (bits_per_key <= 0) return {};
  // k = bits_per_key * ln 2 minimizes the false-positive rate.
  int k = std::clamp(static_cast<int>(bits_per_key * 0.69), 1, 30);
  size_t bits = std::max<size_t>(64, key_hashes.size() * static_cast<size_t>(bits_per_key));
  size_t bytes = (bits + 7) / 8;
  bits = bytes * 8;
  std::string f(bytes, '\0');
  for (uint64_t h : key_hashes) {
    uint64_t delta = (h >> 32) | 1;  // double hashing: probe i at h + i*delta
    for (int i = 0; i < k; ++i) {
      size_t bit = static_cast<size_t>(h % bits);
      f[bit / 8] = static_cast<char>(f[bit / 8] | (1 << (bit % 8)));
      h += delta;
    }
  }
  f.push_back(static_cast<char>(k));
  return f;
}

bool BloomMayContain(std::string_view filter, uint64_t h) {
  if (filter.size() < 2) return true;
  int k = static_cast<unsigned char>(filter.back());
  size_t bits = (filter.size() - 1) * 8;
  uint64_t delta = (h >> 32) | 1;
  for (int i = 0; i < k; ++i) {
    size_t bit = static_cast<size_t>(h % bits);
    if ((filter[bit / 8] & (1 << (bit % 8))) == 0) return false;
    h += delta;
  }
  return true;
}

}  // namespace lsm
