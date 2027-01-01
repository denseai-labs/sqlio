#ifndef SQLIO_FORMAT_INDEX_KEY_H
#define SQLIO_FORMAT_INDEX_KEY_H

// Index keys as byte strings whose unsigned bytewise order is SQLite's
// index order (roadmap M6-5a; ADR-0011 "Index entries";
// docs/file_format/spec.md §5.1): an index is a versioned table keyed by
// these strings, so its keys sort, scan and compare as the index b-tree
// orders its entries (compare_keys).
//
// Each value is encoded by its class, then its content:
// - NULL (and a NaN, which SQLite orders as NULL): the tag alone;
// - a number, INTEGER or REAL, exactly: zero, or a sign, a binary exponent
//   and a 64-bit mantissa, so that 2 and 2.0 encode alike and 2^53 + 1
//   sorts above 2^53 as SQLite's sqlite3IntFloatCompare orders them;
// - TEXT under the column's collation (BINARY as it is; NOCASE with ASCII
//   letters folded, up to a NUL after which only the length counts, as
//   sqlite3StrNICmp compares; RTRIM without trailing spaces), and a BLOB,
//   each byte 0x00 escaped as 0x00 0xFF and the whole ended by 0x00 0x00.
// A DESC column's bytes are complemented. Every encoding is prefix-free,
// so the key of some leading columns is a prefix of the keys of every entry
// that has those values, and of no other.
//
// Values past the key columns (the rowid) encode as BINARY and ascending,
// as compare_keys compares them.

#include "core/result.h"
#include "format/compare.h"
#include "format/sqlite_codec.h"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sqlio {
namespace sqlite_format {

// The key of `values` (leading columns of an index entry, the rowid last
// when given), value i under columns[i].
std::string encode_index_key(const std::vector<Value>& values, const std::vector<KeyColumn>& columns);

// Values that encode to `key` under `columns`, one per encoded value: each
// compares equal (compare_keys) to the value encoded, though it may differ
// from it (text as the collation folded it, a number as INTEGER when it is
// integral, the bytes after a NUL of NOCASE text as NULs). A probe for the
// index b-tree. CORRUPT if `key` is not such an encoding.
Result<std::vector<Value>> decode_index_key(std::string_view key, const std::vector<KeyColumn>& columns);

// The first byte string after every string that starts with `prefix`
// (nothing if there is none: `prefix` all 0xFF bytes, which no key is).
// [prefix, prefix_end(prefix)) is every key with that prefix.
std::optional<std::string> prefix_end(std::string prefix);

}  // namespace sqlite_format
}  // namespace sqlio

#endif  // SQLIO_FORMAT_INDEX_KEY_H
