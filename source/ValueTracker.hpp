#pragma once

#include "DriverMap.hpp"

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

  /// Resolve a read of @p bounds of @p symbol against its drivers, as for
  /// DriverMap::resolveRead. The whole read is undriven if the symbol has no
  /// drivers.
  template <typename D, typename U>
  void resolveRead(ast::ValueSymbol const &symbol, DriverBitRange bounds,
                   D &&onDriven, U &&onUndriven) const {
    bool found = slots.cvisit(&symbol, [&](const auto &pair) {
      pair.second->drivers.resolveRead(bounds, onDriven, onUndriven);
    });
    if (!found) {
      onUndriven(bounds);
    }
  }
};

} // namespace slang::netlist
