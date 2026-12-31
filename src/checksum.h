#pragma once

#include <cstdint>
#include <string_view>

namespace strata {

// CRC-32C (Castagnoli). Pass a previous result as `crc` to continue it.
std::uint32_t crc32c(std::string_view data, std::uint32_t crc = 0);

}  // namespace strata
