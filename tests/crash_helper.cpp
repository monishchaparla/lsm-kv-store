// Child process for crash-injection tests.
//   lsm_crash_helper <db-dir> <crash-point> <skip> <num-ops> <ops-log> [memtable-bytes]
// Runs WorkloadOp(0..num_ops-1), writing "B i" to ops-log before op i and "A i" after it is
// acknowledged. Exits with fault::kCrashExitCode when the armed point is hit, 0 if it never is.
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>

#include "fault.h"
#include "lsm/db.h"
#include "test_util.h"

int main(int argc, char** argv) {
  if (argc < 6) return 2;
  const std::string dir = argv[1];
  lsm::fault::Arm(argv[2], std::atoi(argv[3]));
  const int n = std::atoi(argv[4]);
  std::FILE* log = std::fopen(argv[5], "w");
  if (!log) return 2;

  // Small sizes so a few hundred operations cause flushes and compactions.
  lsm::Options opts;
  if (argc > 6) opts.memtable_bytes = std::strtoull(argv[6], nullptr, 10);
  opts.block_bytes = 1024;
  opts.l0_compaction_trigger = 2;
  opts.level1_bytes = 16 << 10;
  opts.level_multiplier = 4;
  opts.target_file_bytes = 8 << 10;
  std::unique_ptr<lsm::DB> db;
  lsm::Status s = lsm::DB::Open(opts, dir, &db);
  if (!s.ok()) {
    std::fprintf(stderr, "open: %s\n", s.ToString().c_str());
    return 1;
  }
  for (int i = 0; i < n; ++i) {
    lsm::test::Op op = lsm::test::WorkloadOp(i);
    std::fprintf(log, "B %d\n", i);
    std::fflush(log);
    s = op.is_delete ? db->Delete(op.key) : db->Put(op.key, op.value);
    if (!s.ok()) {
      std::fprintf(stderr, "op %d: %s\n", i, s.ToString().c_str());
      return 1;
    }
    std::fprintf(log, "A %d\n", i);
    std::fflush(log);
  }
  std::fclose(log);
  // Drive the remaining crash points: flush, compactions, and a reopen (new MANIFEST).
  if (!(s = db->Flush()).ok() || !(s = db->WaitForCompactions()).ok() ||
      !(s = db->CompactAll()).ok()) {
    std::fprintf(stderr, "maintenance: %s\n", s.ToString().c_str());
    return 1;
  }
  db.reset();
  s = lsm::DB::Open(opts, dir, &db);
  if (!s.ok()) {
    std::fprintf(stderr, "reopen: %s\n", s.ToString().c_str());
    return 1;
  }
  return 0;
}
