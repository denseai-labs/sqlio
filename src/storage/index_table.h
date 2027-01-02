#ifndef SQLIO_STORAGE_INDEX_TABLE_H
#define SQLIO_STORAGE_INDEX_TABLE_H

// An index of a SQLite file as a transactional table (roadmap M6-5a;
// ADR-0011 "Index entries"): the index b-tree holds the latest committed
// entries; keys are encode_index_key(the entry: its columns, then the
// rowid) under the index's collations and directions, so the b-tree's
// order is the keys' bytewise order; values are the entries' records.

#include "core/result.h"
#include "storage/pager.h"
#include "storage/schema.h"
#include "storage/table_base.h"
#include "storage/versioned_table.h"

#include <memory>
#include <optional>
#include <string>

namespace sqlio {

// The base of one index, in a Pager. Calls run under the owning
// VersionedTable's latch, as BtreeTableBase's do.
class BtreeIndexBase final : public TableBase {
 public:
  // `writable`: the index's table may be written (the file is writable for
  // sqlio); apply() fails with UNSUPPORTED otherwise. `schema_format`: the
  // file's, for the records it gives (read once, between commits: a reader
  // must not read the header a commit is changing).
  BtreeIndexBase(Pager& pager, IndexDefinition definition, bool writable, std::uint32_t schema_format)
      : pager_(pager), definition_(std::move(definition)), writable_(writable), schema_format_(schema_format) {}

  const IndexDefinition& definition() const noexcept { return definition_; }
  // An index a transaction creates (M6-5b) has no tree, and no entries,
  // until its commit gives it a root page (root 0 takes it back).
  PageNumber root() const noexcept { return definition_.root; }
  void attach(PageNumber root) noexcept { definition_.root = root; }

  // The entry the key names (its columns and rowid), as a record; nullopt
  // if the index has none. CORRUPT for a key that is not an encoding.
  Result<std::optional<std::string>> get(std::string_view key) override;
  Result<std::unique_ptr<BaseReader>> read(const KeyRange& range) override;
  // Up to `max_rows` (> 0) entries in key order (both directions; read's
  // batches); a backwards scan may start from a bound that is no entry's
  // key (a prefix's end).
  Result<Rows> scan(const KeyRange& range, std::size_t max_rows);
  Status begin_commit() override;
  // A put inserts its entry (the value must be its record), replacing an
  // entry of the same key (the same rowid and values equal under the
  // index's collations); a delete removes the key's entry.
  Status apply(const StagedWrites& writes) override;
  void abandon() noexcept override;

 private:
  Result<std::optional<std::vector<sqlite_format::Value>>> entry_of(std::string_view key);

  Pager& pager_;
  IndexDefinition definition_;
  bool writable_;
  std::uint32_t schema_format_;
};

// The key of an entry (its column values, then the rowid) in `index`.
std::string index_key_of(const IndexDefinition& index, const std::vector<sqlite_format::Value>& entry);

// A durable VersionedTable for `index` (root 0: one a transaction creates);
// `schema_format` the file's.
std::unique_ptr<VersionedTable> open_index_table(Pager& pager, IndexDefinition index, bool writable,
                                                 std::uint32_t schema_format);

}  // namespace sqlio

#endif  // SQLIO_STORAGE_INDEX_TABLE_H
