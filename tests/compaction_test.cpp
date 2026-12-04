// Flush, MANIFEST, Bloom filter and compaction behaviour through the public DB API.
#include <gtest/gtest.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <thread>

#include "file_util.h"
#include "lsm/db.h"
#include "test_util.h"

namespace fs = std::filesystem;

namespace lsm {
namespace {

Options Small() {
  Options o;
  o.sync_every_write = false;
  o.memtable_bytes = 4096;
  o.block_bytes = 512;
  o.l0_compaction_trigger = 3;
  o.level1_bytes = 16 << 10;
  o.level_multiplier = 4;
  o.num_levels = 4;
  o.target_file_bytes = 4096;
  o.background_compaction = false;
  return o;
}

std::string Key(int i) {
  char b[16];
  std::snprintf(b, sizeof(b), "key%06d", i);
  return b;
}

std::unique_ptr<DB> OpenDB(const std::string& dir, const Options& o) {
  std::unique_ptr<DB> db;
  Status s = DB::Open(o, dir, &db);
  EXPECT_TRUE(s.ok()) << s.ToString();
  return db;
}

std::string GetOr(DB* db, const std::string& k) {
  std::string v;
  Status s = db->Get(k, &v);
  if (s.IsNotFound()) return "<missing>";
  if (!s.ok()) return "<error " + s.ToString() + ">";
  return v;
}

int TotalTables(const Stats& s) {
  int n = 0;
  for (int c : s.tables_per_level) n += c;
  return n;
}

std::vector<std::string> FilesWithExt(const std::string& dir, const std::string& ext) {
  std::vector<std::string> out;
  for (const auto& e : fs::directory_iterator(dir)) {
    if (e.path().extension() == ext) out.push_back(e.path().string());
  }
  return out;
}

}  // namespace

TEST(Flush, FullMemtableFlushesAndReopenFindsTables) {
  test::TempDir dir;
  Options o = Small();
  {
    auto db = OpenDB(dir.path(), o);
    for (int i = 0; i < 400; ++i) ASSERT_TRUE(db->Put(Key(i), "value" + std::to_string(i)).ok());
    ASSERT_TRUE(db->Flush().ok());
    Stats st = db->GetStats();
    EXPECT_GE(st.flushes, 3u) << "4 KiB memtable should have filled several times";
    EXPECT_GT(TotalTables(st), 0);
    // Old WALs are deleted after their memtable is in a table: only the live WAL remains.
    EXPECT_EQ(FilesWithExt(dir.path(), ".log").size(), 1u);
    EXPECT_EQ(GetOr(db.get(), Key(123)), "value123");
  }
  auto db = OpenDB(dir.path(), o);
  Stats st = db->GetStats();
  EXPECT_GT(TotalTables(st), 0) << "MANIFEST must list the flushed tables";
  for (int i = 0; i < 400; ++i) ASSERT_EQ(GetOr(db.get(), Key(i)), "value" + std::to_string(i));
}

TEST(Flush, CorruptedTableIsReportedNotReadAsData) {
  test::TempDir dir;
  Options o = Small();
  o.memtable_bytes = 1 << 20;
  {
    auto db = OpenDB(dir.path(), o);
    for (int i = 0; i < 300; ++i) ASSERT_TRUE(db->Put(Key(i), "v" + std::to_string(i)).ok());
    ASSERT_TRUE(db->Flush().ok());
  }
  auto ssts = FilesWithExt(dir.path(), ".sst");
  ASSERT_EQ(ssts.size(), 1u);
  std::string data;
  ASSERT_TRUE(ReadFileToString(ssts[0], &data).ok());
  data[20] ^= 0x08;  // first data block
  std::ofstream(ssts[0], std::ios::binary | std::ios::trunc)
      .write(data.data(), std::streamsize(data.size()));

  auto db = OpenDB(dir.path(), o);
  std::string v;
  EXPECT_TRUE(db->Get(Key(0), &v).IsCorruption());
  EXPECT_EQ(GetOr(db.get(), Key(299)), "v299");  // other blocks still readable
  Status s = db->Scan("", "", [](std::string_view, std::string_view) { return true; });
  EXPECT_TRUE(s.IsCorruption());
}

TEST(Flush, CorruptedFooterFailsOpen) {
  test::TempDir dir;
  Options o = Small();
  {
    auto db = OpenDB(dir.path(), o);
    ASSERT_TRUE(db->Put("a", "1").ok());
    ASSERT_TRUE(db->Flush().ok());
  }
  auto ssts = FilesWithExt(dir.path(), ".sst");
  ASSERT_EQ(ssts.size(), 1u);
  std::string data;
  ASSERT_TRUE(ReadFileToString(ssts[0], &data).ok());
  data[data.size() - 5] ^= 0x01;
  std::ofstream(ssts[0], std::ios::binary | std::ios::trunc)
      .write(data.data(), std::streamsize(data.size()));
  std::unique_ptr<DB> db;
  EXPECT_TRUE(DB::Open(o, dir.path(), &db).IsCorruption());
}

TEST(ReadPath, DeletesHideOlderValuesAcrossTables) {
  test::TempDir dir;
  Options o = Small();
  auto db = OpenDB(dir.path(), o);
  ASSERT_TRUE(db->Put("k", "old").ok());
  ASSERT_TRUE(db->Put("other", "x").ok());
  ASSERT_TRUE(db->Flush().ok());
  ASSERT_TRUE(db->Delete("k").ok());
  ASSERT_TRUE(db->Flush().ok());
  EXPECT_EQ(db->GetStats().tables_per_level[0], 2);
  EXPECT_EQ(GetOr(db.get(), "k"), "<missing>");
  ASSERT_TRUE(db->Put("k", "new").ok());
  EXPECT_EQ(GetOr(db.get(), "k"), "new");  // memtable beats tables
  db.reset();
  db = OpenDB(dir.path(), o);
  EXPECT_EQ(GetOr(db.get(), "k"), "new");
  ASSERT_TRUE(db->Delete("k").ok());
  ASSERT_TRUE(db->Flush().ok());
  db.reset();
  db = OpenDB(dir.path(), o);
  EXPECT_EQ(GetOr(db.get(), "k"), "<missing>");
  EXPECT_EQ(GetOr(db.get(), "other"), "x");
}

// Two overlapping tables (even keys, odd keys). Lookups of absent keys inside their ranges must
// mostly be stopped by the filters, which the counters show.
TEST(ReadPath, BloomFiltersSkipTables) {
  for (int bits : {10, 0}) {
    test::TempDir dir;
    Options o = Small();
    o.memtable_bytes = 1 << 20;
    o.bloom_bits_per_key = bits;
    auto db = OpenDB(dir.path(), o);
    for (int i = 0; i < 2000; i += 2) ASSERT_TRUE(db->Put(Key(i), "e").ok());
    ASSERT_TRUE(db->Flush().ok());
    for (int i = 1; i < 2000; i += 2) ASSERT_TRUE(db->Put(Key(i), "o").ok());
    ASSERT_TRUE(db->Flush().ok());
    Stats before = db->GetStats();
    ASSERT_EQ(before.tables_per_level[0], 2);
    for (int i = 1; i <= 1000; ++i) {
      ASSERT_EQ(GetOr(db.get(), Key(i) + "x"), "<missing>");  // absent, inside both ranges
    }
    Stats after = db->GetStats();
    uint64_t probes = after.table_probes - before.table_probes;
    uint64_t skips = after.bloom_skips - before.bloom_skips;
    uint64_t reads = after.block_reads - before.block_reads;
    EXPECT_EQ(probes, 2000u);
    if (bits > 0) {
      EXPECT_GT(skips, 1900u) << "filters should reject almost every probe";
      EXPECT_LT(reads, 100u);
    } else {
      EXPECT_EQ(skips, 0u);
      EXPECT_EQ(reads, 2000u);
    }
  }
}

TEST(Compaction, KeepsLevel0Bounded) {
  test::TempDir dir;
  Options o = Small();
  o.background_compaction = true;
  auto db = OpenDB(dir.path(), o);
  for (int i = 0; i < 5000; ++i) {
    ASSERT_TRUE(db->Put(Key(i * 7919 % 5000), std::string(60, 'v')).ok());
  }
  ASSERT_TRUE(db->WaitForCompactions().ok());
  Stats st = db->GetStats();
  EXPECT_GT(st.compactions, 0u);
  EXPECT_LT(st.tables_per_level[0], o.l0_compaction_trigger);
  for (int i = 0; i < 5000; i += 37) EXPECT_EQ(GetOr(db.get(), Key(i)), std::string(60, 'v'));
}

TEST(Compaction, DropsOverwrittenData) {
  test::TempDir dir;
  Options o = Small();
  auto db = OpenDB(dir.path(), o);
  for (int round = 0; round < 20; ++round) {
    for (int i = 0; i < 100; ++i) {
      ASSERT_TRUE(db->Put(Key(i), "r" + std::to_string(round) + std::string(50, 'x')).ok());
    }
    ASSERT_TRUE(db->Flush().ok());
  }
  uint64_t before = db->GetStats().live_sst_bytes;
  ASSERT_TRUE(db->CompactAll().ok());
  Stats st = db->GetStats();
  EXPECT_LT(st.live_sst_bytes * 10, before) << "20 copies should shrink to about one";
  EXPECT_EQ(st.tables_per_level[0], 0);
  EXPECT_GT(st.tables_per_level[3], 0);
  for (int i = 0; i < 100; ++i) EXPECT_EQ(GetOr(db.get(), Key(i)), "r19" + std::string(50, 'x'));
}

TEST(Compaction, DropsTombstonesAtBottomLevel) {
  test::TempDir dir;
  Options o = Small();
  auto db = OpenDB(dir.path(), o);
  for (int i = 0; i < 300; ++i) ASSERT_TRUE(db->Put(Key(i), "v").ok());
  ASSERT_TRUE(db->Flush().ok());
  for (int i = 0; i < 300; ++i) ASSERT_TRUE(db->Delete(Key(i)).ok());
  ASSERT_TRUE(db->CompactAll().ok());
  Stats st = db->GetStats();
  EXPECT_EQ(TotalTables(st), 0) << "every entry was deleted, so nothing should remain";
  EXPECT_EQ(st.live_sst_bytes, 0u);
  EXPECT_EQ(GetOr(db.get(), Key(5)), "<missing>");
  db.reset();
  db = OpenDB(dir.path(), o);
  EXPECT_EQ(GetOr(db.get(), Key(5)), "<missing>");
}

// A tombstone compacted into a middle level must survive while older data sits below it.
TEST(Compaction, KeepsTombstoneAboveOlderData) {
  test::TempDir dir;
  Options o = Small();
  auto db = OpenDB(dir.path(), o);
  for (int i = 0; i < 200; ++i) ASSERT_TRUE(db->Put(Key(i), "old").ok());
  ASSERT_TRUE(db->CompactAll().ok());  // old values now at the bottom level
  ASSERT_TRUE(db->Delete(Key(7)).ok());
  for (int j = 0; j < o.l0_compaction_trigger; ++j) {
    ASSERT_TRUE(db->Put("filler" + std::to_string(j), "f").ok());
    ASSERT_TRUE(db->Flush().ok());
  }
  ASSERT_TRUE(db->WaitForCompactions().ok());  // L0 -> L1, not to the bottom
  Stats st = db->GetStats();
  EXPECT_GT(st.tables_per_level[1], 0);
  EXPECT_EQ(GetOr(db.get(), Key(7)), "<missing>");
  EXPECT_EQ(GetOr(db.get(), Key(8)), "old");
}

// Readers and writers run while the background thread flushes and compacts (run under TSan in CI).
TEST(Compaction, ConcurrentReadersAndWriters) {
  test::TempDir dir;
  Options o = Small();
  o.background_compaction = true;
  auto db = OpenDB(dir.path(), o);
  constexpr int kWriters = 3, kPerWriter = 1500;
  std::atomic<bool> failed{false};
  std::atomic<bool> stop{false};
  std::vector<std::thread> threads;
  for (int w = 0; w < kWriters; ++w) {
    threads.emplace_back([&, w] {
      for (int i = 0; i < kPerWriter; ++i) {
        std::string k = "w" + std::to_string(w) + "-" + Key(i);
        if (!db->Put(k, k).ok()) failed = true;
      }
    });
  }
  std::thread reader([&] {
    while (!stop) {
      for (int i = 0; i < kPerWriter; i += 101) {
        std::string k = "w0-" + Key(i), v;
        Status s = db->Get(k, &v);
        if (!(s.ok() && v == k) && !s.IsNotFound()) failed = true;
      }
      Status s = db->Scan("w1-", "w1-key000100", [](std::string_view, std::string_view) { return true; });
      if (!s.ok()) failed = true;
    }
  });
  for (auto& t : threads) t.join();
  stop = true;
  reader.join();
  ASSERT_FALSE(failed);
  ASSERT_TRUE(db->WaitForCompactions().ok());
  for (int w = 0; w < kWriters; ++w) {
    for (int i = 0; i < kPerWriter; i += 13) {
      std::string k = "w" + std::to_string(w) + "-" + Key(i);
      ASSERT_EQ(GetOr(db.get(), k), k);
    }
  }
  EXPECT_GT(db->GetStats().compactions, 0u);
}

}  // namespace lsm
