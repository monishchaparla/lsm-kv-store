// Benchmark: lsm_bench [--num=N] [--value_size=B] [--bloom_bits=K] [--sync=0|1] [--dir=PATH]
//                      [--recovery=0|1]
// Runs fillseq, fillrandom, overwrite, readhit, readmiss and mixed, timing every operation, and
// prints ops/sec, p50 and p99 per workload together with the run parameters and machine info.
// All data lives in <dir>/lsm_bench_run, which is deleted before and after the run.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <numeric>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "lsm/db.h"

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace {

struct Config {
  int num = 100000;
  int value_size = 100;
  int bloom_bits = 10;
  bool sync = false;
  bool recovery = true;
  std::string dir = fs::temp_directory_path().string();
};

std::string Key(uint64_t i) {
  char b[24];
  std::snprintf(b, sizeof(b), "key%016llu", static_cast<unsigned long long>(i));
  return b;
}

std::string CpuName() {
#ifdef _WIN32
  const char* p = std::getenv("PROCESSOR_IDENTIFIER");
  return p ? p : "unknown";
#else
  std::ifstream in("/proc/cpuinfo");
  std::string line;
  while (std::getline(in, line)) {
    if (line.rfind("model name", 0) == 0) return line.substr(line.find(':') + 2);
  }
  return "unknown";
#endif
}

const char* OsName() {
#if defined(_WIN32)
  return "Windows";
#elif defined(__APPLE__)
  return "macOS";
#elif defined(__linux__)
  return "Linux";
#else
  return "unknown";
#endif
}

[[noreturn]] void Die(const lsm::Status& s, const char* what) {
  std::fprintf(stderr, "%s: %s\n", what, s.ToString().c_str());
  std::exit(1);
}

void Check(const lsm::Status& s, const char* what) {
  if (!s.ok()) Die(s, what);
}

struct Result {
  std::vector<double> lat_us;
  double seconds = 0;
};

void Report(const char* name, Result& r, const char* extra = "") {
  std::sort(r.lat_us.begin(), r.lat_us.end());
  auto pct = [&](double p) {
    size_t i = std::min(r.lat_us.size() - 1, static_cast<size_t>(p * static_cast<double>(r.lat_us.size())));
    return r.lat_us[i];
  };
  std::printf("%-11s %10.0f ops/s   p50 %8.2f us   p99 %8.2f us%s\n", name,
              static_cast<double>(r.lat_us.size()) / r.seconds, pct(0.50), pct(0.99), extra);
}

template <typename Fn>
Result Time(int n, Fn&& op) {
  Result r;
  r.lat_us.reserve(static_cast<size_t>(n));
  auto start = Clock::now();
  for (int i = 0; i < n; ++i) {
    auto t0 = Clock::now();
    op(i);
    r.lat_us.push_back(std::chrono::duration<double, std::micro>(Clock::now() - t0).count());
  }
  r.seconds = std::chrono::duration<double>(Clock::now() - start).count();
  return r;
}

std::unique_ptr<lsm::DB> Open(const lsm::Options& o, const std::string& dir) {
  std::unique_ptr<lsm::DB> db;
  Check(lsm::DB::Open(o, dir, &db), "open");
  return db;
}

}  // namespace

int main(int argc, char** argv) {
  Config c;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto val = [&](const std::string& flag, std::string* out) {
      if (a.rfind(flag, 0) != 0) return false;
      *out = a.substr(flag.size());
      return true;
    };
    std::string v;
    if (val("--num=", &v)) {
      c.num = std::atoi(v.c_str());
    } else if (val("--value_size=", &v)) {
      c.value_size = std::atoi(v.c_str());
    } else if (val("--bloom_bits=", &v)) {
      c.bloom_bits = std::atoi(v.c_str());
    } else if (val("--sync=", &v)) {
      c.sync = std::atoi(v.c_str()) != 0;
    } else if (val("--recovery=", &v)) {
      c.recovery = std::atoi(v.c_str()) != 0;
    } else if (val("--dir=", &v)) {
      c.dir = v;
    } else {
      std::fprintf(stderr, "unknown flag %s\n", a.c_str());
      return 2;
    }
  }
  if (c.num <= 0 || c.value_size < 0) {
    std::fprintf(stderr, "--num must be > 0 and --value_size >= 0\n");
    return 2;
  }
  const std::string root = (fs::path(c.dir) / "lsm_bench_run").string();
  fs::remove_all(root);

  std::printf("lsm_bench\n");
  std::printf("  num=%d value_size=%d key_size=19 bloom_bits=%d sync=%d\n", c.num, c.value_size,
              c.bloom_bits, c.sync ? 1 : 0);
#ifdef __VERSION__
  std::printf("  compiler: %s, __cplusplus %ld\n", __VERSION__, static_cast<long>(__cplusplus));
#endif
#ifdef NDEBUG
  std::printf("  build: optimized (NDEBUG)\n");
#else
  std::printf("  build: debug (assertions on) -- numbers are not representative\n");
#endif
  std::printf("  os: %s, cpu: %s, hardware threads: %u\n", OsName(), CpuName().c_str(),
              std::thread::hardware_concurrency());
  std::printf("  data dir: %s\n\n", root.c_str());

  const std::string value(static_cast<size_t>(c.value_size), 'v');
  lsm::Options opts;
  opts.sync_every_write = c.sync;
  opts.bloom_bits_per_key = c.bloom_bits;
  const uint64_t n = static_cast<uint64_t>(c.num);
  std::mt19937_64 rng(301);
  std::vector<uint64_t> perm(n);
  std::iota(perm.begin(), perm.end(), uint64_t{0});

  {
    auto db = Open(opts, root + "/seq");
    Result r = Time(c.num, [&](int i) { Check(db->Put(Key(uint64_t(i)), value), "put"); });
    Report("fillseq", r);
  }

  auto db = Open(opts, root + "/main");
  std::shuffle(perm.begin(), perm.end(), rng);
  {
    Result r = Time(c.num, [&](int i) { Check(db->Put(Key(perm[size_t(i)]), value), "put"); });
    Report("fillrandom", r);
  }
  {
    Result r = Time(c.num, [&](int) { Check(db->Put(Key(rng() % n), value), "put"); });
    Report("overwrite", r);
  }
  Check(db->WaitForCompactions(), "compaction");
  lsm::Stats st = db->GetStats();

  {
    std::string v;
    Result r = Time(c.num, [&](int) { Check(db->Get(Key(rng() % n), &v), "get"); });
    Report("readhit", r);
  }
  {
    lsm::Stats b = db->GetStats();
    std::string v;
    Result r = Time(c.num, [&](int) {
      // Same prefix as real keys, so most misses fall inside table key ranges.
      lsm::Status s = db->Get(Key(rng() % n) + "x", &v);
      if (!s.IsNotFound()) Die(s, "readmiss");
    });
    lsm::Stats a = db->GetStats();
    char extra[160];
    std::snprintf(extra, sizeof(extra), "   tables probed/miss %.2f, block reads/miss %.3f",
                  static_cast<double>(a.table_probes - b.table_probes) / c.num,
                  static_cast<double>(a.block_reads - b.block_reads) / c.num);
    Report("readmiss", r, extra);
  }
  {
    std::string v;
    Result r = Time(c.num, [&](int i) {
      std::string k = Key(rng() % n);
      Check(i % 2 == 0 ? db->Get(k, &v) : db->Put(k, value), "mixed");
    });
    Report("mixed50/50", r);
  }

  std::string tables;
  for (int t : st.tables_per_level) tables += " " + std::to_string(t);
  double user = static_cast<double>(st.user_bytes_written);
  double live = static_cast<double>(n) * (19.0 + c.value_size);
  std::printf("\nafter fillrandom + overwrite + compaction:\n");
  std::printf("  write amplification (WAL + SST bytes / user bytes): %.2f\n",
              static_cast<double>(st.wal_bytes_written + st.sst_bytes_written) / user);
  std::printf("  space amplification (live SST bytes / live key+value bytes): %.2f\n",
              static_cast<double>(st.live_sst_bytes) / live);
  std::printf("  flushes %llu, compactions %llu, tables per level:%s\n",
              static_cast<unsigned long long>(st.flushes),
              static_cast<unsigned long long>(st.compactions), tables.c_str());
  db.reset();

  if (c.recovery) {
    std::printf("\nrecovery (reopen time vs. WAL size; replay + flush to L0):\n");
    for (uint64_t mb : {1, 4, 16}) {
      std::string dir = root + "/recover" + std::to_string(mb);
      lsm::Options o = opts;
      o.memtable_bytes = size_t{64} << 20;  // keep everything in the WAL
      uint64_t wal = 0;
      {
        auto d = Open(o, dir);
        for (uint64_t i = 0; wal < (mb << 20); ++i) {
          Check(d->Put(Key(i), value), "put");
          if (i % 256 == 0) wal = d->GetStats().wal_bytes_written;
        }
        wal = d->GetStats().wal_bytes_written;
      }  // closed without flushing: the data is only in the WAL
      auto t0 = Clock::now();
      auto d = Open(o, dir);
      double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
      std::printf("  WAL %6.2f MiB: reopen %8.1f ms\n", static_cast<double>(wal) / (1 << 20), ms);
    }
  }
  fs::remove_all(root);
  return 0;
}
