#ifndef SQLIO_TRANSACTION_CATALOG_LOOKUP_H
#define SQLIO_TRANSACTION_CATALOG_LOOKUP_H

// Name lookups in the catalog inside a transaction (roadmap M4-4; owner
// decision D22): each is a point read the transaction validates at commit,
// whether the name is found or not.

#include "catalog/catalog.h"
#include "core/result.h"
#include "transaction/transaction_manager.h"

#include <optional>
#include <string_view>
#include <vector>

namespace sqlio {

// The table, index or view named `name` at the transaction's snapshot (or
// in its own catalog writes), or nullopt.
Result<std::optional<catalog::CatalogEntry>> find_in_catalog(Transaction& txn, catalog::Catalog& catalog,
                                                             std::string_view name);

// Every entry at the transaction's snapshot (and its own catalog writes),
// in object id order: sqlite_schema's order at open, then the order the
// objects were created in, which can differ from the commit order (and so
// from sqlite_schema's rowids) when two transactions create objects;
// PRAGMA index_list relies on it for indexes, which sqlio creates from M6-5. A scan the transaction validates, as any scan: a
// concurrent commit that creates, changes or drops an entry conflicts.
Result<std::vector<catalog::CatalogEntry>> list_catalog(Transaction& txn, catalog::Catalog& catalog);

}  // namespace sqlio

#endif  // SQLIO_TRANSACTION_CATALOG_LOOKUP_H
