// Sorted run of key/value entries, the unit of disk reads and caching.
//
// Entry:  varint shared | varint unshared | varint value_len | key suffix | value
// Footer: fixed32 restart offsets, fixed32 restart count
//
// Neighbouring keys share prefixes, so each entry stores only what differs from
// the previous key. Every 16th entry is a "restart" with a full key, which is
// what makes binary search possible.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "internal_key.h"

namespace strata {

class BlockBuilder {
 public:
  void add(std::string_view internal_key, std::string_view value);
  std::string finish();  // Returns the block and resets the builder.
  [[nodiscard]] std::size_t size() const { return data_.size() + 4 * restarts_.size() + 4; }
  [[nodiscard]] bool empty() const { return data_.empty(); }

 private:
  std::string data_;
  std::string last_key_;
  std::vector<std::uint32_t> restarts_;
  int since_restart_ = 0;
};

class Block {
 public:
  explicit Block(std::string data);
  [[nodiscard]] std::size_t size() const { return data_.size(); }
  static std::unique_ptr<InternalIterator> iterator(std::shared_ptr<const Block> block);

 private:
  class Iter;
  std::string data_;
  std::size_t entries_end_ = 0;
  std::uint32_t restarts_ = 0;
};

}  // namespace strata
