// The byte encoding of index keys (roadmap M6-5a; ADR-0011): its bytewise
// order is SQLite's index order, against SQLite itself for every collation
// and direction, and against compare_keys on random multi-column keys; a
// key decodes to values that compare equal and encode back to it; the key
// of leading columns is a prefix of the full keys, and of no other.

#include "format/index_key.h"

#include "support/sqlite_oracle.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <optional>
#include <cstdint>
#include <limits>
#include <random>
#include <string>
#include <vector>

namespace sqlio {
namespace {

using namespace sqlite_format;

struct Sample {
  Value value;
  std::string literal;  // the same value in SQL
};

std::vector<Sample> samples() {
  const auto i = [](std::int64_t v) { return Sample{Value::of_integer(v), std::to_string(v)}; };
  const auto r = [](double v, const char* literal) { return Sample{Value::of_real(v), literal}; };
  const auto t = [](std::string v, const char* literal) { return Sample{Value::of_text(std::move(v)), literal}; };
  return {
      {Value::null(), "NULL"},
      i(0), r(0.0, "0.0"), r(-0.0, "-0.0"), i(1), i(-1), i(2), i(-2), i(255), i(256), i(9007199254740992LL), i(9007199254740993LL),
      i(-9007199254740993LL), i(std::numeric_limits<std::int64_t>::max()), i(std::numeric_limits<std::int64_t>::min()),
      i(std::numeric_limits<std::int64_t>::max() - 1), i(std::numeric_limits<std::int64_t>::min() + 1),
      r(1.0, "1.0"), r(2.0, "2.0"), r(1.5, "1.5"), r(-0.5, "-0.5"), r(-1.5, "-1.5"), r(0.1, "0.1"),
      r(9007199254740992.0, "9007199254740992.0"), r(9007199254740994.0, "9007199254740994.0"),
      r(9223372036854775808.0, "9223372036854775808.0"), r(-9223372036854775808.0, "-9223372036854775808.0"),
      r(9223372036854774784.0, "9223372036854774784.0"), r(1e300, "1e300"), r(-1e300, "-1e300"),
      r(5e-324, "5e-324"), r(-5e-324, "-5e-324"), r(1e-310, "1e-310"),
      r(std::numeric_limits<double>::infinity(), "9e999"), r(-std::numeric_limits<double>::infinity(), "-9e999"),
      t("", "''"), t("a", "'a'"), t("A", "'A'"), t("a ", "'a '"), t("a  ", "'a  '"), t("ab", "'ab'"),
      t("AB", "'AB'"), t("aB", "'aB'"), t("b", "'b'"), t("Z", "'Z'"), t("_", "'_'"), t("[", "'['"), t("`", "'`'"),
      t("\xc3\xa9", "'\xc3\xa9'"), t("\xc3\x89", "'\xc3\x89'"), t(" a", "' a'"), t("a b", "'a b'"),
      t("\x7f", "CAST(x'7f' AS TEXT)"), t("\xff", "CAST(x'ff' AS TEXT)"),
      // NOCASE stops at a NUL in the left string (sqlite3StrNICmp).
      t(std::string("a\0y", 3), "CAST(x'610079' AS TEXT)"), t(std::string("a\0x", 3), "CAST(x'610078' AS TEXT)"),
      t(std::string("A\0", 2), "CAST(x'4100' AS TEXT)"), t(std::string("a\0", 2), "CAST(x'6100' AS TEXT)"),
      t(std::string("a\0zz", 4), "CAST(x'61007a7a' AS TEXT)"), t(std::string("\0", 1), "CAST(x'00' AS TEXT)"),
      t(std::string("a \0", 3), "CAST(x'612000' AS TEXT)"),
      {Value::of_blob(""), "x''"}, {Value::of_blob(std::string("\x00", 1)), "x'00'"},
      {Value::of_blob(std::string("\x00\x00", 2)), "x'0000'"}, {Value::of_blob(std::string("\x00\xff", 2)), "x'00ff'"},
      {Value::of_blob("a"), "x'61'"}, {Value::of_blob("\xff"), "x'ff'"}, {Value::of_blob("\xff\xff"), "x'ffff'"},
  };
}

int sign(int v) { return (v > 0) - (v < 0); }

// For each collation and direction, the order of SQLite's index on the
// column (ORDER BY v COLLATE c ASC|DESC, rowid) is the keys' bytewise order.
TEST(IndexKeyTest, KeysSortAsSqlitesIndexes) {
  const std::vector<Sample> all = samples();
  test_support::TempDir dir;
  test_support::OracleDb db(dir.file("order.db"));
  db.exec("CREATE TABLE t(v)");  // no affinity: values stay as given
  for (std::size_t i = 0; i < all.size(); ++i) {
    db.exec("INSERT INTO t(rowid, v) VALUES (" + std::to_string(i + 1) + ", " + all[i].literal + ")");
  }
  for (const auto& c : {std::make_pair(Collation::kBinary, "BINARY"), std::make_pair(Collation::kNocase, "NOCASE"),
                        std::make_pair(Collation::kRtrim, "RTRIM")}) {
    for (const bool descending : {false, true}) {
      SCOPED_TRACE(std::string(c.second) + (descending ? " DESC" : " ASC"));
      db.exec(std::string("CREATE INDEX i ON t(v COLLATE ") + c.second + (descending ? " DESC)" : ")"));
      std::vector<std::size_t> expected;
      for (const auto& row : db.query("SELECT rowid FROM t INDEXED BY i ORDER BY v COLLATE " + std::string(c.second) +
                                      (descending ? " DESC" : "") + ", rowid")) {
        expected.push_back(std::stoul(row[0]) - 1);
      }
      db.exec("DROP INDEX i");
      const std::vector<KeyColumn> columns = {KeyColumn{c.first, descending}};
      std::vector<std::string> keys;
      for (std::size_t i = 0; i < all.size(); ++i) {
        keys.push_back(encode_index_key({all[i].value, Value::of_integer(static_cast<std::int64_t>(i + 1))}, columns));
      }
      std::vector<std::size_t> ours(all.size());
      for (std::size_t i = 0; i < ours.size(); ++i) ours[i] = i;
      std::sort(ours.begin(), ours.end(), [&](std::size_t a, std::size_t b) { return keys[a] < keys[b]; });
      EXPECT_EQ(ours, expected);
    }
  }
}

// Random keys of one to three columns and a rowid, random collations and
// directions: bytewise order is compare_keys' order; decoding gives values
// that compare equal and encode to the same key; a key's leading columns
// encode to a prefix of it, and [prefix, prefix_end) holds it.
TEST(IndexKeyTest, RandomKeysOrderAndDecodeAsCompareKeys) {
  const std::vector<Sample> all = samples();
  std::mt19937_64 rng(20270101);
  const auto pick = [&](std::size_t n) { return static_cast<std::size_t>(rng() % n); };
  for (int round = 0; round < 20000; ++round) {
    const std::size_t n = 1 + pick(3);
    std::vector<KeyColumn> columns;
    for (std::size_t i = 0; i < n; ++i) {
      const Collation collation = pick(3) == 0 ? Collation::kBinary : (pick(2) == 0 ? Collation::kNocase : Collation::kRtrim);
      const bool descending = pick(2) == 0;
      columns.push_back(KeyColumn{collation, descending});
    }
    const auto make = [&]() {
      std::vector<Value> key;
      for (std::size_t i = 0; i < n; ++i) key.push_back(all[pick(all.size())].value);
      key.push_back(Value::of_integer(static_cast<std::int64_t>(pick(3)) - 1));
      return key;
    };
    const std::vector<Value> a = make();
    std::vector<Value> b = make();
    if (pick(4) == 0) b = a;  // equal keys too
    const std::string ka = encode_index_key(a, columns);
    const std::string kb = encode_index_key(b, columns);
    ASSERT_EQ(sign(ka.compare(kb)), sign(compare_keys(a, b, columns))) << "round " << round;
    const Result<std::vector<Value>> decoded = decode_index_key(ka, columns);
    ASSERT_TRUE(decoded.ok()) << "round " << round;
    ASSERT_EQ(compare_keys(decoded.value(), a, columns), 0) << "round " << round;
    ASSERT_EQ(decoded.value().size(), a.size());
    ASSERT_EQ(encode_index_key(decoded.value(), columns), ka) << "round " << round;
    const std::vector<Value> leading(a.begin(), a.begin() + static_cast<std::ptrdiff_t>(1 + pick(n)));
    const std::string prefix = encode_index_key(leading, columns);
    ASSERT_EQ(ka.compare(0, prefix.size(), prefix), 0) << "round " << round;
    const std::optional<std::string> end = prefix_end(prefix);
    ASSERT_TRUE(end.has_value());
    ASSERT_TRUE(prefix <= ka && ka < *end) << "round " << round;
    // Another key outside the prefix range differs in those leading values.
    const std::string other_prefix(kb.substr(0, std::min(kb.size(), prefix.size())));
    const bool in_range = prefix <= kb && kb < *end;
    const std::vector<Value> b_leading(b.begin(), b.begin() + static_cast<std::ptrdiff_t>(leading.size()));
    ASSERT_EQ(in_range, compare_keys(b_leading, leading, columns) == 0) << "round " << round;
  }
}

TEST(IndexKeyTest, NumbersAreExactAndMalformedKeysAreCorrupt) {
  const std::vector<KeyColumn> none;
  EXPECT_EQ(encode_index_key({Value::of_integer(2)}, none), encode_index_key({Value::of_real(2.0)}, none));
  EXPECT_EQ(encode_index_key({Value::of_integer(0)}, none), encode_index_key({Value::of_real(-0.0)}, none));
  EXPECT_EQ(encode_index_key({Value::of_integer(0)}, none), encode_index_key({Value::of_real(0.0)}, none));
  EXPECT_LT(encode_index_key({Value::of_real(9007199254740992.0)}, none),
            encode_index_key({Value::of_integer(9007199254740993LL)}, none));
  EXPECT_EQ(encode_index_key({Value::of_real(std::nan(""))}, none), encode_index_key({Value::null()}, none))
      << "NaN orders as NULL";
  EXPECT_FALSE(decode_index_key(std::string("\x77", 1), none).ok());
  EXPECT_FALSE(decode_index_key(std::string("\x12\x40", 2), none).ok()) << "a truncated number";
  EXPECT_FALSE(decode_index_key(std::string("\x20" "ab", 3), none).ok()) << "text without its end";
  EXPECT_FALSE(prefix_end(std::string("\xff\xff", 2)).has_value());
  EXPECT_EQ(prefix_end(std::string("a\xff", 2)), std::optional<std::string>("b"));
}

}  // namespace
}  // namespace sqlio
