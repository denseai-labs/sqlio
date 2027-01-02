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

Result<std::unique_ptr<BaseReader>> BtreeIndexBase::read(const KeyRange& range) {
  return std::unique_ptr<BaseReader>(std::make_unique<BatchReader<BtreeIndexBase>>(*this, range));
}

Result<TableBase::Rows> BtreeIndexBase::scan(const KeyRange& range, std::size_t max_rows) {
  Rows result;
  if (definition_.root == 0) return result;  // created, not committed yet
  // One descent to the first entry, then the cursor walks on (M6-5g); it
  // lives within this call, under the caller's latch.
  btree::IndexCursor cursor(pager_, definition_.root, !range.reverse);
  const std::optional<std::string>& from = range.reverse ? range.end : range.start;
  Result<bool> at = false;
  if (!from) {  // from the first entry, or the last
    at = cursor.seek([&](const std::vector<Value>&) { return !range.reverse; });
  } else {
    // A bound that is an encoding of values is compared as values; one that
    // is not (a prefix's end, which may not decode, or decode as another
    // key, M6-5c-2) as keys, each entry probed encoded.
    Result<std::vector<Value>> probe = sqlite_format::decode_index_key(*from, definition_.key);
    const bool exact = probe.ok() && sqlite_format::encode_index_key(probe.value(), definition_.key) == *from;
    const bool strict = !range.reverse && !range.start_inclusive;  // backwards the end is exclusive: >= is past
    if (exact) {
      at = cursor.seek([&](const std::vector<Value>& e) {
        const int c = sqlite_format::compare_keys(e, probe.value(), definition_.key);
        return strict ? c > 0 : c >= 0;
      });
    } else {
      at = cursor.seek([&](const std::vector<Value>& e) {
        const std::string key = index_key_of(definition_, e);
        return strict ? key > *from : key >= *from;
      });
    }
  }
  for (;;) {
    if (!at.ok()) return at.status();
    if (!at.value()) return result;
    SQLIO_TEST_POINT("storage.index_table.scan.entry");
    std::string key = index_key_of(definition_, cursor.entry());
    if (range.reverse) {
      if (range.start && (range.start_inclusive ? key < *range.start : key <= *range.start)) return result;
    } else if (range.end && key >= *range.end) {
      return result;
    }
    if (result.rows.size() == max_rows) {
      result.more = true;
      return result;
    }
    result.rows.emplace_back(std::move(key), sqlite_format::encode_record(cursor.entry(), schema_format_));
    at = cursor.next();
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
