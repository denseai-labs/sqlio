#ifndef SQLIO_STORAGE_TABLE_BASE_H
#define SQLIO_STORAGE_TABLE_BASE_H

// The durable base of a VersionedTable (roadmap M3-12, ADR-0002 M3): the
// latest committed version of every key, on disk. Versions older than the
// newest, needed by open snapshots, stay in the table's in-memory chains.

#include "core/result.h"
#include "storage/key_range.h"
#include "storage/staged_writes.h"

#include <algorithm>
#include <cstdint>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sqlio {

// A base's keys of one range, in scan order, pulled one at a time
// (M6-5g): VersionedTable merges them with its chains and takes only what
// the batch it makes needs. Opened and destroyed within one VersionedTable
// call, under the latch that call holds (installs take it exclusively, so
// the base does not change meanwhile); never stored past it. It owns what
// it read of the base (copied keys and values, or pinned pages). Its
// invariant: after next() returned true it is on an entry, key() and
// value() being that entry's; after false or an error it is at the end and
// next() is not called again.
class BaseReader {
 public:
  virtual ~BaseReader() = default;
  // On to the next key: true, or false past the range's last.
  virtual Result<bool> next() = 0;
  virtual const std::string& key() const noexcept = 0;
  // The entry's value, which the caller may move out.
  virtual std::string& value() noexcept = 0;
};

class TableBase {
 public:
  virtual ~TableBase() = default;

  // The latest committed value of `key`, or nullopt if it has none.
  virtual Result<std::optional<std::string>> get(std::string_view key) = 0;

  struct Rows {
    std::vector<std::pair<std::string, std::string>> rows;  // in scan order
    bool more = false;  // the range has keys after the last one returned
  };

  // A reader of `range`'s keys with their values (BaseReader: used within
  // the caller's latched call only).
  virtual Result<std::unique_ptr<BaseReader>> read(const KeyRange& range) = 0;

  // Called for every written table of a commit before any of them is
  // written (apply), after validation. A base may refuse (e.g. MISUSE while
  // an earlier commit's changes are still pending, which a failure would
  // otherwise drop together with this one's).
  virtual Status begin_commit() = 0;

  // Writes a commit's puts and deletes into the base, before the commit
  // gets its timestamp (so that nothing fails after it). The writes become
  // durable with the commit (M3-12b); until then they are pending.
  virtual Status apply(const StagedWrites& writes) = 0;

  // Before apply: the largest row id the committing transaction's INSERT
  // statements inserted (INT64_MIN for none; rows moved by UPDATE do not
  // count, rows inserted and deleted again do), which an AUTOINCREMENT
  // table's sqlite_sequence takes (sqlite3AutoincrementEnd). Other bases
  // ignore it.
  virtual void inserted_up_to(std::int64_t /*rowid*/) noexcept {}

  // Drops the commit's pending changes (after it failed before getting its
  // timestamp). Called for every written table of the commit, applied or
  // not.
  virtual void abandon() noexcept = 0;

  // Why no transaction may write the table (INSERT, UPDATE and DELETE
  // refused before they run), or OK. A table with indexes of a file SQLite
  // wrote is read but not written until M6-5 keeps its indexes in step.
  virtual Status write_refusal() const { return Status::Ok(); }
};

// A BaseReader over a base's batch scan, `Base::scan(range, max_rows)`
// giving Rows (M6-5g, step (i)): each batch resumes after the last key of
// the one before, twice as large up to kMaxRows. The adapter for bases
// that do not read their keys one at a time yet; it needs a scan whose
// batch is empty only at the range's end (it stops there).
template <class Base>
class BatchReader final : public BaseReader {
 public:
  static constexpr std::size_t kFirstRows = 16;
  static constexpr std::size_t kMaxRows = 1024;

  BatchReader(Base& base, KeyRange range) : base_(base), range_(std::move(range)) {}

  Result<bool> next() override {
    if (index_ + 1 < rows_.size()) {
      ++index_;
      return true;
    }
    if (!more_) return false;
    if (!rows_.empty()) range_ = range_.resume_after(rows_.back().first);
    Result<TableBase::Rows> batch = base_.scan(range_, batch_rows_);
    if (!batch.ok()) {
      more_ = false;
      return batch.status();
    }
    batch_rows_ = std::min(batch_rows_ * 2, kMaxRows);
    rows_ = std::move(batch.value().rows);
    more_ = batch.value().more && !rows_.empty();
    index_ = 0;
    return !rows_.empty();
  }
  const std::string& key() const noexcept override { return rows_[index_].first; }
  std::string& value() noexcept override { return rows_[index_].second; }

 private:
  Base& base_;
  KeyRange range_;  // what is left to read, once rows_ is used up
  std::vector<std::pair<std::string, std::string>> rows_;
  std::size_t index_ = 0;
  std::size_t batch_rows_ = kFirstRows;
  bool more_ = true;
};

}  // namespace sqlio

#endif  // SQLIO_STORAGE_TABLE_BASE_H
