#include "table.h"

#include <system_error>

#include "bloom.h"
#include "checksum.h"

namespace strata {
namespace {
constexpr std::uint64_t kMagic = 0x3154424154415254ULL;  // "TRATABT1"
constexpr std::size_t kFooter = 4 * 8 + 8 + 4;
}  // namespace

TableBuilder::TableBuilder(const std::filesystem::path& path, const Options& options)
    : file_(std::in_place, path), block_bytes_(options.block_bytes), bloom_bits_(options.bloom_bits_per_key) {}

void TableBuilder::add(std::string_view key, std::string_view value) {
  // Versions of one key are adjacent, so this hashes each user key once.
  if (smallest_.empty()) {
    smallest_.assign(key);
    hashes_.push_back(hash64(user_key(key)));
  } else if (user_key(largest_) != user_key(key)) {
    hashes_.push_back(hash64(user_key(key)));
  }
  largest_.assign(key);
  block_.add(key, value);
  if (block_.size() >= block_bytes_) close_block();
}

void TableBuilder::append(std::string_view data) {
  file_->append(data);
  size_ += data.size();
}

TableBuilder::Handle TableBuilder::write_section(std::string_view data) {
  const Handle h{size_, data.size()};
  std::string crc;
  put_fixed(crc, crc32c(data));
  append(data);
  append(crc);
  return h;
}

void TableBuilder::close_block() {
  const Handle h = write_section(block_.finish());
  std::string encoded;
  put_fixed(encoded, h.offset);
  put_fixed(encoded, h.size);
  index_.add(largest_, encoded);
}

void TableBuilder::finish() {
  if (!block_.empty()) close_block();
  const Handle bloom = write_section(build_bloom(hashes_, bloom_bits_));
  const Handle index = write_section(index_.finish());
  std::string footer;
  put_fixed(footer, bloom.offset);
  put_fixed(footer, bloom.size);
  put_fixed(footer, index.offset);
  put_fixed(footer, index.size);
  put_fixed(footer, kMagic);
  put_fixed(footer, crc32c(footer));
  append(footer);
  file_->sync();
  file_.reset();  // Windows refuses to reopen a file that is still open for writing.
}

Table::Table(std::filesystem::path path, TableMeta meta, std::shared_ptr<TableContext> context)
    : path_(std::move(path)), meta_(std::move(meta)), context_(std::move(context)) {
  file_.emplace(path_, FileHandle::Mode::kRead);
  if (file_->size() != meta_.size || meta_.size < kFooter) {
    throw CorruptionError("table has the wrong size: " + path_.string());
  }
  char footer[kFooter];
  file_->read_at(meta_.size - kFooter, footer, kFooter);
  if (get_fixed<std::uint64_t>(footer + 32) != kMagic ||
      get_fixed<std::uint32_t>(footer + 40) != crc32c({footer, kFooter - 4})) {
    throw CorruptionError("bad table footer: " + path_.string());
  }
  bloom_ = read_section(get_fixed<std::uint64_t>(footer), get_fixed<std::uint64_t>(footer + 8));
  index_ = std::make_shared<Block>(
      read_section(get_fixed<std::uint64_t>(footer + 16), get_fixed<std::uint64_t>(footer + 24)));
}

Table::~Table() {
  file_.reset();
  if (obsolete_.load(std::memory_order_relaxed)) {
    // If this fails, the file is an orphan that the next open removes.
    std::error_code ignored;
    std::filesystem::remove(path_, ignored);
  }
}

std::string Table::read_section(std::uint64_t offset, std::uint64_t size) const {
  if (offset > meta_.size || size + 4 > meta_.size - offset) {
    throw CorruptionError("bad section location in " + path_.string());
  }
  std::string data(static_cast<std::size_t>(size + 4), '\0');
  file_->read_at(offset, data.data(), data.size());
  const auto expected = get_fixed<std::uint32_t>(data.data() + size);
  data.resize(static_cast<std::size_t>(size));
  if (crc32c(data) != expected) {
    throw CorruptionError("checksum mismatch in " + path_.string() + " at offset " + std::to_string(offset));
  }
  return data;
}

std::shared_ptr<const Block> Table::read_block(std::string_view handle, bool fill_cache) const {
  Reader r(handle);
  const auto offset = r.fixed<std::uint64_t>();
  const auto size = r.fixed<std::uint64_t>();
  const BlockCache::Key key{meta_.number, offset};
  if (auto cached = context_->cache.get(key)) return cached;
  auto block = std::make_shared<const Block>(read_section(offset, size));
  if (fill_cache) context_->cache.insert(key, block);
  return block;
}

std::optional<LookupResult> Table::get(std::string_view key, std::uint64_t seq) const {
  if (!bloom_may_contain(bloom_, key)) {
    context_->bloom_skips.fetch_add(1, std::memory_order_relaxed);
    return std::nullopt;
  }
  const std::string target = make_seek_key(key, seq);
  const auto index = Block::iterator(index_);
  index->seek(target);
  if (!index->valid()) return std::nullopt;
  const auto it = Block::iterator(read_block(index->value(), true));
  it->seek(target);
  if (!it->valid() || user_key(it->key()) != key) return std::nullopt;
  return LookupResult{type_of(it->key()), std::string(it->value())};
}

// Walks the index, opening one data block at a time.
class Table::Iter final : public InternalIterator {
 public:
  Iter(std::shared_ptr<const Table> table, bool fill_cache)
      : table_(std::move(table)), fill_cache_(fill_cache), index_(Block::iterator(table_->index_)) {}

  bool valid() const override { return block_ != nullptr && block_->valid(); }
  std::string_view key() const override { return block_->key(); }
  std::string_view value() const override { return block_->value(); }

  void seek_to_first() override {
    index_->seek_to_first();
    open_block();
    if (block_) block_->seek_to_first();
    skip_exhausted();
  }
  void seek(std::string_view target) override {
    index_->seek(target);
    open_block();
    if (block_) block_->seek(target);
    skip_exhausted();
  }
  void next() override {
    block_->next();
    skip_exhausted();
  }

 private:
  void open_block() {
    block_ = index_->valid() ? Block::iterator(table_->read_block(index_->value(), fill_cache_)) : nullptr;
  }
  void skip_exhausted() {
    while (block_ && !block_->valid()) {
      index_->next();
      open_block();
      if (block_) block_->seek_to_first();
    }
  }

  std::shared_ptr<const Table> table_;
  bool fill_cache_;
  std::unique_ptr<InternalIterator> index_;
  std::unique_ptr<InternalIterator> block_;
};

std::unique_ptr<InternalIterator> Table::iterator(bool fill_cache) const {
  return std::make_unique<Iter>(shared_from_this(), fill_cache);
}

}  // namespace strata
