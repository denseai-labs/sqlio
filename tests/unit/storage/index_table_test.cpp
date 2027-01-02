// Indexes as transactional tables (roadmap M6-5a; ADR-0011): an index
// b-tree SQLite wrote, read through BtreeIndexBase, scans in key order both
// ways and with any bounds, answers a point read for each entry, and
// writes entries so that SQLite finds the index matching its table.

#include "storage/index_table.h"

#include "core/bytes.h"
#include "core/test_points.h"
#include "format/index_key.h"
#include "format/sqlite_codec.h"
#include "storage/btree_write.h"
#include "storage/schema.h"
#include "storage/storage.h"
#include "support/sqlite_oracle.h"
#include "support/storage_test_util.h"
#include "vfs/os_vfs.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <random>
#include <string>
#include <vector>

namespace sqlio {
namespace {

using sqlite_format::Value;
using test_support::OracleDb;
using test_support::TempDir;
using test_support::require_ok;
using Entries = std::vector<std::pair<std::string, std::string>>;

ByteView view(const std::string& s) { return ByteView(reinterpret_cast<const std::uint8_t*>(s.data()), s.size()); }

std::vector<Value> values_of(const std::string& record) {
  return sqlite_format::decode_record(reinterpret_cast<const std::uint8_t*>(record.data()), record.size()).value();
}

// t(a INTEGER PRIMARY KEY, b TEXT, c) with an index on (b COLLATE NOCASE
// DESC, c) over many pages: b repeats in mixed case, c is of every class.
struct Fixture {
  TempDir dir;
  std::string path;
  OsVfs vfs;
  Storage storage;
  IndexDefinition index;

  Fixture() {
    path = dir.file("index.db");
    {
      OracleDb db(path);
      db.exec("PRAGMA page_size=1024; CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT, c);"
              "CREATE INDEX i ON t(b COLLATE NOCASE DESC, c);"
              "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 1500)"
              " INSERT INTO t SELECT i, CASE i % 3 WHEN 0 THEN 'Key' WHEN 1 THEN 'key' ELSE 'KEY' END || (i % 40),"
              " CASE i % 5 WHEN 0 THEN NULL WHEN 1 THEN i WHEN 2 THEN i + 0.5 WHEN 3 THEN 'c' || i"
              " ELSE printf('%.*c', i % 300, 'x') END FROM n;");
    }
    StorageOptions options;
    options.pager.autocheckpoint_frames = 0;
    storage = test_support::open_or_throw(vfs, path, options);
    const TableDefinition table = table_definition(*storage.pager, "t").value();
    index = table.indexes.at(0);
  }

  // The range's entries, `batch` entries per reader, each reader after
  // the first opened right after the last entry the one before gave.
  Entries scan(BtreeIndexBase& base, KeyRange range, std::size_t batch) {
    Entries out;
    for (;;) {
      Result<std::unique_ptr<BaseReader>> reader = base.read(range);
      EXPECT_TRUE(reader.ok()) << reader.status().to_string();
      if (!reader.ok()) return out;
      std::size_t taken = 0;
      for (; taken < batch; ++taken) {
        const Result<bool> at = reader.value()->next();
        EXPECT_TRUE(at.ok()) << at.status().to_string();
        if (!at.ok() || !at.value()) return out;
        out.emplace_back(reader.value()->key(), reader.value()->value());
      }
      range = range.resume_after(out.back().first);
    }
  }
};

TEST(IndexTableTest, EntriesScanInKeyOrderBothWaysAndReadOneByOne) {
  Fixture f;
  BtreeIndexBase base(*f.storage.pager, f.index, true, 4);
  const Entries all = f.scan(base, KeyRange::all(), 37);
  ASSERT_EQ(all.size(), 1500u);
  for (std::size_t i = 0; i < all.size(); ++i) {
    SCOPED_TRACE(i);
    if (i > 0) {
      ASSERT_LT(all[i - 1].first, all[i].first);
    }
    ASSERT_EQ(index_key_of(f.index, values_of(all[i].second)), all[i].first);
    const Result<std::optional<std::string>> got = base.get(all[i].first);
    ASSERT_TRUE(got.ok() && got.value().has_value());
    ASSERT_EQ(*got.value(), all[i].second);
  }
  KeyRange reverse = KeyRange::all();
  reverse.reverse = true;
  Entries backwards = f.scan(base, reverse, 41);
  std::reverse(backwards.begin(), backwards.end());
  EXPECT_EQ(backwards, all);
  // A key with no entry (another rowid).
  std::vector<Value> missing = values_of(all[7].second);
  missing.back() = Value::of_integer(999999);
  const Result<std::optional<std::string>> none = base.get(index_key_of(f.index, missing));
  ASSERT_TRUE(none.ok());
  EXPECT_FALSE(none.value().has_value());
  // A key of the leading values alone names no entry, though entries start with it.
  const std::vector<Value> leading = {values_of(all[7].second).at(0)};
  const Result<std::optional<std::string>> prefix = base.get(index_key_of(f.index, leading));
  ASSERT_TRUE(prefix.ok());
  EXPECT_FALSE(prefix.value().has_value());
}

TEST(IndexTableTest, BoundedAndPrefixScansHoldExactlyTheirKeys) {
  Fixture f;
  BtreeIndexBase base(*f.storage.pager, f.index, true, 4);
  const Entries all = f.scan(base, KeyRange::all(), 500);
  std::mt19937 rng(7);
  for (int round = 0; round < 15; ++round) {
    SCOPED_TRACE(round);
    const std::size_t i = rng() % all.size();
    const std::size_t j = std::min(all.size() - 1, i + rng() % 200);
    for (const bool inclusive : {true, false}) {
      for (const bool reverse : {false, true}) {
        KeyRange range = KeyRange::between(all[i].first, all[j].first);
        range.start_inclusive = inclusive;
        range.reverse = reverse;
        Entries got = f.scan(base, range, 1 + rng() % 50);
        if (reverse) std::reverse(got.begin(), got.end());
        const Entries want(all.begin() + static_cast<std::ptrdiff_t>(inclusive ? i : std::min(i + 1, j)),
                           all.begin() + static_cast<std::ptrdiff_t>(j));
        ASSERT_EQ(got, want) << "inclusive " << inclusive << ", reverse " << reverse;
      }
    }
    // The entries of one leading value (NOCASE: every case of it).
    const std::vector<Value> entry = values_of(all[i].second);
    const std::string prefix = sqlite_format::encode_index_key({entry[0]}, f.index.key);
    const Entries got = f.scan(base, KeyRange::between(prefix, *sqlite_format::prefix_end(prefix)), 9);
    Entries want;
    for (const auto& e : all) {
      if (sqlite_format::compare_values(values_of(e.second)[0], entry[0], sqlite_format::Collation::kNocase) == 0) {
        want.push_back(e);
      }
    }
    ASSERT_FALSE(want.empty());
    ASSERT_EQ(got, want);
    // Backwards from the prefix's end, which is no entry's key (and may not
    // decode, or decode as another key): compared as keys (M6-5c-2).
    KeyRange back = KeyRange::between(prefix, *sqlite_format::prefix_end(prefix));
    back.reverse = true;
    Entries got_back = f.scan(base, back, 7);
    std::reverse(got_back.begin(), got_back.end());
    ASSERT_EQ(got_back, want);
  }
}

// A reader visits the entries of its range and the one past its end, which
// ends it (M6-5g): no further read of the b-tree.
TEST(IndexTableTest, AReadVisitsItsEntriesAndTheOnePastItsEnd) {
  if (!test_points::enabled()) GTEST_SKIP() << "test points are compiled out";
  Fixture f;
  BtreeIndexBase base(*f.storage.pager, f.index, true, 4);
  const Entries all = f.scan(base, KeyRange::all(), 2000);
  for (const bool reverse : {false, true}) {
    SCOPED_TRACE(reverse);
    KeyRange range = KeyRange::between(all[100].first, all[150].first);
    range.reverse = reverse;
    std::size_t visits = 0;
    test_points::ScopedHandler count("storage.index_table.scan.entry", [&] { ++visits; });
    const Entries got = f.scan(base, range, 1000);
    EXPECT_EQ(got.size(), 50u);
    EXPECT_EQ(visits, 51u);
  }
}

// Entries out of order in the file are CORRUPT, in either direction: built
// from SQLite's file by swapping two cell pointers of the index's page.
TEST(IndexTableTest, EntriesOutOfOrderAreCorrupt) {
  TempDir dir;
  const std::string path = dir.file("order.db");
  {
    OracleDb db(path);
    db.exec("PRAGMA page_size=1024; CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT);"
            "CREATE INDEX i ON t(b); INSERT INTO t VALUES (1, 'a'), (2, 'b'), (3, 'c'), (4, 'd'), (5, 'e');");
  }
  PageNumber root = 0;
  {
    OsVfs vfs;
    Storage storage = test_support::open_or_throw(vfs, path, StorageOptions());
    root = table_definition(*storage.pager, "t").value().indexes.at(0).root;
  }
  ASSERT_GT(root, 1u);
  const std::vector<unsigned char> file = test_support::read_file(path);
  const std::size_t pointers = std::size_t{root - 1} * 1024 + 8;  // a leaf: 8-byte page header
  ASSERT_EQ(file[pointers - 8], 10) << "the index's root is a leaf";
  test_support::overwrite_file(path, pointers + 2,
                               {file[pointers + 4], file[pointers + 5], file[pointers + 2], file[pointers + 3]});
  OsVfs vfs;
  Storage storage = test_support::open_or_throw(vfs, path, StorageOptions());
  const IndexDefinition index = table_definition(*storage.pager, "t").value().indexes.at(0);
  BtreeIndexBase base(*storage.pager, index, false, 4);
  for (const bool reverse : {false, true}) {
    SCOPED_TRACE(reverse);
    KeyRange range = KeyRange::all();
    range.reverse = reverse;
    Result<std::unique_ptr<BaseReader>> reader = base.read(range);
    ASSERT_TRUE(reader.ok());
    Status status;
    for (int i = 0; i < 10 && status.ok(); ++i) {
      const Result<bool> at = reader.value()->next();
      if (!at.ok()) {
        status = at.status();
      } else if (!at.value()) {
        break;
      }
    }
    EXPECT_EQ(status.code(), StatusCode::kCorrupt);
  }
}

TEST(IndexTableTest, AppliedEntriesKeepTheIndexSqliteReads) {
  Fixture f;
  Pager& pager = *f.storage.pager;
  BtreeIndexBase base(pager, f.index, true, 4);
  const PageNumber table_root = table_definition(pager, "t").value().root;
  StagedWrites writes;
  const auto row = [](const std::string& b, const Value& c) {
    return sqlite_format::encode_record({Value::null(), Value::of_text(b), c});
  };
  // Rows 1..300 deleted, with their entries.
  for (std::int64_t r = 1; r <= 300; ++r) {
    const std::optional<std::string> old = btree::find_row(pager, table_root, r).value();
    ASSERT_TRUE(old.has_value());
    const std::vector<Value> v = values_of(*old);
    writes.erase(index_key_of(f.index, {v[1], v[2], Value::of_integer(r)}));
    require_ok(btree::delete_row(pager, table_root, r).status(), "delete_row");
  }
  // Rows 2001..2400 inserted.
  for (std::int64_t r = 2001; r <= 2400; ++r) {
    const std::string b = (r % 2 ? "new" : "NEW") + std::to_string(r % 17);
    const Value c = r % 3 ? Value::of_integer(r) : Value::of_text(std::string(static_cast<std::size_t>(r % 250), 'y'));
    const std::vector<Value> entry = {Value::of_text(b), c, Value::of_integer(r)};
    writes.put(index_key_of(f.index, entry), sqlite_format::encode_record(entry));
    require_ok(btree::insert_row(pager, table_root, r, view(row(b, c))), "insert_row");
  }
  // Row 1000's b changes case only: the same key, another record.
  {
    const std::vector<Value> v = values_of(*btree::find_row(pager, table_root, 1000).value());
    std::string b = v[1].bytes;
    for (char& ch : b) ch = static_cast<char>(ch >= 'a' && ch <= 'z' ? ch - 32 : ch);
    const std::vector<Value> entry = {Value::of_text(b), v[2], Value::of_integer(1000)};
    ASSERT_EQ(index_key_of(f.index, entry), index_key_of(f.index, {v[1], v[2], Value::of_integer(1000)}));
    writes.put(index_key_of(f.index, entry), sqlite_format::encode_record(entry));
    require_ok(btree::insert_row(pager, table_root, 1000, view(row(b, v[2]))), "insert_row");
  }
  require_ok(base.apply(writes), "apply");
  require_ok(pager.flush(), "flush");
  EXPECT_EQ(f.scan(base, KeyRange::all(), 100).size(), 1600u);

  const std::string copy = f.dir.file("copy.db");
  std::filesystem::copy_file(f.path, copy);
  if (std::filesystem::exists(f.path + "-wal")) std::filesystem::copy_file(f.path + "-wal", copy + "-wal");
  OracleDb theirs(copy);
  EXPECT_EQ(theirs.integrity_check(), "ok");
  EXPECT_EQ(theirs.query("SELECT b FROM t INDEXED BY i WHERE a = 1000"),
            theirs.query("SELECT upper(b) FROM t NOT INDEXED WHERE a = 1000"));
  EXPECT_EQ(theirs.query("SELECT count(*) FROM t INDEXED BY i WHERE b = 'new5' COLLATE NOCASE"),
            theirs.query("SELECT count(*) FROM t NOT INDEXED WHERE b = 'new5' COLLATE NOCASE"));
}

TEST(IndexTableTest, AReadOnlyIndexRefusesWrites) {
  Fixture f;
  BtreeIndexBase base(*f.storage.pager, f.index, false, 4);
  StagedWrites writes;
  writes.erase(std::string("\x05", 1));
  EXPECT_EQ(base.apply(writes).code(), StatusCode::kUnsupported);
  EXPECT_FALSE(base.get(std::string("\x77", 1)).ok()) << "a key that is not an encoding";
}

}  // namespace
}  // namespace sqlio
