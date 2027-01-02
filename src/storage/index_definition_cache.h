#ifndef SQLIO_STORAGE_INDEX_DEFINITION_CACHE_H
#define SQLIO_STORAGE_INDEX_DEFINITION_CACHE_H

#include "core/bounded_lru.h"
#include "storage/schema.h"

#include <cstddef>
#include <memory>
#include <mutex>
#include <string>
#include <tuple>

namespace sqlio {

// What an index definition is parsed from (M6-5g): the CREATE TABLE text
// of its table, the table's name as its catalog entry gives it (automatic
// index names are matched against it), whether DESC counts (schema format
// 4), the index's name and its CREATE INDEX text (empty for an automatic
// index). Equal content parses to an equal definition, so the definition
// can be kept by it whatever the schema cookie or the catalog object.
// References only: a lookup copies no text.
struct IndexDefinitionSource {
  const std::string& table_sql;
  const std::string& table_name;
  bool honours_desc;
  const std::string& index_name;
  const std::string& index_sql;
};

// Index definitions parsed from their source, kept by it (M6-5g): a
// statement resolving a table finds each of its indexes here instead of
// parsing its CREATE INDEX text again. Only the parse is kept: the root
// page and which indexes a table has are read per resolution, in the
// transaction (ADR-0011). Only successful parses are kept (a failure is
// parsed again; such a file is not written by sqlio anyway).
//
// Bounded as the table schema cache (BoundedLru): at most kMaxEntries
// definitions and kMaxText bytes of source text. Each key holds its own
// copy of the table's CREATE TABLE text, so a table of n indexes is
// charged its text n times. Thread-safe; a definition handed out stays
// valid with its holder after it is dropped here.
class IndexDefinitionCache {
 public:
  static constexpr std::size_t kMaxEntries = 1024;
  static constexpr std::size_t kMaxText = 4 * 1024 * 1024;

  // The definition parsed from `source`, or null if none is kept.
  std::shared_ptr<const IndexDefinition> find(const IndexDefinitionSource& source);

  // Keeps `definition`, parsed from `source`; returns the definition kept
  // for it (an earlier one, if another thread kept one meanwhile).
  std::shared_ptr<const IndexDefinition> keep(const IndexDefinitionSource& source, IndexDefinition definition);

  // For tests: the definitions kept, the bytes of their sources, and how
  // many keep() calls there were (a parse each).
  std::size_t size() const;
  std::size_t text() const;
  std::size_t offered() const;

 private:
  struct Key {
    std::string table_sql;
    std::string table_name;
    bool honours_desc = true;
    std::string index_name;
    std::string index_sql;
  };
  // Orders keys and sources alike, so that a source finds its key.
  struct Order {
    using is_transparent = void;
    template <typename A, typename B>
    bool operator()(const A& a, const B& b) const {
      return std::tie(a.table_sql, a.table_name, a.honours_desc, a.index_name, a.index_sql) <
             std::tie(b.table_sql, b.table_name, b.honours_desc, b.index_name, b.index_sql);
    }
  };

  mutable std::mutex mutex_;
  BoundedLru<Key, std::shared_ptr<const IndexDefinition>, Order> entries_{kMaxEntries, kMaxText};  // under mutex_
  std::size_t offered_ = 0;                                                                         // under mutex_
};

}  // namespace sqlio

#endif  // SQLIO_STORAGE_INDEX_DEFINITION_CACHE_H
