#include "block.h"

#include <algorithm>

namespace strata {
namespace {
constexpr int kRestartInterval = 16;
}

void BlockBuilder::add(std::string_view key, std::string_view value) {
  std::size_t shared = 0;
  if (restarts_.empty() || since_restart_ == kRestartInterval) {
    restarts_.push_back(static_cast<std::uint32_t>(data_.size()));
    since_restart_ = 0;
  } else {
    const std::size_t limit = std::min(key.size(), last_key_.size());
    while (shared < limit && key[shared] == last_key_[shared]) ++shared;
  }
  put_varint(data_, static_cast<std::uint32_t>(shared));
  put_varint(data_, static_cast<std::uint32_t>(key.size() - shared));
  put_varint(data_, static_cast<std::uint32_t>(value.size()));
  data_.append(key.substr(shared));
  data_.append(value);
  last_key_.assign(key);
  ++since_restart_;
}

std::string BlockBuilder::finish() {
  for (const std::uint32_t r : restarts_) put_fixed(data_, r);
  put_fixed(data_, static_cast<std::uint32_t>(restarts_.size()));
  std::string out = std::move(data_);
  *this = BlockBuilder();
  return out;
}

Block::Block(std::string data) : data_(std::move(data)) {
  if (data_.size() < 4) throw CorruptionError("block too small");
  restarts_ = get_fixed<std::uint32_t>(data_.data() + data_.size() - 4);
  if (restarts_ == 0 || restarts_ > (data_.size() - 4) / 4) throw CorruptionError("bad block restart count");
  entries_end_ = data_.size() - 4 - 4 * std::size_t{restarts_};
}

class Block::Iter final : public InternalIterator {
 public:
  explicit Iter(std::shared_ptr<const Block> block) : block_(std::move(block)) {}

  bool valid() const override { return valid_; }
  std::string_view key() const override { return key_; }
  std::string_view value() const override { return value_; }
  void next() override { parse(); }
  void seek_to_first() override {
    jump(0);
    parse();
  }

  void seek(std::string_view target) override {
    // Last restart whose key is < target, then a short linear scan.
    std::uint32_t lo = 0;
    std::uint32_t hi = block_->restarts_ - 1;
    while (lo < hi) {
      const std::uint32_t mid = lo + (hi - lo + 1) / 2;
      jump(mid);
      parse();
      if (valid_ && compare_internal(key_, target) < 0) {
        lo = mid;
      } else {
        hi = mid - 1;
      }
    }
    jump(lo);
    do parse();
    while (valid_ && compare_internal(key_, target) < 0);
  }

 private:
  void jump(std::uint32_t restart) {
    offset_ = get_fixed<std::uint32_t>(block_->data_.data() + block_->entries_end_ + 4 * std::size_t{restart});
    key_.clear();
  }

  void parse() {
    if (offset_ >= block_->entries_end_) {
      valid_ = false;
      return;
    }
    const std::string_view rest = std::string_view(block_->data_).substr(offset_, block_->entries_end_ - offset_);
    Reader r(rest);
    const std::uint32_t shared = r.varint();
    const std::uint32_t unshared = r.varint();
    const std::uint32_t value_len = r.varint();
    if (shared > key_.size() || std::uint64_t{shared} + unshared < 8) throw CorruptionError("bad block entry");
    key_.resize(shared);
    key_.append(r.bytes(unshared));
    value_ = r.bytes(value_len);
    offset_ = static_cast<std::size_t>(value_.data() + value_.size() - block_->data_.data());
    valid_ = true;
  }

  std::shared_ptr<const Block> block_;
  std::size_t offset_ = 0;
  std::string key_;
  std::string_view value_;
  bool valid_ = false;
};

std::unique_ptr<InternalIterator> Block::iterator(std::shared_ptr<const Block> block) {
  return std::make_unique<Iter>(std::move(block));
}

}  // namespace strata
