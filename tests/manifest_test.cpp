#include "manifest.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>

#include "file_util.h"
#include "test_util.h"

namespace fs = std::filesystem;

namespace lsm {
namespace {

VersionEdit AddEdit(uint64_t id, int level) {
  VersionEdit e;
  e.added.push_back(FileMeta{level, id, 100 + id, "a" + std::to_string(id), "z" + std::to_string(id)});
  e.next_file_id = id + 1;
  return e;
}

void WriteBytes(const std::string& path, const std::string& data) {
  std::ofstream(path, std::ios::binary | std::ios::trunc)
      .write(data.data(), std::streamsize(data.size()));
}

}  // namespace

TEST(Manifest, EditRoundTrip) {
  VersionEdit e = AddEdit(7, 2);
  e.removed = {3, 4};
  e.log_number = 9;
  e.last_seq = 12345;
  VersionEdit d;
  ASSERT_TRUE(d.Decode(e.Encode()));
  EXPECT_EQ(d.added, e.added);
  EXPECT_EQ(d.removed, e.removed);
  EXPECT_EQ(d.log_number, e.log_number);
  EXPECT_EQ(d.next_file_id, e.next_file_id);
  EXPECT_EQ(d.last_seq, e.last_seq);
  EXPECT_FALSE(d.Decode(std::string("\x09", 1)));  // unknown tag
}

TEST(Manifest, NewDirectoryHasNoManifest) {
  test::TempDir dir;
  ManifestState st;
  bool exists = true;
  ASSERT_TRUE(RecoverManifest(dir.path(), &st, &exists).ok());
  EXPECT_FALSE(exists);
}

TEST(Manifest, RecoverAppliesEditsInOrder) {
  test::TempDir dir;
  ManifestState st;
  st.next_file_id = 5;
  std::unique_ptr<ManifestWriter> w;
  ASSERT_TRUE(InstallNewManifest(dir.path(), 4, st, &w).ok());
  ASSERT_TRUE(w->Append(AddEdit(5, 0)).ok());
  ASSERT_TRUE(w->Append(AddEdit(6, 0)).ok());
  VersionEdit rm;
  rm.removed = {5};
  ASSERT_TRUE(w->Append(rm).ok());
  w.reset();

  ManifestState got;
  bool exists = false;
  ASSERT_TRUE(RecoverManifest(dir.path(), &got, &exists).ok());
  EXPECT_TRUE(exists);
  ASSERT_EQ(got.files.size(), 1u);
  EXPECT_EQ(got.files.begin()->first, 6u);
  EXPECT_EQ(got.next_file_id, 7u);
}

TEST(Manifest, TornTailIgnoredMiddleCorruptionReported) {
  test::TempDir dir;
  std::unique_ptr<ManifestWriter> w;
  ASSERT_TRUE(InstallNewManifest(dir.path(), 1, ManifestState{}, &w).ok());
  ASSERT_TRUE(w->Append(AddEdit(2, 0)).ok());
  ASSERT_TRUE(w->Append(AddEdit(3, 0)).ok());
  std::string path = (fs::path(dir.path()) / w->name()).string();
  w.reset();
  std::string full;
  ASSERT_TRUE(ReadFileToString(path, &full).ok());
  size_t rec = AddEdit(3, 0).Encode().size() + 8;

  // Cut inside the last record: recovery keeps the first two records only.
  WriteBytes(path, full.substr(0, full.size() - rec / 2));
  ManifestState st;
  bool exists;
  ASSERT_TRUE(RecoverManifest(dir.path(), &st, &exists).ok());
  EXPECT_EQ(st.files.count(2), 1u);
  EXPECT_EQ(st.files.count(3), 0u);

  // Damage the middle record: that is real corruption, not a torn write.
  std::string bad = full;
  bad[full.size() - rec - 3] ^= 0x10;
  WriteBytes(path, bad);
  EXPECT_TRUE(RecoverManifest(dir.path(), &st, &exists).IsCorruption());
}

TEST(Manifest, CurrentMustNameAManifest) {
  test::TempDir dir;
  WriteBytes((fs::path(dir.path()) / "CURRENT").string(), "../etc/passwd\n");
  ManifestState st;
  bool exists;
  EXPECT_TRUE(RecoverManifest(dir.path(), &st, &exists).IsCorruption());
}

}  // namespace lsm
