// Internal keys: the user key followed by an 8-byte tag of (sequence << 8 | type).
//
// Every update gets a unique, increasing sequence number and nothing is modified
// in place. Snapshots and crash-safe compaction both follow from that.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "coding.h"

namespace strata {

enum class ValueType : std::uint8_t { kDeletion = 0, kValue = 1 };

constexpr std::uint64_t kMaxSequence = (std::uint64_t{1} << 56) - 1;

inline std::string make_internal_key(std::string_view user_key, std::uint64_t seq, ValueType type) {
  std::string out(user_key);
  put_fixed<std::uint64_t>(out, seq << 8 | static_cast<std::uint8_t>(type));
  return out;
}

// Sorts before every version of user_key with a sequence number <= seq.
inline std::string make_seek_key(std::string_view user_key, std::uint64_t seq) {
  std::string out(user_key);
  put_fixed<std::uint64_t>(out, seq << 8 | 0xff);
  return out;
}

inline std::string_view user_key(std::string_view ikey) { return ikey.substr(0, ikey.size() - 8); }
inline std::uint64_t tag_of(std::string_view ikey) { return get_fixed<std::uint64_t>(ikey.data() + ikey.size() - 8); }
inline std::uint64_t sequence_of(std::string_view ikey) { return tag_of(ikey) >> 8; }
inline ValueType type_of(std::string_view ikey) { return static_cast<ValueType>(tag_of(ikey) & 0xff); }

// User keys ascending, then newest version first.
inline int compare_internal(std::string_view a, std::string_view b) {
  if (const int c = user_key(a).compare(user_key(b)); c != 0) return c;
  const std::uint64_t ta = tag_of(a);
  const std::uint64_t tb = tag_of(b);
  return ta > tb ? -1 : ta < tb ? 1 : 0;
}

// Iterator over internal keys, implemented by every layer that stores data.
class InternalIterator {
 public:
  virtual ~InternalIterator() = default;
  [[nodiscard]] virtual bool valid() const = 0;
  virtual void seek_to_first() = 0;
  virtual void seek(std::string_view internal_key) = 0;
  virtual void next() = 0;
  [[nodiscard]] virtual std::string_view key() const = 0;
  [[nodiscard]] virtual std::string_view value() const = 0;
};

}  // namespace strata
