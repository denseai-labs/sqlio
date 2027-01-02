#ifndef SQLIO_STORAGE_BTREE_WRITE_H
#define SQLIO_STORAGE_BTREE_WRITE_H

// Writing table and index b-trees of a SQLite format 3 file (roadmap M3-8,
// M3-8b; docs/file_format/spec.md §3, §4, §5, §7). Changes go to the
// Pager's dirty pages; Pager::flush() writes them. write_row and erase_row
// keep a table's indexes in step with its rows.
//
// A call that fails may leave its changes half applied among the dirty
// pages: the caller must then Pager::discard() (which drops everything
// since the last flush) instead of flushing.
//
// Layout choices (any valid layout is allowed, spec §3): a page whose cells
// no longer fit is split into as many pages as needed, filled in order; the
// root keeps its page number (its content moves down when it splits); a
// non-root page that loses its last cell is removed from its parent (in an
// index, the parent's divider entry moves down into the neighbouring leaf);
// a root left with one child takes that child's content back when it fits.

#include "core/bytes.h"
#include "core/result.h"
#include "format/compare.h"
#include "format/sqlite_codec.h"
#include "storage/btree.h"
#include "storage/pager.h"
#include "storage/schema.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace sqlio {
namespace btree {

// A new, empty table b-tree; returns its root page.
Result<PageNumber> create_table(Pager& pager);

// SQLite's SQLITE_MAX_LENGTH: SQLite refuses to read a value, and to
// write a record, longer than this (SQLITE_TOOBIG), so no row is larger.
constexpr std::uint64_t kMaxRecordSize = 1000000000;

// Inserts the row, or replaces it if `rowid` exists (an update). `payload`
// must start with a record header of at least 2 bytes that fits in it
// (MISUSE otherwise: SQLite's integrity check rejects a header size below
// 2); LIMIT_EXCEEDED above kMaxRecordSize.
Status insert_row(Pager& pager, PageNumber root, std::int64_t rowid, ByteView payload);

// Deletes the row; returns whether it existed.
Result<bool> delete_row(Pager& pager, PageNumber root, std::int64_t rowid);

// Frees every page of the tree, the root included, and their overflow pages
// (table or index).
Status drop_tree(Pager& pager, PageNumber root);

// --- Index b-trees (roadmap M3-8b) --------------------------------------------
// Entries are records ordered by `columns` (sqlite_format::compare_keys):
// the indexed values, then the rowid. Each entry is in the tree once, in a
// leaf or an interior cell.

// A new, empty index b-tree; returns its root page.
Result<PageNumber> create_index(Pager& pager);

// Inserts `entry`; an identical entry already there is left as it is.
Status insert_index_entry(Pager& pager, PageNumber root,
                          const std::vector<sqlite_format::Value>& entry,
                          const std::vector<sqlite_format::KeyColumn>& columns);

// Deletes `entry`; returns whether it was there. An entry in an interior
// cell is replaced by its predecessor (the last entry of its left subtree).
Result<bool> delete_index_entry(Pager& pager, PageNumber root,
                                const std::vector<sqlite_format::Value>& entry,
                                const std::vector<sqlite_format::KeyColumn>& columns);

// Which entry index_entry_near finds, relative to its probe.
enum class IndexSeek : std::uint8_t { kAtOrAfter, kAfter, kBefore };

// The nearest entry to `probe` (which may be a prefix) in the direction
// `seek` names (the first >= or >, the last <), or nullopt. An empty
// probe stands before every entry forward and after every entry in reverse.
Result<std::optional<std::vector<sqlite_format::Value>>> index_entry_near(
    Pager& pager, PageNumber root, const std::vector<sqlite_format::Value>& probe,
    const std::vector<sqlite_format::KeyColumn>& columns, IndexSeek seek);

// A walk over the entries of an index b-tree in key order, forwards or
// backwards (M6-5g): positioned by one descent, then moved from entry to
// entry along its path. An index b-tree keeps entries in its interior cells
// too: forwards, a child's subtree comes before the interior cell after it,
// then the next child's subtree (the mirror backwards). Each entry is
// decoded once, from its page's cell.
//
// Ownership and lifetime: the path holds its pages (shared, immutable
// copies), so they stay valid whatever the pager's cache does; but the tree
// must not change while the cursor is used, so a cursor lives within one
// scan call of its caller, under the caller's latch (commits change and
// free pages between scans), and is never kept across calls. It keeps the
// checks of the other readers: an index page everywhere (CORRUPT
// otherwise), no interior page without cells, at most kMaxDepth levels.
// It does not check the entries' order (that needs the index's
// collations: BtreeIndexBase's reader does), nor share an overflow budget
// between cells: each entry's overflow chain is bounded by its payload's
// size alone (read_payload).
// Invariant: after a call that returned true it is on an entry (entry()),
// after one that returned false it is at the end.
class IndexCursor {
 public:
  IndexCursor(Pager& pager, PageNumber root, bool forward) : pager_(pager), root_(root), forward_(forward) {}

  // Positions on the first entry `past` holds for (forwards), or the last it
  // does not (backwards); `past` must hold for no entry before one it holds
  // for. false: there is none.
  Result<bool> seek(const std::function<bool(const std::vector<sqlite_format::Value>&)>& past);
  // The next entry in the cursor's direction; false: the end.
  Result<bool> next();
  const std::vector<sqlite_format::Value>& entry() const noexcept { return entry_; }

 private:
  // A page on the path and a position on it: on the last level, the cell of
  // the current entry (a leaf's, or an interior page's own entry); above it,
  // the child being walked (cell_count: the right child).
  struct Level {
    Page page;
    std::uint16_t position = 0;
  };
  Result<Page> index_page(PageNumber number) const;
  Result<PageNumber> child(const Page& page, std::uint16_t position) const;
  Result<bool> load_entry();
  Result<bool> descend_to_edge(PageNumber number);
  Result<bool> climb();

  Pager& pager_;
  PageNumber root_;
  bool forward_;
  std::vector<Level> path_;
  std::vector<sqlite_format::Value> entry_;
};

// The first entry >= `probe` (which may be a prefix), or nullopt.
Result<std::optional<std::vector<sqlite_format::Value>>> first_index_entry_at_or_after(
    Pager& pager, PageNumber root, const std::vector<sqlite_format::Value>& probe,
    const std::vector<sqlite_format::KeyColumn>& columns);

// The largest rowid in the table, or nullopt if it is empty.
Result<std::optional<std::int64_t>> max_rowid(Pager& pager, PageNumber root);

// Whether rows of table `name` may be written now: the file must be
// writable (classify_file) and the table's indexes understood
// (table_definition). UNSUPPORTED otherwise; NOT_FOUND if there is no such
// table.
Status table_is_writable(Pager& pager, const std::string& name);

// --- Rows with their indexes (roadmap M3-8b) ------------------------------------

// Writes the row `rowid` with `values` (one per declared column; the rowid
// alias column's value is the rowid, stored as NULL in the record, as
// SQLite does), replacing an existing row, and keeps every index in step.
// CONSTRAINT, with nothing changed, if a unique index already holds the
// key for another row (NULLs never conflict).
Status write_row(Pager& pager, const TableDefinition& table, std::int64_t rowid,
                 const std::vector<sqlite_format::Value>& values);

// Deletes the row and its index entries; returns whether it existed.
Result<bool> erase_row(Pager& pager, const TableDefinition& table, std::int64_t rowid);

// Adds an index to the schema and fills it from the table's rows. `sql` is
// the CREATE INDEX text (M4 will produce it). CONSTRAINT if the name exists
// or a UNIQUE index finds duplicates (the caller must then discard()).
Result<PageNumber> create_index_in_schema(Pager& pager, const std::string& name,
                                          const std::string& table, const std::string& sql);

// Adds an index to the schema without entries (M6-5b: the engine writes
// them through its index table): a new index tree and its sqlite_schema row
// (`sql` the CREATE INDEX text, empty for an automatic index, stored as
// NULL as SQLite stores one); the schema cookie is incremented. Returns
// the root page. CONSTRAINT if an object of that name exists.
Result<PageNumber> add_index_to_schema(Pager& pager, const std::string& name, const std::string& table_name,
                                       const std::string& sql);

// Drops index `name`: its tree and sqlite_schema row, the schema cookie
// incremented; nothing if there is no such index (dropped with its table).
Status drop_index_in_schema(Pager& pager, const std::string& name);

// Adds a table to the schema: a new root page and a sqlite_schema row with
// `sql` (the CREATE TABLE text, which the M4 parser will produce); the
// schema cookie is incremented. Returns the root page. CONSTRAINT if an
// object of that name exists (names compare without case); MISUSE for a
// name starting with "sqlite_" (reserved by SQLite).
Result<PageNumber> create_table_in_schema(Pager& pager, const std::string& name,
                                          const std::string& sql);

// Creates sqlite_sequence as SQLite does for the first AUTOINCREMENT table,
// with its exact text "CREATE TABLE sqlite_sequence(name,seq)". CONSTRAINT
// if it exists.
Result<PageNumber> create_sequence_table(Pager& pager);

// Removes a table and its indexes: frees their trees and deletes their
// sqlite_schema rows; the schema cookie is incremented. NOT_FOUND if there
// is no such table.
Status drop_table_in_schema(Pager& pager, const std::string& name);

}  // namespace btree
}  // namespace sqlio

#endif  // SQLIO_STORAGE_BTREE_WRITE_H
