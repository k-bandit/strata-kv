#include "block_cache.h"

namespace strata {

std::shared_ptr<const Block> BlockCache::get(const Key& key) {
  Shard& s = shard(key);
  const std::lock_guard lock(s.mu);
  const auto it = s.index.find(key);
  if (it == s.index.end()) {
    misses_.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
  }
  hits_.fetch_add(1, std::memory_order_relaxed);
  s.lru.splice(s.lru.begin(), s.lru, it->second);
  return it->second->block;
}

void BlockCache::insert(const Key& key, std::shared_ptr<const Block> block) {
  if (block->size() > shard_capacity_) return;
  Shard& s = shard(key);
  const std::lock_guard lock(s.mu);
  if (s.index.contains(key)) return;  // Another reader loaded it first.
  s.bytes += block->size();
  s.lru.push_front({key, std::move(block)});
  s.index[key] = s.lru.begin();
  while (s.bytes > shard_capacity_) {
    s.bytes -= s.lru.back().block->size();
    s.index.erase(s.lru.back().key);
    s.lru.pop_back();
  }
}

}  // namespace strata
