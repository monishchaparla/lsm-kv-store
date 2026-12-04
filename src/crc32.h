#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lsm {

// CRC-32 (IEEE 802.3, reflected polynomial 0xEDB88320), the same as zlib's crc32().
// Extend(Crc32(a), b) == Crc32(a + b).
uint32_t Crc32Extend(uint32_t crc, const void* data, size_t n);
inline uint32_t Crc32(const void* data, size_t n) { return Crc32Extend(0, data, n); }
inline uint32_t Crc32(std::string_view s) { return Crc32(s.data(), s.size()); }

}  // namespace lsm
