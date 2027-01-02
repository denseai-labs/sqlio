// Readers through an index while a writer commits (M6-5g): a read of the
// index's b-tree, one entry at a time through its cursor, runs under its
// table's latch while commits change that b-tree, and every statement
// reads one snapshot. Run under TSan by the tsan preset.
//
// The writer swaps the indexed values of two rows per transaction, so
// every snapshot holds each value 0..n-1 exactly once: a reader that saw a
// half-applied commit, an entry twice or none, or entries out of order,
// would read another sequence.

#include "api/session.h"
#include "transaction/database.h"
#include "vfs/memory_vfs.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace sqlio {
namespace {

Status run(api::Session& session, const std::string& sql, std::vector<std::int64_t>* column = nullptr) {
  Result<std::unique_ptr<api::Statement>> prepared = session.prepare(sql);
  if (!prepared.ok()) return prepared.status();
  for (;;) {
    const Result<bool> row = prepared.value()->step();
    if (!row.ok()) return row.status();
    if (!row.value()) return Status::Ok();
    if (column != nullptr) column->push_back(prepared.value()->column(0).integer);
  }
}

TEST(IndexReadConcurrencyTest, ReadersThroughAnIndexSeeWholeCommits) {
  constexpr int kRows = 300;
  constexpr int kSwaps = 200;
  MemoryVfs vfs;
  StorageOptions create;
  create.create = true;
  std::unique_ptr<Database> db = std::move(Database::open(vfs, "index_readers.db", create)).value();
  {
    api::Session setup(*db);
    ASSERT_TRUE(run(setup, "CREATE TABLE t(id INTEGER PRIMARY KEY, b INTEGER, pad TEXT)").ok());
    ASSERT_TRUE(run(setup, "CREATE INDEX t_b ON t(b)").ok());
    ASSERT_TRUE(run(setup, "BEGIN").ok());
    const std::string pad = "'" + std::string(200, 'x') + "'";  // a few rows per page: several levels
    for (int i = 0; i < kRows; ++i) {
      const std::string n = std::to_string(i);
      ASSERT_TRUE(run(setup, "INSERT INTO t VALUES (" + n + ", " + n + ", " + pad + ")").ok());
    }
    ASSERT_TRUE(run(setup, "COMMIT").ok());
  }

  std::atomic<bool> writing{true};
  std::atomic<int> failures{0};
  std::atomic<int> reads{0};
  // `sql` gives `count` values from `first`, by `step` (1 or -1).
  const auto reader = [&](const std::string& sql, std::int64_t first, std::int64_t count, std::int64_t step) {
    api::Session session(*db);
    do {
      std::vector<std::int64_t> values;
      const Status status = run(session, sql, &values);
      bool ok = status.ok() && values.size() == static_cast<std::size_t>(count);
      for (std::size_t i = 0; ok && i < values.size(); ++i) ok = values[i] == first + step * static_cast<std::int64_t>(i);
      if (!ok && failures.fetch_add(1) == 0) {
        std::string seen;
        for (std::size_t i = 0; i < values.size() && i < 40; ++i) seen += std::to_string(values[i]) + " ";
        ADD_FAILURE() << sql << ": " << status.to_string() << ", " << values.size() << " values: " << seen;
      }
      reads.fetch_add(1);
    } while (writing.load());
  };
  std::thread all([&] { reader("SELECT b FROM t ORDER BY b", 0, kRows, 1); });
  std::thread some([&] { reader("SELECT b FROM t WHERE b >= 100 AND b < 200 ORDER BY b DESC", 199, 100, -1); });
  std::thread backwards([&] { reader("SELECT b FROM t ORDER BY b DESC", kRows - 1, kRows, -1); });

  api::Session writer(*db);
  std::vector<int> b(kRows);
  for (int i = 0; i < kRows; ++i) b[static_cast<std::size_t>(i)] = i;
  std::mt19937 rng(6511);
  for (int s = 0; s < kSwaps; ++s) {
    const int x = static_cast<int>(rng() % kRows);
    const int y = static_cast<int>((x + 1 + rng() % (kRows - 1)) % kRows);
    const std::string bx = std::to_string(b[static_cast<std::size_t>(x)]);
    const std::string by = std::to_string(b[static_cast<std::size_t>(y)]);
    EXPECT_TRUE(run(writer, "BEGIN").ok());
    EXPECT_TRUE(run(writer, "UPDATE t SET b = " + by + " WHERE id = " + std::to_string(x)).ok());
    EXPECT_TRUE(run(writer, "UPDATE t SET b = " + bx + " WHERE id = " + std::to_string(y)).ok());
    const Status committed = run(writer, "COMMIT");
    EXPECT_TRUE(committed.ok()) << committed.to_string();
    std::swap(b[static_cast<std::size_t>(x)], b[static_cast<std::size_t>(y)]);
  }
  writing.store(false);
  all.join();
  some.join();
  backwards.join();
  EXPECT_EQ(failures.load(), 0) << "of " << reads.load() << " reads";
  EXPECT_GE(reads.load(), 3);

  // The file holds the writer's values.
  api::Session check(*db);
  std::vector<std::int64_t> ids;
  ASSERT_TRUE(run(check, "SELECT id FROM t ORDER BY b", &ids).ok());
  ASSERT_EQ(ids.size(), static_cast<std::size_t>(kRows));
  for (int v = 0; v < kRows; ++v) {
    EXPECT_EQ(b[static_cast<std::size_t>(ids[static_cast<std::size_t>(v)])], v);
  }
}

}  // namespace
}  // namespace sqlio
