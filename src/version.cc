#include "version.h"

#include <algorithm>

#include "checksum.h"
#include "coding.h"
#include "file.h"

namespace strata {
namespace {

// First table whose largest user key is >= key.
auto find_table(const std::vector<TablePtr>& tables, std::string_view key) {
  return std::partition_point(tables.begin(), tables.end(),
                              [&](const TablePtr& t) { return user_key(t->meta().largest) < key; });
}

}  // namespace

std::optional<LookupResult> Version::get(std::string_view key, std::uint64_t seq) const {
  // Newer data always sits in newer level-0 tables or shallower levels, so the
  // first match is the right one.
  for (auto it = levels[0].rbegin(); it != levels[0].rend(); ++it) {
    const TableMeta& m = (*it)->meta();
    if (key < user_key(m.smallest) || key > user_key(m.largest)) continue;
    if (auto r = (*it)->get(key, seq)) return r;
  }
  for (std::size_t level = 1; level < kLevels; ++level) {
    const auto it = find_table(levels[level], key);
    if (it == levels[level].end() || key < user_key((*it)->meta().smallest)) continue;
    if (auto r = (*it)->get(key, seq)) return r;
  }
  return std::nullopt;
}

void Version::add_iterators(std::vector<std::unique_ptr<InternalIterator>>& out) const {
  for (const TablePtr& t : levels[0]) out.push_back(t->iterator(true));
  for (std::size_t level = 1; level < kLevels; ++level) {
    if (!levels[level].empty()) out.push_back(make_level_iterator(levels[level], true));
  }
}

std::uint64_t Version::level_bytes(int level) const {
  std::uint64_t total = 0;
  for (const TablePtr& t : levels[static_cast<std::size_t>(level)]) total += t->meta().size;
  return total;
}

std::vector<TablePtr> Version::overlapping(int level, std::string_view lo, std::string_view hi) const {
  std::vector<TablePtr> out;
  for (const TablePtr& t : levels[static_cast<std::size_t>(level)]) {
    if (user_key(t->meta().largest) >= lo && user_key(t->meta().smallest) <= hi) out.push_back(t);
  }
  return out;
}

namespace {

class LevelIterator final : public InternalIterator {
 public:
  LevelIterator(std::vector<TablePtr> tables, bool fill_cache) : tables_(std::move(tables)), fill_cache_(fill_cache) {}

  bool valid() const override { return it_ != nullptr && it_->valid(); }
  std::string_view key() const override { return it_->key(); }
  std::string_view value() const override { return it_->value(); }

  void seek_to_first() override {
    index_ = 0;
    open();
    if (it_) it_->seek_to_first();
    skip_exhausted();
  }
  void seek(std::string_view target) override {
    index_ = static_cast<std::size_t>(find_table(tables_, user_key(target)) - tables_.begin());
    open();
    if (it_) it_->seek(target);
    skip_exhausted();
  }
  void next() override {
    it_->next();
    skip_exhausted();
  }

 private:
  void open() { it_ = index_ < tables_.size() ? tables_[index_]->iterator(fill_cache_) : nullptr; }
  void skip_exhausted() {
    while (it_ && !it_->valid()) {
      ++index_;
      open();
      if (it_) it_->seek_to_first();
    }
  }

  std::vector<TablePtr> tables_;
  bool fill_cache_;
  std::size_t index_ = 0;
  std::unique_ptr<InternalIterator> it_;
};

// Keeps the inputs in a min-heap by current key: O(log n) per step.
class MergingIterator final : public InternalIterator {
 public:
  explicit MergingIterator(std::vector<std::unique_ptr<InternalIterator>> inputs) : inputs_(std::move(inputs)) {}

  bool valid() const override { return !heap_.empty(); }
  std::string_view key() const override { return heap_.front()->key(); }
  std::string_view value() const override { return heap_.front()->value(); }

  void seek_to_first() override {
    for (auto& it : inputs_) it->seek_to_first();
    rebuild();
  }
  void seek(std::string_view target) override {
    for (auto& it : inputs_) it->seek(target);
    rebuild();
  }
  void next() override {
    std::pop_heap(heap_.begin(), heap_.end(), after);
    heap_.back()->next();
    if (heap_.back()->valid()) {
      std::push_heap(heap_.begin(), heap_.end(), after);
    } else {
      heap_.pop_back();
    }
  }

 private:
  static bool after(const InternalIterator* a, const InternalIterator* b) {
    return compare_internal(a->key(), b->key()) > 0;
  }
  void rebuild() {
    heap_.clear();
    for (auto& it : inputs_) {
      if (it->valid()) heap_.push_back(it.get());
    }
    std::make_heap(heap_.begin(), heap_.end(), after);
  }

  std::vector<std::unique_ptr<InternalIterator>> inputs_;
  std::vector<InternalIterator*> heap_;
};

constexpr std::uint32_t kManifestVersion = 1;

}  // namespace

std::unique_ptr<InternalIterator> make_level_iterator(std::vector<TablePtr> tables, bool fill_cache) {
  return std::make_unique<LevelIterator>(std::move(tables), fill_cache);
}

std::unique_ptr<InternalIterator> make_merging_iterator(std::vector<std::unique_ptr<InternalIterator>> inputs) {
  return std::make_unique<MergingIterator>(std::move(inputs));
}

void Manifest::save(const std::filesystem::path& path) const {
  std::string body;
  put_fixed(body, kManifestVersion);
  put_fixed(body, next_file);
  put_fixed(body, last_sequence);
  put_fixed(body, oldest_log);
  for (const auto& level : levels) {
    put_varint(body, static_cast<std::uint32_t>(level.size()));
    for (const TableMeta& t : level) {
      put_fixed(body, t.number);
      put_fixed(body, t.size);
      put_string(body, t.smallest);
      put_string(body, t.largest);
    }
  }
  std::string out;
  put_fixed(out, crc32c(body));
  out += body;
  replace_file(path, out);
}

Manifest Manifest::load(const std::filesystem::path& path) {
  const std::string data = read_file(path);
  Reader r(data);
  const auto crc = r.fixed<std::uint32_t>();
  if (crc != crc32c(std::string_view(data).substr(4))) throw CorruptionError("manifest checksum mismatch");
  if (r.fixed<std::uint32_t>() != kManifestVersion) throw Error("unsupported manifest version");
  Manifest m;
  m.next_file = r.fixed<std::uint64_t>();
  m.last_sequence = r.fixed<std::uint64_t>();
  m.oldest_log = r.fixed<std::uint64_t>();
  for (auto& level : m.levels) {
    for (std::uint32_t n = r.varint(); n > 0; --n) {
      TableMeta t;
      t.number = r.fixed<std::uint64_t>();
      t.size = r.fixed<std::uint64_t>();
      t.smallest = r.string();
      t.largest = r.string();
      if (t.smallest.size() < 8 || t.largest.size() < 8) throw CorruptionError("bad key in manifest");
      level.push_back(std::move(t));
    }
  }
  return m;
}

}  // namespace strata
