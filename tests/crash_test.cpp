// Crash-injection tests: a child process runs a workload and dies at a named point; the test then
// reopens the database and checks that every acknowledged operation survived.
#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <set>

#include "fault.h"
#include "lsm/db.h"
#include "test_util.h"

namespace fs = std::filesystem;

namespace lsm {
namespace {

struct CrashCase {
  std::string point;
  int skip;
  int ops;
  size_t memtable_bytes;
};

void PrintTo(const CrashCase& c, std::ostream* os) { *os << c.point << "#" << c.skip; }

class CrashTest : public ::testing::TestWithParam<CrashCase> {};

TEST_P(CrashTest, AcknowledgedWritesSurvive) {
  const CrashCase& c = GetParam();
  test::TempDir dir;
  std::string db_dir = (fs::path(dir.path()) / "db").string();
  std::string ops_log = (fs::path(dir.path()) / "ops.txt").string();

  int rc = test::RunProcess(LSM_CRASH_HELPER,
                            {db_dir, c.point, std::to_string(c.skip), std::to_string(c.ops),
                             ops_log, std::to_string(c.memtable_bytes)});
  ASSERT_EQ(rc, fault::kCrashExitCode) << "crash point " << c.point << " was never reached";

  // Ops log: "B i" before op i, "A i" once acknowledged.
  int acked = -1, begun = -1;
  std::ifstream in(ops_log);
  std::string tag;
  int i;
  while (in >> tag >> i) (tag == "A" ? acked : begun) = i;
  // A background crash point can fire between operations, after the last ack.
  ASSERT_TRUE(begun == acked || begun == acked + 1) << begun << " " << acked;

  // Expected state after every acknowledged op; an in-flight op may or may not have landed.
  std::map<std::string, std::string> model;
  for (int j = 0; j <= acked; ++j) {
    test::Op op = test::WorkloadOp(j);
    if (op.is_delete) {
      model.erase(op.key);
    } else {
      model[op.key] = op.value;
    }
  }
  bool has_inflight = begun == acked + 1;
  test::Op inflight = test::WorkloadOp(std::max(begun, 0));
  std::optional<std::string> inflight_after;  // nullopt = deleted
  if (!inflight.is_delete) inflight_after = inflight.value;

  std::unique_ptr<DB> db;
  Status s = DB::Open(Options{}, db_dir, &db);
  ASSERT_TRUE(s.ok()) << s.ToString();

  std::set<std::string> keys;
  for (int j = 0; j <= begun; ++j) keys.insert(test::WorkloadOp(j).key);
  for (const std::string& k : keys) {
    std::string v;
    s = db->Get(k, &v);
    ASSERT_TRUE(s.ok() || s.IsNotFound()) << s.ToString();
    std::optional<std::string> got;
    if (s.ok()) got = v;
    std::optional<std::string> want;
    if (model.count(k)) want = model[k];
    if (has_inflight && k == inflight.key) {
      EXPECT_TRUE(got == want || got == inflight_after) << k;
    } else {
      EXPECT_EQ(got, want) << k;
    }
  }

  // The recovered database keeps working and a further reopen sees the same data.
  ASSERT_TRUE(db->Put("post-crash", "ok").ok());
  db.reset();
  ASSERT_TRUE(DB::Open(Options{}, db_dir, &db).ok());
  std::string v;
  ASSERT_TRUE(db->Get("post-crash", &v).ok());
  EXPECT_EQ(v, "ok");
}

INSTANTIATE_TEST_SUITE_P(Write, CrashTest,
                         ::testing::Values(CrashCase{"wal.mid_append", 0, 50, 4 << 20},
                                           CrashCase{"wal.mid_append", 137, 400, 4 << 20},
                                           CrashCase{"write.after_wal", 0, 50, 4 << 20},
                                           CrashCase{"write.after_wal", 250, 400, 4 << 20}));

// skip > 0 lets earlier flushes/compactions complete so the crash hits a populated database.
INSTANTIATE_TEST_SUITE_P(
    FlushCompactManifest, CrashTest,
    ::testing::Values(CrashCase{"flush.mid", 0, 600, 8192}, CrashCase{"flush.mid", 3, 600, 8192},
                      CrashCase{"flush.before_manifest", 0, 600, 8192},
                      CrashCase{"flush.before_manifest", 4, 600, 8192},
                      CrashCase{"flush.after_manifest", 0, 600, 8192},
                      CrashCase{"flush.after_manifest", 4, 600, 8192},
                      CrashCase{"compact.mid", 0, 600, 8192},
                      CrashCase{"compact.mid", 2, 600, 8192},
                      CrashCase{"compact.before_manifest", 0, 600, 8192},
                      CrashCase{"compact.before_manifest", 2, 600, 8192},
                      CrashCase{"compact.after_manifest", 0, 600, 8192},
                      CrashCase{"compact.after_manifest", 2, 600, 8192},
                      CrashCase{"manifest.mid_append", 0, 600, 8192},
                      CrashCase{"manifest.mid_append", 5, 600, 8192},
                      CrashCase{"manifest.before_current", 1, 600, 8192}));

}  // namespace
}  // namespace lsm
