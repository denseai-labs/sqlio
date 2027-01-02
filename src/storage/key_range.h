#ifndef SQLIO_STORAGE_KEY_RANGE_H
#define SQLIO_STORAGE_KEY_RANGE_H

#include "sqlio/config.h"

#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace sqlio {

// Key range for scans: start inclusive (or exclusive after resume_after),
// end exclusive. Missing bounds are open. Keys compare as unsigned bytes.
struct KeyRange {
  std::optional<std::string> start;
  bool start_inclusive = true;
  std::optional<std::string> end;
  bool reverse = false;  // bounds stay in ascending key order in both directions

  static KeyRange all() { return KeyRange{}; }
  static KeyRange from(std::string start_key) {
    return KeyRange{std::move(start_key), true, std::nullopt};
  }
  static KeyRange before(std::string end_key) {
    return KeyRange{std::nullopt, true, std::move(end_key)};
  }
  static KeyRange between(std::string start_key, std::string end_key) {
    return KeyRange{std::move(start_key), true, std::move(end_key)};
  }

  // Strictly after the last key in scan order, including across gaps.
  KeyRange resume_after(std::string last_key) const {
    if (reverse) return KeyRange{start, start_inclusive, std::move(last_key), true};
    return KeyRange{std::move(last_key), false, end};
  }

  bool precedes(std::string_view a, std::string_view b) const {
    return reverse ? a > b : a < b;
  }

  // The map's entries within the range, as a half-open iterator range in
  // key order (whichever the direction). The same bounds for version
  // chains, staged writes and catalog rows.
  template <class Map>
  std::pair<typename Map::const_iterator, typename Map::const_iterator> bounds(const Map& map) const {
    auto first = !start ? map.begin() : start_inclusive ? map.lower_bound(*start) : map.upper_bound(*start);
    const auto last = end ? map.lower_bound(*end) : map.end();
    if (start && end && *start >= *end) first = last;
    return {first, last};
  }

  // Pass the map's entries within the range to fn, as a half-open iterator
  // range in scan order.
  template <class Map, class Fn>
  auto in_order(const Map& map, Fn fn) const {
    const auto [first, last] = bounds(map);
    if (reverse) return fn(std::make_reverse_iterator(last), std::make_reverse_iterator(first));
    return fn(first, last);
  }
};

}  // namespace sqlio

#endif  // SQLIO_STORAGE_KEY_RANGE_H
