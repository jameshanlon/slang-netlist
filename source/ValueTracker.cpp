#include "ValueTracker.hpp"

using namespace slang::netlist;

auto ValueTracker::getOrAddSlot(ast::ValueSymbol const &symbol) -> Slot & {
  Slot *slot = nullptr;
  if (slots.cvisit(&symbol,
                   [&slot](const auto &pair) { slot = pair.second.get(); })) {
    return *slot;
  }

  // If another thread adds the symbol first, the candidate is discarded.
  auto candidate = std::make_unique<Slot>();
  auto *added = candidate.get();
  bool inserted = slots.try_emplace_or_cvisit(
      &symbol, std::move(candidate),
      [&slot](const auto &pair) { slot = pair.second.get(); });
  return inserted ? *added : *slot;
}

void ValueTracker::addDrivers(ast::ValueSymbol const &symbol,
                              DriverBitRange bounds,
                              DriverList const &driverList, DriverUpdate mode) {
  auto &slot = getOrAddSlot(symbol);
  std::lock_guard slotLock(slot.mutex);
  slot.drivers.addDrivers(bounds, driverList, mode);
}
