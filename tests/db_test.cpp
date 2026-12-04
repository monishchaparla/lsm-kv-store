#include "lsm/db.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <map>

#include "file_util.h"
#include "test_util.h"

namespace fs = std::filesystem;

namespace lsm {
namespace {

std::unique_ptr<DB> OpenDB(const std::string& dir, Options opts = {}) {
  std::unique_ptr<DB> db;
  Status s = DB::Open(opts, dir, &db);
  EXPECT_TRUE(s.ok()) << s.ToString();
  return db;
}

std::string GetOr(DB* db, const std::string& k, const std::string& missing = "<missing>") {
  std::string v;
  Status s = db->Get(k, &v);
  if (s.IsNotFound()) return missing;
  EXPECT_TRUE(s.ok()) << s.ToString();
  return v;
}

std::vector<std::string> LogFiles(const std::string& dir) {
  std::vector<std::string> out;
  for (const auto& e : fs::directory_iterator(dir)) {
    if (e.path().extension() == ".log") out.push_back(e.path().string());
  }
  return out;
}

std::map<std::string, std::string> ScanAll(DB* db) {
  std::map<std::string, std::string> got;
  Status s = db->Scan("", "", [&](std::string_view k, std::string_view v) {
    got.emplace(k, v);
    return true;
  });
  EXPECT_TRUE(s.ok()) << s.ToString();
  return got;
}

}  // namespace

TEST(DB, PutGetDelete) {
  test::TempDir dir;
  auto db = OpenDB(dir.path());
  ASSERT_TRUE(db->Put("a", "1").ok());
  ASSERT_TRUE(db->Put("b", "2").ok());
  ASSERT_TRUE(db->Put("a", "3").ok());
  EXPECT_EQ(GetOr(db.get(), "a"), "3");
  EXPECT_EQ(GetOr(db.get(), "b"), "2");
  ASSERT_TRUE(db->Delete("a").ok());
  EXPECT_EQ(GetOr(db.get(), "a"), "<missing>");
  EXPECT_EQ(GetOr(db.get(), "zz"), "<missing>");
}

TEST(DB, EmptyKeyAndBinaryValues) {
  test::TempDir dir;
  std::string bin("\0\x01\xff\n", 4);
  {
    auto db = OpenDB(dir.path());
    ASSERT_TRUE(db->Put("", "empty-key").ok());
    ASSERT_TRUE(db->Put(bin, bin).ok());
  }
  auto db = OpenDB(dir.path());
  EXPECT_EQ(GetOr(db.get(), ""), "empty-key");
  EXPECT_EQ(GetOr(db.get(), bin), bin);
}

TEST(DB, ScanRangeSkipsDeleted) {
  test::TempDir dir;
  auto db = OpenDB(dir.path());
  for (char c = 'a'; c <= 'f'; ++c) {
    ASSERT_TRUE(db->Put(std::string(1, c), std::string(1, c)).ok());
  }
  ASSERT_TRUE(db->Delete("c").ok());
  std::string seen;
  ASSERT_TRUE(db->Scan("b", "f", [&](std::string_view k, std::string_view) {
                  seen += k;
                  return true;
                }).ok());
  EXPECT_EQ(seen, "bde");
  seen.clear();
  ASSERT_TRUE(db->Scan("", "", [&](std::string_view k, std::string_view) {
                  seen += k;
                  return seen.size() < 2;
                }).ok());
  EXPECT_EQ(seen, "ab");
}

TEST(DB, ReopenRestoresWritesAndDeletes) {
  test::TempDir dir;
  std::map<std::string, std::string> model;
  for (int round = 0; round < 3; ++round) {
    auto db = OpenDB(dir.path());
    for (int i = 0; i < 200; ++i) {
      std::string k = "k" + std::to_string((i * 31 + round) % 97);
      if (i % 5 == 0) {
        ASSERT_TRUE(db->Delete(k).ok());
        model.erase(k);
      } else {
        std::string v = "r" + std::to_string(round) + "i" + std::to_string(i);
        ASSERT_TRUE(db->Put(k, v).ok());
        model[k] = v;
      }
    }
  }
  auto db = OpenDB(dir.path());
  EXPECT_EQ(ScanAll(db.get()), model);
}

TEST(DB, CorruptWalStopsCleanlyAtDamagedRecord) {
  test::TempDir dir;
  {
    auto db = OpenDB(dir.path());
    for (int i = 0; i < 10; ++i) ASSERT_TRUE(db->Put("k" + std::to_string(i), "v").ok());
  }
  auto logs = LogFiles(dir.path());
  ASSERT_EQ(logs.size(), 1u);
  std::string data;
  ASSERT_TRUE(ReadFileToString(logs[0], &data).ok());
  size_t rec = data.size() / 10;  // records are equal-sized here
  data[rec * 6 + rec / 2] ^= 0x01;  // damage record 6
  std::ofstream(logs[0], std::ios::binary | std::ios::trunc)
      .write(data.data(), std::streamsize(data.size()));

  auto db = OpenDB(dir.path());
  for (int i = 0; i < 6; ++i) EXPECT_EQ(GetOr(db.get(), "k" + std::to_string(i)), "v") << i;
  for (int i = 6; i < 10; ++i) {
    EXPECT_EQ(GetOr(db.get(), "k" + std::to_string(i)), "<missing>") << i;
  }
  // New writes after recovery land after the last good record and survive another reopen.
  ASSERT_TRUE(db->Put("after", "x").ok());
  db.reset();
  db = OpenDB(dir.path());
  EXPECT_EQ(GetOr(db.get(), "after"), "x");
  EXPECT_EQ(GetOr(db.get(), "k5"), "v");
}

}  // namespace lsm
