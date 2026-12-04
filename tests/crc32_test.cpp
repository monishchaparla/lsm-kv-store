#include "crc32.h"

#include <gtest/gtest.h>

#include <string>

namespace lsm {

TEST(Crc32, KnownVectors) {
  EXPECT_EQ(Crc32(""), 0x00000000u);
  EXPECT_EQ(Crc32("a"), 0xE8B7BE43u);
  EXPECT_EQ(Crc32("123456789"), 0xCBF43926u);
  EXPECT_EQ(Crc32("The quick brown fox jumps over the lazy dog"), 0x414FA339u);
  EXPECT_EQ(Crc32(std::string(32, '\0')), 0x190A55ADu);
}

TEST(Crc32, ExtendMatchesWhole) {
  std::string a = "hello, ", b = "world";
  EXPECT_EQ(Crc32Extend(Crc32(a), b.data(), b.size()), Crc32(a + b));
}

TEST(Crc32, DetectsSingleBitFlip) {
  std::string s(100, 'q');
  uint32_t base = Crc32(s);
  for (size_t i = 0; i < s.size(); ++i) {
    for (int bit = 0; bit < 8; ++bit) {
      std::string t = s;
      t[i] = static_cast<char>(t[i] ^ (1 << bit));
      EXPECT_NE(Crc32(t), base);
    }
  }
}

}  // namespace lsm
