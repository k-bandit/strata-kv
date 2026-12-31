// Immutable sorted table file.
//
//   data blocks | bloom filter | index block | footer
//
// The index maps the last key of each data block to its location. Every section
// is followed by its own CRC-32C, checked whenever it is read from disk.
#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "block.h"
#include "block_cache.h"
#include "file.h"
#include "memtable.h"
#include "strata/db.h"

namespace strata {

// State shared by all tables of a database.
struct TableContext {
  explicit TableContext(std::size_t cache_bytes) : cache(cache_bytes) {}
  BlockCache cache;
  std::atomic<std::uint64_t> bloom_skips{0};
};

class TableBuilder {
 public:
  TableBuilder(const std::filesystem::path& path, const Options& options);
  // Keys must be added in increasing internal-key order.
  void add(std::string_view internal_key, std::string_view value);
  void finish();  // Writes the metadata, then syncs and closes the file.
  [[nodiscard]] std::uint64_t file_size() const { return size_; }
  [[nodiscard]] std::uint64_t estimated_size() const { return size_ + block_.size(); }
  [[nodiscard]] const std::string& smallest() const { return smallest_; }
  [[nodiscard]] const std::string& largest() const { return largest_; }

 private:
  struct Handle {
    std::uint64_t offset;
    std::uint64_t size;
  };
  Handle write_section(std::string_view data);
  void close_block();

  void append(std::string_view data);

  std::optional<WritableFile> file_;
  std::uint64_t size_ = 0;
  std::size_t block_bytes_;
  int bloom_bits_;
  BlockBuilder block_;
  BlockBuilder index_;
  std::vector<std::uint64_t> hashes_;
  std::string smallest_;
  std::string largest_;
};

struct TableMeta {
  std::uint64_t number = 0;
  std::uint64_t size = 0;
  std::string smallest;  // Internal keys.
  std::string largest;
};

// An open table. Readers share ownership, so a table replaced by compaction stays
// readable until its last reader is done, and only then is the file deleted.
class Table : public std::enable_shared_from_this<Table> {
 public:
  Table(std::filesystem::path path, TableMeta meta, std::shared_ptr<TableContext> context);
  ~Table();
  Table(const Table&) = delete;
  Table& operator=(const Table&) = delete;

  [[nodiscard]] const TableMeta& meta() const { return meta_; }
  [[nodiscard]] std::optional<LookupResult> get(std::string_view user_key, std::uint64_t seq) const;
  // fill_cache=false keeps bulk scans from evicting blocks that lookups need.
  [[nodiscard]] std::unique_ptr<InternalIterator> iterator(bool fill_cache) const;
  void mark_obsolete() { obsolete_.store(true, std::memory_order_relaxed); }

 private:
  class Iter;
  std::string read_section(std::uint64_t offset, std::uint64_t size) const;
  std::shared_ptr<const Block> read_block(std::string_view handle, bool fill_cache) const;

  std::filesystem::path path_;
  TableMeta meta_;
  std::shared_ptr<TableContext> context_;
  std::optional<FileHandle> file_;
  std::string bloom_;
  std::shared_ptr<const Block> index_;
  std::atomic<bool> obsolete_{false};
};

}  // namespace strata
