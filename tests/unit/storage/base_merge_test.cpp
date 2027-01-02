// A VersionedTable's scan merging its base, read one key at a time, with
// its chains (M6-5g; ADR-0001 "Execution"): the rows of an in-memory
// table given the same history, batch by batch within the batch rules
// (a chain decides for its key; visits bounded; `more` only when a further
// visible row exists; resuming after the last key visited), reading of the
// base only what the batch takes, and a failure of the base.

#include "storage/versioned_table.h"

#include "storage/table_base.h"

#include <gtest/gtest.h>

#include <map>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <utility>
#include <vector>

namespace sqlio {
namespace {

// A base in memory: the latest committed value of each key. Counts the
// keys its readers give, and fails the n-th when told.
class MapBase final : public TableBase {
 public:
  std::map<std::string, std::string> rows;
  std::size_t reads = 0;            // keys given by readers (next() that returned true or failed)
  std::size_t fail_at = 0;          // 1-based: that read fails (0: none)
  std::size_t readers = 0;          // readers opened

  Result<std::optional<std::string>> get(std::string_view key) override {
    const auto it = rows.find(std::string(key));
    if (it == rows.end()) return std::optional<std::string>();
    return std::optional<std::string>(it->second);
  }
  Result<std::unique_ptr<BaseReader>> read(const KeyRange& range) override {
    ++readers;
    std::vector<std::pair<std::string, std::string>> in_range;
    range.in_order(rows, [&](auto it, auto last) {
      for (; it != last; ++it) in_range.emplace_back(it->first, it->second);
    });
    return std::unique_ptr<BaseReader>(std::make_unique<Reader>(*this, std::move(in_range)));
  }
  Status begin_commit() override { return Status::Ok(); }
  Status apply(const StagedWrites& writes) override {
    for (const auto& write : writes) {
      if (write.second) {
        rows[write.first] = *write.second;
      } else {
        rows.erase(write.first);
      }
    }
    return Status::Ok();
  }
  void abandon() noexcept override {}

 private:
  class Reader final : public BaseReader {
   public:
    Reader(MapBase& base, std::vector<std::pair<std::string, std::string>> rows)
        : base_(base), rows_(std::move(rows)) {}
    Result<bool> next() override {
      if (position_ >= rows_.size()) return false;  // at the end
      if (started_) ++position_;
      started_ = true;
      if (position_ >= rows_.size()) return false;
      ++base_.reads;
      if (base_.reads == base_.fail_at) return Status(StatusCode::kIoError, "the base failed");
      return true;
    }
    const std::string& key() const noexcept override { return rows_[position_].first; }
    std::string& value() noexcept override { return rows_[position_].second; }

   private:
    MapBase& base_;
    std::vector<std::pair<std::string, std::string>> rows_;
    std::size_t position_ = 0;
    bool started_ = false;
  };
};

using Rows = std::vector<std::pair<std::string, std::string>>;

struct Pair {
  MapBase* base = nullptr;
  std::unique_ptr<VersionedTable> based;
  VersionedTable model;  // no base: the same history installed at timestamp 1 on

  explicit Pair(const Rows& base_rows) {
    auto owned = std::make_unique<MapBase>();
    base = owned.get();
    StagedWrites initial;
    for (const auto& row : base_rows) {
      base->rows[row.first] = row.second;
      initial.put(row.first, row.second);
    }
    based = std::make_unique<VersionedTable>(std::move(owned));
    if (!base_rows.empty()) model.install(initial, 1);
  }
  void install(const StagedWrites& writes, Timestamp cts) {  // cts > 1
    based->install(writes, cts);
    model.install(writes, cts);
  }
};

// Every batch of a scan, checked against the batch rules; the rows.
Rows scan_all(VersionedTable& table, KeyRange range, Timestamp snapshot, std::size_t max_rows,
              std::size_t* batches = nullptr) {
  Rows out;
  for (int n = 0;; ++n) {
    EXPECT_LT(n, 100000) << "the scan does not end";
    if (n >= 100000) return out;
    const VersionedTable::ScanBatch batch = table.scan(range, snapshot, max_rows);
    EXPECT_TRUE(batch.error.ok()) << batch.error.to_string();
    if (!batch.error.ok()) return out;
    EXPECT_LE(batch.rows.size(), max_rows);
    EXPECT_LE(batch.visited, max_rows + VersionedTable::kExtraVisitsPerBatch);
    EXPECT_GE(batch.visited, batch.rows.size());
    for (const VersionedTable::Row& row : batch.rows) out.emplace_back(row.key, row.value);
    if (batches != nullptr) ++*batches;
    if (!batch.more) {
      EXPECT_TRUE(batch.resume_key.empty());
      return out;
    }
    EXPECT_FALSE(batch.resume_key.empty());
    if (!batch.rows.empty()) {
      EXPECT_FALSE(range.precedes(batch.resume_key, batch.rows.back().key)) << "resumes after its last row";
    }
    range = range.resume_after(batch.resume_key);
  }
}

std::string key_of(int i) {
  std::string k = std::to_string(i);
  return "k" + std::string(3 - k.size(), '0') + k;
}

TEST(BaseMergeTest, RandomHistoriesReadAsTheInMemoryTable) {
  std::mt19937 rng(20270102);
  for (int round = 0; round < 400; ++round) {
    SCOPED_TRACE(round);
    const int keys = 1 + static_cast<int>(rng() % 60);
    Rows base_rows;
    for (int i = 0; i < keys; ++i) {
      if (rng() % 2) base_rows.emplace_back(key_of(i), "b" + std::to_string(i));
    }
    Pair p(base_rows);
    const Timestamp commits = 1 + rng() % 5;
    for (Timestamp cts = 2; cts < 2 + commits; ++cts) {
      StagedWrites writes;
      const int changes = static_cast<int>(rng() % 12);
      for (int c = 0; c < changes; ++c) {
        const std::string k = key_of(static_cast<int>(rng() % (keys + 5)));
        if (rng() % 3 == 0) {
          writes.erase(k);
        } else {
          writes.put(k, "c" + std::to_string(cts) + k);
        }
      }
      p.install(writes, cts);
    }
    KeyRange range = KeyRange::all();
    if (rng() % 2) range.start = key_of(static_cast<int>(rng() % (keys + 5)));
    range.start_inclusive = rng() % 2;
    if (rng() % 2) range.end = key_of(static_cast<int>(rng() % (keys + 5)));
    range.reverse = rng() % 2;
    const Timestamp snapshot = 1 + rng() % (commits + 1);
    const std::size_t max_rows = 1 + rng() % 8;
    const Rows expected = scan_all(p.model, range, snapshot, 1000);
    EXPECT_EQ(scan_all(*p.based, range, snapshot, max_rows), expected);
  }
}

TEST(BaseMergeTest, ABatchReadsOfTheBaseOnlyWhatItTakes) {
  Pair p(Rows{{"a", "1"}, {"b", "2"}, {"c", "3"}, {"d", "4"}});
  // No chains: the rows asked for, and one more to see whether the range goes on.
  VersionedTable::ScanBatch batch = p.based->scan(KeyRange::all(), 1, 2);
  ASSERT_EQ(batch.rows.size(), 2u);
  EXPECT_TRUE(batch.more);
  EXPECT_EQ(batch.resume_key, "b");
  EXPECT_EQ(p.base->reads, 3u);
  // Exactly the rows left: the end is seen without a further row.
  p.base->reads = 0;
  batch = p.based->scan(KeyRange::all().resume_after("b"), 1, 2);
  ASSERT_EQ(batch.rows.size(), 2u);
  EXPECT_FALSE(batch.more);
  EXPECT_EQ(p.base->reads, 2u);
  // Backwards alike.
  p.base->reads = 0;
  KeyRange back = KeyRange::all();
  back.reverse = true;
  batch = p.based->scan(back, 1, 3);
  ASSERT_EQ(batch.rows.size(), 3u);
  EXPECT_EQ(batch.rows[0].key, "d");
  EXPECT_TRUE(batch.more);
  EXPECT_EQ(batch.resume_key, "b");
  EXPECT_EQ(p.base->reads, 4u);
}

TEST(BaseMergeTest, TheChainDecidesForAKeyTheBaseAlsoHasAtTheBatchsEdge) {
  Pair p(Rows{{"a", "base-a"}, {"b", "base-b"}, {"c", "base-c"}});
  StagedWrites change_b;
  change_b.put("b", "chain-b");
  p.install(change_b, 2);
  // Chains and base ending together at the batch's edge.
  VersionedTable::ScanBatch batch = p.based->scan(KeyRange::all(), 2, 2);
  ASSERT_EQ(batch.rows.size(), 2u);
  EXPECT_EQ(batch.rows[1].key, "b");
  EXPECT_EQ(batch.rows[1].value, "chain-b");
  EXPECT_TRUE(batch.more);
  EXPECT_EQ(batch.resume_key, "b");
  batch = p.based->scan(KeyRange::all().resume_after("b"), 2, 2);
  ASSERT_EQ(batch.rows.size(), 1u);
  EXPECT_EQ(batch.rows[0].key, "c");
  EXPECT_FALSE(batch.more);
  // An older snapshot reads the base's value the chain keeps for it.
  EXPECT_EQ(scan_all(*p.based, KeyRange::all(), 1, 1), (Rows{{"a", "base-a"}, {"b", "base-b"}, {"c", "base-c"}}));
  // b deleted: neither the base's b (gone too) nor the chain's.
  StagedWrites erase_b;
  erase_b.erase("b");
  p.install(erase_b, 3);
  EXPECT_EQ(scan_all(*p.based, KeyRange::all(), 3, 1), (Rows{{"a", "base-a"}, {"c", "base-c"}}));
  // The batch ends exactly where the chains and the base run out.
  batch = p.based->scan(KeyRange::all(), 3, 2);
  ASSERT_EQ(batch.rows.size(), 2u);
  EXPECT_FALSE(batch.more);
}

// A full batch followed only by keys this snapshot cannot see: no further
// visible row, so no `more` (the look past the batch is at what follows).
TEST(BaseMergeTest, MoreIsFalseWhenOnlyInvisibleKeysFollowAFullBatch) {
  Pair p(Rows{{"a", "1"}, {"b", "2"}, {"c", "3"}});
  StagedWrites erase_c;
  erase_c.erase("c");
  p.install(erase_c, 2);
  StagedWrites future;
  future.put("d", "4");
  p.install(future, 5);
  const VersionedTable::ScanBatch batch = p.based->scan(KeyRange::all(), 3, 2);
  ASSERT_EQ(batch.rows.size(), 2u);
  EXPECT_FALSE(batch.more) << "c is deleted and d is newer than the snapshot";
  EXPECT_TRUE(batch.resume_key.empty());
  KeyRange back = KeyRange::all();
  back.reverse = true;
  back.end = "c";
  const VersionedTable::ScanBatch backwards = p.based->scan(back, 3, 2);
  ASSERT_EQ(backwards.rows.size(), 2u);
  EXPECT_FALSE(backwards.more);
}

TEST(BaseMergeTest, ChainsBeyondTheBasesLastKeyBothWays) {
  Pair p(Rows{{"a", "1"}, {"b", "2"}});
  StagedWrites later;
  later.put("x", "24");
  later.put("y", "25");
  p.install(later, 2);
  const Rows forward{{"a", "1"}, {"b", "2"}, {"x", "24"}, {"y", "25"}};
  for (std::size_t max_rows = 1; max_rows <= 5; ++max_rows) {
    SCOPED_TRACE(max_rows);
    EXPECT_EQ(scan_all(*p.based, KeyRange::all(), 2, max_rows), forward);
    KeyRange back = KeyRange::all();
    back.reverse = true;
    EXPECT_EQ(scan_all(*p.based, back, 2, max_rows), (Rows{forward.rbegin(), forward.rend()}));
  }
  // Only chains in the range.
  KeyRange tail = KeyRange::all();
  tail.start = "c";
  EXPECT_EQ(scan_all(*p.based, tail, 2, 1), (Rows{{"x", "24"}, {"y", "25"}}));
}

TEST(BaseMergeTest, ALongRunOfDeletedBaseKeysResumesWithinTheVisitBound) {
  Rows base_rows;
  for (int i = 0; i < 900; ++i) base_rows.emplace_back(key_of(i), "v");
  base_rows.emplace_back("z-live", "last");
  Pair p(base_rows);
  StagedWrites deletes;
  for (int i = 0; i < 900; ++i) deletes.erase(key_of(i));
  p.install(deletes, 2);
  std::size_t batches = 0;
  EXPECT_EQ(scan_all(*p.based, KeyRange::all(), 2, 4, &batches), (Rows{{"z-live", "last"}}));
  EXPECT_GE(batches, 900 / (4 + VersionedTable::kExtraVisitsPerBatch)) << "bounded visits: several batches";
  EXPECT_EQ(scan_all(*p.based, KeyRange::all(), 1, 4).size(), 901u) << "an older snapshot sees them all";
}

TEST(BaseMergeTest, AFailingBaseFailsTheBatchWithNoRows) {
  Pair p(Rows{{"a", "1"}, {"b", "2"}, {"c", "3"}});
  StagedWrites change;
  change.put("a", "chain-a");
  p.install(change, 2);
  for (std::size_t fail_at = 1; fail_at <= 3; ++fail_at) {
    SCOPED_TRACE(fail_at);
    p.base->reads = 0;
    p.base->fail_at = fail_at;
    const VersionedTable::ScanBatch batch = p.based->scan(KeyRange::all(), 2, 10);
    EXPECT_EQ(batch.error.code(), StatusCode::kIoError);
    EXPECT_TRUE(batch.rows.empty());
    EXPECT_FALSE(batch.more);
  }
  p.base->fail_at = 0;
  EXPECT_EQ(scan_all(*p.based, KeyRange::all(), 2, 10), (Rows{{"a", "chain-a"}, {"b", "2"}, {"c", "3"}}));
}

TEST(BaseMergeTest, ADroppedTableIsRefusedBeforeItsBaseIsRead) {
  Pair p(Rows{{"a", "1"}});
  p.based->set_dropped();
  const std::size_t readers = p.base->readers;
  const VersionedTable::ScanBatch batch = p.based->scan(KeyRange::all(), 1, 10);
  EXPECT_FALSE(batch.error.ok());
  EXPECT_TRUE(batch.rows.empty());
  EXPECT_EQ(p.base->readers, readers);
}

// A batch scan the adapter reads: counts its calls and the rows asked for.
struct BatchedRows {
  std::map<std::string, std::string> rows;
  std::vector<std::size_t> asked;  // max_rows of each call
  bool fail = false;
  Result<TableBase::Rows> scan(const KeyRange& range, std::size_t max_rows) {
    asked.push_back(max_rows);
    if (fail) return Status(StatusCode::kIoError, "the scan failed");
    TableBase::Rows out;
    range.in_order(rows, [&](auto it, auto last) {
      for (; it != last; ++it) {
        if (out.rows.size() == max_rows) {
          out.more = true;
          break;
        }
        out.rows.emplace_back(it->first, it->second);
      }
    });
    return out;
  }
};

TEST(BatchReaderTest, ReadsInGrowingBatchesEachResumingAfterTheLast) {
  BatchedRows base;
  for (int i = 0; i < 100; ++i) base.rows[key_of(i)] = std::to_string(i);
  for (const bool reverse : {false, true}) {
    SCOPED_TRACE(reverse);
    base.asked.clear();
    KeyRange range = KeyRange::all();
    range.reverse = reverse;
    BatchReader<BatchedRows> reader(base, range);
    std::vector<std::string> keys;
    for (;;) {
      const Result<bool> at = reader.next();
      ASSERT_TRUE(at.ok());
      if (!at.value()) break;
      keys.push_back(reader.key());
      EXPECT_EQ(reader.value(), std::to_string(std::stoi(reader.key().substr(1))));
    }
    ASSERT_EQ(keys.size(), 100u);
    for (std::size_t i = 0; i < keys.size(); ++i) EXPECT_EQ(keys[i], key_of(reverse ? 99 - static_cast<int>(i) : static_cast<int>(i)));
    EXPECT_EQ(base.asked, (std::vector<std::size_t>{16, 32, 64})) << "16 + 32 + 52: the last batch ends the range";
    const Result<bool> after = reader.next();
    ASSERT_TRUE(after.ok());
    EXPECT_FALSE(after.value()) << "stays at the end";
    EXPECT_EQ(base.asked.size(), 3u);
  }
  // A range without keys: one call.
  base.asked.clear();
  KeyRange none = KeyRange::all();
  none.start = "z";
  BatchReader<BatchedRows> empty(base, none);
  const Result<bool> at = empty.next();
  ASSERT_TRUE(at.ok());
  EXPECT_FALSE(at.value());
  EXPECT_EQ(base.asked.size(), 1u);
  // A failing scan: the error, then the end.
  base.fail = true;
  BatchReader<BatchedRows> failing(base, KeyRange::all());
  EXPECT_EQ(failing.next().status().code(), StatusCode::kIoError);
  const Result<bool> then = failing.next();
  ASSERT_TRUE(then.ok());
  EXPECT_FALSE(then.value());
}

}  // namespace
}  // namespace sqlio
