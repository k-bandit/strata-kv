#include "bloom.h"

#include <algorithm>
#include <cmath>

namespace strata {

// FNV-1a with a final mix, because the filter uses both halves of the hash.
std::uint64_t hash64(std::string_view key) {
  std::uint64_t h = 0xcbf29ce484222325ULL;
  for (const char c : key) h = (h ^ static_cast<unsigned char>(c)) * 0x100000001b3ULL;
  h = (h ^ (h >> 30)) * 0xbf58476d1ce4e5b9ULL;
  h = (h ^ (h >> 27)) * 0x94d049bb133111ebULL;
  return h ^ (h >> 31);
}

// Double hashing: probe i is h1 + i * h2, as good as k independent hashes.
// Layout: bit array, then one byte holding the number of probes.
std::string build_bloom(const std::vector<std::uint64_t>& key_hashes, int bits_per_key) {
  if (bits_per_key <= 0) return {};
  const int probes = std::clamp(static_cast<int>(std::lround(bits_per_key * 0.693)), 1, 30);
  const std::size_t bytes =
      std::max<std::size_t>(8, (key_hashes.size() * static_cast<std::size_t>(bits_per_key) + 7) / 8);
  const std::uint64_t bits = bytes * 8;
  std::string filter(bytes, '\0');
  for (std::uint64_t h : key_hashes) {
    const std::uint64_t step = (h >> 33) | 1;
    for (int i = 0; i < probes; ++i, h += step) {
      const auto bit = static_cast<std::size_t>(h % bits);
      filter[bit / 8] = static_cast<char>(static_cast<unsigned char>(filter[bit / 8]) | (1u << (bit % 8)));
    }
  }
  filter.push_back(static_cast<char>(probes));
  return filter;
}

bool bloom_may_contain(std::string_view filter, std::string_view key) {
  if (filter.size() < 2) return true;
  const std::uint64_t bits = (filter.size() - 1) * 8;
  const int probes = static_cast<unsigned char>(filter.back());
  std::uint64_t h = hash64(key);
  const std::uint64_t step = (h >> 33) | 1;
  for (int i = 0; i < probes; ++i, h += step) {
    const auto bit = static_cast<std::size_t>(h % bits);
    if ((static_cast<unsigned char>(filter[bit / 8]) & (1u << (bit % 8))) == 0) return false;
  }
  return true;
}

}  // namespace strata
