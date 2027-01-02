// IndexDefinitionCache (M6-5g): a definition is found only by the whole of
// what it was parsed from, the first one kept wins, and the cache keeps to
// its bounds, the least recently used dropped first.

#include "storage/index_definition_cache.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace sqlio {
namespace {

IndexDefinition named(const std::string& name, int column) {
  IndexDefinition d;
  d.name = name;
  d.columns = {column};
  return d;
}

TEST(IndexDefinitionCacheTest, ADefinitionIsFoundByAllItWasParsedFrom) {
  IndexDefinitionCache cache;
  const std::string table_sql = "CREATE TABLE t(a, b)";
  const std::string table = "t";
  const std::string index = "t_a";
  const std::string index_sql = "CREATE INDEX t_a ON t(a)";
  const IndexDefinitionSource source{table_sql, table, true, index, index_sql};
  EXPECT_EQ(cache.find(source), nullptr);
  const std::shared_ptr<const IndexDefinition> kept = cache.keep(source, named(index, 0));
  ASSERT_NE(kept, nullptr);
  EXPECT_EQ(cache.find(source), kept);
  EXPECT_EQ(cache.size(), 1u);
  EXPECT_EQ(cache.text(), table_sql.size() + table.size() + index.size() + index_sql.size());

  // Any part different: another source.
  const std::string other_table_sql = "CREATE TABLE t(b, a)";
  const std::string other_table = "T";
  const std::string other_index = "t_b";
  const std::string other_index_sql = "CREATE INDEX t_a ON t(b)";
  EXPECT_EQ(cache.find({other_table_sql, table, true, index, index_sql}), nullptr);
  EXPECT_EQ(cache.find({table_sql, other_table, true, index, index_sql}), nullptr);
  EXPECT_EQ(cache.find({table_sql, table, false, index, index_sql}), nullptr);
  EXPECT_EQ(cache.find({table_sql, table, true, other_index, index_sql}), nullptr);
  EXPECT_EQ(cache.find({table_sql, table, true, index, other_index_sql}), nullptr);
  const std::string empty;
  EXPECT_EQ(cache.find({table_sql, table, true, index, empty}), nullptr) << "an automatic index of that name";

  // The first kept wins.
  EXPECT_EQ(cache.keep(source, named(index, 1)), kept);
  EXPECT_EQ(cache.find(source)->columns, std::vector<int>{0});
  EXPECT_EQ(cache.size(), 1u);
}

TEST(IndexDefinitionCacheTest, TheLeastRecentlyUsedGoFirstPastTheCount) {
  IndexDefinitionCache cache;
  const std::string table_sql = "CREATE TABLE t(a)";
  const std::string table = "t";
  const std::string sql = "CREATE INDEX i ON t(a)";
  const auto name = [](std::size_t i) { return "i" + std::to_string(i); };
  const std::string hot_name = name(0);
  const std::shared_ptr<const IndexDefinition> hot = cache.keep({table_sql, table, true, hot_name, sql}, named(hot_name, 0));
  const std::string cold_name = name(1);
  cache.keep({table_sql, table, true, cold_name, sql}, named(cold_name, 0));
  for (std::size_t i = 2; i < IndexDefinitionCache::kMaxEntries + 10; ++i) {
    const std::string n = name(i);
    cache.keep({table_sql, table, true, n, sql}, named(n, 0));
    EXPECT_EQ(cache.find({table_sql, table, true, hot_name, sql}), hot) << "used throughout, so kept";
    ASSERT_LE(cache.size(), IndexDefinitionCache::kMaxEntries);
  }
  EXPECT_EQ(cache.size(), IndexDefinitionCache::kMaxEntries);
  EXPECT_EQ(cache.find({table_sql, table, true, cold_name, sql}), nullptr) << "the least recently used went";
  const std::string early = name(2);
  EXPECT_EQ(cache.find({table_sql, table, true, early, sql}), nullptr);
  const std::string last = name(IndexDefinitionCache::kMaxEntries + 9);
  EXPECT_NE(cache.find({table_sql, table, true, last, sql}), nullptr);
  EXPECT_EQ(hot->name, hot_name) << "a definition handed out lives on with its holder";
}

TEST(IndexDefinitionCacheTest, TheTextIsBoundedAndOneSourceOverItIsKeptAlone) {
  IndexDefinitionCache cache;
  const std::string table = "t";
  const std::string index = "i";
  const std::string sql = "CREATE INDEX i ON t(a)";
  const std::string comment(300 * 1024, 'x');
  for (int i = 0; i < 20; ++i) {
    const std::string table_sql = "CREATE TABLE t(a /*" + std::to_string(i) + comment + "*/)";
    cache.keep({table_sql, table, true, index, sql}, named(index, 0));
    ASSERT_LE(cache.text(), IndexDefinitionCache::kMaxText);
  }
  EXPECT_LT(cache.size(), 20u);
  EXPECT_GT(cache.text(), IndexDefinitionCache::kMaxText - 400 * 1024);

  const std::string huge = "CREATE TABLE t(a /*" + std::string(IndexDefinitionCache::kMaxText, 'y') + "*/)";
  const std::shared_ptr<const IndexDefinition> kept = cache.keep({huge, table, true, index, sql}, named(index, 0));
  EXPECT_EQ(cache.size(), 1u);
  EXPECT_GT(cache.text(), IndexDefinitionCache::kMaxText);
  EXPECT_EQ(cache.find({huge, table, true, index, sql}), kept);
}

// Threads keeping and finding the same sources get one definition per
// source; under eviction each still gets its source's definition, and the
// bound holds (run under TSan by the tsan preset).
TEST(IndexDefinitionCacheTest, ThreadsShareOneDefinitionPerSource) {
  IndexDefinitionCache cache;
  const std::string table_sql = "CREATE TABLE t(a, b)";
  const std::string table = "t";
  const std::string sql = "CREATE INDEX i ON t(a)";
  constexpr std::size_t kThreads = 8;
  constexpr std::size_t kShared = 16;
  std::vector<std::string> shared_names;
  for (std::size_t i = 0; i < kShared; ++i) shared_names.push_back("s" + std::to_string(i));

  // Within the bound: the first kept wins for every thread.
  std::vector<std::vector<std::shared_ptr<const IndexDefinition>>> got(kThreads);
  std::vector<std::thread> threads;
  for (std::size_t t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t] {
      for (std::size_t i = 0; i < kShared; ++i) {
        const IndexDefinitionSource source{table_sql, table, true, shared_names[i], sql};
        std::shared_ptr<const IndexDefinition> d = cache.find(source);
        if (d == nullptr) d = cache.keep(source, named(shared_names[i], static_cast<int>(t)));
        got[t].push_back(d);
      }
    });
  }
  for (std::thread& th : threads) th.join();
  threads.clear();
  for (std::size_t i = 0; i < kShared; ++i) {
    const std::shared_ptr<const IndexDefinition> kept = cache.find({table_sql, table, true, shared_names[i], sql});
    ASSERT_NE(kept, nullptr);
    for (std::size_t t = 0; t < kThreads; ++t) EXPECT_EQ(got[t][i], kept) << shared_names[i];
  }
  EXPECT_EQ(cache.size(), kShared);
  EXPECT_GE(cache.offered(), kShared) << "a keep() per source at least, more where threads raced";

  // Past the count bound: entries come and go; each thread still gets its source's definition.
  std::vector<int> wrong(kThreads, 0);
  for (std::size_t t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t] {
      for (std::size_t i = 0; i < IndexDefinitionCache::kMaxEntries / 2; ++i) {
        const std::string name = (i % 4 == 0) ? shared_names[i % kShared] : "p" + std::to_string(t) + "_" + std::to_string(i);
        const IndexDefinitionSource source{table_sql, table, true, name, sql};
        std::shared_ptr<const IndexDefinition> d = cache.find(source);
        if (d == nullptr) d = cache.keep(source, named(name, 0));
        if (d == nullptr || d->name != name) ++wrong[t];
      }
    });
  }
  for (std::thread& th : threads) th.join();
  for (std::size_t t = 0; t < kThreads; ++t) EXPECT_EQ(wrong[t], 0) << "thread " << t;
  EXPECT_EQ(cache.size(), IndexDefinitionCache::kMaxEntries);
}

}  // namespace
}  // namespace sqlio
