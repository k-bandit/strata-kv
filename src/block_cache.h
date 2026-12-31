// LRU cache of decoded blocks, split into shards so that readers on different
// threads rarely wait for the same lock.
#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "block.h"

namespace strata {

class BlockCache {
 public:
  struct Key {
    std::uint64_t file;
    std::uint64_t offset;
    bool operator==(const Key&) const = default;
  };

  explicit BlockCache(std::size_t capacity_bytes) : shard_capacity_(capacity_bytes / kShards) {}

  std::shared_ptr<const Block> get(const Key& key);  // Null when absent.
  void insert(const Key& key, std::shared_ptr<const Block> block);

  [[nodiscard]] std::uint64_t hits() const { return hits_.load(std::memory_order_relaxed); }
  [[nodiscard]] std::uint64_t misses() const { return misses_.load(std::memory_order_relaxed); }

 private:
  static constexpr std::size_t kShards = 16;
  struct Hash {
    std::size_t operator()(const Key& k) const {
      std::uint64_t h = (k.file * 0x9e3779b97f4a7c15ULL) ^ k.offset;
      h = (h ^ (h >> 32)) * 0xd6e8feb86659fd93ULL;
      return static_cast<std::size_t>(h ^ (h >> 32));
    }
  };
  struct Entry {
    Key key;
    std::shared_ptr<const Block> block;
  };
  struct Shard {
    std::mutex mu;
    std::list<Entry> lru;  // Most recently used first.
    std::unordered_map<Key, std::list<Entry>::iterator, Hash> index;
    std::size_t bytes = 0;
  };
  Shard& shard(const Key& key) { return shards_[Hash{}(key) % kShards]; }

  std::size_t shard_capacity_;
  std::array<Shard, kShards> shards_;
  std::atomic<std::uint64_t> hits_{0};
  std::atomic<std::uint64_t> misses_{0};
};

}  // namespace strata
