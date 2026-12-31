// What is left after crashes and damaged files.
#include "test_util.h"

#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>

#include <csignal>
#endif

namespace strata {
namespace {

using test::dump;
using test::key_name;
using test::Model;
using test::TempDir;
using test::tiny;
namespace fs = std::filesystem;

TEST(Recovery, ReopenRestoresEverything) {
  const TempDir dir;
  Model want;
  for (int round = 0; round < 5; ++round) {
    const auto db = DB::open(dir.path(), tiny());
    EXPECT_EQ(dump(*db), want);
    for (int i = 0; i < 400; ++i) {
      const std::string k = key_name((round * 97 + i) % 1000);
      db->put(k, std::to_string(round));
      want[k] = std::to_string(round);
    }
  }
  EXPECT_EQ(dump(*DB::open(dir.path(), tiny())), want);
}

// Simulates power loss at every possible point of the log: whatever its length,
// the result must be exactly the first N batches, never a gap or half a batch.
TEST(Recovery, LogCutAtAnyByteLeavesAPrefixOfTheWrites) {
  const TempDir source;
  std::vector<Model> states{{}};
  {
    const auto db = DB::open(source.path());
    for (int i = 0; i < 12; ++i) {
      WriteBatch b;
      Model next = states.back();
      b.put("a", std::to_string(i));
      b.put(key_name(i), "x");
      next["a"] = std::to_string(i);
      next[key_name(i)] = "x";
      if (i % 3 == 2) {
        b.del(key_name(i - 1));
        next.erase(key_name(i - 1));
      }
      db->write(b);
      states.push_back(next);
    }
  }
  const auto logs = test::files_with(source.path(), ".log");
  ASSERT_EQ(logs.size(), 1u);
  const std::string log = test::slurp(logs[0]);
  std::size_t reached = 0;
  for (std::size_t cut = 0; cut <= log.size(); ++cut) {
    const TempDir dir;
    fs::copy_file(source.path() / "MANIFEST", dir.path() / "MANIFEST");
    test::spit(dir.path() / logs[0].filename(), log.substr(0, cut));
    const Model got = dump(*DB::open(dir.path()));
    if (reached + 1 < states.size() && got == states[reached + 1]) ++reached;
    ASSERT_EQ(got, states[reached]) << "cut at byte " << cut;
    // A second recovery must agree with the first.
    ASSERT_EQ(dump(*DB::open(dir.path())), states[reached]) << "cut at byte " << cut;
  }
  EXPECT_EQ(reached, states.size() - 1);
}

TEST(Recovery, RefusesDamagedMetadata) {
  const TempDir dir;
  {
    const auto db = DB::open(dir.path());
    db->put("k", "v");
    db->flush();
  }
  const std::string good = test::slurp(dir.path() / "MANIFEST");
  std::string bad = good;
  bad[bad.size() / 2] ^= 1;
  test::spit(dir.path() / "MANIFEST", bad);
  EXPECT_THROW(DB::open(dir.path()), CorruptionError);
  test::spit(dir.path() / "MANIFEST", good);
  EXPECT_EQ(DB::open(dir.path())->get("k"), "v");
}

TEST(Recovery, RemovesFilesLeftByACrash) {
  const TempDir dir;
  DB::open(dir.path())->put("k", "v");
  test::spit(dir.path() / "000900.sst", "unfinished table");
  test::spit(dir.path() / "MANIFEST.tmp", "unfinished manifest");
  test::spit(dir.path() / "notes.txt", "not ours");
  const auto db = DB::open(dir.path());
  EXPECT_EQ(db->get("k"), "v");
  EXPECT_FALSE(fs::exists(dir.path() / "000900.sst"));
  EXPECT_FALSE(fs::exists(dir.path() / "MANIFEST.tmp"));
  EXPECT_TRUE(fs::exists(dir.path() / "notes.txt"));
}

#ifndef _WIN32
// Kills a writing process with SIGKILL again and again. The child reports each
// write through a pipe once it is acknowledged; none of those may be missing.
TEST(Recovery, KilledProcessLosesNoAcknowledgedWrite) {
  const TempDir dir;
  int next = 0;
  for (int round = 0; round < 15; ++round) {
    int fds[2];
    ASSERT_EQ(::pipe(fds), 0);
    const pid_t child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
      ::close(fds[0]);
      try {
        const auto db = DB::open(dir.path(), tiny());
        for (int i = next;; ++i) {
          WriteBatch b;
          b.put(key_name(i), std::string(100, 'v'));
          b.put("latest", std::to_string(i));
          db->write(b);
          if (::write(fds[1], &i, sizeof i) != sizeof i) ::_exit(1);
        }
      } catch (...) {
        ::_exit(2);
      }
    }
    ::close(fds[1]);
    int acked = next - 1;
    // Different lengths, so kills land in writes, flushes and compactions.
    const int target = next + 300 + round * 137;
    while (acked < target) ASSERT_EQ(::read(fds[0], &acked, sizeof acked), static_cast<ssize_t>(sizeof acked));
    ::kill(child, SIGKILL);
    int v = 0;
    while (::read(fds[0], &v, sizeof v) == static_cast<ssize_t>(sizeof v)) acked = v;
    ::close(fds[0]);
    int status = 0;
    ASSERT_EQ(::waitpid(child, &status, 0), child);
    ASSERT_TRUE(WIFSIGNALED(status));

    const auto db = DB::open(dir.path(), tiny());
    const int latest = std::stoi(db->get("latest").value_or("-1"));
    ASSERT_GE(latest, acked);
    ASSERT_LE(latest, acked + 1) << "at most the one write in flight";
    ASSERT_EQ(dump(*db).size(), static_cast<std::size_t>(latest) + 2) << "a write is missing";
    next = latest + 1;
  }
}
#endif

}  // namespace
}  // namespace strata
