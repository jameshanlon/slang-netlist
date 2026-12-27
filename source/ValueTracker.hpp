#pragma once

#include "DriverMap.hpp"

#include "slang/ast/symbols/ValueSymbol.h"
#include "slang/util/ConcurrentMap.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

namespace slang::netlist {

/// Map value symbols to dense slot numbers for a single-threaded user, such
/// as one data flow analysis, which keeps a vector of driver maps per state
/// indexed by slot.
class SymbolSlots {
  std::unordered_map<const ast::ValueSymbol *, uint32_t> slots;
  std::vector<const ast::ValueSymbol *> symbols;

public:
  /// Get the slot of @p symbol, if it has one.
  auto find(ast::ValueSymbol const &symbol) const -> std::optional<uint32_t> {
    if (auto it = slots.find(&symbol); it != slots.end()) {
      return it->second;
    }
    return std::nullopt;
  }

  /// Get the slot of @p symbol, assigning the next free one if needed.
  auto getOrAdd(ast::ValueSymbol const &symbol) -> uint32_t {
    auto [it, inserted] =
        slots.try_emplace(&symbol, static_cast<uint32_t>(symbols.size()));
    if (inserted) {
      symbols.push_back(&symbol);
    }
    return it->second;
  }

  /// The symbols in slot order.
  auto getSymbols() const -> std::vector<const ast::ValueSymbol *> const & {
    return symbols;
  }
};

/// The driver map of every value symbol in a design, shared by concurrent
/// writers.
///
/// Writes to distinct symbols do not contend. Reads take no locks, so they
/// must not overlap with writes.
class ValueTracker {

  /// A symbol's driver map and the lock serialising writes to it.
  struct Slot {
    std::mutex mutex;
    DriverMap drivers;
  };

  // Guards the slot vector against reallocation while it is in use.
  mutable std::shared_mutex slotsMutex;

  // Heap-allocated so that a slot does not move when the vector grows.
  std::vector<std::unique_ptr<Slot>> slots;

  concurrent_map<const ast::ValueSymbol *, uint32_t> valueToSlot;

  std::atomic<uint32_t> nextSlot{0};

  auto getOrAddSlot(ast::ValueSymbol const &symbol) -> uint32_t;

public:
  /// Record drivers for the given bit range of a value symbol, combining
  /// them with any already present as directed by @p mode.
  void addDrivers(ast::ValueSymbol const &symbol, DriverBitRange bounds,
                  DriverList const &driverList, DriverUpdate mode);

  /// Invoke @p fn once per driver interval of @p symbol that overlaps @p
  /// bounds, with the interval's own bounds and its driver list.
  template <typename F>
  void forEachDriverInterval(ast::ValueSymbol const &symbol,
                             DriverBitRange bounds, F &&fn) const {
    valueToSlot.cvisit(&symbol, [&](const auto &pair) {
      auto index = pair.second;
      if (index < slots.size()) {
        slots[index]->drivers.forEachInterval(bounds, fn);
      }
    });
  }
};

} // namespace slang::netlist
