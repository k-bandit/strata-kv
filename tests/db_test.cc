// Behaviour of the public API.
#include <random>
#include <thread>

#include "test_util.h"

namespace strata {
namespace {

using test::dump;
using test::key_name;
using test::Model;
using test::TempDir;
using test::tiny;

TEST(DB, PutGetDelete) {
  const TempDir dir;
  const auto db = DB::open(dir.path());
  EXPECT_FALSE(db->get("a").has_value());
  db->put("a", "1");
  db->put("a", "2");
  db->put("empty", "");
  const std::string binary("\0\xff\n", 3);
  db->put(binary, binary);
  EXPECT_EQ(db->get("a"), "2");
  EXPECT_EQ(db->get("empty"), "");
  EXPECT_EQ(db->get(binary), binary);
  db->del("a");
  db->del("never existed");
  EXPECT_FALSE(db->get("a").has_value());
}

TEST(DB, BatchAppliesInOrder) {
  const TempDir dir;
  const auto db = DB::open(dir.path());
  WriteBatch b;
  b.put("a", "1");
  b.del("a");
  b.put("b", "1");
  b.put("b", "2");
  db->write(b);
  EXPECT_EQ(dump(*db), (Model{{"b", "2"}}));
}

TEST(DB, OnlyOneInstanceMayOpenADirectory) {
  const TempDir dir;
  auto db = DB::open(dir.path());
  EXPECT_THROW(DB::open(dir.path()), Error);
  db.reset();
  EXPECT_NO_THROW(DB::open(dir.path()));
}

TEST(DB, SnapshotSurvivesOverwritesAndCompaction) {
  const TempDir dir;
  const auto db = DB::open(dir.path(), tiny());
  for (int i = 0; i < 500; ++i) db->put(key_name(i), "old");
  auto snap = db->snapshot();
  for (int i = 0; i < 500; ++i) i % 2 != 0 ? db->del(key_name(i)) : db->put(key_name(i), "new");
  db->compact();
  EXPECT_EQ(db->get(key_name(1), {snap}), "old");
  EXPECT_EQ(db->get(key_name(2), {snap}), "old");
  EXPECT_FALSE(db->get(key_name(1)).has_value());
  EXPECT_EQ(db->get(key_name(2)), "new");
  EXPECT_EQ(dump(*db, {snap}).size(), 500u);
  EXPECT_EQ(dump(*db).size(), 250u);
}

// The versions of this key are far larger than one table. They must still end up
// together, because a lookup only opens one table per level.
TEST(DB, ManyVersionsOfOneKeyStayReadable) {
  const TempDir dir;
  const auto db = DB::open(dir.path(), tiny());
  std::vector<std::shared_ptr<const Snapshot>> snapshots;
  const auto version = [](int i) { return std::to_string(i) + std::string(2000, 'v'); };
  for (int i = 0; i < 60; ++i) {
    db->put("before" + std::to_string(i), version(i));
    db->put("key", version(i));
    db->put("later" + std::to_string(i), version(i));
    snapshots.push_back(db->snapshot());
  }
  db->compact();
  for (int i = 0; i < 60; ++i) {
    EXPECT_EQ(db->get("key", {snapshots[static_cast<std::size_t>(i)]}), version(i)) << "version " << i;
  }
}

TEST(DB, CompactionReclaimsDeletedData) {
  const TempDir dir;
  const auto db = DB::open(dir.path(), tiny());
  for (int i = 0; i < 2000; ++i) db->put(key_name(i), std::string(100, 'x'));
  for (int i = 0; i < 2000; ++i) db->del(key_name(i));
  db->compact();
  for (const std::size_t n : db->stats().files_per_level) EXPECT_EQ(n, 0u);
  EXPECT_TRUE(test::files_with(dir.path(), ".sst").empty());
  EXPECT_TRUE(dump(*db).empty());
}

TEST(DB, IteratorOutlivesTheDatabase) {
  const TempDir dir;
  auto db = DB::open(dir.path(), tiny());
  for (int i = 0; i < 1000; ++i) db->put(key_name(i), "v");
  const auto it = db->iterator();
  const auto snap = db->snapshot();
  for (int i = 0; i < 1000; ++i) db->del(key_name(i));
  db->compact();
  db.reset();
  int n = 0;
  for (it->seek_to_first(); it->valid(); it->next()) ++n;
  EXPECT_EQ(n, 1000);
}

// Runs random operations against both the database and a std::map, with snapshots,
// flushes, compactions and reopens mixed in. They must always agree.
class ModelTest : public ::testing::TestWithParam<unsigned> {};

TEST_P(ModelTest, AgreesWithAStdMap) {
  const TempDir dir;
  std::mt19937 rng(GetParam());
  const auto pick = [&](int n) { return static_cast<int>(rng() % static_cast<unsigned>(n)); };
  auto db = DB::open(dir.path(), tiny());
  Model model;
  std::vector<std::pair<std::shared_ptr<const Snapshot>, Model>> snapshots;

  for (int step = 0; step < 6000; ++step) {
    const std::string key = key_name(pick(800));
    const int op = pick(1000);
    if (op < 550) {
      const std::string value(static_cast<std::size_t>(pick(200)), static_cast<char>('a' + pick(26)));
      db->put(key, value);
      model[key] = value;
    } else if (op < 700) {
      db->del(key);
      model.erase(key);
    } else if (op < 750) {
      WriteBatch b;
      for (int i = pick(20); i >= 0; --i) {
        const std::string k = key_name(pick(800));
        if (pick(3) == 0) {
          b.del(k);
          model.erase(k);
        } else {
          b.put(k, std::to_string(step));
          model[k] = std::to_string(step);
        }
      }
      db->write(b);
    } else if (op < 950) {
      const auto want = model.find(key);
      const auto got = db->get(key);
      ASSERT_EQ(got.has_value(), want != model.end()) << key;
      if (got) {
        ASSERT_EQ(*got, want->second);
      }
    } else if (op < 985) {
      const auto it = db->iterator();
      it->seek(key);
      auto want = model.lower_bound(key);
      for (int i = 0; i < 20 && want != model.end(); ++i, ++want, it->next()) {
        ASSERT_TRUE(it->valid());
        ASSERT_EQ(it->key(), want->first);
        ASSERT_EQ(it->value(), want->second);
      }
      if (want == model.end()) {
        ASSERT_FALSE(it->valid());
      }
    } else if (op < 990) {
      if (snapshots.size() == 3) snapshots.erase(snapshots.begin());
      snapshots.emplace_back(db->snapshot(), model);
    } else if (op < 995) {
      for (const auto& [snap, want] : snapshots) ASSERT_EQ(dump(*db, {snap}), want);
    } else if (op < 997) {
      db->flush();
    } else if (op < 998) {
      db->compact();
    } else {
      snapshots.clear();
      db.reset();
      db = DB::open(dir.path(), tiny());
      ASSERT_EQ(dump(*db), model);
    }
  }
  ASSERT_EQ(dump(*db), model);
  EXPECT_GT(db->stats().user_bytes, 0u);
}

INSTANTIATE_TEST_SUITE_P(Seeds, ModelTest, ::testing::Range(1u, 9u));

TEST(DB, DataMovesThroughSeveralLevels) {
  const TempDir dir;
  const auto db = DB::open(dir.path(), tiny());
  std::mt19937 rng(1);
  Model model;
  for (int i = 0; i < 20000; ++i) {
    const std::string k = key_name(static_cast<int>(rng() % 20000));
    const std::string v = std::to_string(i) + std::string(80, '.');
    db->put(k, v);
    model[k] = v;
  }
  db->flush();
  EXPECT_EQ(dump(*db), model);
  const Stats s = db->stats();
  EXPECT_GT(s.compactions, 5u);
  EXPECT_GT(s.files_per_level[2], 0u);
}

// Writers move two counters together; readers must never see them differ.
TEST(DB, ConcurrentReadersSeeAtomicBatches) {
  const TempDir dir;
  const auto db = DB::open(dir.path(), tiny());
  constexpr int kWriters = 4;
  constexpr int kWrites = 1500;
  std::atomic<bool> stop{false};
  std::vector<std::thread> writers;
  std::vector<std::thread> readers;
  for (int w = 0; w < kWriters; ++w) {
    writers.emplace_back([&, w] {
      for (int i = 0; i < kWrites; ++i) {
        WriteBatch b;
        const std::string v = std::to_string(w) + ":" + std::to_string(i);
        b.put("left", v);
        b.put("own" + std::to_string(w) + key_name(i), std::string(60, 'z'));
        b.put("right", v);
        db->write(b, {.sync = i % 100 == 0});
      }
    });
  }
  for (int r = 0; r < 3; ++r) {
    readers.emplace_back([&, r] {
      while (!stop) {
        if (r == 0) {
          const auto it = db->iterator();
          it->seek("left");
          if (!it->valid()) continue;
          ASSERT_EQ(it->key(), "left");
          const std::string left(it->value());
          it->seek("right");
          ASSERT_TRUE(it->valid());
          ASSERT_EQ(it->value(), left);
        } else {
          const ReadOptions at{db->snapshot()};
          ASSERT_EQ(db->get("left", at), db->get("right", at));
        }
      }
    });
  }
  for (auto& t : writers) t.join();
  stop = true;
  for (auto& t : readers) t.join();
  EXPECT_EQ(dump(*db).size(), static_cast<std::size_t>(kWriters * kWrites + 2));
}

}  // namespace
}  // namespace strata
