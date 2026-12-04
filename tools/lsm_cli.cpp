// Command-line client: lsm_cli <data-dir> <command> [args]
#include <cstdio>
#include <memory>
#include <string>

#include "lsm/db.h"

namespace {

int Usage() {
  std::fprintf(stderr,
               "usage: lsm_cli <data-dir> put <key> <value>\n"
               "       lsm_cli <data-dir> get <key>\n"
               "       lsm_cli <data-dir> del <key>\n"
               "       lsm_cli <data-dir> scan [start [end]]\n"
               "       lsm_cli <data-dir> flush | compact | stats\n");
  return 2;
}

int Fail(const lsm::Status& s) {
  std::fprintf(stderr, "error: %s\n", s.ToString().c_str());
  return 1;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) return Usage();
  const std::string dir = argv[1];
  const std::string cmd = argv[2];

  std::unique_ptr<lsm::DB> db;
  lsm::Status s = lsm::DB::Open(lsm::Options{}, dir, &db);
  if (!s.ok()) return Fail(s);

  if (cmd == "put" && argc == 5) {
    s = db->Put(argv[3], argv[4]);
    if (!s.ok()) return Fail(s);
    std::puts("OK");
  } else if (cmd == "get" && argc == 4) {
    std::string v;
    s = db->Get(argv[3], &v);
    if (s.IsNotFound()) {
      std::puts("(not found)");
      return 1;
    }
    if (!s.ok()) return Fail(s);
    std::fwrite(v.data(), 1, v.size(), stdout);
    std::puts("");
  } else if (cmd == "del" && argc == 4) {
    s = db->Delete(argv[3]);
    if (!s.ok()) return Fail(s);
    std::puts("OK");
  } else if (cmd == "scan" && argc <= 5) {
    std::string start = argc > 3 ? argv[3] : "";
    std::string end = argc > 4 ? argv[4] : "";
    s = db->Scan(start, end, [](std::string_view k, std::string_view v) {
      std::printf("%.*s\t%.*s\n", static_cast<int>(k.size()), k.data(), static_cast<int>(v.size()),
                  v.data());
      return true;
    });
    if (!s.ok()) return Fail(s);
  } else if (cmd == "flush" && argc == 3) {
    s = db->Flush();
    if (!s.ok()) return Fail(s);
    std::puts("OK");
  } else if (cmd == "compact" && argc == 3) {
    s = db->CompactAll();
    if (!s.ok()) return Fail(s);
    std::puts("OK");
  } else if (cmd == "stats" && argc == 3) {
    lsm::Stats st = db->GetStats();
    std::printf("tables_per_level");
    for (int n : st.tables_per_level) std::printf(" %d", n);
    std::printf("\nlive_sst_bytes %llu\n", static_cast<unsigned long long>(st.live_sst_bytes));
  } else {
    return Usage();
  }
  return 0;
}
