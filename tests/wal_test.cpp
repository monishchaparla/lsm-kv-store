#include "wal.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <vector>

#include "file_util.h"
#include "test_util.h"

namespace fs = std::filesystem;

namespace lsm {
namespace {

struct Rec {
  ValueType type;
  uint64_t seq;
  std::string key, value;
  bool operator==(const Rec&) const = default;
};

std::vector<Rec> Sample() {
  std::vector<Rec> v;
  for (int i = 0; i < 20; ++i) {
    bool del = i % 4 == 3;
    v.push_back({del ? ValueType::kDelete : ValueType::kPut, uint64_t(i + 1),
                 "key" + std::to_string(i), del ? "" : std::string(size_t(i * 3), char('a' + i))});
  }
  return v;
}

std::string WriteSample(const std::string& dir, std::vector<size_t>* ends) {
  std::string path = (fs::path(dir) / "w.log").string();
  std::unique_ptr<WalWriter> w;
  EXPECT_TRUE(WalWriter::Open(path, false, &w).ok());
  for (const Rec& r : Sample()) {
    EXPECT_TRUE(w->Append(r.type, r.seq, r.key, r.value).ok());
    ends->push_back(w->BytesWritten());
  }
  return path;
}

std::vector<Rec> ReadAll(const std::string& path, bool truncate, WalReadResult* res) {
  std::vector<Rec> got;
  Status s = ReadWal(
      path, truncate,
      [&](const WalRecord& r) {
        got.push_back({r.type, r.seq, std::string(r.key), std::string(r.value)});
      },
      res);
  EXPECT_TRUE(s.ok()) << s.ToString();
  return got;
}

void WriteBytes(const std::string& path, const std::string& data) {
  std::ofstream(path, std::ios::binary | std::ios::trunc)
      .write(data.data(), std::streamsize(data.size()));
}

}  // namespace

TEST(Wal, RoundTrip) {
  test::TempDir dir;
  std::vector<size_t> ends;
  std::string path = WriteSample(dir.path(), &ends);
  WalReadResult res;
  EXPECT_EQ(ReadAll(path, false, &res), Sample());
  EXPECT_TRUE(res.stop_reason.empty());
  EXPECT_EQ(res.good_bytes, ends.back());
}

TEST(Wal, AppendAfterReopenContinues) {
  test::TempDir dir;
  std::vector<size_t> ends;
  std::string path = WriteSample(dir.path(), &ends);
  {
    std::unique_ptr<WalWriter> w;
    ASSERT_TRUE(WalWriter::Open(path, true, &w).ok());
    ASSERT_TRUE(w->Append(ValueType::kPut, 99, "z", "last").ok());
  }
  WalReadResult res;
  auto got = ReadAll(path, false, &res);
  ASSERT_EQ(got.size(), Sample().size() + 1);
  EXPECT_EQ(got.back(), (Rec{ValueType::kPut, 99, "z", "last"}));
}

// Cutting the file at every offset must deliver exactly the records that fit, then shorten the
// file to the last good record.
TEST(Wal, TruncateAtEveryOffset) {
  test::TempDir dir;
  std::vector<size_t> ends;
  std::string path = WriteSample(dir.path(), &ends);
  std::string full;
  ASSERT_TRUE(ReadFileToString(path, &full).ok());
  auto expected_all = Sample();
  for (size_t cut = 0; cut <= full.size(); ++cut) {
    WriteBytes(path, full.substr(0, cut));
    size_t fit = 0;
    while (fit < ends.size() && ends[fit] <= cut) ++fit;
    WalReadResult res;
    auto got = ReadAll(path, true, &res);
    ASSERT_EQ(got.size(), fit) << "cut=" << cut;
    EXPECT_TRUE(std::equal(got.begin(), got.end(), expected_all.begin()));
    size_t good = fit == 0 ? 0 : ends[fit - 1];
    EXPECT_EQ(res.good_bytes, good);
    EXPECT_EQ(res.stop_reason.empty(), good == cut) << "cut=" << cut;
    EXPECT_EQ(fs::file_size(path), good) << "file not cut back to last good record";
  }
}

// Flipping any byte must stop replay at the damaged record and never deliver it.
TEST(Wal, FlipEveryByte) {
  test::TempDir dir;
  std::vector<size_t> ends;
  std::string path = WriteSample(dir.path(), &ends);
  std::string full;
  ASSERT_TRUE(ReadFileToString(path, &full).ok());
  auto expected_all = Sample();
  for (size_t pos = 0; pos < full.size(); ++pos) {
    std::string bad = full;
    bad[pos] = static_cast<char>(bad[pos] ^ 0x5A);
    WriteBytes(path, bad);
    size_t damaged = 0;
    while (ends[damaged] <= pos) ++damaged;
    WalReadResult res;
    auto got = ReadAll(path, false, &res);
    ASSERT_EQ(got.size(), damaged) << "pos=" << pos;
    EXPECT_TRUE(std::equal(got.begin(), got.end(), expected_all.begin()));
    EXPECT_FALSE(res.stop_reason.empty());
  }
}

TEST(Wal, MissingFileIsIOError) {
  WalReadResult res;
  Status s = ReadWal("/definitely/not/here.log", false, [](const WalRecord&) {}, &res);
  EXPECT_TRUE(s.IsIOError());
}

}  // namespace lsm
