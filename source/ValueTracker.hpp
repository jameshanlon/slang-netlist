#pragma once

#include "DriverMap.hpp"

#include "netlist/NetlistNode.hpp"

#include "slang/ast/symbols/ValueSymbol.h"
#include "slang/util/ConcurrentMap.h"

#include <memory>
#include <mutex>

namespace slang::netlist {

/// The driver map of every value symbol in a design, shared by concurrent
/// writers.
///
/// Writes to distinct symbols do not contend. Reads take no locks on the
/// driver maps, so they must not overlap with writes.
class ValueTracker {

  /// A symbol's driver map and the lock serialising writes to it.
  struct Slot {
    std::mutex mutex;
    DriverMap drivers;
  };

  // Heap-allocated so that a slot stays put while the map rehashes.
  concurrent_map<const ast::ValueSymbol *, std::unique_ptr<Slot>> slots;

  auto getOrAddSlot(ast::ValueSymbol const &symbol) -> Slot &;

public:
  /// Record drivers for the given bit range of a value symbol, combining
  /// them with any already present as directed by @p mode.
  void addDrivers(ast::ValueSymbol const &symbol, DriverBitRange bounds,
                  DriverList const &driverList, DriverUpdate mode);

  /// Invoke @p onDriven with each part of a read of @p bounds of @p symbol
  /// that has drivers, and those drivers, as for DriverMap::resolveRead.
  template <typename D>
  void resolveRead(ast::ValueSymbol const &symbol, DriverBitRange bounds,
                   D &&onDriven) const {
    slots.cvisit(&symbol, [&](const auto &pair) {
      pair.second->drivers.resolveRead(bounds, onDriven, [](DriverBitRange) {});
    });
  }
};

/// Records drivers in a ValueTracker for the code that wires up ports and
/// declarations, which may only add to the drivers of a range or stand in
/// for its storage.
class DriverRecorder {
public:
  explicit DriverRecorder(ValueTracker &drivers) : drivers(drivers) {}

  /// Record @p node as the declaration-level stand-in driver for a bit
  /// range, used where a node represents the storage itself rather than a
  /// write to it. Registered before any procedural block runs, and
  /// displaced by a State node if one later covers the range.
  void addPlaceholder(ast::ValueSymbol const &symbol, DriverBitRange bounds,
                      NetlistNode *node) {
    node->placeholder = true;
    drivers.addDrivers(symbol, bounds, {DriverInfo(node, nullptr)},
                       DriverUpdate::Replace);
  }

  /// Merge @p driverList into the drivers of a bit range of @p symbol.
  void merge(ast::ValueSymbol const &symbol, DriverBitRange bounds,
             DriverList const &driverList) {
    drivers.addDrivers(symbol, bounds, driverList, DriverUpdate::Merge);
  }

private:
  ValueTracker &drivers;
};

} // namespace slang::netlist
