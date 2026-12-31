#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "file.h"
#include "memtable.h"
#include "strata/db.h"
#include "version.h"
#include "wal.h"

namespace strata {

// Threads and locking:
//   * mu_ guards every member marked below. It is never held during a WAL write,
//     a table write or a table read.
//   * Writers queue up. The one at the front writes for the whole group.
//   * One background thread does all flushes and compactions, so it alone writes
//     the manifest and replaces version_.
//   * Readers copy the shared pointers they need under mu_, then read unlocked.
class DBImpl final : public DB {
 public:
  DBImpl(std::filesystem::path dir, const Options& options);
  ~DBImpl() override;

  void write(const WriteBatch& batch, const WriteOptions& options) override;
  std::optional<std::string> get(std::string_view key, const ReadOptions& options) override;
  std::unique_ptr<Iterator> iterator(const ReadOptions& options) override;
  std::shared_ptr<const Snapshot> snapshot() override;
  void flush() override;
  void compact() override;
  Stats stats() const override;

 private:
  using Lock = std::unique_lock<std::mutex>;
  struct Writer;
  struct View {  // Everything a reader needs.
    std::shared_ptr<const MemTable> mem;
    std::shared_ptr<const MemTable> imm;
    std::shared_ptr<const Version> version;
    std::uint64_t sequence;
  };
  struct Compaction {
    std::array<std::vector<TablePtr>, kLevels> inputs;
    int output_level = 0;
  };
  // Outlives the DB if a snapshot does.
  struct SnapshotList {
    std::mutex mu;
    std::multiset<std::uint64_t> live;
  };
  class SnapshotImpl;

  void recover();
  void remove_unused_files(const Manifest& manifest) const;

  // Runs `writer` in queue order, possibly as part of another writer's group.
  void enqueue(Writer& writer);
  std::exception_ptr commit_group(Lock& lock, std::size_t& group_size);
  void make_room(Lock& lock, bool force);
  void rotate_memtable();

  View view(const ReadOptions& options) const;

  void background_loop();
  void flush_immutable();
  [[nodiscard]] std::optional<Compaction> pick_compaction();
  [[nodiscard]] std::optional<Compaction> full_compaction() const;
  void run_compaction(const Compaction& compaction);
  // Records the edited version in the manifest, then makes it current.
  void install(const std::function<void(Version&)>& edit, std::optional<std::uint64_t> oldest_log);
  TablePtr finish_table(TableBuilder& builder, std::uint64_t number);
  [[nodiscard]] std::uint64_t level_limit(int level) const;

  [[nodiscard]] std::filesystem::path file_path(std::uint64_t number, const char* extension) const;
  [[nodiscard]] std::filesystem::path manifest_path() const { return dir_ / "MANIFEST"; }

  const std::filesystem::path dir_;
  const Options options_;
  std::optional<FileHandle> lock_file_;
  std::shared_ptr<TableContext> tables_;
  std::shared_ptr<SnapshotList> snapshots_ = std::make_shared<SnapshotList>();

  mutable std::mutex mu_;
  std::condition_variable work_cv_;  // Wakes the background thread.
  std::condition_variable done_cv_;  // Wakes threads waiting for background work.
  // Guarded by mu_:
  std::deque<Writer*> writers_;
  std::shared_ptr<MemTable> mem_;
  std::shared_ptr<MemTable> imm_;  // Full memtable being written to a table.
  std::shared_ptr<const Version> version_;
  std::uint64_t last_sequence_ = 0;
  std::uint64_t log_number_ = 0;  // The log that belongs to mem_.
  std::uint64_t compact_requests_ = 0;
  std::uint64_t compact_done_ = 0;
  std::exception_ptr background_error_;
  bool stopping_ = false;
  std::array<std::string, kLevels> compact_cursor_;  // Where to continue per level.
  Stats counters_;

  // Used only by the writer at the front of the queue.
  std::unique_ptr<WalWriter> log_;

  std::atomic<std::uint64_t> next_file_{1};
  std::atomic<bool> imm_pending_{false};  // Lets a compaction notice waiting flushes.
  std::uint64_t oldest_log_ = 0;          // Background thread only.
  std::thread background_;
};

}  // namespace strata
