// Which tables make up the database, and how that is recorded on disk.
#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "internal_key.h"
#include "table.h"

namespace strata {

constexpr int kLevels = 7;

using TablePtr = std::shared_ptr<Table>;

// An immutable set of tables. Flushes and compactions build a new Version and
// swap it in, so a reader holding the old one is never disturbed.
//
// Level 0 tables come straight from memtables and may overlap; they are ordered
// oldest to newest. Tables in deeper levels are sorted and never share a user key.
struct Version {
  std::array<std::vector<TablePtr>, kLevels> levels;

  [[nodiscard]] std::optional<LookupResult> get(std::string_view user_key, std::uint64_t seq) const;
  void add_iterators(std::vector<std::unique_ptr<InternalIterator>>& out) const;
  [[nodiscard]] std::uint64_t level_bytes(int level) const;
  // Tables in `level` that hold any user key in [lo, hi].
  [[nodiscard]] std::vector<TablePtr> overlapping(int level, std::string_view lo, std::string_view hi) const;
};

// Iterates over sorted, non-overlapping tables, opening each when reached.
std::unique_ptr<InternalIterator> make_level_iterator(std::vector<TablePtr> tables, bool fill_cache);

// Merges sorted inputs into one sorted stream.
std::unique_ptr<InternalIterator> make_merging_iterator(std::vector<std::unique_ptr<InternalIterator>> inputs);

// Durable description of the database. It is small, so each change rewrites it
// completely and renames it into place, which makes every change atomic.
struct Manifest {
  std::uint64_t next_file = 1;
  std::uint64_t last_sequence = 0;
  std::uint64_t oldest_log = 0;  // Logs with smaller numbers are already in tables.
  std::array<std::vector<TableMeta>, kLevels> levels;

  void save(const std::filesystem::path& path) const;
  static Manifest load(const std::filesystem::path& path);
};

}  // namespace strata
