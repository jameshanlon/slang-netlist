#pragma once

#include "ExternalManager.hpp"

#include "netlist/DriverBitRange.hpp"

#include "slang/ast/Expression.h"
#include "slang/util/BumpAllocator.h"
#include "slang/util/IntervalMap.h"

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace slang::netlist {

class NetlistNode;

/// Information about a driver of a particular range of a symbol.
struct DriverInfo {
  NetlistNode *node;
  const ast::Expression *lsp;

  auto operator==(const DriverInfo &other) const -> bool {
    return node == other.node;
  }

  struct Hash {
    auto operator()(const DriverInfo &info) const -> size_t {
      return std::hash<const void *>()(info.node);
    }
  };
};

/// A list of AST/netlist drivers for a particular range of a symbol.
using DriverList = std::unordered_set<DriverInfo, DriverInfo::Hash>;

/// How incoming drivers combine with those already recorded for a range.
///
/// Merge and Supersede are commutative, so a range written by several
/// blocks ends up with the same driver set however the blocks are
/// interleaved. Replace is not, and is only safe before any block runs.
enum class DriverUpdate {
  /// Discard the drivers already recorded for the range.
  Replace,
  /// Union the incoming drivers with those already recorded.
  Merge,
  /// Union as for Merge, but drop the declaration placeholders that the
  /// incoming driver stands in for.
  Supersede,
};

/// The driven ranges of one value and the drivers of each.
///
/// Intervals are non-overlapping and each owns its own driver list. The map
/// owns the storage for its intervals and is independent of the AST. Clones
/// share that storage, so a map and its clones must stay on one thread.
class DriverMap {
public:
  using Handle = ExternalManager<DriverList>::Handle;
  using IntervalMapType = IntervalMap<int32_t, Handle>;
  using AllocatorType = IntervalMapType::allocator_type;

  /// Create a deep copy of this map with storage of its own.
  [[nodiscard]] auto clone() const -> DriverMap;

  /// Record @p drivers for @p bounds, combining them with any already
  /// recorded for overlapping ranges as directed by @p mode.
  void addDrivers(DriverBitRange bounds, DriverList const &drivers,
                  DriverUpdate mode);

  /// Invoke @p fn with the bounds and driver list of each interval that
  /// overlaps @p bounds, in ascending order.
  template <typename F>
  void forEachInterval(DriverBitRange bounds, F &&fn) const {
    visitFrom(find(bounds), fn);
  }

  /// Invoke @p fn with the bounds and driver list of every interval, in
  /// ascending order.
  template <typename F> void forEachInterval(F &&fn) const {
    visitFrom(begin(), fn);
  }

  /// The driven intervals, mapped to driver list handles.
  auto intervals() const -> IntervalMapType const & { return driverIntervals; }

  /// Return an iterator to all intervals that overlap the specified bounds.
  auto find(DriverBitRange bounds) const ->
      typename IntervalMapType::overlap_iterator {
    return driverIntervals.find(bounds.toPair());
  }

  /// Return an iterator to the first interval.
  auto begin() const -> typename IntervalMapType::const_iterator {
    return driverIntervals.begin();
  }

  /// Return an iterator past the last interval.
  auto end() const -> typename IntervalMapType::const_iterator {
    return driverIntervals.end();
  }

  /// Get the driver list for the specified handle.
  auto getDriverList(Handle handle) const -> DriverList const & {
    return driverLists.get(handle);
  }

  /// Check whether no range is driven.
  [[nodiscard]] auto empty() const -> bool { return driverIntervals.empty(); }

  /// Render the intervals and their driver counts for debugging output.
  [[nodiscard]] auto dump() const -> std::string;

private:
  /// Interval storage. The pool allocator refers to the bump allocator, so
  /// the pair is kept at a stable address.
  struct Storage {
    BumpAllocator bump;
    AllocatorType pool{bump};
  };

  /// Made on first use, so that an empty map allocates nothing.
  std::shared_ptr<Storage> storage;
  IntervalMapType driverIntervals;
  ExternalManager<DriverList> driverLists;

  auto allocator() -> AllocatorType &;

  auto getDriverList(Handle handle) -> DriverList & {
    return driverLists.get(handle);
  }

  auto addDriverList(DriverList const &list) -> Handle {
    auto handle = driverLists.allocate();
    driverLists.get(handle) = list;
    return handle;
  }

  void insert(DriverBitRange bounds, Handle handle) {
    driverIntervals.insert(bounds.toPair(), handle, allocator());
  }

  void erase(typename IntervalMapType::overlap_iterator it) {
    driverIntervals.erase(std::move(it), allocator());
  }

  template <typename It, typename F> void visitFrom(It it, F &fn) const {
    for (; it != end(); ++it) {
      auto itBounds = it.bounds();
      fn(DriverBitRange{itBounds.first, itBounds.second}, getDriverList(*it));
    }
  }

  /// Split the interval containing @p point so that one begins there.
  void splitAt(int32_t point);

  void stripPlaceholders(DriverBitRange bounds);
};

/// Driver maps indexed by a value's slot number.
using ValueDrivers = std::vector<DriverMap>;

} // namespace slang::netlist
