#pragma once

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

#include "strata/db.h"

namespace strata::test {

// A fresh directory that is removed afterwards.
class TempDir {
 public:
  TempDir() {
    static std::atomic<int> counter{0};
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    path_ =
        std::filesystem::temp_directory_path() / ("strata_" + std::to_string(stamp) + "_" + std::to_string(counter++));
    std::filesystem::create_directories(path_);
  }
  ~TempDir() {
    std::error_code ignored;
    std::filesystem::remove_all(path_, ignored);
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  [[nodiscard]] const std::filesystem::path& path() const { return path_; }

 private:
  std::filesystem::path path_;
};

// Tiny limits, so that small tests still go through flushes and several levels.
inline Options tiny() {
  Options o;
  o.memtable_bytes = 32 << 10;
  o.table_bytes = 16 << 10;
  o.block_bytes = 512;
  o.block_cache_bytes = 64 << 10;
  o.level1_bytes = 64 << 10;
  return o;
}

inline std::string key_name(int i) {
  std::string s = std::to_string(i);
  return "key" + std::string(8 - s.size(), '0') + s;
}

using Model = std::map<std::string, std::string>;

inline Model dump(DB& db, const ReadOptions& options = {}) {
  Model out;
  const auto it = db.iterator(options);
  std::string last;
  for (it->seek_to_first(); it->valid(); it->next()) {
    EXPECT_TRUE(out.empty() || last < it->key()) << "iterator out of order";
    last = it->key();
    out.emplace(it->key(), it->value());
  }
  return out;
}

inline std::string slurp(const std::filesystem::path& p) {
  std::ifstream in(p, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), {}};
}

inline void spit(const std::filesystem::path& p, const std::string& data) {
  std::ofstream(p, std::ios::binary | std::ios::trunc).write(data.data(), static_cast<std::streamsize>(data.size()));
}

inline std::vector<std::filesystem::path> files_with(const std::filesystem::path& dir, const std::string& ext) {
  std::vector<std::filesystem::path> out;
  for (const auto& e : std::filesystem::directory_iterator(dir)) {
    if (e.path().extension() == ext) out.push_back(e.path());
  }
  return out;
}

}  // namespace strata::test
