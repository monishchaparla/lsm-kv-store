#include "sstable.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>

#include "file_util.h"
#include "test_util.h"

namespace fs = std::filesystem;

namespace lsm {
namespace {

std::string Key(int i) {
  char b[16];
  std::snprintf(b, sizeof(b), "k%06d", i);
  return b;
}

// Even keys 0..2*(n-1); every 10th is a tombstone.
std::string BuildTable(const std::string& dir, int n, int bloom_bits = 10) {
  std::string path = (fs::path(dir) / "000001.sst").string();
  TableBuilder b(path, 256, bloom_bits);
  EXPECT_TRUE(b.Open().ok());
  for (int i = 0; i < n; ++i) {
    bool del = i % 10 == 9;
    EXPECT_TRUE(b.Add(Key(2 * i), uint64_t(i + 1), del ? ValueType::kDelete : ValueType::kPut,
                      del ? "" : "v" + std::to_string(i))
                    .ok());
  }
  EXPECT_TRUE(b.Finish().ok());
  return path;
}

void WriteBytes(const std::string& path, const std::string& data) {
  std::ofstream(path, std::ios::binary | std::ios::trunc)
      .write(data.data(), std::streamsize(data.size()));
}

}  // namespace

TEST(SSTable, RoundTripLookupsAndBounds) {
  test::TempDir dir;
  ReadCounters rc;
  std::string path = BuildTable(dir.path(), 1000);
  std::shared_ptr<Table> t;
  ASSERT_TRUE(Table::Open(path, 1, &rc, &t).ok());
  EXPECT_EQ(t->meta().smallest, Key(0));
  EXPECT_EQ(t->meta().largest, Key(1998));
  for (int i = 0; i < 1000; ++i) {
    bool found = false;
    Entry e;
    ASSERT_TRUE(t->Get(Key(2 * i), &found, &e).ok());
    ASSERT_TRUE(found) << i;
    EXPECT_EQ(e.seq, uint64_t(i + 1));
    if (i % 10 == 9) {
      EXPECT_EQ(e.type, ValueType::kDelete);
    } else {
      EXPECT_EQ(e.value, "v" + std::to_string(i));
    }
    ASSERT_TRUE(t->Get(Key(2 * i + 1), &found, &e).ok());  // odd keys are absent
    EXPECT_FALSE(found);
  }
  bool found = true;
  Entry e;
  ASSERT_TRUE(t->Get("a", &found, &e).ok());  // before the first key
  EXPECT_FALSE(found);
  ASSERT_TRUE(t->Get("z", &found, &e).ok());  // after the last key
  EXPECT_FALSE(found);
  // Absent keys are mostly answered by the Bloom filter without a block read.
  EXPECT_GT(rc.bloom_skips.load(), 950u);
}

TEST(SSTable, IteratorAndSeek) {
  test::TempDir dir;
  ReadCounters rc;
  std::shared_ptr<Table> t;
  ASSERT_TRUE(Table::Open(BuildTable(dir.path(), 500), 1, &rc, &t).ok());
  auto it = t->NewIterator();
  int n = 0;
  for (it->SeekToFirst(); it->Valid(); it->Next()) {
    ASSERT_EQ(it->key(), Key(2 * n));
    ++n;
  }
  EXPECT_TRUE(it->status().ok());
  EXPECT_EQ(n, 500);
  it->Seek(Key(301));  // between keys: lands on the next one
  ASSERT_TRUE(it->Valid());
  EXPECT_EQ(it->key(), Key(302));
  it->Seek(Key(998));
  ASSERT_TRUE(it->Valid());
  EXPECT_EQ(it->key(), Key(998));
  it->Seek("zzz");
  EXPECT_FALSE(it->Valid());
}

TEST(SSTable, RejectsOutOfOrderKeys) {
  test::TempDir dir;
  TableBuilder b((fs::path(dir.path()) / "x.sst").string(), 256, 10);
  ASSERT_TRUE(b.Open().ok());
  ASSERT_TRUE(b.Add("b", 1, ValueType::kPut, "").ok());
  EXPECT_FALSE(b.Add("a", 2, ValueType::kPut, "").ok());
  EXPECT_FALSE(b.Add("b", 3, ValueType::kPut, "").ok());
}

TEST(SSTable, CorruptedDataBlockIsReported) {
  test::TempDir dir;
  std::string path = BuildTable(dir.path(), 300);
  std::string data;
  ASSERT_TRUE(ReadFileToString(path, &data).ok());
  data[10] ^= 0x40;  // inside the first data block
  WriteBytes(path, data);
  ReadCounters rc;
  std::shared_ptr<Table> t;
  ASSERT_TRUE(Table::Open(path, 1, &rc, &t).ok());  // open reads footer/index/bloom/last block
  bool found = false;
  Entry e;
  EXPECT_TRUE(t->Get(Key(0), &found, &e).IsCorruption());
  auto it = t->NewIterator();
  it->SeekToFirst();
  EXPECT_FALSE(it->Valid());
  EXPECT_TRUE(it->status().IsCorruption());
}

TEST(SSTable, CorruptedOrTruncatedFooterIsReported) {
  test::TempDir dir;
  std::string path = BuildTable(dir.path(), 50);
  std::string full;
  ASSERT_TRUE(ReadFileToString(path, &full).ok());
  ReadCounters rc;
  for (size_t i = full.size() - kFooterBytes; i < full.size(); ++i) {
    std::string bad = full;
    bad[i] ^= 0x01;
    WriteBytes(path, bad);
    std::shared_ptr<Table> t;
    EXPECT_TRUE(Table::Open(path, 1, &rc, &t).IsCorruption()) << "byte " << i;
  }
  for (size_t cut = 0; cut < full.size(); ++cut) {
    WriteBytes(path, full.substr(0, cut));
    std::shared_ptr<Table> t;
    Status s = Table::Open(path, 1, &rc, &t);
    EXPECT_FALSE(s.ok()) << "cut " << cut;
  }
}

// Whatever byte is damaged, a lookup returns the right answer or an error, never wrong data.
TEST(SSTable, FlipEveryByteNeverReturnsWrongData) {
  test::TempDir dir;
  std::string path = BuildTable(dir.path(), 40);
  std::string full;
  ASSERT_TRUE(ReadFileToString(path, &full).ok());
  ReadCounters rc;
  for (size_t pos = 0; pos < full.size(); ++pos) {
    std::string bad = full;
    bad[pos] = static_cast<char>(bad[pos] ^ 0x21);
    WriteBytes(path, bad);
    std::shared_ptr<Table> t;
    if (!Table::Open(path, 1, &rc, &t).ok()) continue;
    for (int i = 0; i < 40; ++i) {
      bool found = false;
      Entry e;
      Status s = t->Get(Key(2 * i), &found, &e);
      if (!s.ok()) {
        EXPECT_TRUE(s.IsCorruption()) << s.ToString();
        continue;
      }
      ASSERT_TRUE(found) << "pos " << pos << " key " << i;  // no false negative either
      if (i % 10 != 9) {
        EXPECT_EQ(e.value, "v" + std::to_string(i)) << "pos " << pos;
      }
    }
  }
}

}  // namespace lsm
