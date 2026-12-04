// Model-based randomized test: the engine and a std::map receive the same random operations,
// with random flushes, reopens and compactions mixed in, and must agree at every read.
#include <gtest/gtest.h>

#include <map>
#include <random>

#include "lsm/db.h"
#include "test_util.h"

namespace lsm {
namespace {

Options SmallOptions(bool background) {
  Options o;
  o.sync_every_write = false;
  o.memtable_bytes = 2048;
  o.block_bytes = 256;
  o.l0_compaction_trigger = 2;
  o.level1_bytes = 8 << 10;
  o.level_multiplier = 4;
  o.num_levels = 4;
  o.target_file_bytes = 2048;
  o.background_compaction = background;
  return o;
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

class ModelTest : public ::testing::TestWithParam<int> {};

TEST_P(ModelTest, AgreesWithStdMap) {
  const int seed = GetParam();
  std::mt19937 rng(static_cast<unsigned>(seed));
  const bool background = seed % 2 == 0;
  test::TempDir dir;
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(SmallOptions(background), dir.path(), &db).ok());
  std::map<std::string, std::string> model;

  auto rand_key = [&] { return "key" + std::to_string(rng() % 300); };
  for (int step = 0; step < 3000; ++step) {
    unsigned r = rng() % 1000;
    if (r < 500) {
      std::string k = rand_key();
      std::string v = "v" + std::to_string(step) + std::string(rng() % 40, 'p');
      ASSERT_TRUE(db->Put(k, v).ok());
      model[k] = v;
    } else if (r < 650) {
      std::string k = rand_key();
      ASSERT_TRUE(db->Delete(k).ok());
      model.erase(k);
    } else if (r < 980) {
      std::string k = rand_key(), v;
      Status s = db->Get(k, &v);
      auto it = model.find(k);
      if (it == model.end()) {
        ASSERT_TRUE(s.IsNotFound()) << "seed " << seed << " step " << step << " key " << k;
      } else {
        ASSERT_TRUE(s.ok()) << s.ToString() << " seed " << seed << " step " << step;
        ASSERT_EQ(v, it->second) << "seed " << seed << " step " << step;
      }
    } else if (r < 985) {
      ASSERT_TRUE(db->Flush().ok());
    } else if (r < 990) {
      db.reset();
      ASSERT_TRUE(DB::Open(SmallOptions(background), dir.path(), &db).ok());
    } else if (r < 995) {
      ASSERT_TRUE(db->WaitForCompactions().ok());
    } else if (r < 997) {
      ASSERT_TRUE(db->CompactAll().ok());
    } else {
      ASSERT_EQ(ScanAll(db.get()), model) << "seed " << seed << " step " << step;
    }
  }
  ASSERT_EQ(ScanAll(db.get()), model);
  db.reset();
  ASSERT_TRUE(DB::Open(SmallOptions(background), dir.path(), &db).ok());
  ASSERT_EQ(ScanAll(db.get()), model);
  ASSERT_TRUE(db->CompactAll().ok());
  ASSERT_EQ(ScanAll(db.get()), model);
}

INSTANTIATE_TEST_SUITE_P(Seeds, ModelTest, ::testing::Range(1, 11));

}  // namespace
}  // namespace lsm
