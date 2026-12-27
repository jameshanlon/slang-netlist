#include "ValueTracker.hpp"

#include <algorithm>
#include <cstddef>

using namespace slang::netlist;

auto ValueTracker::getOrAddSlot(ast::ValueSymbol const &symbol) -> uint32_t {
  uint32_t index;
  if (valueToSlot.cvisit(&symbol,
                         [&index](const auto &pair) { index = pair.second; })) {
    return index;
  }

  // Claim a slot number up front so that the entry is correct as soon as it
  // is visible. If another thread wins the race, the claimed number is
  // simply never used.
  uint32_t candidate = nextSlot.fetch_add(1, std::memory_order_relaxed);
  bool inserted = valueToSlot.try_emplace_or_cvisit(
      &symbol, candidate, [&index](const auto &pair) { index = pair.second; });
  return inserted ? candidate : index;
}

void ValueTracker::addDrivers(ast::ValueSymbol const &symbol,
                              DriverBitRange bounds,
                              DriverList const &driverList, DriverUpdate mode) {
  auto index = getOrAddSlot(symbol);

  // Hold the shared lock for the whole update so that a concurrent resize
  // cannot invalidate the slot vector. Growth at least doubles it, so that
  // the exclusive lock is not taken once for every symbol in the design.
  std::shared_lock readLock(slotsMutex);
  if (index >= slots.size()) {
    readLock.unlock();
    {
      std::unique_lock writeLock(slotsMutex);
      if (index >= slots.size()) {
        auto oldSize = slots.size();
        auto newSize = std::max<size_t>(index + 1, oldSize * 2);
        slots.resize(newSize);
        for (auto i = oldSize; i < newSize; ++i) {
          slots[i] = std::make_unique<Slot>();
        }
      }
    }
    readLock.lock();
  }

  auto &slot = *slots[index];
  std::lock_guard slotLock(slot.mutex);
  slot.drivers.addDrivers(bounds, driverList, mode);
}
