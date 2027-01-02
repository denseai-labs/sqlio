#include "storage/index_definition_cache.h"

#include <utility>

namespace sqlio {

std::shared_ptr<const IndexDefinition> IndexDefinitionCache::find(const IndexDefinitionSource& source) {
  std::lock_guard<std::mutex> guard(mutex_);
  std::shared_ptr<const IndexDefinition>* found = entries_.find(source);
  return found != nullptr ? *found : nullptr;
}

std::shared_ptr<const IndexDefinition> IndexDefinitionCache::keep(const IndexDefinitionSource& source,
                                                                  IndexDefinition definition) {
  // Made and copied outside the lock.
  auto kept = std::make_shared<const IndexDefinition>(std::move(definition));
  Key key{source.table_sql, source.table_name, source.honours_desc, source.index_name, source.index_sql};
  const std::size_t bytes = key.table_sql.size() + key.table_name.size() + key.index_name.size() + key.index_sql.size();
  std::lock_guard<std::mutex> guard(mutex_);
  ++offered_;
  return entries_.keep(std::move(key), bytes, std::move(kept));
}

std::size_t IndexDefinitionCache::size() const {
  std::lock_guard<std::mutex> guard(mutex_);
  return entries_.size();
}

std::size_t IndexDefinitionCache::text() const {
  std::lock_guard<std::mutex> guard(mutex_);
  return entries_.bytes();
}

std::size_t IndexDefinitionCache::offered() const {
  std::lock_guard<std::mutex> guard(mutex_);
  return offered_;
}

}  // namespace sqlio
