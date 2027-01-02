#include "storage/index_table.h"

#include "core/test_points.h"
#include "format/index_key.h"
#include "storage/btree_write.h"

#include <utility>

namespace sqlio {
namespace {

using sqlite_format::Value;

constexpr Status kPendingCommit(StatusCode::kMisuse, "an earlier commit's changes are still pending");
constexpr Status kReadOnlyIndex(StatusCode::kUnsupported, "the file is read-only for sqlio");
constexpr Status kNoRoot(StatusCode::kMisuse, "a created index's commit gave it no root page");


}  // namespace

std::string index_key_of(const IndexDefinition& index, const std::vector<Value>& entry) {
  return sqlite_format::encode_index_key(entry, index.key);
}

Result<std::optional<std::vector<Value>>> BtreeIndexBase::entry_of(std::string_view key) {
  if (definition_.root == 0) return std::optional<std::vector<Value>>();  // created, not committed yet
  Result<std::vector<Value>> probe = sqlite_format::decode_index_key(key, definition_.key);
  if (!probe.ok()) return probe.status();
  Result<std::optional<std::vector<Value>>> found =
      btree::index_entry_near(pager_, definition_.root, probe.value(), definition_.key, btree::IndexSeek::kAtOrAfter);
  if (!found.ok()) return found.status();
  // (compare_keys orders a shorter record first: a probe of leading values
  // alone equals no entry.)
  if (!found.value() || sqlite_format::compare_keys(*found.value(), probe.value(), definition_.key) != 0) {
    return std::optional<std::vector<Value>>();
  }
  return found;
}

Result<std::optional<std::string>> BtreeIndexBase::get(std::string_view key) {
  Result<std::optional<std::vector<Value>>> entry = entry_of(key);
  if (!entry.ok()) return entry.status();
  if (!entry.value()) return std::optional<std::string>();
  return std::optional<std::string>(sqlite_format::encode_record(*entry.value(), schema_format_));
}

Result<TableBase::Rows> BtreeIndexBase::scan(const KeyRange& range, std::size_t max_rows) {
  Rows result;
  if (definition_.root == 0) return result;  // created, not committed yet
  std::vector<Value> probe;  // empty: before every entry
  btree::IndexSeek seek = range.reverse ? btree::IndexSeek::kBefore : btree::IndexSeek::kAtOrAfter;
  const std::optional<std::string>& from = range.reverse ? range.end : range.start;
  // A backwards scan from its (exclusive) end starts at the last entry
  // whose key sorts before it, compared as keys (M6-5c-2): the end may be
  // no entry's key (a prefix's end), which may even decode as another.
  const bool from_bound = range.reverse && from.has_value();
  if (from && !range.reverse) {
    Result<std::vector<Value>> decoded = sqlite_format::decode_index_key(*from, definition_.key);
    if (!decoded.ok()) return decoded.status();
    probe = std::move(decoded).value();
    seek = range.start_inclusive ? btree::IndexSeek::kAtOrAfter : btree::IndexSeek::kAfter;
  }  // (an empty probe: before every entry forward, after every one in reverse)
  bool first = true;
  for (;;) {
    Result<std::optional<std::vector<Value>>> entry =
        first && from_bound ? btree::last_index_entry_before(
                                  pager_, definition_.root,
                                  [&](const std::vector<Value>& e) { return index_key_of(definition_, e) < *from; })
                            : btree::index_entry_near(pager_, definition_.root, probe, definition_.key, seek);
    first = false;
    if (!entry.ok()) return entry.status();
    if (!entry.value()) return result;
    SQLIO_TEST_POINT("storage.index_table.scan.entry");
    std::string key = index_key_of(definition_, *entry.value());
    if (range.reverse) {
      if (range.start && (range.start_inclusive ? key < *range.start : key <= *range.start)) return result;
    } else if (range.end && key >= *range.end) {
      return result;
    }
    if (result.rows.size() == max_rows) {
      result.more = true;
      return result;
    }
    result.rows.emplace_back(std::move(key), sqlite_format::encode_record(*entry.value(), schema_format_));
    probe = std::move(*entry.value());
    seek = range.reverse ? btree::IndexSeek::kBefore : btree::IndexSeek::kAfter;
  }
}

Status BtreeIndexBase::begin_commit() {
  if (pager_.has_changes()) return kPendingCommit;
  return Status::Ok();
}

Status BtreeIndexBase::apply(const StagedWrites& writes) {
  if (!writable_) return kReadOnlyIndex;
  if (definition_.root == 0) return kNoRoot;
  for (const auto& write : writes) {
    Result<std::optional<std::vector<Value>>> old = entry_of(write.first);
    if (!old.ok()) return old.status();
    if (old.value()) {
      const Result<bool> deleted = btree::delete_index_entry(pager_, definition_.root, *old.value(), definition_.key);
      if (!deleted.ok()) return deleted.status();
    }
    if (!write.second.has_value()) continue;
    const std::string& record = *write.second;
    Result<std::vector<Value>> entry =
        sqlite_format::decode_record(reinterpret_cast<const std::uint8_t*>(record.data()), record.size());
    if (!entry.ok()) return entry.status();
    const Status inserted = btree::insert_index_entry(pager_, definition_.root, entry.value(), definition_.key);
    if (!inserted.ok()) return inserted;
  }
  return Status::Ok();
}

void BtreeIndexBase::abandon() noexcept { pager_.discard(); }

std::unique_ptr<VersionedTable> open_index_table(Pager& pager, IndexDefinition index, bool writable,
                                                 std::uint32_t schema_format) {
  return std::make_unique<VersionedTable>(
      std::make_unique<BtreeIndexBase>(pager, std::move(index), writable, schema_format));
}

}  // namespace sqlio
