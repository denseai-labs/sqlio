#ifndef SQLIO_CORE_BOUNDED_LRU_H
#define SQLIO_CORE_BOUNDED_LRU_H

#include <cstddef>
#include <functional>
#include <list>
#include <map>
#include <utility>

namespace sqlio {

// A map kept within two bounds, a count of entries and a sum of bytes
// each entry is charged when kept (M4.5-7, M6-5g): past either, the least
// recently used entries are dropped first, never the one just kept (so a
// single entry over the byte bound is kept alone). A value kept for a key
// stays until dropped: keeping another for the same key returns the first.
//
// Not thread-safe: its owner locks around every call. A pointer or
// reference it returns is valid until the next keep() (which may drop the
// entry) or the map's destruction; a value meant to outlive that is
// shared, e.g. a shared_ptr. `Order` may be transparent, so that a lookup
// by another type than Key (a view of it) copies nothing.
template <typename Key, typename Value, typename Order = std::less<Key>>
class BoundedLru {
 public:
  BoundedLru(std::size_t max_entries, std::size_t max_bytes) : max_entries_(max_entries), max_bytes_(max_bytes) {}
  BoundedLru(const BoundedLru&) = delete;
  BoundedLru& operator=(const BoundedLru&) = delete;

  // The value kept for `key`, now the most recently used; null if none.
  template <typename K>
  Value* find(const K& key) {
    const auto it = entries_.find(key);
    if (it == entries_.end()) return nullptr;
    lru_.splice(lru_.begin(), lru_, it->second.position);
    return &it->second.value;
  }

  // As find(), leaving the order of use as it is.
  template <typename K>
  Value* peek(const K& key) {
    const auto it = entries_.find(key);
    return it == entries_.end() ? nullptr : &it->second.value;
  }

  // The value kept for `key`: an earlier one if there is one (now the most
  // recently used), else `value`, charged `bytes`; then drops the least
  // recently used past the bounds. A failed insert (bad_alloc) leaves the
  // map as it was.
  Value& keep(Key key, std::size_t bytes, Value value) {
    const auto found = entries_.find(key);
    if (found != entries_.end()) {
      lru_.splice(lru_.begin(), lru_, found->second.position);
      return found->second.value;
    }
    // The list node first, so that a failed insert into the map leaves both
    // as they were.
    lru_.push_front(nullptr);
    typename Map::iterator added;
    try {
      added = entries_.emplace(std::move(key), Entry{std::move(value), bytes, lru_.begin()}).first;
    } catch (...) {
      lru_.pop_front();
      throw;
    }
    lru_.front() = &added->first;
    bytes_ += bytes;
    while (entries_.size() > 1 && (entries_.size() > max_entries_ || bytes_ > max_bytes_)) {
      const auto oldest = entries_.find(*lru_.back());
      bytes_ -= oldest->second.bytes;
      lru_.pop_back();
      entries_.erase(oldest);
    }
    return added->second.value;
  }

  std::size_t size() const noexcept { return entries_.size(); }
  std::size_t bytes() const noexcept { return bytes_; }

 private:
  struct Entry {
    Value value;
    std::size_t bytes;
    typename std::list<const Key*>::iterator position;  // in lru_
  };
  using Map = std::map<Key, Entry, Order>;

  std::size_t max_entries_;
  std::size_t max_bytes_;
  Map entries_;
  std::list<const Key*> lru_;  // keys of entries_, most recently used first
  std::size_t bytes_ = 0;      // charged by the entries kept
};

}  // namespace sqlio

#endif  // SQLIO_CORE_BOUNDED_LRU_H
