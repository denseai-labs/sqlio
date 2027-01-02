#include "storage/versioned_table.h"

#include <algorithm>
#include <limits>

#include "core/check.h"
#include "core/test_points.h"

#include <mutex>
#include <shared_mutex>

namespace sqlio {
namespace {

bool is_expired(const std::atomic<bool>* expired) noexcept {
  return expired != nullptr && expired->load(std::memory_order_acquire);
}

// A read of a table a later commit dropped (its pages freed): SNAPSHOT_TOO_OLD
// with its own message, not the long-reader limit's (SQL spec §9).
constexpr Status kDroppedTable(StatusCode::kSnapshotTooOld, "the table was dropped by a later commit");
// Rows a merged batch makes room for at once (a LIMIT's small batch in one
// allocation, a large one growing as it fills).
constexpr std::size_t kReservedRows = 64;

}  // namespace

namespace {
std::atomic<TableId> next_auto_table_id{kFirstAutoTableId};
}  // namespace

VersionedTable::VersionedTable()
    : id_(next_auto_table_id.fetch_add(1, std::memory_order_relaxed)) {}

VersionedTable::VersionedTable(std::unique_ptr<TableBase> base)
    : id_(next_auto_table_id.fetch_add(1, std::memory_order_relaxed)), base_(std::move(base)) {
  SQLIO_CHECK(base_ != nullptr, "a durable table needs a base");
}

Lookup VersionedTable::base_lookup(std::string_view key) const {
  Lookup lookup;
  if (base_ == nullptr) return lookup;
  const Result<std::optional<std::string>> value = base_->get(key);
  if (!value.ok()) {
    lookup.error = value.status();
    return lookup;
  }
  if (value.value().has_value()) {
    lookup.found = true;
    lookup.value = *value.value();
  }
  return lookup;  // cts kNoTimestamp: older than every snapshot that can read
}

VersionedTable::VersionedTable(TableId id) : id_(id) {
  SQLIO_CHECK(id != 0 && id < kFirstAutoTableId, "explicit table id out of range");
}

VersionedTable::VersionedTable(std::unique_ptr<TableBase> base, TableId id) : id_(id), base_(std::move(base)) {
  SQLIO_CHECK(id != 0 && id < kFirstAutoTableId, "explicit table id out of range");
  SQLIO_CHECK(base_ != nullptr, "a durable table needs a base");
}

void VersionedTable::set_dropped() {
  std::unique_lock<SharedLatch> guard(latch_);
  dropped_.store(true);
}

void VersionedTable::undo_dropped() noexcept { dropped_.store(false); }

std::size_t VersionedTable::cost(const Version& version) noexcept {
  return sizeof(Version) + (version.value.has_value() ? version.value->size() : 0);
}

const VersionedTable::Version* VersionedTable::visible(const Chain& chain, Timestamp snapshot) {
  for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
    if (it->cts <= snapshot) return &*it;
  }
  return nullptr;
}

Lookup VersionedTable::get(std::string_view key, Timestamp snapshot,
                           const std::atomic<bool>* expired) const {
  SQLIO_TEST_POINT("storage.versioned_table.read.before_latch");
  std::shared_lock<SharedLatch> guard(latch_);
  Lookup lookup;
  if (dropped_.load()) {  // after the latch: see the class comment
    lookup.error = kDroppedTable;
    return lookup;
  }
  if (is_expired(expired)) {
    lookup.expired = true;
    return lookup;
  }
  const auto it = rows_.find(key);
  if (it == rows_.end()) return base_lookup(key);
  const Version* version = visible(it->second, snapshot);
  if (version == nullptr) return lookup;
  lookup.cts = version->cts;
  if (version->value.has_value()) {
    lookup.found = true;
    lookup.value = *version->value;  // copied while the latch is held
  }
  return lookup;
}

Lookup VersionedTable::get(std::string_view key, Timestamp snapshot, const StagedWrites& own,
                           const std::atomic<bool>* expired) const {
  if (const std::optional<std::string>* staged = own.find(key)) {
    Lookup lookup;
    if (is_expired(expired)) {  // reads no shared state, but fails all the same
      lookup.expired = true;
      return lookup;
    }
    lookup.from_own_writes = true;
    if (staged->has_value()) {
      lookup.found = true;
      lookup.value = **staged;
    }
    return lookup;  // own writes have no commit timestamp yet
  }
  return get(key, snapshot, expired);
}

VersionedTable::ScanBatch VersionedTable::scan(const KeyRange& range, Timestamp snapshot,
                                               std::size_t max_rows,
                                               const std::atomic<bool>* expired) const {
  SQLIO_CHECK(max_rows > 0, "scan batch size must be positive");
  SQLIO_TEST_POINT("storage.versioned_table.read.before_latch");
  std::shared_lock<SharedLatch> guard(latch_);
  if (dropped_.load()) {  // after the latch: see the class comment
    ScanBatch batch;
    batch.error = kDroppedTable;
    return batch;
  }
  if (is_expired(expired)) {
    ScanBatch batch;
    batch.expired = true;
    return batch;
  }

  return range.in_order(rows_, [&](auto it, auto last) {
    if (base_ != nullptr) return scan_with_base(range, snapshot, max_rows, it, last);
    ScanBatch result;
    const std::size_t visit_limit = max_rows + kExtraVisitsPerBatch;
    for (; it != last; ++it) {
      if (result.visited == visit_limit) {  // bound the time the latch is held
        result.more = true;
        break;
      }
      const Version* version = visible(it->second, snapshot);
      if (version != nullptr && version->value.has_value()) {
        if (result.rows.size() == max_rows) {
          result.more = true;
          break;
        }
        result.rows.push_back(Row{it->first, *version->value, version->cts});
      }
      ++result.visited;
      result.resume_key = it->first;
    }
    if (!result.more) result.resume_key.clear();
    return result;
  });
}

template <class Iterator>
VersionedTable::ScanBatch VersionedTable::scan_with_base(
    const KeyRange& range, Timestamp snapshot, std::size_t max_rows, Iterator it, Iterator last) const {
  // The base's keys merged with the chains' keys, in scan order (a chain
  // decides for its key). The base is read one key at a time, only as far
  // as the merge goes (M6-5g): the batch ends where the merge ends, never
  // at a batch of the base's own.
  const auto failed = [](Status status) {
    ScanBatch batch;  // a failure gives no rows
    batch.error = std::move(status);
    return batch;
  };
  Result<std::unique_ptr<BaseReader>> opened = base_->read(range);
  if (!opened.ok()) return failed(opened.status());
  BaseReader& base = *opened.value();  // destroyed with this call, under the latch
  Result<bool> base_left = base.next();
  if (!base_left.ok()) return failed(base_left.status());
  ScanBatch batch;
  batch.rows.reserve(std::min<std::size_t>(max_rows, kReservedRows));
  const std::size_t visit_limit = max_rows + kExtraVisitsPerBatch;
  for (;;) {
    const bool chain_left = it != last;
    if (!chain_left && !base_left.value()) break;
    if (batch.visited == visit_limit) {  // bound the time the latch is held
      batch.more = true;
      break;
    }
    const bool from_chain = chain_left && (!base_left.value() || !range.precedes(base.key(), it->first));
    std::optional<Row> row;
    if (from_chain) {
      const Version* version = visible(it->second, snapshot);
      if (version != nullptr && version->value.has_value()) row = Row{it->first, *version->value, version->cts};
    } else {
      row = Row{base.key(), std::move(base.value()), kNoTimestamp};
    }
    if (row.has_value() && batch.rows.size() == max_rows) {  // a further visible row exists
      batch.more = true;
      break;
    }
    ++batch.visited;
    batch.resume_key = from_chain ? it->first : base.key();
    if (row.has_value()) batch.rows.push_back(std::move(*row));
    const bool base_too = !from_chain || (base_left.value() && base.key() == it->first);  // the chain decides for its key
    if (from_chain) ++it;
    if (base_too) {
      base_left = base.next();
      if (!base_left.ok()) return failed(base_left.status());
    }
  }
  if (!batch.more) batch.resume_key.clear();
  return batch;
}

VersionInfo VersionedTable::newest_accepted(std::string_view key) const {
  std::shared_lock<SharedLatch> guard(latch_);
  VersionInfo info;
  if (dropped_.load()) {  // changed by the drop, newer than any snapshot
    info.state = VersionState::kTombstone;
    info.cts = std::numeric_limits<Timestamp>::max();
    return info;
  }
  const auto it = rows_.find(key);
  if (it == rows_.end() && base_ != nullptr) {
    const Lookup lookup = base_lookup(key);
    info.error = lookup.error;
    info.state = lookup.found ? VersionState::kLive : VersionState::kAbsent;
    return info;  // cts kNoTimestamp
  }
  if (it == rows_.end() || it->second.empty()) return info;
  const Version& newest = it->second.back();
  info.cts = newest.cts;
  info.state = newest.value.has_value() ? VersionState::kLive : VersionState::kTombstone;
  return info;
}

void VersionedTable::update_base(const std::function<void(TableBase&)>& update) {
  std::unique_lock<SharedLatch> guard(latch_);
  if (base_ != nullptr) update(*base_);
}

Status VersionedTable::prepare_install(const StagedWrites& writes, std::unique_lock<SharedLatch>* keep_latch) {
  SQLIO_TEST_POINT("storage.versioned_table.prepare_install.before_latch");
  std::unique_lock<SharedLatch> guard(latch_);
  // A durable base may now hold changes that a failure would drop: hand
  // the latch to the caller, so that no reader is inside them meanwhile.
  const auto keep = [&]() noexcept {
    if (keep_latch != nullptr && base_ != nullptr) *keep_latch = std::move(guard);
  };
  try {
    const Status prepared = prepare_locked(writes);
    keep();
    return prepared;
  } catch (...) {
    keep();
    throw;
  }
}

Status VersionedTable::prepare_locked(const StagedWrites& writes) {
  // Dropped by this commit (its catalog write applies first), or by an
  // earlier one: its pages are free, and a write through a pointer kept
  // from before the drop must not reach them.
  if (dropped_.load()) return Status(StatusCode::kMisuse, "a write to a dropped table");
  for (const auto& write : writes) {
    auto it = rows_.find(write.first);
    if (it == rows_.end()) {
      Chain chain;
      if (base_ != nullptr) {
        // The base's value stays readable by older snapshots once the base
        // changes: it becomes the chain's first version.
        const Lookup seed = base_lookup(write.first);
        if (!seed.error.ok()) return seed.error;
        if (seed.found) chain.push_back(Version{kNoTimestamp, seed.value});
      }
      it = rows_.emplace(write.first, std::move(chain)).first;  // may throw std::bad_alloc
    }
    Chain& chain = it->second;
    if (chain.capacity() == chain.size()) chain.reserve(chain.size() * 2 + 1);
  }
  if (base_ != nullptr) return base_->apply(writes);
  return Status::Ok();
}

Status VersionedTable::begin_commit() {
  if (base_ == nullptr) return Status::Ok();
  std::unique_lock<SharedLatch> guard(latch_);
  return base_->begin_commit();
}

void VersionedTable::abandon_base() noexcept {
  if (base_ != nullptr) base_->abandon();
}

void VersionedTable::install_prepared(StagedWrites&& writes, Timestamp cts) noexcept {
  SQLIO_CHECK(cts != kNoTimestamp, "install needs a commit timestamp");
  SQLIO_TEST_POINT("storage.versioned_table.install.before_latch");
  // Not moved as a whole: that may allocate (MSVC), and nothing here may fail.
  StagedWrites::Map& entries = writes.entries_to_move();
  std::unique_lock<SharedLatch> guard(latch_);
  // Check every key first, so that a violated precondition aborts before
  // anything is installed.
  for (const auto& write : entries) {
    const auto it = rows_.find(write.first);
    SQLIO_CHECK(it != rows_.end() && it->second.capacity() > it->second.size(),
                      "install without prepare_install");
    SQLIO_CHECK(it->second.empty() || it->second.back().cts < cts,
                      "commit timestamps must increase per key");
  }
  for (auto& write : entries) {
    Chain& chain = rows_.find(write.first)->second;
    if (!chain.empty()) old_version_bytes_ += cost(chain.back());  // no longer the newest
    // Within reserved capacity, with a moved value: cannot throw.
    chain.push_back(Version{cts, std::move(write.second)});
  }
}

void VersionedTable::install(const StagedWrites& writes, Timestamp cts) {
  StagedWrites copy = writes;
  const Status prepared = prepare_install(copy);
  SQLIO_CHECK(prepared.ok(), "install: preparing failed");
  install_prepared(std::move(copy), cts);
}

VersionedTable::CollectBatch VersionedTable::collect(
    Timestamp horizon, const std::optional<std::string>& resume_after, std::size_t max_keys) {
  SQLIO_CHECK(max_keys > 0, "collect batch size must be positive");
  CollectBatch batch;
  std::unique_lock<SharedLatch> guard(latch_);
  auto it = resume_after.has_value() ? rows_.upper_bound(*resume_after) : rows_.begin();
  while (it != rows_.end()) {
    if (batch.keys_visited == max_keys) {  // bound the time the latch is held
      batch.more = true;
      break;
    }
    ++batch.keys_visited;
    batch.resume_key = it->first;
    Chain& chain = it->second;

    // Keep the newest version with cts <= horizon and everything newer.
    std::size_t keep_from = 0;
    for (std::size_t i = chain.size(); i > 0; --i) {
      if (chain[i - 1].cts <= horizon) {
        keep_from = i - 1;
        break;
      }
    }
    for (std::size_t i = 0; i < keep_from; ++i) {  // all older than the newest
      const std::size_t bytes = cost(chain[i]);
      old_version_bytes_ -= bytes;
      batch.bytes_freed += bytes;
      ++batch.versions_freed;
    }
    // Erasing from a vector moves elements but cannot throw for Version
    // (nothrow move); the capacity install reserved is kept.
    chain.erase(chain.begin(), chain.begin() + static_cast<std::ptrdiff_t>(keep_from));

    const bool deleted_for_everyone =
        chain.size() == 1 && !chain.front().value.has_value() && chain.front().cts <= horizon;
    // With a durable base, a chain whose only version every snapshot sees
    // is what the base holds: the base serves the key from now on.
    const bool in_base_for_everyone = base_ != nullptr && chain.size() == 1 && chain.front().cts <= horizon;
    if (chain.empty() || deleted_for_everyone || in_base_for_everyone) {
      batch.versions_freed += chain.size();
      it = rows_.erase(it);
      continue;
    }
    ++it;
  }
  if (!batch.more) batch.resume_key.clear();
  return batch;
}

std::size_t VersionedTable::old_version_bytes() const {
  std::shared_lock<SharedLatch> guard(latch_);
  return old_version_bytes_;
}

std::size_t VersionedTable::key_count() const {
  std::shared_lock<SharedLatch> guard(latch_);
  return rows_.size();
}

std::size_t VersionedTable::version_count(std::string_view key) const {
  std::shared_lock<SharedLatch> guard(latch_);
  const auto it = rows_.find(key);
  return it == rows_.end() ? 0 : it->second.size();
}

}  // namespace sqlio
