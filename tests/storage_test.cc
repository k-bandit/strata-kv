// Tests for the building blocks below the database.
#include <thread>

#include "block.h"
#include "bloom.h"
#include "checksum.h"
#include "coding.h"
#include "memtable.h"
#include "table.h"
#include "test_util.h"
#include "wal.h"

namespace strata {
namespace {

using test::key_name;
using test::TempDir;

TEST(Checksum, MatchesPublishedVectors) {
  EXPECT_EQ(crc32c("123456789"), 0xe3069283u);
  EXPECT_EQ(crc32c(std::string(32, '\0')), 0x8a9136aau);  // RFC 3720, B.4
  EXPECT_EQ(crc32c("56789", crc32c("1234")), crc32c("123456789"));
}

TEST(Coding, RoundTripsAndRejectsTruncation) {
  std::string buf;
  for (const std::uint32_t v : {0u, 127u, 128u, 16384u, UINT32_MAX}) put_varint(buf, v);
  put_fixed<std::uint64_t>(buf, 0x0123456789abcdefULL);
  put_string(buf, "hello");
  Reader r(buf);
  for (const std::uint32_t v : {0u, 127u, 128u, 16384u, UINT32_MAX}) EXPECT_EQ(r.varint(), v);
  EXPECT_EQ(r.fixed<std::uint64_t>(), 0x0123456789abcdefULL);
  EXPECT_EQ(r.string(), "hello");
  EXPECT_TRUE(r.done());
  EXPECT_THROW(r.bytes(1), CorruptionError);
  EXPECT_THROW(Reader("\x05hi").string(), CorruptionError);
  EXPECT_THROW(Reader("\xff\xff\xff\xff\xff\xff").varint(), CorruptionError);
}

TEST(Bloom, HasNoFalseNegativesAndFewFalsePositives) {
  std::vector<std::uint64_t> hashes;
  for (int i = 0; i < 10000; ++i) hashes.push_back(hash64(key_name(i)));
  const std::string filter = build_bloom(hashes, 10);
  int false_positives = 0;
  for (int i = 0; i < 10000; ++i) {
    ASSERT_TRUE(bloom_may_contain(filter, key_name(i)));
    false_positives += bloom_may_contain(filter, key_name(i + 1000000)) ? 1 : 0;
  }
  EXPECT_LT(false_positives, 200);  // 2%; theory predicts about 0.8%.
  EXPECT_TRUE(bloom_may_contain("", "anything"));
}

TEST(Block, SeeksToEveryPosition) {
  BlockBuilder b;
  for (int i = 0; i < 100; ++i) b.add(make_internal_key(key_name(i * 2), 5, ValueType::kValue), std::to_string(i));
  const auto it = Block::iterator(std::make_shared<Block>(b.finish()));
  for (int i = 0; i < 199; ++i) {
    it->seek(make_seek_key(key_name(i), kMaxSequence));
    ASSERT_TRUE(it->valid());
    EXPECT_EQ(user_key(it->key()), key_name((i + 1) / 2 * 2));
  }
  it->seek(make_seek_key(key_name(199), kMaxSequence));
  EXPECT_FALSE(it->valid());
}

TEST(MemTable, ReturnsTheVersionVisibleAtASequence) {
  const auto m = std::make_shared<MemTable>();
  EXPECT_TRUE(m->empty());
  m->add(1, ValueType::kValue, "k", "one");
  m->add(3, ValueType::kDeletion, "k", "");
  m->add(5, ValueType::kValue, "k", "five");
  EXPECT_FALSE(m->get("k", 0).has_value());
  EXPECT_EQ(m->get("k", 2)->value, "one");
  EXPECT_EQ(m->get("k", 3)->type, ValueType::kDeletion);
  EXPECT_EQ(m->get("k", 99)->value, "five");
  EXPECT_FALSE(m->get("other", 99).has_value());
}

// Mainly interesting under ThreadSanitizer.
TEST(MemTable, ReadersRunAlongsideTheWriter) {
  const auto m = std::make_shared<MemTable>();
  std::atomic<int> written{0};
  std::vector<std::thread> readers;
  for (int t = 0; t < 3; ++t) {
    readers.emplace_back([&] {
      int n = 0;
      while (n < 5000) {
        n = written.load(std::memory_order_acquire);
        if (n > 0) {
          EXPECT_EQ(m->get(key_name(n - 1), kMaxSequence)->value, std::to_string(n - 1));
        }
      }
      int count = 0;
      const auto it = m->iterator();
      for (it->seek_to_first(); it->valid(); it->next()) ++count;
      EXPECT_EQ(count, 5000);
    });
  }
  for (int i = 0; i < 5000; ++i) {
    m->add(static_cast<std::uint64_t>(i) + 1, ValueType::kValue, key_name(i), std::to_string(i));
    written.store(i + 1, std::memory_order_release);
  }
  for (auto& r : readers) r.join();
}

class TableTest : public ::testing::Test {
 protected:
  void build(int keys) {
    TableBuilder b(path_, test::tiny());
    for (int i = 0; i < keys; ++i) b.add(make_internal_key(key_name(i), 7, ValueType::kValue), "v" + std::to_string(i));
    b.finish();
    meta_ = {1, b.file_size(), b.smallest(), b.largest()};
  }
  std::shared_ptr<Table> open() {
    return std::make_shared<Table>(path_, meta_, std::make_shared<TableContext>(1 << 20));
  }

  TempDir dir_;
  std::filesystem::path path_ = dir_.path() / "1.sst";
  TableMeta meta_;
};

TEST_F(TableTest, FindsEveryKeyAndScansInOrder) {
  build(2000);
  const auto t = open();
  for (int i = 0; i < 2000; ++i) ASSERT_EQ(t->get(key_name(i), 10)->value, "v" + std::to_string(i));
  EXPECT_FALSE(t->get(key_name(5), 6).has_value()) << "written after this sequence";
  EXPECT_FALSE(t->get("nope", 10).has_value());
  int n = 0;
  const auto it = t->iterator(true);
  for (it->seek_to_first(); it->valid(); it->next()) EXPECT_EQ(user_key(it->key()), key_name(n++));
  EXPECT_EQ(n, 2000);
}

TEST_F(TableTest, DetectsAFlippedBitAnywhere) {
  build(60);
  const std::string good = test::slurp(path_);
  for (std::size_t i = 0; i < good.size(); ++i) {
    std::string bad = good;
    bad[i] = static_cast<char>(bad[i] ^ 0x10);
    test::spit(path_, bad);
    const auto read_all = [&] {
      const auto it = open()->iterator(false);
      for (it->seek_to_first(); it->valid(); it->next()) {
      }
    };
    ASSERT_THROW(read_all(), CorruptionError) << "byte " << i;
  }
}

TEST_F(TableTest, DeletesAnObsoleteFileOnlyAfterTheLastReader) {
  build(100);
  auto t = open();
  auto it = t->iterator(false);
  t->mark_obsolete();
  t.reset();
  it->seek_to_first();
  EXPECT_TRUE(it->valid());
  EXPECT_TRUE(std::filesystem::exists(path_));
  it.reset();
  EXPECT_FALSE(std::filesystem::exists(path_));
}

class WalTest : public ::testing::Test {
 protected:
  std::vector<std::string> replay(bool allow_torn_tail) {
    std::vector<std::string> out;
    replay_wal(path_, allow_torn_tail, [&](std::string_view p) { out.emplace_back(p); });
    return out;
  }
  void SetUp() override {
    WalWriter w(path_);
    for (const std::string& r : records_) w.append(r);
  }
  TempDir dir_;
  std::filesystem::path path_ = dir_.path() / "1.log";
  std::vector<std::string> records_{"first", std::string(300, 'x'), "third"};
};

TEST_F(WalTest, ReplaysRecordsInOrder) { EXPECT_EQ(replay(false), records_); }

TEST_F(WalTest, DropsATornTailOnlyWhenAllowed) {
  const std::string full = test::slurp(path_);
  test::spit(path_, full.substr(0, full.size() - 1));
  EXPECT_EQ(replay(true), (std::vector<std::string>{records_[0], records_[1]}));
  EXPECT_THROW(replay(false), CorruptionError);
  test::spit(path_, full + std::string(100, '\0'));
  EXPECT_EQ(replay(true), records_) << "zero padding left by the filesystem";
}

TEST_F(WalTest, ReportsDamageBeforeTheTail) {
  std::string data = test::slurp(path_);
  data[10] ^= 1;
  test::spit(path_, data);
  EXPECT_THROW(replay(true), CorruptionError);
}

}  // namespace
}  // namespace strata
