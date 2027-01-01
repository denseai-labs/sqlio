#include "transaction/catalog_lookup.h"

#include <algorithm>
#include <utility>

namespace sqlio {

Result<std::optional<catalog::CatalogEntry>> find_in_catalog(Transaction& txn, catalog::Catalog& catalog,
                                                             std::string_view name) {
  const Result<Lookup> lookup = txn.get(catalog.table(), catalog::catalog_key("table", name));
  if (!lookup.ok()) return lookup.status();
  if (!lookup.value().error.ok()) return lookup.value().error;
  if (!lookup.value().found) return std::optional<catalog::CatalogEntry>();
  Result<catalog::CatalogEntry> entry = catalog::decode_entry(lookup.value().value);
  if (!entry.ok()) return entry.status();
  return std::optional<catalog::CatalogEntry>(std::move(entry).value());
}

Result<std::vector<catalog::CatalogEntry>> list_catalog(Transaction& txn, catalog::Catalog& catalog) {
  std::vector<catalog::CatalogEntry> entries;
  KeyRange range = KeyRange::all();
  for (;;) {
    Result<VersionedTable::ScanBatch> batch = txn.scan(catalog.table(), range, 256);
    if (!batch.ok()) return batch.status();
    if (!batch.value().error.ok()) return batch.value().error;
    for (const VersionedTable::Row& row : batch.value().rows) {
      Result<catalog::CatalogEntry> entry = catalog::decode_entry(row.value);
      if (!entry.ok()) return entry.status();
      entries.push_back(std::move(entry).value());
    }
    if (!batch.value().more) break;
    range = range.resume_after(batch.value().resume_key);
  }
  std::sort(entries.begin(), entries.end(),
            [](const catalog::CatalogEntry& a, const catalog::CatalogEntry& b) { return a.object_id < b.object_id; });
  return entries;
}

}  // namespace sqlio
