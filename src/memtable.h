// In-memory sorted buffer of recent writes.
#pragma once

#include <atomic>
#include <cstddef>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include "internal_key.h"

namespace strata {

struct LookupResult {
  ValueType type;
  std::string value;
};

// Bump allocator. Everything is released together when the memtable goes away.
class Arena {
 public:
  char* allocate(std::size_t n);
  [[nodiscard]] std::size_t bytes_used() const { return used_.load(std::memory_order_relaxed); }

 private:
  std::vector<std::unique_ptr<std::max_align_t[]>> blocks_;
  char* cursor_ = nullptr;
  std::size_t remaining_ = 0;
  std::atomic<std::size_t> used_{0};
};

// A skip list supporting one writer and any number of concurrent readers without
// locks. Nodes are never removed, and each is fully built before a release store
// links it in, so a reader that sees a node also sees its contents.
class MemTable : public std::enable_shared_from_this<MemTable> {
 public:
  MemTable();
  MemTable(const MemTable&) = delete;
  MemTable& operator=(const MemTable&) = delete;

  // Callers must not run add() concurrently with itself.
  void add(std::uint64_t seq, ValueType type, std::string_view user_key, std::string_view value);

  // Newest version of user_key visible at seq, which may be a deletion.
  [[nodiscard]] std::optional<LookupResult> get(std::string_view user_key, std::uint64_t seq) const;

  [[nodiscard]] bool empty() const;
  [[nodiscard]] std::size_t bytes_used() const { return arena_.bytes_used(); }
  // The iterator keeps the memtable alive.
  [[nodiscard]] std::unique_ptr<InternalIterator> iterator() const;

 private:
  struct Node;
  class Iter;
  static constexpr int kMaxHeight = 12;

  Node* new_node(std::string_view key, std::string_view value, int height);
  int random_height();
  // First node >= key. Fills prev[] with the predecessor per level when given.
  Node* find(std::string_view key, Node** prev) const;

  Arena arena_;
  Node* head_;
  std::atomic<int> height_{1};
  std::minstd_rand rng_{0x5eed};
};

}  // namespace strata
