#include "test_util.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <system_error>

namespace fs = std::filesystem;

namespace lsm::test {

TempDir::TempDir() {
  static std::atomic<int> counter{0};
  auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  path_ = (fs::temp_directory_path() /
           ("lsm_test_" + std::to_string(stamp) + "_" + std::to_string(counter++)))
              .string();
  fs::create_directories(path_);
}

TempDir::~TempDir() {
  std::error_code ec;
  fs::remove_all(path_, ec);
}

int RunProcess(const std::string& program, const std::vector<std::string>& args) {
  std::string cmd = "\"" + program + "\"";
  for (const auto& a : args) cmd += " \"" + a + "\"";
#ifdef _WIN32
  // cmd.exe strips the outermost pair of quotes when the line has more than two.
  int rc = std::system(("\"" + cmd + "\"").c_str());
  return rc;
#else
  int rc = std::system(cmd.c_str());
  return WIFEXITED(rc) ? WEXITSTATUS(rc) : -1;
#endif
}

Op WorkloadOp(int i) {
  char key[16];
  std::snprintf(key, sizeof(key), "key%05d", (i * 7919) % 600);
  Op op;
  op.key = key;
  op.is_delete = (i % 7 == 3);
  if (!op.is_delete) op.value = "value-" + std::to_string(i) + "-" + std::string(40 + i % 50, 'x');
  return op;
}

}  // namespace lsm::test
