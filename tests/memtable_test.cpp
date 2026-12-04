#include "memtable.h"

#include <gtest/gtest.h>

namespace lsm {

TEST(MemTable, OrderedIteration) {
  MemTable m;
  m.Add(1, ValueType::kPut, "b", "2");
  m.Add(2, ValueType::kPut, "a", "1");
  m.Add(3, ValueType::kPut, "c", "3");
  std::string keys;
  for (const auto& [k, e] : m.entries()) keys += k;
  EXPECT_EQ(keys, "abc");
  EXPECT_EQ(m.MaxSeq(), 3u);
}

TEST(MemTable, OverwriteKeepsNewest) {
  MemTable m;
  m.Add(1, ValueType::kPut, "k", "old");
  m.Add(2, ValueType::kPut, "k", "new-value");
  const Entry* e = m.Find("k");
  ASSERT_NE(e, nullptr);
  EXPECT_EQ(e->value, "new-value");
  EXPECT_EQ(e->seq, 2u);
  EXPECT_EQ(m.Count(), 1u);
}

TEST(MemTable, DeleteLeavesTombstone) {
  MemTable m;
  m.Add(1, ValueType::kPut, "k", "v");
  m.Add(2, ValueType::kDelete, "k", "");
  const Entry* e = m.Find("k");
  ASSERT_NE(e, nullptr);
  EXPECT_EQ(e->type, ValueType::kDelete);
  EXPECT_EQ(m.Find("missing"), nullptr);
}

TEST(MemTable, ByteAccountingTracksOverwrites) {
  MemTable m;
  m.Add(1, ValueType::kPut, "k", std::string(100, 'x'));
  size_t big = m.ApproximateBytes();
  m.Add(2, ValueType::kPut, "k", "x");
  EXPECT_EQ(m.ApproximateBytes(), big - 99);
}

}  // namespace lsm
