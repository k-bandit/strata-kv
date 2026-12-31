// Fixed-width little-endian and varint encoding, and bounds-checked decoding.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "strata/db.h"

namespace strata {

template <typename T>
void put_fixed(std::string& out, T v) {
  for (std::size_t i = 0; i < sizeof(T); ++i) out.push_back(static_cast<char>((v >> (8 * i)) & 0xff));
}

template <typename T>
T get_fixed(const char* p) {
  T v = 0;
  for (std::size_t i = 0; i < sizeof(T); ++i) {
    v |= static_cast<T>(static_cast<unsigned char>(p[i])) << (8 * i);
  }
  return v;
}

inline void put_varint(std::string& out, std::uint32_t v) {
  while (v >= 0x80) {
    out.push_back(static_cast<char>(v | 0x80));
    v >>= 7;
  }
  out.push_back(static_cast<char>(v));
}

inline void put_string(std::string& out, std::string_view s) {
  put_varint(out, static_cast<std::uint32_t>(s.size()));
  out.append(s);
}

// Consumes a buffer from the front. Running past the end means the data is
// damaged, so it throws rather than returning partial values.
class Reader {
 public:
  explicit Reader(std::string_view data) : data_(data) {}

  [[nodiscard]] bool done() const { return data_.empty(); }

  std::string_view bytes(std::size_t n) {
    if (n > data_.size()) throw CorruptionError("unexpected end of data");
    std::string_view out = data_.substr(0, n);
    data_.remove_prefix(n);
    return out;
  }

  template <typename T>
  T fixed() {
    return get_fixed<T>(bytes(sizeof(T)).data());
  }

  std::uint32_t varint() {
    std::uint64_t v = 0;
    for (int shift = 0; shift < 35; shift += 7) {
      const auto b = static_cast<unsigned char>(bytes(1)[0]);
      v |= static_cast<std::uint64_t>(b & 0x7f) << shift;
      if ((b & 0x80) == 0) {
        if (v > UINT32_MAX) break;
        return static_cast<std::uint32_t>(v);
      }
    }
    throw CorruptionError("invalid varint");
  }

  std::string_view string() { return bytes(varint()); }

 private:
  std::string_view data_;
};

}  // namespace strata
