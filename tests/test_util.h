#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace lsm::test {

// A fresh, empty directory under the system temp dir, removed on destruction.
class TempDir {
 public:
  TempDir();
  ~TempDir();
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  const std::string& path() const { return path_; }

 private:
  std::string path_;
};

// Runs a program with arguments (no shell redirection) and returns its exit code.
int RunProcess(const std::string& program, const std::vector<std::string>& args);

// Deterministic workload shared by the crash helper process and the tests that check its result.
struct Op {
  bool is_delete;
  std::string key;
  std::string value;
};
Op WorkloadOp(int i);

}  // namespace lsm::test
