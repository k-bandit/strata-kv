// StrataKV: an embedded, persistent, ordered key-value store.
//
// Errors (I/O failures, corruption) are reported as strata::Error.
// A missing key is not an error: get() returns std::nullopt.
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace strata {

class Error : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

// Data on disk failed a checksum or could not be decoded.
class CorruptionError : public Error {
 public:
  using Error::Error;
};

struct Options {
  // Writes are buffered in memory up to this size, then written as one table.
  std::size_t memtable_bytes = 4 << 20;
  // Approximate size of the tables produced by compaction.
  std::size_t table_bytes = 2 << 20;
  // Uncompressed size at which a data block is closed.
  std::size_t block_bytes = 4096;
  // Capacity of the shared cache of decoded blocks. 0 disables it.
  std::size_t block_cache_bytes = 8 << 20;
  // Bloom filter size. 10 bits gives roughly 1% false positives. 0 disables it.
  int bloom_bits_per_key = 10;
  // Number of level-0 tables that triggers a compaction.
  int l0_compaction_trigger = 4;
  // Number of level-0 tables at which writers wait for compaction to catch up.
  int l0_stop_writes = 12;
  // Target size of level 1. Each deeper level is ten times larger.
  std::uint64_t level1_bytes = 10 << 20;
};

struct WriteOptions {
  // false: survives a crash of the process, but a power loss may drop the most
  //        recent writes. Whatever survives is always a prefix of the writes.
  // true:  write() returns only once the data has been synced to the device.
  bool sync = false;
};

// A group of updates that is applied atomically.
class WriteBatch {
 public:
  void put(std::string_view key, std::string_view value);
  void del(std::string_view key);
  void clear();
  [[nodiscard]] std::size_t count() const { return count_; }
  [[nodiscard]] bool empty() const { return count_ == 0; }

 private:
  friend class DBImpl;
  std::string ops_;
  std::uint32_t count_ = 0;
};

// A consistent, read-only view of the database at one point in time.
// Holding one keeps the old versions it can see from being compacted away.
class Snapshot {
 public:
  virtual ~Snapshot() = default;
  [[nodiscard]] virtual std::uint64_t sequence() const = 0;
};

struct ReadOptions {
  // Read as of this snapshot, or the latest state when null.
  std::shared_ptr<const Snapshot> snapshot;
};

// Forward iterator over live keys in ascending byte order. It sees the state as
// of its creation. key() and value() stay valid until the next move.
class Iterator {
 public:
  virtual ~Iterator() = default;
  [[nodiscard]] virtual bool valid() const = 0;
  virtual void seek_to_first() = 0;
  // Moves to the first key >= target.
  virtual void seek(std::string_view target) = 0;
  virtual void next() = 0;
  [[nodiscard]] virtual std::string_view key() const = 0;
  [[nodiscard]] virtual std::string_view value() const = 0;
};

struct Stats {
  std::vector<std::size_t> files_per_level;
  std::vector<std::uint64_t> bytes_per_level;
  std::uint64_t flushes = 0;
  std::uint64_t compactions = 0;
  std::uint64_t user_bytes = 0;   // Size of the batches passed to write().
  std::uint64_t table_bytes = 0;  // Bytes written to tables, compaction included.
  std::uint64_t wal_syncs = 0;
  std::uint64_t cache_hits = 0;
  std::uint64_t cache_misses = 0;
  std::uint64_t bloom_skips = 0;  // Table reads avoided by a Bloom filter.
};

// All methods are safe to call from several threads. Iterators, and the WriteBatch
// passed in, must not be shared between threads without locking. Iterators and
// snapshots may outlive the DB.
class DB {
 public:
  // Opens the database in `dir`, creating it if needed and recovering from the
  // write-ahead log after a crash. Only one DB may have a directory open.
  static std::unique_ptr<DB> open(const std::filesystem::path& dir, const Options& options = {});

  virtual ~DB() = default;

  virtual void write(const WriteBatch& batch, const WriteOptions& options = {}) = 0;
  void put(std::string_view key, std::string_view value, const WriteOptions& options = {});
  void del(std::string_view key, const WriteOptions& options = {});

  virtual std::optional<std::string> get(std::string_view key, const ReadOptions& options = {}) = 0;
  virtual std::unique_ptr<Iterator> iterator(const ReadOptions& options = {}) = 0;
  virtual std::shared_ptr<const Snapshot> snapshot() = 0;

  // Writes the in-memory data to a table and waits for it.
  virtual void flush() = 0;
  // Merges every table into one level, reclaiming overwritten and deleted data.
  virtual void compact() = 0;
  virtual Stats stats() const = 0;
};

}  // namespace strata
