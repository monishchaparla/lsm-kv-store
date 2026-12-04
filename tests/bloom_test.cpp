#include "bloom.h"

#include <gtest/gtest.h>

#include <cstdio>

namespace lsm {

TEST(Bloom, NoFalseNegativesAndLowFalsePositiveRate) {
  std::vector<uint64_t> hashes;
  for (int i = 0; i < 10000; ++i) hashes.push_back(BloomHash("present-" + std::to_string(i)));
  std::string f = BuildBloomFilter(hashes, 10);
  for (uint64_t h : hashes) ASSERT_TRUE(BloomMayContain(f, h));

  int fp = 0;
  const int probes = 100000;
  for (int i = 0; i < probes; ++i) fp += BloomMayContain(f, BloomHash("absent-" + std::to_string(i)));
  double rate = static_cast<double>(fp) / probes;
  std::printf("bloom: 10 bits/key, measured false-positive rate %.4f\n", rate);
  EXPECT_LT(rate, 0.02);  // theory: ~0.008 at 10 bits/key, 6 probes
}

TEST(Bloom, DisabledFilterSaysMaybe) {
  std::string f = BuildBloomFilter({1, 2, 3}, 0);
  EXPECT_TRUE(f.empty());
  EXPECT_TRUE(BloomMayContain(f, BloomHash("anything")));
}

TEST(Bloom, EmptyKeySet) {
  std::string f = BuildBloomFilter({}, 10);
  EXPECT_FALSE(BloomMayContain(f, BloomHash("x")));
}

}  // namespace lsm
