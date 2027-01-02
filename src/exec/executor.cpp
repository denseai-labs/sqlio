#include "exec/executor.h"

#include "catalog/catalog.h"
#include "core/test_points.h"
#include "schema/table_schema.h"
#include "exec/order_planner.h"
#include "exec/row_estimate.h"
#include "exec/planner.h"
#include "format/compare.h"
#include "format/database_header.h"
#include "format/index_key.h"
#include "format/sqlite_codec.h"
#include "sql/value.h"
#include "storage/index_table.h"
#include "transaction/bind_table.h"
#include "storage/key_range.h"
#include "storage/rowid.h"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <optional>
#include <string>
#include <utility>

namespace sqlio {
namespace exec {
namespace {

using sql::ExprId;

constexpr Status kMismatch(StatusCode::kMismatch, "datatype mismatch");
constexpr Status kCorruptIndexEntry(StatusCode::kCorrupt, "an index entry without a rowid");
constexpr Status kInterrupted(StatusCode::kInterrupted, "interrupted");
constexpr Status kUtf16(StatusCode::kUnsupported, "SQL on a UTF-16 database is not supported");
constexpr Status kSchemaRowid(StatusCode::kUnsupported, "the rowids of sqlite_schema are not kept");
constexpr Status kDefaultColumn(StatusCode::kUnsupported, "a row without a value for a column with a DEFAULT");
constexpr Status kNoRows(StatusCode::kMisuse, "the table has no rows to read");
constexpr std::size_t kBatch = 64;

Status check_interrupt(const Context& c) {
  if (c.interrupted != nullptr && c.interrupted->load(std::memory_order_acquire)) return kInterrupted;
  return Status::Ok();
}

// OP_MustBeInt: the value as an integer after NUMERIC affinity, if it is one.
std::optional<std::int64_t> must_be_int(Value v) {
  v = sql::apply_column_affinity(std::move(v), sql::Affinity::kInteger);
  if (v.type != Value::Type::kInteger) return std::nullopt;
  return v.integer;
}

// The table's rows, as the transaction sees them: what the statement's
// table needs to be read and written.
struct TableRows {
  const sql::BindTable* table = nullptr;
  VersionedTable* rows = nullptr;  // nullptr for sqlite_schema
  std::uint32_t schema_format = 4;
  std::vector<ResolvedIndex> indexes;  // its indexes (M6-5a), which its writes keep in step
};

std::vector<bool> used_columns(const sql::BoundStatement& bound, std::size_t count);

// What the planner may use of `t` (M6-5c-1): it owns nothing, so `t`
// must outlive it.
PlanTable plan_table(const Context& c, const TableRows& t, bool not_indexed, bool writes) {
  PlanTable p;
  p.table = t.table;
  p.not_indexed = not_indexed;
  p.writes = writes;
  p.used = used_columns(*c.bound, t.table->columns.size());
  for (const ResolvedIndex& index : t.indexes) p.indexes.push_back(&index.definition);
  return p;
}

Result<TableRows> open_rows(const Context& c, const sql::BindTable& table) {
  TableRows t;
  t.table = &table;
  if (c.db->text_encoding() != 1) return kUtf16;
  t.schema_format = c.db->schema_format();
  if (table.schema_table) return t;
  if (c.resolved != nullptr) {
    for (const ResolvedTable& r : *c.resolved) {
      if (r.entry.name != table.name) continue;
      if (r.table == nullptr) return r.table_status;
      t.rows = r.table;
      t.indexes = r.indexes;
      return t;
    }
  }
  Result<std::optional<ResolvedTable>> resolved = c.db->resolve_table(*c.txn, table.name);
  if (!resolved.ok()) return resolved.status();
  if (!resolved.value()) return kNoRows;
  if (resolved.value()->table == nullptr) return resolved.value()->table_status;
  t.rows = resolved.value()->table;
  t.indexes = resolved.value()->indexes;
  return t;
}

// A stored row as the statement sees it: columns past the record's end are
// NULL, the INTEGER PRIMARY KEY is the rowid, a REAL column's integers
// read as REAL (OP_RealAffinity). The record is decoded into the row's own
// vector (its memory reused from row to row); a column `wanted` marks false
// is left NULL without being built (M4.5-6), every check still made.
Status decode_row(const sql::BindTable& table, std::int64_t rowid, const std::string& record, Row* row,
                  const std::vector<bool>* wanted = nullptr) {
  std::vector<Value>& columns = row->columns;
  const Status decoded = sqlite_format::decode_record_into(reinterpret_cast<const std::uint8_t*>(record.data()),
                                                           record.size(), &columns, wanted);
  if (!decoded.ok()) return decoded;
  row->rowid = rowid;
  const std::size_t stored = columns.size();
  columns.resize(table.columns.size(), Value::null());
  for (std::size_t j = stored; j < table.columns.size(); ++j) {
    // Added by ALTER TABLE ... DEFAULT after the row was written: the
    // DEFAULT's value (OP_Column's P4, sqlite3ColumnDefault).
    if (static_cast<std::int32_t>(j) == table.rowid_alias || !table.columns[j].has_default) continue;
    if (table.constraints == nullptr) return kDefaultColumn;  // a text even ParseMode::kSchema refused
    columns[j] = table.constraints->stored_defaults[j];
  }
  for (std::size_t j = 0; j < table.columns.size(); ++j) {
    if (static_cast<std::int32_t>(j) == table.rowid_alias) {
      columns[j] = Value::of_integer(rowid);
    } else if (table.columns[j].affinity == sql::Affinity::kReal && columns[j].type == Value::Type::kInteger) {
      columns[j] = Value::of_real(static_cast<double>(columns[j].integer));
    }
  }
  return Status::Ok();
}

// The columns of a table with `count` columns that the statement's
// expressions read, and those a `*` gave (M4.5-6). More than needed is
// harmless: an expression of another clause, or of a SELECT's other table.
std::vector<bool> used_columns(const sql::BoundStatement& bound, std::size_t count) {
  std::vector<bool> used(count, false);
  const auto mark = [&](std::int32_t column) {
    if (column >= 0 && static_cast<std::size_t>(column) < count) used[static_cast<std::size_t>(column)] = true;
  };
  for (const sql::BoundExpr& e : bound.exprs) {
    if (e.ref == sql::Ref::kColumn || e.ref == sql::Ref::kRowid) mark(e.column);
  }
  for (const std::vector<sql::ResultItem>* results : {&bound.select.results, &bound.insert.select.results}) {
    for (const sql::ResultItem& item : *results) {
      if (item.expr == sql::kNoExpr) mark(item.column);
    }
  }
  return used;
}

// Each column's affinity applied to a row's values (sqlite3TableAffinity),
// the INTEGER PRIMARY KEY's left as it is.
void apply_affinities(const sql::BindTable& table, std::vector<Value>* columns) {
  for (std::size_t j = 0; j < columns->size(); ++j) {
    if (static_cast<std::int32_t>(j) == table.rowid_alias) continue;
    (*columns)[j] = sql::apply_column_affinity(std::move((*columns)[j]), table.columns[j].affinity);
  }
}

// The record of a row whose affinities are applied: the INTEGER PRIMARY
// KEY as NULL (its value is the rowid).
std::string encode_row(const TableRows& t, std::vector<Value> columns) {
  if (t.table->rowid_alias >= 0) columns[static_cast<std::size_t>(t.table->rowid_alias)] = Value::null();
  return sqlite_format::encode_record(columns, t.schema_format);
}

// The rowid range of `access` (from low to high), in its direction.
KeyRange rowid_range(const Access& access) {
  KeyRange range = KeyRange::all();
  if (!access.all()) {
    range.start = encode_rowid(access.low);
    if (access.high != std::numeric_limits<std::int64_t>::max()) range.end = encode_rowid(access.high + 1);
  }
  range.reverse = access.reverse;
  return range;
}

// A read's first seek (M6-5c-2): the bounds its access left to the seek
// resolved as SQLite resolves them, the bound the seek starts from first,
// the other only once the seek found an entry; for the rowid's range (the
// start, then the end after OP_SeekGE) and an index's ranges (the end after
// the first range's seek). Its only job: the scanner reads the rows.
class SeekStart {
 public:
  // All must outlive it.
  SeekStart(const Context& c, const TableRows& t, Evaluator& evaluator) : c_(c), t_(t), evaluator_(evaluator) {}

  // Whether `access` has a bound left to the seek.
  static bool pending(const Access& access) {
    return access.rowid_lower.has_value() || access.rowid_upper.has_value() || access.index.end.has_value();
  }

  // Resolves those bounds into `access`, clearing them: false when no row
  // can match (nothing to read).
  Result<bool> resolve(Access* access) const { return access->uses_index() ? resolve_index(access) : resolve_rowid(access); }

 private:
  // Whether `table` holds an entry in `range` (its first one, read as any
  // read, so the commit validates what was seen). A batch may come back
  // empty with more to read (entries this transaction removed).
  Result<bool> any_in(VersionedTable& table, const KeyRange& range) const {
    Result<std::unique_ptr<Cursor>> opened = c_.txn->open_cursor(table, range);
    if (!opened.ok()) return opened.status();
    for (;;) {
      Result<VersionedTable::ScanBatch> batch = opened.value()->next(1);
      if (!batch.ok()) return batch.status();
      if (!batch.value().rows.empty()) return true;
      if (!batch.value().more) return false;
    }
  }

  // The bound the seek starts from (the lower, the upper backwards), then,
  // only when the seek finds a row from there, the other.
  Result<bool> resolve_rowid(Access* access) const {
    const std::optional<DeferredBound> first = access->reverse ? access->rowid_upper : access->rowid_lower;
    const std::optional<DeferredBound> second = access->reverse ? access->rowid_lower : access->rowid_upper;
    access->rowid_lower.reset();
    access->rowid_upper.reset();
    if (first) {
      const Status s = apply_rowid_bound(evaluator_, *first, access);
      if (!s.ok()) return s;
    }
    if (!access->empty && second) {
      Result<bool> any = any_in(*t_.rows, rowid_range(*access));  // from the start, open on the end's side
      if (!any.ok()) return any.status();
      if (!any.value()) return false;
      const Status s = apply_rowid_bound(evaluator_, *second, access);
      if (!s.ok()) return s;
    }
    return !access->empty;
  }

  // The end bound once the first range's seek found an entry: none at or
  // after its start, no row and no evaluation.
  Result<bool> resolve_index(Access* access) const {
    const ResolvedIndex& index = t_.indexes[static_cast<std::size_t>(access->index.position)];
    Result<bool> any = any_in(*index.table, *access->index.seek);
    access->index.seek.reset();
    if (!any.ok()) return any.status();
    if (!any.value()) return false;
    const Status bounded = apply_end_bound(evaluator_, index.definition.key, &access->index);
    if (!bounded.ok()) return bounded;
    return !access->index.ranges.empty();
  }

  const Context& c_;
  const TableRows& t_;
  Evaluator& evaluator_;
};

// The rows of an access path, one at a time: a point is a read, a range a
// scan in batches (each validated, ADR-0001); sqlite_schema's from the
// catalog. Through an index (M6-5c-1; ADR-0011 "Reads"): each of its ranges
// a scan of the index table in batches, each entry's row a point read of
// the table, in index order. The bounds left to the first seek are
// SeekStart's, resolved before the first read.
class Scanner {
 public:
  // `wanted`: the columns decoded (all if null); it must outlive the scanner.
  // `evaluator`: evaluates the access's deferred bounds (M6-5c-2); it must
  // outlive the scanner.
  // `limit`: the rows a backwards rowid scan may stop after (smaller batches).
  Scanner(const Context& c, const TableRows& t, const Access& access, const std::vector<bool>* wanted,
          Evaluator* evaluator, std::int64_t limit = -1)
      : c_(c), t_(t), access_(access), wanted_(wanted), evaluator_(evaluator) {
    if (access.uses_index()) {
      index_table_ = &t.indexes[static_cast<std::size_t>(access.index.position)];
      covering_ = access.index.covering;
      if (!access.index.ranges.empty()) range_ = access.index.ranges[0];
      return;  // in index order: an ORDER BY is sorted (scan_order), a LIMIT keeps normal batches
    }
    range_ = rowid_range(access);
    if (access.reverse && limit > 0 && limit < static_cast<std::int64_t>(kBatch)) {
      batch_size_ = static_cast<std::size_t>(limit);
    }
  }

  // The next row: true, or false at the end.
  Result<bool> next(Row* row) {
    restart_after_rollback();
    for (;;) {
      if (index_ < rows_.size()) {
        const VersionedTable::Row& r = rows_[index_++];
        last_key_ = r.key;
        if (index_table_ != nullptr && !drained_) last_index_key_ = row_index_keys_[index_ - 1];
        if (covering_) return entry_row(r, row);
        if (t_.rows == nullptr) {
          const Result<catalog::CatalogEntry> entry = catalog::decode_entry(r.value);
          if (!entry.ok()) return entry.status();
          schema_row(entry.value(), row);
          return true;
        }
        const Result<std::int64_t> rowid = decode_rowid(r.key);
        if (!rowid.ok()) return rowid.status();
        const Status decoded = decode_row(*t_.table, rowid.value(), r.value, row, wanted_);
        if (!decoded.ok()) return decoded;
        return true;
      }
      if (done_ || access_.empty) return false;
      const Status loaded = load();
      if (!loaded.ok()) return loaded;
    }
  }

 private:
  Status load() {
    rows_.clear();
    index_ = 0;
    if (t_.rows == nullptr) {  // sqlite_schema: the catalog's entries
      Result<catalog::Catalog*> catalog = c_.db->catalog();
      if (!catalog.ok()) return catalog.status();
      catalog_ = catalog.value();
      return scan_batch(catalog_->table());
    }
    if (SeekStart::pending(access_)) {  // the first seek (M6-5c-2)
      Result<bool> any = SeekStart(c_, t_, *evaluator_).resolve(&access_);
      if (!any.ok()) return any.status();
      if (!any.value()) {
        done_ = true;
        return Status::Ok();
      }
      range_ = index_table_ != nullptr ? access_.index.ranges[0] : rowid_range(access_);
    }
    if (index_table_ != nullptr) return load_index();
    if (access_.low == access_.high) {  // a point: one read
      done_ = true;
      const std::string key = encode_rowid(access_.low);
      Result<Lookup> found = c_.txn->get(*t_.rows, key);
      if (!found.ok()) return found.status();
      if (found.value().found) rows_.push_back(VersionedTable::Row{key, std::move(found.value().value), 0});
      return Status::Ok();
    }
    return scan_batch(*t_.rows);
  }

 public:
  // A ROLLBACK that kept reads (M5-6), or a ROLLBACK TO (M6-6), since the
  // batch came: its unread rows may hold writes taken back. Drop them and
  // read on from right after the last row returned, as SQLite re-seeks its
  // cursor in the rolled-back tree (sqlite3BtreeTripAllCursors). Through an
  // index: after the last entry returned, in the current range (the rows
  // buffered all came from it, see load_index), which is not left yet.
  void restart_after_rollback() {
    if (!cursor_ || cursor_->rollbacks() == rollbacks_seen_) return;
    rollbacks_seen_ = cursor_->rollbacks();
    rows_.clear();
    row_index_keys_.clear();
    index_ = 0;
    done_ = false;
    range_done_ = false;
    const std::optional<std::string>& last = index_table_ != nullptr ? last_index_key_ : last_key_;
    cursor_->restart(last ? range_.resume_after(*last) : range_);
  }

  // Before its transaction commits (M6-5c-1; ADR-0011 "Reads"): a scan
  // through an index reads the rest of its rows now, through the still
  // active transaction, so that the rest of its index range and each row it
  // leads to are validated by the commit, and serves them afterwards (the
  // state at the commit point, as a cursor's is). Nothing for other scans:
  // their cursor goes on by itself.
  Status drain() {
    if (index_table_ == nullptr || drained_ || access_.empty) return Status::Ok();
    restart_after_rollback();  // a ROLLBACK TO since the batch: its rows are not to be kept
    std::vector<VersionedTable::Row> rest(rows_.begin() + static_cast<std::ptrdiff_t>(index_), rows_.end());
    // Within the result buffer a sort has (Buffered): past it the SELECT
    // fails, and the session aborts it, as after any failure to drain.
    const std::uint64_t limit = std::max(c_.max_result_buffer, c_.max_value_size);
    std::uint64_t used = 0;
    for (const VersionedTable::Row& r : rest) used += 16 + r.key.size() + r.value.size();
    while (!done_) {
      if (used > limit) return kResultBufferFull;
      const Status loaded = load();
      if (!loaded.ok()) return loaded;
      for (VersionedTable::Row& r : rows_) {
        used += 16 + r.key.size() + r.value.size();
        rest.push_back(std::move(r));
      }
    }
    if (used > limit) return kResultBufferFull;
    finish_drain(std::move(rest));
    return Status::Ok();
  }

  // Before its transaction rolls back while the statement reads on (M5-6;
  // M6-5c-1): a scan through an index reads the rest of its rows now as its
  // snapshot holds them, without the transaction's own writes (which the
  // rollback takes back), from right after the last entry it returned, so
  // that it never uses the transaction again; within the result buffer, as
  // drain(). Nothing for other scans: their cursor reads the snapshot on.
  Status drain_snapshot() {
    if (index_table_ == nullptr || drained_ || access_.empty) return Status::Ok();
    const Timestamp snapshot = c_.txn->snapshot();
    const std::uint64_t limit = std::max(c_.max_result_buffer, c_.max_value_size);
    std::uint64_t used = 0;
    std::vector<VersionedTable::Row> rest;
    const std::vector<KeyRange>& ranges = access_.index.ranges;
    for (std::size_t r = range_index_; r < ranges.size(); ++r) {
      KeyRange range = r == range_index_ && last_index_key_ ? range_.resume_after(*last_index_key_) : ranges[r];
      if (r == range_index_ && !last_index_key_) range = range_;
      for (;;) {
        VersionedTable::ScanBatch batch = index_table_->table->scan(range, snapshot, kBatch);
        if (!batch.error.ok()) return batch.error;
        for (VersionedTable::Row& entry : batch.rows) {
          Result<std::optional<VersionedTable::Row>> row = row_of(entry, snapshot);
          if (!row.ok()) return row.status();
          if (!row.value()) continue;
          used += 16 + row.value()->key.size() + row.value()->value.size();
          if (used > limit) return kResultBufferFull;
          rest.push_back(std::move(*row.value()));
        }
        if (!batch.more) break;
        range = range.resume_after(batch.resume_key);
      }
    }
    finish_drain(std::move(rest));
    return Status::Ok();
  }

 private:
  // The rows a drain read become the rest of the scan.
  void finish_drain(std::vector<VersionedTable::Row> rest) noexcept {
    rows_ = std::move(rest);
    row_index_keys_.clear();
    index_ = 0;
    drained_ = true;
    done_ = true;
    cursor_.reset();  // its transaction is ending: it would only restart from the snapshot
  }

  // The row an index entry leads to, at `snapshot` (no own writes, nothing
  // recorded): the entry itself when the index covers the statement.
  Result<std::optional<VersionedTable::Row>> row_of(VersionedTable::Row& entry, Timestamp snapshot) {
    if (covering_) return std::optional<VersionedTable::Row>(std::move(entry));
    Result<std::int64_t> rowid = rowid_of_entry(entry.key);
    if (!rowid.ok()) return rowid.status();
    std::string key = encode_rowid(rowid.value());
    Lookup found = t_.rows->get(key, snapshot);
    if (!found.error.ok()) return found.error;
    if (!found.found) return std::optional<VersionedTable::Row>();
    return std::optional<VersionedTable::Row>(VersionedTable::Row{std::move(key), std::move(found.value), 0});
  }

  // The rowid an index entry's key ends with.
  Result<std::int64_t> rowid_of_entry(std::string_view key) const {
    const Result<std::vector<Value>> values = sqlite_format::decode_index_key(key, index_table_->definition.key);
    if (!values.ok()) return values.status();
    if (values.value().empty() || values.value().back().type != Value::Type::kInteger) return kCorruptIndexEntry;
    return values.value().back().integer;
  }

  // A covering index's entry as the row (M6-5c-1): its record holds the
  // index's columns as written (the key folds NOCASE and RTRIM text), then
  // the rowid; the statement reads no other column. A REAL column's
  // integral value, stored as an integer there too, reads as REAL, as
  // decode_row reads it (OP_RealAffinity after a covering index's column).
  Result<bool> entry_row(const VersionedTable::Row& entry, Row* row) const {
    Result<std::vector<Value>> values =
        sqlite_format::decode_record(reinterpret_cast<const std::uint8_t*>(entry.value.data()), entry.value.size());
    if (!values.ok()) return values.status();
    const IndexDefinition& index = index_table_->definition;
    if (values.value().size() != index.columns.size() + 1 || values.value().back().type != Value::Type::kInteger) {
      return kCorruptIndexEntry;
    }
    row->rowid = values.value().back().integer;
    row->columns.assign(t_.table->columns.size(), Value::null());
    for (std::size_t i = 0; i < index.columns.size(); ++i) {
      const int c = index.columns[i];
      if (c < 0) continue;
      Value& v = row->columns[static_cast<std::size_t>(c)];
      v = std::move(values.value()[i]);
      if (t_.table->columns[static_cast<std::size_t>(c)].affinity == sql::Affinity::kReal &&
          v.type == Value::Type::kInteger) {
        v = Value::of_real(static_cast<double>(v.integer));
      }
    }
    if (t_.table->rowid_alias >= 0) {
      row->columns[static_cast<std::size_t>(t_.table->rowid_alias)] = Value::of_integer(row->rowid);
    }
    return true;
  }

 public:

 private:

  // A batch through a cursor (ADR-0001 "Statements and cursors"): each
  // batch is validated like a scan, and a SELECT still reading when its
  // transaction commits goes on with the state at the commit point.
  Status scan_batch(VersionedTable& table) {
    if (!cursor_) {
      Result<std::unique_ptr<Cursor>> opened = c_.txn->open_cursor(table, range_);
      if (!opened.ok()) return opened.status();
      cursor_ = std::move(opened).value();
    }
    Result<VersionedTable::ScanBatch> batch = cursor_->next(batch_size_);
    if (!batch.ok()) return batch.status();
    rows_ = std::move(batch.value().rows);
    if (!batch.value().more) done_ = true;
    return Status::Ok();
  }

  // Through an index: the next batch of its entries and the rows they lead
  // to. A range is left only when a load finds it ended, so the rows
  // buffered always come from the current range (a rollback restarts it).
  Status load_index() {
    row_index_keys_.clear();
    const std::vector<KeyRange>& ranges = access_.index.ranges;
    while (rows_.empty()) {
      if (range_done_) {
        if (++range_index_ >= ranges.size()) {
          done_ = true;
          return Status::Ok();
        }
        range_ = ranges[range_index_];
        cursor_.reset();
        last_index_key_.reset();
        range_done_ = false;
      }
      if (!cursor_) {
        Result<std::unique_ptr<Cursor>> opened = c_.txn->open_cursor(*index_table_->table, range_);
        if (!opened.ok()) return opened.status();
        cursor_ = std::move(opened).value();
        rollbacks_seen_ = cursor_->rollbacks();
      }
      Result<VersionedTable::ScanBatch> batch = cursor_->next(batch_size_);
      if (!batch.ok()) return batch.status();
      for (VersionedTable::Row& entry : batch.value().rows) {
        if (covering_) {  // the entry holds every column read: no read of the table
          std::string index_key = entry.key;
          rows_.push_back(std::move(entry));
          row_index_keys_.push_back(std::move(index_key));
          continue;
        }
        const Result<std::int64_t> rowid = rowid_of_entry(entry.key);
        if (!rowid.ok()) return rowid.status();
        std::string key = encode_rowid(rowid.value());
        Result<Lookup> found = c_.txn->get(*t_.rows, key);
        if (!found.ok()) return found.status();
        if (!found.value().found) continue;  // not in this transaction's view
        rows_.push_back(VersionedTable::Row{std::move(key), std::move(found.value().value), 0});
        row_index_keys_.push_back(std::move(entry.key));
      }
      if (!batch.value().more) range_done_ = true;
    }
    return Status::Ok();
  }

  void schema_row(const catalog::CatalogEntry& e, Row* row) const {
    std::int64_t root = e.root_page;
    if (root == 0) root = catalog_->created_root(e.object_id).value_or(0);
    row->rowid = 0;
    row->columns = {Value::of_text(e.type), Value::of_text(e.name), Value::of_text(e.table_name),
                    Value::of_integer(root), e.sql.empty() ? Value::null() : Value::of_text(e.sql)};
  }

  const Context& c_;
  const TableRows& t_;
  Access access_;
  const std::vector<bool>* wanted_;
  Evaluator* evaluator_;
  KeyRange range_;
  std::optional<std::string> last_key_;  // the key of the last row returned
  std::uint64_t rollbacks_seen_ = 0;     // cursor_->rollbacks() when the batch came
  std::size_t batch_size_ = kBatch;
  catalog::Catalog* catalog_ = nullptr;
  std::unique_ptr<Cursor> cursor_;
  std::vector<VersionedTable::Row> rows_;
  // Through an index (M6-5c-1): the index, the current range's position,
  // each buffered row's index key, the last one returned.
  const ResolvedIndex* index_table_ = nullptr;
  bool covering_ = false;  // its entries hold every column read (M6-5c-1)
  std::size_t range_index_ = 0;
  bool range_done_ = false;
  bool drained_ = false;
  std::vector<std::string> row_index_keys_;
  std::optional<std::string> last_index_key_;
  std::size_t index_ = 0;
  bool done_ = false;
};

// What a statement buffers, against Context::max_result_buffer.
class Buffered {
 public:
  explicit Buffered(const Context& c) : limit_(std::max(c.max_result_buffer, c.max_value_size)) {}
  // Counts `bytes` more; kResultBufferFull past the limit.
  Status add(std::uint64_t bytes) {
    used_ += bytes;
    return used_ > limit_ ? kResultBufferFull : Status::Ok();
  }
  void remove(std::uint64_t bytes) { used_ -= std::min(bytes, used_); }

  static std::uint64_t of(const std::vector<Value>& values) {
    std::uint64_t n = 0;
    for (const Value& v : values) n += 16 + v.bytes.size();
    return n;
  }

 private:
  std::uint64_t limit_;
  std::uint64_t used_ = 0;
};

const std::vector<Value>& no_parameters() {
  static const std::vector<Value> none;
  return none;
}

// --- SELECT -----------------------------------------------------------------------------------

class SelectQuery final : public Query {
 public:
  // `defer`: with a LIMIT, a sorted row's result columns wait until its
  // keys show it is kept (pDeferredRowLoad). Not for the rows of an INSERT
  // whose columns are in the table's order (dest.iSdst preset): SQLite
  // computes their results first.
  SelectQuery(const Context& c, const sql::BoundSelect& select, bool defer = true)
      : c_(c),
        select_(select),
        defer_(defer),
        evaluator_(*c.statement, *c.bound, c.parameters != nullptr ? *c.parameters : no_parameters(), &select.results),
        buffered_(c) {
    evaluator_.set_max_value_size(c.max_value_size);
    evaluator_.set_nondeterministic_flag(c.nondeterministic);
  }

  // The clock shared with the statement's other evaluators (an INSERT's).
  void set_clock(StatementClock* clock) { evaluator_.set_clock(clock); }

  Status start() {
    // computeLimitRegisters: LIMIT then OFFSET, before any row.
    if (select_.limit != sql::kNoExpr) {
      Result<Value> v = evaluator_.evaluate(select_.limit, nullptr);
      if (!v.ok()) return v.status();
      const std::optional<std::int64_t> n = must_be_int(std::move(v).value());
      if (!n) return kMismatch;
      limit_ = *n;  // negative: none
      if (limit_ == 0) return Status::Ok();  // LIMIT 0 ends there: no OFFSET, no reading
    }
    if (select_.offset != sql::kNoExpr) {
      Result<Value> v = evaluator_.evaluate(select_.offset, nullptr);
      if (!v.ok()) return v.status();
      const std::optional<std::int64_t> n = must_be_int(std::move(v).value());
      if (!n) return kMismatch;
      offset_ = *n;  // negative: as 0
    }
    std::size_t satisfied = 0;  // the ORDER BY terms the reading order gives
    if (select_.table) {
      for (const sql::BoundExpr& b : c_.bound->exprs) {
        if (select_.table->schema_table && b.ref == sql::Ref::kRowid) return kSchemaRowid;
      }
      Result<TableRows> t = open_rows(c_, *select_.table);
      if (!t.ok()) return t.status();
      table_ = t.value();
      const PlanTable plan = plan_table(c_, table_, select_.not_indexed, false);
      // The ORDER BY weighs the loop (M6-5c-2); sqlite_schema's entries are
      // not read in rowid order: always sorted.
      OrderRequest request;
      const bool ordered = !select_.order_by.empty() && !select_.table->schema_table;
      if (ordered) {
        request.items = &select_.order_by;
        request.result_columns = select_.results.size();
        if (select_.limit != sql::kNoExpr) {  // SF_FixedLimit
          const std::optional<std::int64_t> n =
              sqlite_small_integer(*c_.statement, select_.limit, &evaluator_);
          if (n && *n > 0) request.limit = sql::log_estimate(static_cast<std::uint64_t>(*n));
        }
      }
      const Result<Access> access = plan_access(*c_.statement, *c_.bound, &select_.results, select_.where,
                                                evaluator_, &plan, ordered ? &request : nullptr);
      if (!access.ok()) return access.status();
      wanted_ = used_columns(*c_.bound, select_.table->columns.size());
      satisfied = access.value().order_satisfied;
      // A filter or OFFSET may need many visits even for LIMIT 1. Keep
      // normal batches then, so skipped rows do not each cause a re-seek.
      const auto take = select_.where == sql::kNoExpr && offset_ <= 0 ? limit_ : -1;
      scanner_ = std::make_unique<Scanner>(c_, table_, access.value(), &wanted_, &evaluator_, take);
    } else {
      satisfied = select_.order_by.size();  // no FROM: one row, its ORDER BY never evaluated (nOBSat)
    }
    if (satisfied >= select_.order_by.size()) return Status::Ok();
    return sort(satisfied);
  }

  // Nothing to read when no row is left to return (a LIMIT used up).
  Status before_commit() override { return scanner_ && limit_ != 0 ? scanner_->drain() : Status::Ok(); }
  Status before_rollback() override { return scanner_ && limit_ != 0 ? scanner_->drain_snapshot() : Status::Ok(); }

  Result<bool> next(std::vector<Value>* out) override {
    if (sorted_) {
      for (;;) {
        if (limit_ == 0) return false;
        if (index_ >= rows_.size()) {  // a partial sort's next block (M6-5c-2)
          if (!sorter_.pending) return false;
          const Status filled = fill();
          if (!filled.ok()) return filled;
          continue;
        }
        Sorted& s = rows_[index_++];
        if (offset_ > 0) {
          --offset_;
          continue;
        }
        if (limit_ > 0) --limit_;
        *out = std::move(s.values);
        return true;
      }
    }
    for (;;) {
      if (limit_ == 0) return false;
      Row& row = row_;  // its memory reused from row to row
      Result<bool> found = next_row(&row);
      if (!found.ok()) return found.status();
      if (!found.value()) return false;
      if (offset_ > 0) {  // codeOffset: before the result is computed
        --offset_;
        continue;
      }
      const Status computed = results(row, out);
      if (!computed.ok()) return computed;
      // A COMMIT before the next step must not extend the cursor over
      // rows this statement can no longer return.
      if (limit_ > 0 && --limit_ == 0) scanner_.reset();
      return true;
    }
  }

 private:
  struct Sorted {
    std::vector<Value> keys;
    std::vector<Value> values;
    std::uint64_t sequence = 0;  // the order it was read in (OP_Sequence)
  };

  // The next row that passes WHERE.
  Result<bool> next_row(Row* row) {
    for (;;) {
      const Status interrupted = check_interrupt(c_);
      if (!interrupted.ok()) return interrupted;
      if (!scanner_) {  // no FROM: one row, if WHERE lets it
        if (single_done_) return false;
        single_done_ = true;
      } else {
        Result<bool> found = scanner_->next(row);
        if (!found.ok() || !found.value()) return found;
      }
      if (select_.where == sql::kNoExpr) return true;
      Result<bool> keep = evaluator_.test(select_.where, scanner_ ? row : nullptr);
      if (!keep.ok()) return keep.status();
      if (keep.value()) return true;
    }
  }

  Status results(const Row& row, std::vector<Value>* out) {
    out->clear();
    for (const sql::ResultItem& item : select_.results) {
      Result<Value> v = evaluator_.result(item, scanner_ ? &row : nullptr);
      if (!v.ok()) return v.status();
      out->push_back(std::move(v).value());
    }
    return Status::Ok();
  }

  // pushOntoSorter: each row's ORDER BY keys first (a term naming a result
  // column computes that column), then, with a LIMIT, a row whose keys do
  // not come before the last of the LIMIT+OFFSET rows kept so far is passed
  // over before its other result columns are computed (OP_IdxLE: a tie is
  // passed over too); otherwise the result is computed and the row kept,
  // the last one dropped if there are too many. Then sorted; ties keep the
  // order rows were read in.
  //
  // When the reading order gives the first `presorted` terms (M6-5c-2: a
  // partial sort), the rows come in blocks of equal such keys, each sorted
  // on its own when the next begins; SQLite's LIMIT+OFFSET counter counts
  // the rows kept while it is positive, and once it is down to nothing at
  // a block's end the reading stops: the next block's first row, read, is
  // not kept. Within a block, the rows kept past that count are as above.
  Status sort(std::size_t presorted) {
    // OP_OffsetLimit: LIMIT plus a positive OFFSET; none for a negative
    // LIMIT or an overflowing sum.
    std::int64_t keep = -1;
    if (limit_ > 0) {
      keep = limit_;
      if (offset_ > 0 && keep > std::numeric_limits<std::int64_t>::max() - offset_) {
        keep = -1;
      } else if (offset_ > 0) {
        keep += offset_;
      }
    }
    sorter_.counter = keep;
    sorter_.presorted = presorted;
    sorter_.deferred = defer_ && select_.limit != sql::kNoExpr;  // p->iLimit, nPrefixReg > 0
    sorted_ = true;
    return fill();
  }

  // A row read, its keys computed, not kept yet: the first of the next
  // block (with its result columns computed so far and the row itself).
  struct Pending {
    Sorted sorted;
    std::vector<std::optional<Value>> computed;
    Row row;
  };

  // The sorter's state (pushOntoSorter): the LIMIT+OFFSET counter
  // (OP_IfNotZero), the rows the block keeps once it is down, the terms the
  // reading order gives, whether result columns wait for the keys.
  struct SorterState {
    std::int64_t counter = -1;
    std::int64_t cap = -1;
    std::uint64_t sequence = 0;
    std::size_t presorted = 0;
    bool deferred = false;
    std::optional<Pending> pending;
  };

  // a after b in the sorter's order; ties in the order rows were read in.
  bool later(const Sorted& a, const Sorted& b) const {
    const int c = compare_keys(a.keys, b.keys);
    return c != 0 ? c > 0 : a.sequence > b.sequence;
  }

  // The next block into rows_, sorted: every row without a partial order;
  // else the rows up to the next block's first row, which is kept for the
  // block after, unless the counter is down (the reading stops there).
  Status fill() {
    for (const Sorted& done : rows_) buffered_.remove(Buffered::of(done.keys) + Buffered::of(done.values));
    rows_.clear();
    index_ = 0;
    sorter_.cap = -1;
    if (sorter_.pending) {
      Pending p = std::move(*sorter_.pending);
      sorter_.pending.reset();
      const Status kept = keep_row(std::move(p.sorted), std::move(p.computed), p.row);
      if (!kept.ok()) return kept;
    }
    Row row;  // its memory reused from row to row
    for (;;) {
      Result<bool> found = next_row(&row);
      if (!found.ok()) return found.status();
      if (!found.value()) break;
      Sorted s;
      s.sequence = sorter_.sequence++;
      std::vector<std::optional<Value>> computed(select_.results.size());
      if (!sorter_.deferred) {  // the result first (innerLoopLoadRow), then the keys
        for (std::size_t r = 0; r < select_.results.size(); ++r) {
          Result<Value> v = evaluator_.result(select_.results[r], scanner_ ? &row : nullptr);
          if (!v.ok()) return v.status();
          computed[r] = std::move(v).value();
        }
      }
      for (const sql::OrderItem& item : select_.order_by) {
        if (item.result >= 0) {
          const auto r = static_cast<std::size_t>(item.result);
          if (!computed[r]) {
            Result<Value> v = evaluator_.result(select_.results[r], scanner_ ? &row : nullptr);
            if (!v.ok()) return v.status();
            computed[r] = std::move(v).value();
          }
          s.keys.push_back(*computed[r]);
          continue;
        }
        Result<Value> v = evaluator_.evaluate(item.expr, scanner_ ? &row : nullptr);
        if (!v.ok()) return v.status();
        s.keys.push_back(std::move(v).value());
      }
      // With a partial order SQLite makes the row's record right after its
      // keys (makeSorterRecord, the deferred result columns loaded), before
      // the block test and the LIMIT test: for every row read.
      if (sorter_.presorted > 0) {
        const Status made = make_record(&s, &computed, row);
        if (!made.ok()) return made;
      }
      if (sorter_.presorted > 0 && !rows_.empty() && compare_keys(s.keys, rows_.front().keys, sorter_.presorted) != 0) {
        // A new block: the one before is output (OP_Compare, OP_Gosub),
        // then the reading stops if the counter is down (OP_IfNot): the
        // scanner goes, so nothing is read on at a COMMIT or ROLLBACK.
        if (sorter_.counter != 0) {
          sorter_.pending = Pending{std::move(s), std::move(computed), row};
        } else {
          scanner_.reset();
        }
        break;
      }
      const Status kept = keep_row(std::move(s), std::move(computed), row);
      if (!kept.ok()) return kept;
    }
    std::sort(rows_.begin(), rows_.end(), [this](const Sorted& a, const Sorted& b) { return later(b, a); });
    return Status::Ok();
  }

  // A row into the block: passed over when the counter is down and it
  // would not be kept (no result computed, unless a partial order made its
  // record already, in fill), else its result columns computed and the row
  // kept, the block's last dropped past its share.
  Status keep_row(Sorted s, std::vector<std::optional<Value>> computed, const Row& row) {
    // A max-heap of the block's rows once the counter is down: the last on top.
    const auto heap_order = [this](const Sorted& a, const Sorted& b) { return later(b, a); };
    // With a partial order the record is made already (fill); otherwise
    // after the LIMIT test.
    const bool partial = sorter_.presorted > 0;
    if (sorter_.cap >= 0 && rows_.size() == static_cast<std::size_t>(sorter_.cap) &&
        compare_keys(s.keys, rows_.front().keys) >= 0) {
      return Status::Ok();
    }
    if (!partial) {
      const Status made = make_record(&s, &computed, row);
      if (!made.ok()) return made;
    }
    const Status room = buffered_.add(Buffered::of(s.keys) + Buffered::of(s.values));
    if (!room.ok()) return room;
    rows_.push_back(std::move(s));
    if (sorter_.cap >= 0) {  // the counter down: the block's last dropped
      std::push_heap(rows_.begin(), rows_.end(), heap_order);
      std::pop_heap(rows_.begin(), rows_.end(), heap_order);
      buffered_.remove(Buffered::of(rows_.back().keys) + Buffered::of(rows_.back().values));
      rows_.pop_back();
    } else if (sorter_.counter > 0 && --sorter_.counter == 0) {
      sorter_.cap = static_cast<std::int64_t>(rows_.size());  // from now on the block keeps this many
      std::make_heap(rows_.begin(), rows_.end(), heap_order);
    }
    return Status::Ok();
  }

  // The row's result columns still to compute, then the sorter's record
  // (pushOntoSorter, OP_MakeRecord) within SQLITE_LIMIT_LENGTH: the keys
  // after those the reading order gives, a sequence number when there is a
  // LIMIT (no SORTFLAG_UseSorter), and the result columns no such key
  // stands for.
  Status make_record(Sorted* s, std::vector<std::optional<Value>>* computed, const Row& row) {
    for (std::size_t r = 0; r < select_.results.size(); ++r) {
      if ((*computed)[r]) {
        s->values.push_back(std::move(*(*computed)[r]));
        continue;
      }
      Result<Value> v = evaluator_.result(select_.results[r], scanner_ ? &row : nullptr);
      if (!v.ok()) return v.status();
      s->values.push_back(std::move(v).value());
    }
    if (c_.max_value_size < Buffered::of(s->keys) + Buffered::of(s->values) + 32) {
      const std::size_t from = sorter_.presorted;
      std::vector<Value> record(s->keys.begin() + static_cast<std::ptrdiff_t>(from), s->keys.end());
      if (select_.limit != sql::kNoExpr) record.push_back(Value::of_integer(static_cast<std::int64_t>(s->sequence)));
      for (std::size_t r = 0; r < s->values.size(); ++r) {
        if (!keyed(r, from)) record.push_back(s->values[r]);
      }
      if (record_size(record) > c_.max_value_size) return kValueTooBig;
    }
    return Status::Ok();
  }

  // Whether a key stands for result column `r`, so the sorter's record
  // leaves it out (iOrderByCol): the term names it, or both are the same
  // column of the table (sqlite3ExprCompare; a COLLATE on the term makes
  // them differ). Not WhereTerms::column_node, which looks through COLLATE:
  // this asks whether two expressions are the same, not which column one
  // names.
  bool keyed(std::size_t r, std::size_t from_term = 0) const {
    const sql::ResultItem& result = select_.results[r];
    const auto column_of = [this](ExprId id) -> std::int32_t {
      if (id == sql::kNoExpr) return -2;
      const sql::Expr& e = c_.statement->exprs[static_cast<std::size_t>(id)];
      const sql::BoundExpr& b = c_.bound->exprs[static_cast<std::size_t>(id)];
      if ((e.kind != sql::ExprKind::kId && e.kind != sql::ExprKind::kDot) || b.ref != sql::Ref::kColumn) return -2;
      return b.column;
    };
    const std::int32_t column = result.expr != sql::kNoExpr ? column_of(result.expr) : result.column;
    for (std::size_t i = from_term; i < select_.order_by.size(); ++i) {
      const sql::OrderItem& item = select_.order_by[i];
      if (item.result == static_cast<std::int32_t>(r)) return true;
      if (column >= 0 && item.result < 0 && column_of(item.expr) == column) return true;
    }
    return false;
  }

  // The ORDER BY comparison of two rows' keys (the first `terms` of them):
  // <0, 0 or >0.
  int compare_keys(const std::vector<Value>& a, const std::vector<Value>& b,
                   std::size_t terms = static_cast<std::size_t>(-1)) const {
    const std::vector<sql::OrderItem>& order = select_.order_by;
    for (std::size_t i = 0; i < order.size() && i < terms; ++i) {
      const Value& x = a[i];
      const Value& y = b[i];
      const bool desc = order[i].order == sql::SortOrder::kDesc;
      const bool nulls_first = order[i].nulls == sql::NullsOrder::kFirst ||
                               (order[i].nulls == sql::NullsOrder::kUndefined && !desc);
      const bool xn = x.type == Value::Type::kNull;
      const bool yn = y.type == Value::Type::kNull;
      if (xn || yn) {
        if (xn && yn) continue;
        return xn == nulls_first ? -1 : 1;
      }
      int c = sqlite_format::compare_values(x, y, order[i].collation);
      if (desc) c = -c;
      if (c != 0) return c < 0 ? -1 : 1;
    }
    return 0;
  }

  Context c_;
  const sql::BoundSelect& select_;
  const bool defer_;
  Evaluator evaluator_;
  TableRows table_;
  std::vector<bool> wanted_;  // the columns the scanner decodes
  std::unique_ptr<Scanner> scanner_;
  Row row_;  // the row being read (next)
  std::int64_t limit_ = -1;  // negative: none
  std::int64_t offset_ = 0;
  bool single_done_ = false;
  bool sorted_ = false;
  SorterState sorter_;
  std::vector<Sorted> rows_;
  Buffered buffered_;
  std::size_t index_ = 0;
};

// --- INSERT, UPDATE, DELETE ---------------------------------------------------------------------

Status rowid_conflict(const sql::BindTable& t) { return t.rowid_alias >= 0 ? kPrimaryKeyConflict : kRowidConflict; }

// The constraints of the statement's table (M6-4), as
// sqlite3GenerateConstraintChecks tests them on a row about to be written.
class RowConstraints {
 public:
  RowConstraints(const Context& c, const sql::BindTable& table, StatementClock* clock) : table_(table) {
    if (table.constraints == nullptr) return;
    for (const sql::TableConstraints::Program& p : table.constraints->programs) {
      evaluators_.push_back(std::make_unique<Evaluator>(p.statement, p.bound, no_parameters()));
      evaluators_.back()->set_max_value_size(c.max_value_size);
      evaluators_.back()->set_clock(clock);
    }
    for (const sql::TableConstraints::Check& check : table.constraints->checks) reads_rowid_ |= check.rowid;
  }

  // Whether a CHECK reads the rowid: a new one is then taken first.
  bool reads_rowid() const { return reads_rowid_; }

  // The DEFAULT of column `j`, if it has one.
  Result<std::optional<Value>> default_value(std::size_t j) {
    if (table_.constraints == nullptr || table_.constraints->defaults[j] < 0) return std::optional<Value>();
    const std::size_t program = static_cast<std::size_t>(table_.constraints->defaults[j]);
    Result<Value> v = evaluators_[program]->evaluate(table_.constraints->programs[program].root, nullptr);
    if (!v.ok()) return v.status();
    return std::optional<Value>(std::move(v).value());
  }

  // NOT NULL column by column (not the INTEGER PRIMARY KEY, whose NULL is a
  // new rowid), then each CHECK, on `row` after its affinities. For an
  // UPDATE (`update`), only the columns its SET changes, and the CHECKs
  // that read one of them or the rowid it changes
  // (sqlite3ExprReferencesUpdatedColumn).
  Status check(const Row& row, const sql::BoundUpdate* update) {
    const auto changed = [update](std::size_t j) {
      return update == nullptr || update->column_values[j] != sql::kNoExpr;
    };
    for (std::size_t j = 0; j < row.columns.size(); ++j) {
      if (static_cast<std::int32_t>(j) == table_.rowid_alias || !table_.columns[j].not_null || !changed(j)) continue;
      if (row.columns[j].type == Value::Type::kNull) return kNotNullFailed;
    }
    if (table_.constraints == nullptr) return Status::Ok();
    for (const sql::TableConstraints::Check& check : table_.constraints->checks) {
      if (update != nullptr) {
        bool reads = check.rowid && update->rowid_value != sql::kNoExpr;
        for (std::size_t j = 0; j < check.columns.size() && !reads; ++j) reads = check.columns[j] && changed(j);
        if (!reads) continue;
      }
      Result<bool> holds = evaluators_[check.program]->holds(table_.constraints->programs[check.program].root, &row);
      if (!holds.ok()) return holds.status();
      if (!holds.value()) return kCheckFailed;
    }
    return Status::Ok();
  }

 private:
  const sql::BindTable& table_;
  std::vector<std::unique_ptr<Evaluator>> evaluators_;  // one for each program
  bool reads_rowid_ = false;
};

// The entry of `index` for a row (its columns with their affinities, the
// INTEGER PRIMARY KEY's being the rowid): the indexed values, then the rowid.
std::vector<Value> index_entry(const sql::BindTable& table, const IndexDefinition& index, const Row& row) {
  std::vector<Value> entry;
  entry.reserve(index.columns.size() + 1);
  for (const int column : index.columns) {
    if (column < 0 || column == table.rowid_alias) {
      entry.push_back(Value::of_integer(row.rowid));
    } else {
      entry.push_back(row.columns[static_cast<std::size_t>(column)]);
    }
  }
  entry.push_back(Value::of_integer(row.rowid));
  return entry;
}

bool has_unique_index(const TableRows& t) {
  for (const ResolvedIndex& index : t.indexes) {
    if (index.definition.unique) return true;
  }
  return false;
}

// The index entries of a row written (M6-5a; ADR-0011 "Index entries"):
// `old` the row as it was (nullptr for an INSERT), `row` as it is now
// (nullptr for a DELETE). An entry whose key does not change is rewritten
// only if its record does (a NOCASE value changing case); otherwise the old
// entry goes and the new one comes. A unique index's new entry is checked
// unless a key column is NULL, which never conflicts, in SQLite's order
// (sqlite3GenerateConstraintChecks, after the rowid): the table's index
// list, where each index SQLite creates goes first (sqlite3CreateIndex), so
// the file's order reversed (explicit indexes, the newest first, then the
// automatic ones from the last).
Status write_index_entries(const Context& c, const TableRows& t, const Row* old, const Row* row) {
  SQLIO_TEST_POINT("exec.executor.write_index_entries");
  for (auto it = t.indexes.rbegin(); it != t.indexes.rend(); ++it) {
    const ResolvedIndex& index = *it;
    const IndexDefinition& def = index.definition;
    std::string old_key;
    if (old != nullptr) old_key = index_key_of(def, index_entry(*t.table, def, *old));
    if (row == nullptr) {
      c.txn->erase(*index.table, std::move(old_key));
      continue;
    }
    std::vector<Value> entry = index_entry(*t.table, def, *row);
    std::string key = index_key_of(def, entry);
    std::string record = sqlite_format::encode_record(entry, t.schema_format);
    // Each index's entry is made (OP_MakeRecord, SQLITE_LIMIT_LENGTH) before
    // its check, index by index.
    if (record.size() > c.max_value_size) return kValueTooBig;
    if (old != nullptr && key == old_key) {
      const Result<Lookup> current = c.txn->get(*index.table, key);
      if (!current.ok()) return current.status();
      if (!current.value().found || current.value().value != record) c.txn->put(*index.table, std::move(key), std::move(record));
      continue;
    }
    if (old != nullptr) c.txn->erase(*index.table, std::move(old_key));
    bool null_in_key = false;
    for (std::size_t i = 0; i < def.columns.size(); ++i) null_in_key = null_in_key || entry[i].type == Value::Type::kNull;
    if (!def.unique || null_in_key) {
      c.txn->put(*index.table, std::move(key), std::move(record));
      continue;
    }
    const std::vector<Value> unique_key(entry.begin(), entry.begin() + static_cast<std::ptrdiff_t>(def.columns.size()));
    std::string prefix = sqlite_format::encode_index_key(unique_key, def.key);
    std::optional<std::string> end = sqlite_format::prefix_end(prefix);
    const KeyRange range{std::move(prefix), true, std::move(end)};
    const Status inserted = c.txn->insert_unique(*index.table, range, std::move(key), std::move(record));
    if (inserted.code() == StatusCode::kConstraint) return def.primary ? kPrimaryKeyIndexConflict : kUniqueConflict;
    if (!inserted.ok()) return inserted;
  }
  return Status::Ok();
}

// One row of values into the table; `defaults`: for each column left out,
// its DEFAULT's value, if it has one.
Status insert_row(const Context& c, const TableRows& t, RowConstraints& constraints, const std::vector<Value>& values,
                  const std::vector<std::optional<Value>>& defaults, WriteResult* out) {
  const sql::BoundInsert& ins = c.bound->insert;
  const Status interrupted = check_interrupt(c);
  if (!interrupted.ok()) return interrupted;
  Row row;
  row.columns.assign(t.table->columns.size(), Value::null());
  for (std::size_t j = 0; j < row.columns.size(); ++j) {
    const std::int32_t place = ins.column_values[j];
    if (place >= 0) {
      row.columns[j] = values[static_cast<std::size_t>(place)];
    } else if (defaults[j]) {
      row.columns[j] = *defaults[j];
    }
  }
  std::optional<std::int64_t> rowid;
  if (ins.rowid_value >= 0) {
    const Value& v = values[static_cast<std::size_t>(ins.rowid_value)];
    if (v.type != Value::Type::kNull) {
      rowid = must_be_int(v);
      if (!rowid) return kMismatch;
    }
  }
  apply_affinities(*t.table, &row.columns);
  std::string record = encode_row(t, row.columns);
  // OP_MakeRecord comes after the constraints and the rowid's OP_NotExists:
  // a constraint fails even a record over the limit (a row staged here is
  // taken back with the statement).
  const bool too_long = record.size() > c.max_value_size;
  if (!rowid && (constraints.reads_rowid() || has_unique_index(t))) {
    // OP_NewRowid comes before the constraints: a CHECK reads the new rowid,
    // and a unique index's check comes before the record's size.
    Result<std::int64_t> id = c.txn->insert_with_new_rowid(*t.rows, std::move(record),
                                                           /*random_when_full=*/!t.table->autoincrement);
    if (!id.ok()) return id.status();
    row.rowid = id.value();
    const Status checked = constraints.check(row, nullptr);
    if (!checked.ok()) return checked;
    const Status indexed = write_index_entries(c, t, nullptr, &row);
    if (!indexed.ok()) return indexed;
    if (too_long) return kValueTooBig;
    out->last_rowid = id.value();
  } else {
    row.rowid = rowid.value_or(0);  // no CHECK reads it when it is new
    const Status checked = constraints.check(row, nullptr);
    if (!checked.ok()) return checked;
    if (rowid) {
      const Status inserted = c.txn->insert_with_rowid(*t.rows, *rowid, std::move(record));
      if (inserted.code() == StatusCode::kConstraint) return rowid_conflict(*t.table);
      if (!inserted.ok()) return inserted;
      const Status indexed = write_index_entries(c, t, nullptr, &row);
      if (!indexed.ok()) return indexed;
      if (too_long) return kValueTooBig;
      out->last_rowid = *rowid;
    } else {
      if (too_long) return kValueTooBig;
      Result<std::int64_t> id = c.txn->insert_with_new_rowid(*t.rows, std::move(record),
                                                             /*random_when_full=*/!t.table->autoincrement);
      if (!id.ok()) return id.status();
      row.rowid = id.value();
      const Status indexed = write_index_entries(c, t, nullptr, &row);
      if (!indexed.ok()) return indexed;
      out->last_rowid = id.value();
    }
  }
  out->inserted = true;
  ++out->changes;
  return Status::Ok();
}

// Row by row, as SQLite inserts: each row of VALUES as it is computed, each
// row of a SELECT as it is read, except from the table written itself,
// whose rows are all read first (SQLite's temporary table).
Status insert_rows(const Context& c, WriteResult* out) {
  const sql::BoundInsert& ins = c.bound->insert;
  const sql::Insert& source = c.statement->insert;
  const std::vector<Value>& parameters = c.parameters != nullptr ? *c.parameters : no_parameters();
  Result<TableRows> opened = open_rows(c, ins.table);
  if (!opened.ok()) return opened.status();
  const TableRows t = opened.value();
  StatementClock clock;
  RowConstraints constraints(c, ins.table, &clock);
  // The DEFAULTs of the columns left out, computed once before any row
  // (sqlite3ExprCodeFactorable: constants run once, at the start).
  std::vector<std::optional<Value>> defaults(ins.table.columns.size());
  for (std::size_t j = 0; j < defaults.size(); ++j) {
    if (ins.column_values[j] >= 0 || static_cast<std::int32_t>(j) == ins.table.rowid_alias) continue;
    Result<std::optional<Value>> v = constraints.default_value(j);
    if (!v.ok()) return v.status();
    defaults[j] = std::move(v).value();
  }
  if (source.source == sql::Insert::Source::kDefaultValues) return insert_row(c, t, constraints, {}, defaults, out);
  if (source.source == sql::Insert::Source::kValues) {
    Evaluator evaluator(*c.statement, *c.bound, parameters);
    evaluator.set_max_value_size(c.max_value_size);
    evaluator.set_nondeterministic_flag(c.nondeterministic);
    evaluator.set_clock(&clock);
    for (const std::vector<ExprId>& exprs : source.rows) {
      std::vector<Value> values;
      for (const ExprId e : exprs) {
        Result<Value> v = evaluator.evaluate(e, nullptr);
        if (!v.ok()) return v.status();
        values.push_back(std::move(v).value());
      }
      const Status inserted = insert_row(c, t, constraints, values, defaults, out);
      if (!inserted.ok()) return inserted;
    }
    return Status::Ok();
  }
  // bIdListInOrder: no column list, or one naming the table's columns from
  // the first in order (no rowid name, no column twice).
  bool in_order = true;
  const std::size_t selected = ins.select.results.size();
  for (std::size_t i = 0; i < selected && in_order; ++i) {
    in_order = i < ins.column_values.size() && ins.column_values[i] == static_cast<std::int32_t>(i);
  }
  SelectQuery query(c, ins.select, !in_order);
  query.set_clock(&clock);
  Status status = query.start();
  if (!status.ok()) return status;
  const bool same_table = ins.select.table && !ins.select.table->schema_table &&
                          schemadef::same_name(ins.select.table->name, ins.table.name);
  std::vector<std::vector<Value>> buffered;
  Buffered room(c);
  for (;;) {
    std::vector<Value> values;
    Result<bool> found = query.next(&values);
    if (!found.ok()) return found.status();
    if (!found.value()) break;
    if (same_table) {
      // Into SQLite's temporary table: a record each (OP_MakeRecord).
      if (record_size(values) > c.max_value_size) return kValueTooBig;
      status = room.add(Buffered::of(values));
      if (!status.ok()) return status;
      buffered.push_back(std::move(values));
      continue;
    }
    status = insert_row(c, t, constraints, values, defaults, out);
    if (!status.ok()) return status;
  }
  for (const std::vector<Value>& values : buffered) {
    status = insert_row(c, t, constraints, values, defaults, out);
    if (!status.ok()) return status;
  }
  return Status::Ok();
}

// The rowids of the rows WHERE matches, in the order the access path reads
// them (rowid order, or an index's through one, as SQLite visits them).
Status matching_rowids(const Context& c, const TableRows& t, ExprId where, bool not_indexed, Evaluator& evaluator,
                       std::vector<std::int64_t>* out, Access* used = nullptr) {
  const PlanTable plan = plan_table(c, t, not_indexed, true);
  const Result<Access> access = plan_access(*c.statement, *c.bound, nullptr, where, evaluator, &plan);
  if (!access.ok()) return access.status();
  if (used != nullptr) *used = access.value();
  const std::vector<bool> wanted = used_columns(*c.bound, t.table->columns.size());
  Scanner scanner(c, t, access.value(), &wanted, &evaluator);
  Buffered room(c);
  Row row;  // its memory reused from row to row
  for (;;) {
    const Status interrupted = check_interrupt(c);
    if (!interrupted.ok()) return interrupted;
    Result<bool> found = scanner.next(&row);
    if (!found.ok()) return found.status();
    if (!found.value()) return Status::Ok();
    if (where != sql::kNoExpr) {
      Result<bool> keep = evaluator.test(where, &row);
      if (!keep.ok()) return keep.status();
      if (!keep.value()) continue;
    }
    const Status more = room.add(8);
    if (!more.ok()) return more;
    out->push_back(row.rowid);
  }
}

Status update_rows(const Context& c, WriteResult* out) {
  const sql::BoundUpdate& up = c.bound->update;
  Result<TableRows> opened = open_rows(c, up.table);
  if (!opened.ok()) return opened.status();
  const TableRows t = opened.value();
  StatementClock clock;
  Evaluator evaluator(*c.statement, *c.bound, c.parameters != nullptr ? *c.parameters : no_parameters());
  evaluator.set_max_value_size(c.max_value_size);
  evaluator.set_nondeterministic_flag(c.nondeterministic);
  evaluator.set_clock(&clock);
  RowConstraints constraints(c, up.table, &clock);
  std::vector<std::int64_t> rowids;
  Access access;
  Status status = matching_rowids(c, t, up.where, up.not_indexed, evaluator, &rowids, &access);
  if (!status.ok()) return status;
  // The order SQLite updates in (update.c): the order read when it updates
  // in one pass (ONEPASS_MULTI), else ascending rowids (its RowSet). No
  // one pass when the rowid changes, or any column of the index the rows
  // were read through (its cursor would move under the loop).
  if (access.uses_index()) {
    bool one_pass = up.rowid_value == sql::kNoExpr;
    for (const int column : t.indexes[static_cast<std::size_t>(access.index.position)].definition.columns) {
      if (column >= 0 && up.column_values[static_cast<std::size_t>(column)] != sql::kNoExpr) one_pass = false;
      if (column < 0 && up.rowid_value != sql::kNoExpr) one_pass = false;
    }
    if (!one_pass) std::sort(rowids.begin(), rowids.end());
  }
  for (const std::int64_t rowid : rowids) {
    status = check_interrupt(c);
    if (!status.ok()) return status;
    const std::string key = encode_rowid(rowid);
    Result<Lookup> found = c.txn->get(*t.rows, key);
    if (!found.ok()) return found.status();
    if (!found.value().found) continue;
    Row row;
    status = decode_row(*t.table, rowid, found.value().value, &row);
    if (!status.ok()) return status;
    // The new rowid first (update.c: OP_MustBeInt before the columns), then
    // every SET value, all from the row as it was.
    std::int64_t new_rowid = rowid;
    if (up.rowid_value != sql::kNoExpr) {
      Result<Value> v = evaluator.evaluate(up.rowid_value, &row);
      if (!v.ok()) return v.status();
      const std::optional<std::int64_t> n =
          v.value().type == Value::Type::kNull ? std::nullopt : must_be_int(std::move(v).value());
      if (!n) return kMismatch;
      new_rowid = *n;
    }
    Row next;
    next.rowid = new_rowid;
    next.columns = row.columns;
    for (std::size_t j = 0; j < next.columns.size(); ++j) {
      if (up.column_values[j] == sql::kNoExpr) continue;
      Result<Value> v = evaluator.evaluate(up.column_values[j], &row);
      if (!v.ok()) return v.status();
      next.columns[j] = std::move(v).value();
    }
    apply_affinities(*t.table, &next.columns);
    status = constraints.check(next, &up);
    if (!status.ok()) return status;
    std::string record = encode_row(t, next.columns);
    // OP_MakeRecord comes after OP_NotExists and the unique indexes' checks.
    const bool too_long = record.size() > c.max_value_size;
    if (new_rowid != rowid) {
      c.txn->erase(*t.rows, key);
      const Status moved = c.txn->insert_with_rowid(*t.rows, new_rowid, std::move(record), /*counts_for_sequence=*/false);
      if (moved.code() == StatusCode::kConstraint) return rowid_conflict(*t.table);
      if (!moved.ok()) return moved;
    }
    status = write_index_entries(c, t, &row, &next);
    if (!status.ok()) return status;
    if (too_long) return kValueTooBig;
    if (new_rowid == rowid) c.txn->put(*t.rows, key, std::move(record));
    ++out->changes;
  }
  return Status::Ok();
}

Status delete_rows(const Context& c, WriteResult* out) {
  const sql::BoundDelete& del = c.bound->del;
  Result<TableRows> opened = open_rows(c, del.table);
  if (!opened.ok()) return opened.status();
  const TableRows t = opened.value();
  Evaluator evaluator(*c.statement, *c.bound, c.parameters != nullptr ? *c.parameters : no_parameters());
  evaluator.set_max_value_size(c.max_value_size);
  evaluator.set_nondeterministic_flag(c.nondeterministic);
  std::vector<std::int64_t> rowids;
  Status status = matching_rowids(c, t, del.where, del.not_indexed, evaluator, &rowids);
  if (!status.ok()) return status;
  Row row;  // a row with indexes is read again for its entries' keys
  for (const std::int64_t rowid : rowids) {
    status = check_interrupt(c);
    if (!status.ok()) return status;
    std::string key = encode_rowid(rowid);
    if (!t.indexes.empty()) {
      Result<Lookup> found = c.txn->get(*t.rows, key);
      if (!found.ok()) return found.status();
      if (!found.value().found) continue;
      status = decode_row(*t.table, rowid, found.value().value, &row);
      if (!status.ok()) return status;
      status = write_index_entries(c, t, &row, nullptr);
      if (!status.ok()) return status;
    }
    c.txn->erase(*t.rows, std::move(key));
    ++out->changes;
  }
  return Status::Ok();
}

}  // namespace

Status build_index(const Context& c, const std::string& table_name, const std::string& index_name) {
  if (c.db->text_encoding() != 1) return kUtf16;
  Result<std::optional<ResolvedTable>> resolved = c.db->resolve_table(*c.txn, table_name);
  if (!resolved.ok()) return resolved.status();
  if (!resolved.value()) return kNoRows;
  const ResolvedTable& r = *resolved.value();
  if (r.table == nullptr) return r.table_status;
  const sql::BindTable table = bind_table_of(r);
  TableRows t;
  t.table = &table;
  t.rows = r.table;
  t.schema_format = c.db->schema_format();
  for (const ResolvedIndex& index : r.indexes) {
    if (schemadef::same_name(index.definition.name, index_name)) t.indexes.push_back(index);
  }
  if (t.indexes.size() != 1) return Status(StatusCode::kMisuse, "the index to build is not the table's");
  KeyRange range = KeyRange::all();
  Row row;
  for (;;) {
    const Status interrupted = check_interrupt(c);
    if (!interrupted.ok()) return interrupted;
    const Result<VersionedTable::ScanBatch> batch = c.txn->scan(*t.rows, range, kBatch);
    if (!batch.ok()) return batch.status();
    for (const VersionedTable::Row& stored : batch.value().rows) {
      const Result<std::int64_t> rowid = decode_rowid(stored.key);
      if (!rowid.ok()) return rowid.status();
      Status status = decode_row(table, rowid.value(), stored.value, &row);
      if (!status.ok()) return status;
      status = write_index_entries(c, t, nullptr, &row);
      if (!status.ok()) return status;
    }
    if (!batch.value().more) return Status::Ok();
    range = range.resume_after(batch.value().resume_key);
  }
}

Result<std::unique_ptr<Query>> run_select(const Context& context) {
  auto query = std::make_unique<SelectQuery>(context, context.bound->select);
  const Status started = query->start();
  if (!started.ok()) return started;
  return std::unique_ptr<Query>(std::move(query));
}

Status run_write(const Context& context, WriteResult* result) {
  *result = WriteResult();
  Status writable = context.db->writable();
  if (!writable.ok()) return writable;
  context.txn->begin_statement();
  Status status = Status::Ok();
  try {
    switch (context.bound->kind) {
      case sql::StatementKind::kInsert: status = insert_rows(context, result); break;
      case sql::StatementKind::kUpdate: status = update_rows(context, result); break;
      case sql::StatementKind::kDelete: status = delete_rows(context, result); break;
      default: status = Status(StatusCode::kMisuse, "not a statement that writes"); break;
    }
  } catch (...) {  // std::bad_alloc: the statement's writes go, then it propagates
    context.txn->rollback_statement();
    throw;
  }
  if (!status.ok()) {
    context.txn->rollback_statement();
    result->changes = 0;  // taken back; last_rowid stays the last row it inserted
    return status;
  }
  context.txn->end_statement();
  return status;
}

}  // namespace exec
}  // namespace sqlio
