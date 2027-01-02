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
constexpr Status kEntryOrder(StatusCode::kCorrupt, "index entries out of order");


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

namespace {

// An index's entries of one range through an IndexCursor (M6-5g): one
// descent to the first entry, then the cursor walks on; each entry given
// is one visit, the one past the range's end included. Keys must come
// strictly in scan order (a key holds its rowid: no two are equal), else
// CORRUPT: the cursor does not check the tree's order, and the merge above
// relies on it. Lives within the caller's latched call (BaseReader), as
// its cursor must.
class BtreeIndexReader final : public BaseReader {
 public:
  BtreeIndexReader(Pager& pager, const IndexDefinition& definition, std::uint32_t schema_format, KeyRange range)
      : definition_(definition),
        schema_format_(schema_format),
        range_(std::move(range)),
        cursor_(pager, definition.root, !range_.reverse),
        done_(definition.root == 0) {}  // created, not committed yet

  Result<bool> next() override {
    if (done_) return false;
    const Result<bool> at = started_ ? cursor_.next() : seek();
    started_ = true;
    if (!at.ok() || !at.value()) {
      done_ = true;
      return at;
    }
    SQLIO_TEST_POINT("storage.index_table.scan.entry");
    std::swap(previous_, key_);
    key_ = index_key_of(definition_, cursor_.entry());
    if (visited_ && (range_.reverse ? key_ >= previous_ : key_ <= previous_)) {
      done_ = true;
      return kEntryOrder;
    }
    visited_ = true;
    const bool past = range_.reverse
                          ? range_.start && (range_.start_inclusive ? key_ < *range_.start : key_ <= *range_.start)
                          : range_.end && key_ >= *range_.end;
    if (past) {
      done_ = true;
      return false;
    }
    value_ = sqlite_format::encode_record(cursor_.entry(), schema_format_);
    return true;
  }
  const std::string& key() const noexcept override { return key_; }
  std::string& value() noexcept override { return value_; }

 private:
  // The first entry of the range in scan order.
  Result<bool> seek() {
    const std::optional<std::string>& from = range_.reverse ? range_.end : range_.start;
    if (!from) {  // from the first entry, or the last
      return cursor_.seek([&](const std::vector<Value>&) { return !range_.reverse; });
    }
    // A bound that is an encoding of values is compared as values; one that
    // is not (a prefix's end, which may not decode, or decode as another
    // key, M6-5c-2) as keys, each entry probed encoded.
    Result<std::vector<Value>> probe = sqlite_format::decode_index_key(*from, definition_.key);
    const bool exact = probe.ok() && sqlite_format::encode_index_key(probe.value(), definition_.key) == *from;
    const bool strict = !range_.reverse && !range_.start_inclusive;  // backwards the end is exclusive: >= is past
    if (exact) {
      return cursor_.seek([&](const std::vector<Value>& e) {
        const int c = sqlite_format::compare_keys(e, probe.value(), definition_.key);
        return strict ? c > 0 : c >= 0;
      });
    }
    return cursor_.seek([&](const std::vector<Value>& e) {
      const std::string key = index_key_of(definition_, e);
      return strict ? key > *from : key >= *from;
    });
  }

  const IndexDefinition& definition_;  // the base's, which outlives the reader
  std::uint32_t schema_format_;
  KeyRange range_;
  btree::IndexCursor cursor_;
  bool done_;
  bool started_ = false;
  bool visited_ = false;  // an entry was given: previous_ holds its key
  std::string key_;
  std::string previous_;  // the key before key_, or anything before the first
  std::string value_;
};

}  // namespace

Result<std::unique_ptr<BaseReader>> BtreeIndexBase::read(const KeyRange& range) {
  return std::unique_ptr<BaseReader>(std::make_unique<BtreeIndexReader>(pager_, definition_, schema_format_, range));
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
