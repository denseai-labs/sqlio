#include "storage/btree.h"

#include "format/sqlite_codec.h"

#include <algorithm>
#include <limits>
#include <utility>
#include <vector>

namespace sqlio {
namespace btree {
namespace {

using sqlite_format::get_be;
using sqlite_format::get_varint;

constexpr Status kBadPageType(StatusCode::kCorrupt, "not a b-tree page");
constexpr Status kBadPageHeader(StatusCode::kCorrupt, "b-tree page header out of range");
constexpr Status kBadCellPointer(StatusCode::kCorrupt, "cell pointer outside the cell content area");
constexpr Status kBadCell(StatusCode::kCorrupt, "cell runs past the end of its page");
constexpr Status kBadFreeblock(StatusCode::kCorrupt, "freeblock chain damaged");
constexpr Status kBadFreeSpace(StatusCode::kCorrupt, "free space on the page out of range");
constexpr Status kOverlap(StatusCode::kCorrupt, "cells or freeblocks overlap");
constexpr Status kBadChild(StatusCode::kCorrupt, "child page of the wrong kind");
constexpr Status kTooDeep(StatusCode::kCorrupt, "b-tree deeper than SQLite allows (or a cycle)");
constexpr Status kRowidOrder(StatusCode::kCorrupt, "rowids out of order");
constexpr Status kKeyBound(StatusCode::kCorrupt, "rowid outside the range its interior key allows");
constexpr Status kOverflowShort(StatusCode::kCorrupt, "overflow chain ends before the payload");
constexpr Status kOverflowLong(StatusCode::kCorrupt, "overflow chain longer than the database");
constexpr Status kPayloadTooLarge(StatusCode::kCorrupt, "payload larger than allowed");
constexpr Status kNotATable(StatusCode::kCorrupt, "expected a table b-tree");
constexpr Status kNotAnIndex(StatusCode::kCorrupt, "expected an index b-tree");
constexpr Status kPageTwice(StatusCode::kCorrupt, "b-tree page reached twice");
constexpr Status kEmptyChild(StatusCode::kCorrupt, "b-tree child page without cells");
constexpr Status kOverflowBudget(StatusCode::kCorrupt, "overflow pages read more than once");

// Pages of one b-tree already visited: a page reached twice (two parents)
// is corrupt, which also bounds a scan by the database size.
struct Visited {
  explicit Visited(PageNumber pages) : seen(std::size_t{pages} + 1, false) {}
  bool first_time(PageNumber number) {
    if (number >= seen.size() || seen[number]) return false;
    seen[number] = true;
    return true;
  }
  std::vector<bool> seen;
};

// SQLite refuses payloads above 2^31 - 1 bytes (SQLITE_MAX_LENGTH ceiling).
constexpr std::uint64_t kMaxPayload = 0x7FFFFFFF;

bool valid_type(std::uint8_t type) { return type == 2 || type == 5 || type == 10 || type == 13; }

std::size_t page_header_size(PageType type) {
  return (type == PageType::kLeafTable || type == PageType::kLeafIndex) ? 8 : 12;
}

// The bytes the cell at `at` occupies, as SQLite's cellSizePtr counts them
// (local payload, the overflow page number if any, and at least 4 bytes);
// 0 if it does not fit before `end`.
std::size_t cell_extent(const std::uint8_t* base, std::size_t at, std::size_t end, PageType type,
                        std::uint32_t usable) {
  std::size_t n = at;
  const bool leaf = type == PageType::kLeafTable || type == PageType::kLeafIndex;
  if (!leaf) n += 4;
  if (n >= end) return 0;
  const Result<sqlite_format::Varint> first = get_varint(base + n, end - n);
  if (!first.ok()) return 0;
  n += first.value().size;
  if (type != PageType::kInteriorTable) {
    const std::uint64_t payload = first.value().value;
    if (type == PageType::kLeafTable) {
      if (n >= end) return 0;
      const Result<sqlite_format::Varint> rowid = get_varint(base + n, end - n);
      if (!rowid.ok()) return 0;
      n += rowid.value().size;
    }
    const std::size_t local = local_payload_size(payload, usable, type == PageType::kLeafTable);
    n += local + (local < payload ? 4 : 0);
  }
  const std::size_t size = std::max<std::size_t>(n - at, 4);
  return at + size <= end ? size : 0;
}

}  // namespace

Result<Page> read_page(Pager& pager, PageNumber number) {
  bool checked = false;  // the pager's cached bytes, already found sound below
  const Result<PageRef> bytes = pager.page(number, &checked);
  if (!bytes.ok()) return bytes.status();
  Page page;
  page.number = number;
  page.bytes = bytes.value();
  page.header_offset = number == 1 ? 100 : 0;
  const std::uint8_t* p = page.bytes->data() + page.header_offset;
  const std::uint32_t usable = pager.usable_size();
  if (!valid_type(p[0])) return kBadPageType;
  page.type = static_cast<PageType>(p[0]);
  const std::size_t header_end = page.header_offset + page_header_size(page.type);
  page.cell_count = static_cast<std::uint16_t>(get_be(p + 3, 2));
  std::uint32_t content_start = static_cast<std::uint32_t>(get_be(p + 5, 2));
  if (content_start == 0) content_start = 65536;
  if (!page.is_leaf()) page.right_child = static_cast<PageNumber>(get_be(p + 8, 4));
  const std::size_t pointers_end = header_end + 2 * std::size_t{page.cell_count};
  if (pointers_end > usable || pointers_end > content_start || content_start > usable) {
    return kBadPageHeader;
  }
  // The rest of the check walks every cell; a cached page needs it once
  // (M4.5-9): its bytes do not change while the pager holds them.
  if (checked) return page;
  const std::uint8_t* base = page.bytes->data();
  const std::uint8_t* pointers = base + header_end;
  // Freeblocks, as SQLite's btreeComputeFreeSpace checks them: each at
  // least 4 bytes, inside the content area, in ascending order with gaps of
  // at least 4 bytes; the free space they, the gap and the fragmented bytes
  // add up to must fit between the pointer array and the end of the page.
  std::vector<std::pair<std::size_t, std::size_t>> used;  // [start, end) of cells and freeblocks
  used.reserve(std::size_t{page.cell_count} + 4);
  std::size_t free_bytes = std::size_t{p[7]} + content_start;
  std::size_t block = get_be(p + 1, 2);
  if (block != 0) {
    if (block < content_start) return kBadFreeblock;
    std::size_t next = 0;
    std::size_t size = 0;
    for (;;) {
      if (block > usable - 4) return kBadFreeblock;  // also keeps the reads below on the page
      next = get_be(base + block, 2);
      size = get_be(base + block + 2, 2);
      if (size < 4) return kBadFreeblock;
      free_bytes += size;
      used.emplace_back(block, block + size);
      if (next < block + size + 4) break;
      block = next;
    }
    if (next > 0) return kBadFreeblock;
    if (block + size > usable) return kBadFreeblock;
  }
  // (It cannot be below the end of the pointer array, SQLite's other bound:
  // the content area was already checked to start after it.)
  if (free_bytes > usable) return kBadFreeSpace;
  // Cells: each starts in the content area, fits on the page with SQLite's
  // 4-byte minimum (so it starts at most 4 bytes before the end), and
  // overlaps no other cell or freeblock.
  for (std::uint16_t i = 0; i < page.cell_count; ++i) {
    const std::size_t at = get_be(pointers + 2 * i, 2);
    if (at < content_start) return kBadCellPointer;
    const std::size_t size = cell_extent(base, at, usable, page.type, usable);
    if (size == 0) return kBadCell;
    used.emplace_back(at, at + size);
  }
  std::sort(used.begin(), used.end());
  for (std::size_t i = 1; i < used.size(); ++i) {
    if (used[i].first < used[i - 1].second) return kOverlap;
  }
  pager.mark_checked(number, page.bytes);
  return page;
}

std::size_t local_payload_size(std::uint64_t payload_size, std::uint32_t usable_size,
                               bool table_leaf) noexcept {
  const std::uint64_t u = usable_size;
  const std::uint64_t max_local = table_leaf ? u - 35 : ((u - 12) * 64 / 255) - 23;
  if (payload_size <= max_local) return static_cast<std::size_t>(payload_size);
  const std::uint64_t min_local = ((u - 12) * 32 / 255) - 23;
  const std::uint64_t k = min_local + (payload_size - min_local) % (u - 4);
  return static_cast<std::size_t>(k <= max_local ? k : min_local);
}

Result<Cell> read_cell(const Page& page, std::uint16_t index, std::uint32_t usable_size) {
  const std::uint8_t* base = page.bytes->data();
  const std::size_t header_end = page.header_offset + page_header_size(page.type);
  std::size_t at = get_be(base + header_end + 2 * std::size_t{index}, 2);
  const std::size_t end = usable_size;  // checked against `at` by read_page
  Cell cell;
  if (!page.is_leaf()) {
    if (at + 4 > end) return kBadCell;
    cell.left_child = static_cast<PageNumber>(get_be(base + at, 4));
    at += 4;
  }
  if (page.type == PageType::kInteriorTable) {
    const Result<sqlite_format::Varint> key = get_varint(base + at, end - at);
    if (!key.ok()) return kBadCell;
    cell.rowid = static_cast<std::int64_t>(key.value().value);
    return cell;
  }
  const Result<sqlite_format::Varint> size = get_varint(base + at, end - at);
  if (!size.ok()) return kBadCell;
  at += size.value().size;
  cell.payload_size = size.value().value;
  if (cell.payload_size > kMaxPayload) return kPayloadTooLarge;
  if (page.type == PageType::kLeafTable) {
    const Result<sqlite_format::Varint> rowid = get_varint(base + at, end - at);
    if (!rowid.ok()) return kBadCell;
    at += rowid.value().size;
    cell.rowid = static_cast<std::int64_t>(rowid.value().value);
  }
  cell.local_size = local_payload_size(cell.payload_size, usable_size,
                                       page.type == PageType::kLeafTable);
  const bool overflows = cell.local_size < cell.payload_size;
  if (at + cell.local_size + (overflows ? 4 : 0) > end) return kBadCell;
  cell.local = base + at;
  if (overflows) {
    cell.first_overflow = static_cast<PageNumber>(get_be(base + at + cell.local_size, 4));
  }
  return cell;
}

Result<std::string> read_payload(Pager& pager, const Cell& cell, std::uint64_t* overflow_budget) {
  std::uint64_t remaining = cell.payload_size - cell.local_size;
  const std::size_t per_page = pager.usable_size() - 4;
  // SQLite's bound (sqlite3BtreeMaxRecordSize): no payload exceeds what the
  // database's pages can hold; checked before reserving memory for it.
  if (remaining > std::uint64_t{pager.page_count()} * per_page) return kOverflowLong;
  std::string payload(reinterpret_cast<const char*>(cell.local), cell.local_size);
  PageNumber next = cell.first_overflow;
  std::uint32_t pages = 0;
  if (remaining > 0) payload.reserve(static_cast<std::size_t>(cell.payload_size));
  while (remaining > 0) {
    if (next == 0) return kOverflowShort;
    if (++pages > pager.page_count()) return kOverflowLong;
    if (overflow_budget != nullptr) {
      if (*overflow_budget == 0) return kOverflowBudget;
      --*overflow_budget;
    }
    const Result<PageRef> page = pager.page(next);
    if (!page.ok()) return page.status();
    const std::uint8_t* p = page.value()->data();
    const std::size_t take = static_cast<std::size_t>(std::min<std::uint64_t>(remaining, per_page));
    payload.append(reinterpret_cast<const char*>(p + 4), take);
    remaining -= take;
    next = static_cast<PageNumber>(get_be(p, 4));
  }
  return payload;
}

namespace {

// Rows of a table subtree, in order, with the range its parent allows:
// (lower, upper] where `lower` is exclusive (none for the leftmost).
struct IndexScan {
  Pager& pager;
  const std::function<Status(const std::string&)>& visit;
  Visited visited_pages;
  std::uint64_t overflow_budget;

  Status walk(PageNumber number, int depth) {
    if (depth >= kMaxDepth) return kTooDeep;
    if (number != 0 && number <= pager.page_count() && !visited_pages.first_time(number)) {
      return kPageTwice;
    }
    const Result<Page> page = read_page(pager, number);
    if (!page.ok()) return page.status();
    if (page.value().is_table()) return depth == 0 ? kNotAnIndex : kBadChild;
    if (depth > 0 && page.value().cell_count == 0) return kEmptyChild;
    const std::uint32_t usable = pager.usable_size();
    for (std::uint16_t i = 0; i < page.value().cell_count; ++i) {
      const Result<Cell> cell = read_cell(page.value(), i, usable);
      if (!cell.ok()) return cell.status();
      if (!page.value().is_leaf()) {
        const Status child = walk(cell.value().left_child, depth + 1);
        if (!child.ok()) return child;
      }
      const Result<std::string> payload = read_payload(pager, cell.value(), &overflow_budget);
      if (!payload.ok()) return payload.status();
      const Status visited = visit(payload.value());
      if (!visited.ok()) return visited;
    }
    if (!page.value().is_leaf()) return walk(page.value().right_child, depth + 1);
    return Status::Ok();
  }
};

}  // namespace

namespace {

// Rows from a cursor to `visit` until it fails, sets *stop or the rows end.
Status visit_rows(TableCursor& cursor, const std::function<Status(std::int64_t, std::string&)>& visit,
                  const bool* stop) {
  for (;;) {
    const Result<bool> at = cursor.next();
    if (!at.ok()) return at.status();
    if (!at.value()) return Status::Ok();
    const Status visited = visit(cursor.rowid(), cursor.payload());
    if (!visited.ok()) return visited;
    if (stop != nullptr && *stop) return Status::Ok();
  }
}

}  // namespace

Status scan_table(Pager& pager, PageNumber root,
                  const std::function<Status(std::int64_t, std::string&)>& visit) {
  TableCursor cursor(pager, root, true, std::nullopt);
  return visit_rows(cursor, visit, nullptr);
}

Status scan_table_from(Pager& pager, PageNumber root, std::int64_t first_rowid,
                       const std::function<Status(std::int64_t, std::string&)>& visit, const bool* stop, bool reverse) {
  TableCursor cursor(pager, root, !reverse, first_rowid);
  return visit_rows(cursor, visit, stop);
}

TableCursor::TableCursor(Pager& pager, PageNumber root, bool forward, std::optional<std::int64_t> first_rowid,
                         std::optional<std::int64_t> last_rowid)
    : pager_(pager),
      forward_(forward),
      from_(first_rowid),
      to_(last_rowid),
      seen_(std::size_t{pager.page_count()} + 1, false),
      overflow_budget_(pager.page_count()),
      root_(root) {
  path_.reserve(4);  // a table of millions of rows has 3 or 4 levels
}

Status TableCursor::push(PageNumber number, int depth, std::optional<std::int64_t> lower,
                         std::optional<std::int64_t> upper) {
  if (depth >= kMaxDepth) return kTooDeep;
  if (number != 0 && number <= pager_.page_count()) {
    if (seen_[number]) return kPageTwice;
    seen_[number] = true;
  }
  Result<Page> page = read_page(pager_, number);
  if (!page.ok()) return page.status();
  if (!page.value().is_table()) return depth == 0 ? kNotATable : kBadChild;
  if (depth > 0 && page.value().cell_count == 0) return kEmptyChild;
  Level level;
  level.page = std::move(page).value();
  level.depth = depth;
  level.lower = lower;
  level.upper = upper;
  level.right = level.page.right_child;
  path_.push_back(std::move(level));
  return Status::Ok();
}

Result<bool> TableCursor::fail(Status status) {
  path_.clear();  // at the end
  return status;
}

Result<bool> TableCursor::next() {
  // A recursive walk unrolled: each level is a page whose cells are taken
  // in scan order; an interior cell's child goes on top (skipped if before
  // the first rowid), the right child replaces its page once its cells are
  // taken.
  if (!started_) {
    started_ = true;
    const Status entered = push(root_, 0, std::nullopt, std::nullopt);
    if (!entered.ok()) return fail(entered);
  }
  const std::uint32_t usable = pager_.usable_size();
  while (!path_.empty()) {
    Level& level = path_.back();
    const std::uint16_t count = level.page.cell_count;
    if (level.done == count) {
      const bool interior = !level.page.is_leaf();
      const PageNumber right = level.right;
      const int depth = level.depth + 1;
      const std::optional<std::int64_t> lower = level.lower;
      const std::optional<std::int64_t> upper = level.upper;
      path_.pop_back();
      if (interior) {
        const Status entered = push(right, depth, lower, upper);
        if (!entered.ok()) return fail(entered);
      }
      continue;
    }
    const auto slot = forward_ ? level.done : static_cast<std::uint16_t>(count - 1 - level.done);
    ++level.done;
    const Result<Cell> cell = read_cell(level.page, slot, usable);
    if (!cell.ok()) return fail(cell.status());
    if (level.page.is_leaf()) {
      const std::int64_t rowid = cell.value().rowid;
      if (last_ && (forward_ ? rowid <= *last_ : rowid >= *last_)) return fail(kRowidOrder);
      if ((level.upper && rowid > *level.upper) || (level.lower && rowid <= *level.lower)) return fail(kKeyBound);
      last_ = rowid;
      if (from_ && (forward_ ? rowid < *from_ : rowid > *from_)) continue;
      if (to_ && (forward_ ? rowid > *to_ : rowid < *to_)) {
        path_.clear();  // past the last rowid: at the end
        return false;
      }
      Result<std::string> payload = read_payload(pager_, cell.value(), &overflow_budget_);
      if (!payload.ok()) return fail(payload.status());
      rowid_ = rowid;
      payload_ = std::move(payload).value();
      return true;
    }
    const std::int64_t key = cell.value().rowid;
    if ((level.upper && key > *level.upper) || (level.lower && key < *level.lower)) return fail(kKeyBound);
    // The separator belongs to the left child's range. In reverse, walk
    // (key, upper] first, then carry its left sibling to the next
    // separator; at equality with the first rowid the right child is skipped.
    const int depth = level.depth + 1;
    if (forward_) {
      const std::optional<std::int64_t> lower = level.lower;
      level.lower = key;
      if (!from_ || key >= *from_) {
        const Status entered = push(cell.value().left_child, depth, lower, key);  // `level` may move
        if (!entered.ok()) return fail(entered);
      }
    } else {
      const PageNumber child = level.right;
      const std::optional<std::int64_t> upper = level.upper;
      level.right = cell.value().left_child;
      level.upper = key;
      if (!from_ || key < *from_) {
        const Status entered = push(child, depth, key, upper);
        if (!entered.ok()) return fail(entered);
      }
    }
  }
  return false;
}

Result<std::optional<std::string>> find_row(Pager& pager, PageNumber root, std::int64_t rowid) {
  PageNumber number = root;
  for (int depth = 0;; ++depth) {
    if (depth >= kMaxDepth) return kTooDeep;
    const Result<Page> page = read_page(pager, number);
    if (!page.ok()) return page.status();
    if (!page.value().is_table()) return depth == 0 ? kNotATable : kBadChild;
    if (depth > 0 && page.value().cell_count == 0) return kEmptyChild;
    const std::uint32_t usable = pager.usable_size();
    // Cells are in key order: binary search for the first key >= rowid.
    std::uint16_t lo = 0;
    std::uint16_t hi = page.value().cell_count;
    while (lo < hi) {
      const std::uint16_t mid = static_cast<std::uint16_t>(lo + (hi - lo) / 2);
      const Result<Cell> cell = read_cell(page.value(), mid, usable);
      if (!cell.ok()) return cell.status();
      if (cell.value().rowid < rowid) {
        lo = static_cast<std::uint16_t>(mid + 1);
      } else {
        hi = mid;
      }
    }
    if (page.value().is_leaf()) {
      if (lo == page.value().cell_count) return std::optional<std::string>();
      const Result<Cell> cell = read_cell(page.value(), lo, usable);
      if (!cell.ok()) return cell.status();
      if (cell.value().rowid != rowid) return std::optional<std::string>();
      const Result<std::string> payload = read_payload(pager, cell.value());
      if (!payload.ok()) return payload.status();
      return std::optional<std::string>(payload.value());
    }
    if (lo == page.value().cell_count) {
      number = page.value().right_child;
    } else {
      const Result<Cell> cell = read_cell(page.value(), lo, usable);
      if (!cell.ok()) return cell.status();
      number = cell.value().left_child;
    }
  }
}

Status scan_index(Pager& pager, PageNumber root,
                  const std::function<Status(const std::string&)>& visit) {
  IndexScan scan{pager, visit, Visited(pager.page_count()), pager.page_count()};
  return scan.walk(root, 0);
}

}  // namespace btree
}  // namespace sqlio
