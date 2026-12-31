#include "db_impl.h"

#include <algorithm>
#include <map>
#include <system_error>

#include "coding.h"

namespace strata {
namespace fs = std::filesystem;

namespace {

constexpr std::size_t kMaxKey = 64 << 10;
constexpr std::size_t kMaxValue = 256 << 20;
constexpr std::size_t kMaxBatch = std::size_t{1} << 30;
constexpr std::size_t kMaxGroup = 1 << 20;
constexpr std::size_t kBatchHeader = 12;  // fixed64 first sequence, fixed32 count

template <typename Fn>
void for_each_op(std::string_view ops, Fn&& fn) {
  Reader r(ops);
  while (!r.done()) {
    const auto type = static_cast<ValueType>(r.bytes(1)[0]);
    if (type != ValueType::kValue && type != ValueType::kDeletion) throw CorruptionError("bad operation in log");
    const std::string_view key = r.string();
    fn(type, key, type == ValueType::kValue ? r.string() : std::string_view{});
  }
}

// Turns the stream of internal versions into the live keys at one sequence.
class DBIterator final : public Iterator {
 public:
  DBIterator(std::unique_ptr<InternalIterator> it, std::uint64_t seq) : it_(std::move(it)), seq_(seq) {}

  bool valid() const override { return it_->valid(); }
  std::string_view key() const override { return user_key(it_->key()); }
  std::string_view value() const override { return it_->value(); }
  void seek_to_first() override {
    it_->seek_to_first();
    settle(false);
  }
  void seek(std::string_view target) override {
    it_->seek(make_seek_key(target, seq_));
    settle(false);
  }
  void next() override {
    skip_.assign(key());
    it_->next();
    settle(true);
  }

 private:
  // Advances to the newest visible version of the next key that is not deleted.
  void settle(bool skipping) {
    for (; it_->valid(); it_->next()) {
      const std::string_view k = it_->key();
      if (sequence_of(k) > seq_) continue;
      if (skipping && user_key(k) == skip_) continue;
      if (type_of(k) == ValueType::kValue) return;
      skip_.assign(user_key(k));
      skipping = true;
    }
  }

  std::unique_ptr<InternalIterator> it_;
  std::uint64_t seq_;
  std::string skip_;
};

}  // namespace

// ---- Public API helpers ----------------------------------------------------

void WriteBatch::put(std::string_view key, std::string_view value) {
  if (key.size() > kMaxKey || value.size() > kMaxValue) throw Error("key or value too large");
  ops_.push_back(static_cast<char>(ValueType::kValue));
  put_string(ops_, key);
  put_string(ops_, value);
  ++count_;
}

void WriteBatch::del(std::string_view key) {
  if (key.size() > kMaxKey) throw Error("key too large");
  ops_.push_back(static_cast<char>(ValueType::kDeletion));
  put_string(ops_, key);
  ++count_;
}

void WriteBatch::clear() {
  ops_.clear();
  count_ = 0;
}

void DB::put(std::string_view key, std::string_view value, const WriteOptions& options) {
  WriteBatch b;
  b.put(key, value);
  write(b, options);
}

void DB::del(std::string_view key, const WriteOptions& options) {
  WriteBatch b;
  b.del(key);
  write(b, options);
}

std::unique_ptr<DB> DB::open(const fs::path& dir, const Options& options) {
  return std::make_unique<DBImpl>(dir, options);
}

// ---- Opening and recovery --------------------------------------------------

DBImpl::DBImpl(fs::path dir, const Options& options)
    : dir_(std::move(dir)), options_(options), tables_(std::make_shared<TableContext>(options.block_cache_bytes)) {
  if (options.memtable_bytes == 0 || options.table_bytes == 0 || options.block_bytes == 0 ||
      options.l0_compaction_trigger < 1 || options.l0_stop_writes <= options.l0_compaction_trigger) {
    throw Error("invalid options");
  }
  try {
    fs::create_directories(dir_);
    lock_file_.emplace(dir_ / "LOCK", FileHandle::Mode::kLock);
    recover();
  } catch (const fs::filesystem_error& e) {
    throw Error(e.what());
  }
  background_ = std::thread([this] { background_loop(); });
}

DBImpl::~DBImpl() {
  {
    const std::lock_guard lock(mu_);
    stopping_ = true;
  }
  work_cv_.notify_all();
  background_.join();
  try {
    log_->sync();  // Unflushed data stays in the log and is replayed on open.
  } catch (const Error&) {
    // Destructors must not throw. Callers that need certainty use sync writes.
  }
}

fs::path DBImpl::file_path(std::uint64_t number, const char* extension) const {
  std::string name = std::to_string(number);
  if (name.size() < 6) name.insert(0, 6 - name.size(), '0');
  return dir_ / (name + extension);
}

void DBImpl::recover() {
  Manifest manifest;
  if (fs::exists(manifest_path())) manifest = Manifest::load(manifest_path());

  // Files created after the last manifest update can have numbers past next_file.
  std::uint64_t next = manifest.next_file;
  std::map<std::uint64_t, fs::path> logs;
  for (const auto& entry : fs::directory_iterator(dir_)) {
    const std::string stem = entry.path().stem().string();
    const std::string ext = entry.path().extension().string();
    if ((ext != ".log" && ext != ".sst") || stem.empty() || stem.size() > 19 ||
        stem.find_first_not_of("0123456789") != std::string::npos) {
      continue;
    }
    const std::uint64_t number = std::stoull(stem);
    next = std::max(next, number + 1);
    if (ext == ".log" && number >= manifest.oldest_log) logs.emplace(number, entry.path());
  }
  next_file_ = next;

  Version version;
  for (std::size_t level = 0; level < kLevels; ++level) {
    for (const TableMeta& meta : manifest.levels[level]) {
      version.levels[level].push_back(std::make_shared<Table>(file_path(meta.number, ".sst"), meta, tables_));
    }
  }

  // Replay the logs into level-0 tables.
  std::uint64_t last = manifest.last_sequence;
  auto mem = std::make_shared<MemTable>();
  const auto write_out = [&] {
    if (mem->empty()) return;
    const std::uint64_t number = next_file_++;
    TableBuilder builder(file_path(number, ".sst"), options_);
    const auto it = mem->iterator();
    for (it->seek_to_first(); it->valid(); it->next()) builder.add(it->key(), it->value());
    const TablePtr table = finish_table(builder, number);
    version.levels[0].push_back(table);
    manifest.levels[0].push_back(table->meta());
    mem = std::make_shared<MemTable>();
  };
  for (const auto& [number, path] : logs) {
    // A log is synced before its successor is created, so only the last one can
    // have been cut short by a crash.
    const bool newest = number == logs.rbegin()->first;
    replay_wal(path, newest, [&](std::string_view payload) {
      Reader header(payload);
      std::uint64_t seq = header.fixed<std::uint64_t>();
      const auto count = header.fixed<std::uint32_t>();
      const std::uint64_t first = seq;
      for_each_op(payload.substr(kBatchHeader), [&](ValueType type, std::string_view key, std::string_view value) {
        mem->add(seq++, type, key, value);
      });
      if (seq - first != count) throw CorruptionError("wrong operation count in log");
      last = std::max(last, seq - 1);
      if (mem->bytes_used() >= options_.memtable_bytes) write_out();
    });
  }
  write_out();

  // The manifest must stop referring to the old logs before the new one exists.
  // Otherwise, after a second crash, an old log with a torn tail would no longer
  // be the newest one and its tail would look like corruption.
  log_number_ = next_file_++;
  manifest.next_file = next_file_;
  manifest.last_sequence = last;
  manifest.oldest_log = log_number_;
  sync_dir(dir_);
  manifest.save(manifest_path());
  log_ = std::make_unique<WalWriter>(file_path(log_number_, ".log"));
  sync_dir(dir_);

  last_sequence_ = last;
  oldest_log_ = log_number_;
  mem_ = std::make_shared<MemTable>();
  version_ = std::make_shared<const Version>(std::move(version));
  remove_unused_files(manifest);
}

// Removes what a crash left behind: unfinished tables, replaced tables, old logs.
void DBImpl::remove_unused_files(const Manifest& manifest) const {
  std::set<fs::path> keep{file_path(manifest.oldest_log, ".log")};
  for (const auto& level : manifest.levels) {
    for (const TableMeta& t : level) keep.insert(file_path(t.number, ".sst"));
  }
  std::vector<fs::path> unused;
  for (const auto& entry : fs::directory_iterator(dir_)) {
    const fs::path ext = entry.path().extension();
    if ((ext == ".sst" || ext == ".log" || ext == ".tmp") && !keep.contains(entry.path())) {
      unused.push_back(entry.path());
    }
  }
  std::error_code ignored;
  for (const fs::path& p : unused) fs::remove(p, ignored);
}

// ---- Writing ---------------------------------------------------------------

struct DBImpl::Writer {
  const WriteBatch* batch;  // Null for flush().
  bool sync;
  bool done = false;
  std::exception_ptr error;
  std::condition_variable cv;
};

void DBImpl::write(const WriteBatch& batch, const WriteOptions& options) {
  if (batch.empty()) return;
  if (batch.ops_.size() > kMaxBatch) throw Error("batch too large");
  Writer w{&batch, options.sync, false, nullptr, {}};
  enqueue(w);
}

// Group commit: while one writer waits for the disk, others line up behind it.
// The next leader commits all of them with a single log record and sync.
void DBImpl::enqueue(Writer& w) {
  Lock lock(mu_);
  writers_.push_back(&w);
  w.cv.wait(lock, [&] { return w.done || writers_.front() == &w; });
  if (!w.done) {
    std::size_t group = 1;
    const std::exception_ptr error = commit_group(lock, group);
    for (std::size_t i = 0; i < group; ++i) {
      Writer* member = writers_.front();
      writers_.pop_front();
      member->error = error;
      member->done = true;
      if (member != &w) member->cv.notify_one();
    }
    if (!writers_.empty()) writers_.front()->cv.notify_one();
  }
  if (w.error) std::rethrow_exception(w.error);
}

std::exception_ptr DBImpl::commit_group(Lock& lock, std::size_t& group) {
  try {
    const Writer& leader = *writers_.front();
    make_room(lock, leader.batch == nullptr);
    if (leader.batch == nullptr) return nullptr;

    std::string record;
    put_fixed(record, last_sequence_ + 1);
    put_fixed(record, std::uint32_t{0});
    std::uint32_t count = 0;
    bool sync = false;
    group = 0;
    for (const Writer* w : writers_) {
      if (w->batch == nullptr) break;
      if (group > 0 && record.size() + w->batch->ops_.size() > kMaxGroup) break;
      record += w->batch->ops_;
      count += w->batch->count_;
      sync = sync || w->sync;
      ++group;
    }
    std::string encoded_count;
    put_fixed(encoded_count, count);
    record.replace(8, 4, encoded_count);

    // Only the front writer touches log_ and adds to mem_, so both are safe to use
    // without the lock. Readers ignore the new entries until last_sequence_ moves.
    std::uint64_t seq = last_sequence_ + 1;
    MemTable& mem = *mem_;
    std::exception_ptr error;
    lock.unlock();
    try {
      log_->append(record);
      if (sync) log_->sync();
      for_each_op(
          std::string_view(record).substr(kBatchHeader),
          [&](ValueType type, std::string_view key, std::string_view value) { mem.add(seq++, type, key, value); });
    } catch (...) {
      error = std::current_exception();
    }
    lock.lock();
    if (error) {
      // The end of the log is now unknown, so nothing may be appended after it.
      if (!background_error_) background_error_ = error;
      done_cv_.notify_all();
      return error;
    }
    last_sequence_ += count;
    counters_.user_bytes += record.size() - kBatchHeader;
    if (sync) ++counters_.wal_syncs;
    return nullptr;
  } catch (...) {
    return std::current_exception();
  }
}

// Ensures mem_ can take a write, waiting for the background thread if it has
// fallen behind. With `force`, replaces mem_ even if it is not full.
void DBImpl::make_room(Lock& lock, bool force) {
  while (true) {
    if (background_error_) std::rethrow_exception(background_error_);
    if (!force && mem_->bytes_used() < options_.memtable_bytes) return;
    if (mem_->empty()) return;
    if (imm_ || version_->levels[0].size() >= static_cast<std::size_t>(options_.l0_stop_writes)) {
      done_cv_.wait(lock);
      continue;
    }
    rotate_memtable();
    return;
  }
}

void DBImpl::rotate_memtable() {
  // Sync the old log first. Otherwise a synced write in the new log could survive
  // a power loss that takes older writes with it, leaving a hole in the history.
  try {
    log_->sync();
    const std::uint64_t number = next_file_++;
    auto log = std::make_unique<WalWriter>(file_path(number, ".log"));
    sync_dir(dir_);
    log_ = std::move(log);
    log_number_ = number;
  } catch (...) {
    background_error_ = std::current_exception();
    done_cv_.notify_all();
    throw;
  }
  imm_ = std::move(mem_);
  mem_ = std::make_shared<MemTable>();
  imm_pending_ = true;
  work_cv_.notify_one();
}

void DBImpl::flush() {
  Writer w{nullptr, false, false, nullptr, {}};
  enqueue(w);
  Lock lock(mu_);
  done_cv_.wait(lock, [&] { return !imm_ || background_error_; });
  if (background_error_) std::rethrow_exception(background_error_);
}

// ---- Reading ---------------------------------------------------------------

class DBImpl::SnapshotImpl final : public Snapshot {
 public:
  SnapshotImpl(std::shared_ptr<SnapshotList> list, std::uint64_t seq) : list_(std::move(list)), seq_(seq) {
    const std::lock_guard lock(list_->mu);
    list_->live.insert(seq_);
  }
  ~SnapshotImpl() override {
    const std::lock_guard lock(list_->mu);
    list_->live.erase(list_->live.find(seq_));
  }
  std::uint64_t sequence() const override { return seq_; }

 private:
  std::shared_ptr<SnapshotList> list_;
  std::uint64_t seq_;
};

std::shared_ptr<const Snapshot> DBImpl::snapshot() {
  // Registered under mu_, so a compaction can't start in between and miss it.
  const std::lock_guard lock(mu_);
  return std::make_shared<SnapshotImpl>(snapshots_, last_sequence_);
}

DBImpl::View DBImpl::view(const ReadOptions& options) const {
  const std::lock_guard lock(mu_);
  return {mem_, imm_, version_, options.snapshot ? options.snapshot->sequence() : last_sequence_};
}

std::optional<std::string> DBImpl::get(std::string_view key, const ReadOptions& options) {
  const View v = view(options);
  std::optional<LookupResult> r = v.mem->get(key, v.sequence);
  if (!r && v.imm) r = v.imm->get(key, v.sequence);
  if (!r) r = v.version->get(key, v.sequence);
  if (!r || r->type == ValueType::kDeletion) return std::nullopt;
  return std::move(r->value);
}

std::unique_ptr<Iterator> DBImpl::iterator(const ReadOptions& options) {
  const View v = view(options);
  std::vector<std::unique_ptr<InternalIterator>> inputs;
  inputs.push_back(v.mem->iterator());
  if (v.imm) inputs.push_back(v.imm->iterator());
  v.version->add_iterators(inputs);
  return std::make_unique<DBIterator>(make_merging_iterator(std::move(inputs)), v.sequence);
}

Stats DBImpl::stats() const {
  const std::lock_guard lock(mu_);
  Stats s = counters_;
  for (int level = 0; level < kLevels; ++level) {
    s.files_per_level.push_back(version_->levels[static_cast<std::size_t>(level)].size());
    s.bytes_per_level.push_back(version_->level_bytes(level));
  }
  s.cache_hits = tables_->cache.hits();
  s.cache_misses = tables_->cache.misses();
  s.bloom_skips = tables_->bloom_skips.load(std::memory_order_relaxed);
  return s;
}

// ---- Background work -------------------------------------------------------

void DBImpl::background_loop() {
  Lock lock(mu_);
  while (true) {
    std::optional<Compaction> compaction;
    if (!background_error_ && !stopping_ && !imm_) {
      if (compact_done_ == compact_requests_) compaction = pick_compaction();
    }
    const bool full = compact_done_ < compact_requests_;
    if (stopping_) return;
    if (background_error_ || (!imm_ && !full && !compaction)) {
      work_cv_.wait(lock);
      continue;
    }
    const bool flush_first = imm_ != nullptr;
    const std::uint64_t request = compact_requests_;
    if (!flush_first && full) compaction = full_compaction();
    lock.unlock();
    std::exception_ptr error;
    try {
      if (flush_first) {
        flush_immutable();
      } else if (compaction) {
        run_compaction(*compaction);
      }
    } catch (...) {
      error = std::current_exception();
    }
    compaction.reset();  // May delete files, so do it without the lock.
    lock.lock();
    if (error && !background_error_) background_error_ = error;
    if (!flush_first && full) compact_done_ = request;
    done_cv_.notify_all();
  }
}

void DBImpl::flush_immutable() {
  std::shared_ptr<const MemTable> imm;
  std::uint64_t live_log = 0;
  {
    const std::lock_guard lock(mu_);
    imm = imm_;
    live_log = log_number_;
  }
  const std::uint64_t number = next_file_++;
  TableBuilder builder(file_path(number, ".sst"), options_);
  const auto it = imm->iterator();
  for (it->seek_to_first(); it->valid(); it->next()) builder.add(it->key(), it->value());
  const TablePtr table = finish_table(builder, number);

  const std::uint64_t old_log = oldest_log_;
  install([&](Version& v) { v.levels[0].push_back(table); }, live_log);
  for (std::uint64_t n = old_log; n < live_log; ++n) {
    std::error_code ignored;
    fs::remove(file_path(n, ".log"), ignored);
  }
}

TablePtr DBImpl::finish_table(TableBuilder& builder, std::uint64_t number) {
  builder.finish();
  return std::make_shared<Table>(file_path(number, ".sst"),
                                 TableMeta{number, builder.file_size(), builder.smallest(), builder.largest()},
                                 tables_);
}

void DBImpl::install(const std::function<void(Version&)>& edit, std::optional<std::uint64_t> oldest_log) {
  Manifest m;
  std::shared_ptr<const Version> base;
  {
    const std::lock_guard lock(mu_);
    base = version_;
    m.last_sequence = last_sequence_;
  }
  auto next = std::make_shared<Version>(*base);
  edit(*next);
  for (std::size_t level = 0; level < kLevels; ++level) {
    for (const TablePtr& t : next->levels[level]) m.levels[level].push_back(t->meta());
  }
  m.next_file = next_file_;
  m.oldest_log = oldest_log.value_or(oldest_log_);
  sync_dir(dir_);  // New tables must be durable before the manifest names them.
  m.save(manifest_path());
  oldest_log_ = m.oldest_log;

  const std::lock_guard lock(mu_);
  version_ = std::move(next);
  if (oldest_log) {
    // Same critical section, so readers always find the data in one place or the other.
    imm_.reset();
    imm_pending_ = false;
    ++counters_.flushes;
    counters_.table_bytes += version_->levels[0].back()->meta().size;
    done_cv_.notify_all();
  }
}

std::uint64_t DBImpl::level_limit(int level) const {
  std::uint64_t limit = options_.level1_bytes;
  for (int i = 1; i < level; ++i) limit *= 10;
  return limit;
}

// Leveled compaction: take the level that is furthest over its limit and merge
// part of it into the next one.
std::optional<DBImpl::Compaction> DBImpl::pick_compaction() {
  const Version& v = *version_;
  int best = -1;
  double best_score = 1.0;
  for (int level = 0; level < kLevels - 1; ++level) {
    const double score = level == 0
                             ? static_cast<double>(v.levels[0].size()) / options_.l0_compaction_trigger
                             : static_cast<double>(v.level_bytes(level)) / static_cast<double>(level_limit(level) + 1);
    if (score >= best_score && (best < 0 || score > best_score)) {
      best = level;
      best_score = score;
    }
  }
  if (best < 0) return std::nullopt;

  Compaction c;
  c.output_level = best + 1;
  const auto from = static_cast<std::size_t>(best);
  std::string lo;
  std::string hi;
  if (best == 0) {
    c.inputs[0] = v.levels[0];
    lo = user_key(v.levels[0][0]->meta().smallest);
    hi = user_key(v.levels[0][0]->meta().largest);
    for (const TablePtr& t : v.levels[0]) {
      lo = std::min(lo, std::string(user_key(t->meta().smallest)));
      hi = std::max(hi, std::string(user_key(t->meta().largest)));
    }
  } else {
    // Go through the key space in turn, so every range gets compacted.
    const auto& tables = v.levels[from];
    auto it = std::find_if(tables.begin(), tables.end(), [&](const TablePtr& t) {
      return std::string_view(t->meta().largest) != compact_cursor_[from] &&
             (compact_cursor_[from].empty() || compare_internal(t->meta().largest, compact_cursor_[from]) > 0);
    });
    if (it == tables.end()) it = tables.begin();
    c.inputs[from] = {*it};
    compact_cursor_[from] = (*it)->meta().largest;
    lo = user_key((*it)->meta().smallest);
    hi = user_key((*it)->meta().largest);
  }
  c.inputs[from + 1] = v.overlapping(best + 1, lo, hi);
  return c;
}

std::optional<DBImpl::Compaction> DBImpl::full_compaction() const {
  Compaction c;
  c.inputs = version_->levels;
  bool any = false;
  for (int level = 0; level < kLevels; ++level) {
    if (c.inputs[static_cast<std::size_t>(level)].empty()) continue;
    any = true;
    c.output_level = std::max(level, 1);
  }
  if (!any) return std::nullopt;
  return c;
}

void DBImpl::run_compaction(const Compaction& c) {
  std::shared_ptr<const Version> base;
  std::uint64_t oldest_visible = 0;
  {
    const std::lock_guard lock(mu_);
    base = version_;
    oldest_visible = last_sequence_;
    const std::lock_guard snapshots(snapshots_->mu);
    if (!snapshots_->live.empty()) oldest_visible = std::min(oldest_visible, *snapshots_->live.begin());
  }

  std::vector<std::unique_ptr<InternalIterator>> inputs;
  for (const TablePtr& t : c.inputs[0]) inputs.push_back(t->iterator(false));
  for (std::size_t level = 1; level < kLevels; ++level) {
    if (!c.inputs[level].empty()) inputs.push_back(make_level_iterator(c.inputs[level], false));
  }
  const auto it = make_merging_iterator(std::move(inputs));

  std::vector<TablePtr> outputs;
  std::unique_ptr<TableBuilder> builder;
  std::uint64_t number = 0;
  const auto close_output = [&] {
    if (!builder) return;
    outputs.push_back(finish_table(*builder, number));
    builder.reset();
  };
  // Could an older version of this key exist below the output level?
  const auto exists_deeper = [&](std::string_view key) {
    for (int level = c.output_level + 1; level < kLevels; ++level) {
      if (!base->overlapping(level, key, key).empty()) return true;
    }
    return false;
  };

  std::string current;
  bool have_current = false;
  std::uint64_t newer_sequence = kMaxSequence;  // Of the previous version of `current`.
  for (it->seek_to_first(); it->valid(); it->next()) {
    // A long compaction must not make writers wait for memtable space.
    if (imm_pending_.load(std::memory_order_relaxed)) flush_immutable();

    const std::string_view ikey = it->key();
    const std::string_view key = user_key(ikey);
    if (!have_current || key != current) {
      current.assign(key);
      have_current = true;
      newer_sequence = kMaxSequence;
      // Split only between user keys, so all versions of a key stay in one table.
      if (builder && builder->estimated_size() >= options_.table_bytes) close_output();
    }
    const std::uint64_t seq = sequence_of(ikey);
    // Every snapshot sees a newer version than this one.
    const bool shadowed = newer_sequence <= oldest_visible;
    // A deletion marker is only needed while it hides something.
    const bool stale_marker = type_of(ikey) == ValueType::kDeletion && seq <= oldest_visible && !exists_deeper(key);
    newer_sequence = seq;
    if (shadowed || stale_marker) continue;

    if (!builder) {
      number = next_file_++;
      builder = std::make_unique<TableBuilder>(file_path(number, ".sst"), options_);
    }
    builder->add(ikey, it->value());
  }
  close_output();

  install(
      [&](Version& v) {
        for (std::size_t level = 0; level < kLevels; ++level) {
          std::erase_if(v.levels[level], [&](const TablePtr& t) {
            return std::find(c.inputs[level].begin(), c.inputs[level].end(), t) != c.inputs[level].end();
          });
        }
        auto& out = v.levels[static_cast<std::size_t>(c.output_level)];
        out.insert(out.end(), outputs.begin(), outputs.end());
        std::sort(out.begin(), out.end(), [](const TablePtr& a, const TablePtr& b) {
          return compare_internal(a->meta().smallest, b->meta().smallest) < 0;
        });
      },
      std::nullopt);

  for (const auto& level : c.inputs) {
    for (const TablePtr& t : level) t->mark_obsolete();
  }
  const std::lock_guard lock(mu_);
  ++counters_.compactions;
  for (const TablePtr& t : outputs) counters_.table_bytes += t->meta().size;
}

void DBImpl::compact() {
  flush();
  Lock lock(mu_);
  const std::uint64_t request = ++compact_requests_;
  work_cv_.notify_one();
  done_cv_.wait(lock, [&] { return compact_done_ >= request || background_error_; });
  if (background_error_) std::rethrow_exception(background_error_);
}

}  // namespace strata
