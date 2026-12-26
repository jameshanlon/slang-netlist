#pragma once

#include "slang/util/BumpAllocator.h"
#include "slang/util/IntervalMap.h"

namespace slang::netlist {

/// Utility class for working with IntervalMaps.
struct IntervalMapUtils {

  template <typename TKey, typename TValue, uint32_t N>
  static void
  subtractSingle(IntervalMap<TKey, TValue, N> &result,
                 std::pair<TKey, TKey> const &interval, TValue const &value,
                 IntervalMap<TKey, TValue, N> const &second,
                 IntervalMap<TKey, TValue, N>::allocator_type &alloc) {
    TKey start = interval.first;
    TKey end = interval.second;
    TKey current = start;

    // Intervals in the second map are sorted by start, so stop once the
    // interval is consumed or the remaining ones start beyond it.
    for (auto it = second.begin(); it != second.end() && current <= end; ++it) {
      auto rbounds = it.bounds();

      if (rbounds.second < current) {
        // Right interval ends before the remaining range.
        continue;
      }

      if (rbounds.first > end) {
        // Right interval and all later ones start after the range.
        break;
      }

      if (rbounds.first > current) {
        // Keep the gap before the right interval.
        result.unionWith(current, rbounds.first - 1, value, alloc);
      }

      // Skip past the right interval.
      current = rbounds.second + 1;
    }

    if (current <= end) {
      result.unionWith(current, end, value, alloc);
    }
  }

  /// Construct the difference between two IntervalMaps.
  template <typename TKey, typename TValue, uint32_t N>
  static auto difference(IntervalMap<TKey, TValue, N> const &first,
                         IntervalMap<TKey, TValue, N> const &second,
                         IntervalMap<TKey, TValue, N>::allocator_type &alloc)
      -> IntervalMap<TKey, TValue, N> {

    if (second.empty()) {
      // If the second map is empty, return the first map.
      return first.clone(alloc);
    }

    IntervalMap<TKey, TValue, N> result;

    for (auto it = first.begin(); it != first.end(); ++it) {
      subtractSingle(result, it.bounds(), *it, second, alloc);
    }

    return result;
  }
};

} // namespace slang::netlist
