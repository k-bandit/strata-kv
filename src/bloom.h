// Bloom filter: answers "definitely absent" or "maybe present" for a user key,
// which lets most lookups skip tables that don't hold the key.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace strata {

std::uint64_t hash64(std::string_view key);

// Returns an empty filter when bits_per_key <= 0.
std::string build_bloom(const std::vector<std::uint64_t>& key_hashes, int bits_per_key);

// An empty filter matches everything.
bool bloom_may_contain(std::string_view filter, std::string_view key);

}  // namespace strata
