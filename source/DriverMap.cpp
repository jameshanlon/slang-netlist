#include "DriverMap.hpp"

#include "netlist/Debug.hpp"
#include "netlist/NetlistNode.hpp"

#include "common/FormatBuffer.hpp"
#include "slang/util/Util.h"

using namespace slang::netlist;

namespace {

/// Whether a driver is the stand-in for a value's declared storage.
auto isPlaceholder(DriverInfo const &driver) -> bool {
  return driver.node != nullptr && driver.node->placeholder;
}

} // namespace

void DriverMap::makeUnique() {
  if (!contents) {
    contents = std::make_shared<Contents>(std::make_shared<Storage>());
    return;
  }
  if (contents.use_count() == 1) {
    return;
  }
  auto unique = std::make_shared<Contents>(contents->storage);
  unique->intervals = contents->intervals.clone(unique->storage->pool);
  unique->lists = contents->lists.clone();
  contents = std::move(unique);
}

void DriverMap::merge(DriverMap const &other) {
  // Maps that share contents already hold the same drivers, and an empty map
  // merges to a copy of the other.
  if (contents == other.contents) {
    return;
  }
  if (empty()) {
    *this = other;
    return;
  }
  other.forEachInterval([&](DriverBitRange bounds, DriverList const &drivers) {
    addDrivers(bounds, drivers, DriverUpdate::Merge);
  });
}

void DriverMap::splitAt(int32_t point) {
  auto it = find(DriverBitRange{point, point});
  if (it == end() || it.bounds().first == point) {
    return;
  }
  auto [lower, upper] = it.bounds();
  auto handle = *it;
  erase(it);
  insert(DriverBitRange{lower, point - 1}, handle);
  insert(DriverBitRange{point, upper}, addDriverList(getDriverList(handle)));
}

/// Drop the declaration placeholder from every interval overlapping @p
/// bounds.
///
/// Each interval owns its driver list, so the lists can be edited in place
/// without disturbing ranges the caller never named or the walk itself.
void DriverMap::stripPlaceholders(DriverBitRange bounds) {
  for (auto it = find(bounds); it != end(); ++it) {
    std::erase_if(getDriverList(*it), isPlaceholder);
  }
}

void DriverMap::addDrivers(DriverBitRange bounds, DriverList const &drivers,
                           DriverUpdate mode) {

  makeUnique();

  bool const replace = mode == DriverUpdate::Replace;

  // Fold the incoming drivers into an existing list.
  auto combine = [&](DriverList &target) {
    target.insert(drivers.begin(), drivers.end());
  };

  // Normalize to ascending order so that IntervalMap insertions and the
  // bounds-adjustment arithmetic below (bounds.left = ...) work correctly
  // regardless of how the SV range was declared ([hi:lo] vs [lo:hi]).
  bounds = DriverBitRange{bounds.lower(), bounds.upper()};

  DEBUG_PRINT("Add driver range {}\n", toString(bounds));

  // A superseding driver stands in for the declaration placeholder, so
  // drop that first and then fold the driver in as an ordinary merge. The
  // map is split at the edges of the range beforehand, so that only the
  // placeholders inside it are dropped.
  if (mode == DriverUpdate::Supersede) {
    splitAt(bounds.lower());
    splitAt(bounds.upper() + 1);
    stripPlaceholders(bounds);
  }

  // Build the list for a range that @p handle currently covers: the
  // incoming drivers on their own when replacing, otherwise those drivers
  // combined with the ones already recorded there.
  auto derive = [&](Handle handle) {
    auto newHandle = replace ? contents->lists.allocate()
                             : addDriverList(getDriverList(handle));
    combine(getDriverList(newHandle));
    return newHandle;
  };

  for (auto it = find(bounds); it != end();) {
    DEBUG_PRINT("Examining existing definition {}\n", toString(it.bounds()));

    auto itBounds = it.bounds();
    auto existingHandle = *it;

    // Matching intervals: add driver to existing entry.
    if (ConstantRange(itBounds) == bounds) {
      auto &existingDrivers = getDriverList(existingHandle);
      if (replace) {
        existingDrivers.clear();
        existingDrivers.insert(drivers.begin(), drivers.end());
        DEBUG_PRINT("Replaced existing definition\n");
      } else {
        combine(existingDrivers);
        DEBUG_PRINT("Added to existing definition\n");
      }
      DEBUG_PRINT("{}\n", dump());
      return;
    }

    // An existing entry completely contains the new bounds, so split the
    // existing entry to create an interval for the new driver.
    //  Existing entry:    [---------------]
    //  New bounds:           [-------]
    if (ConstantRange(itBounds).contains(bounds)) {
      erase(it);

      // Left part.
      bool reusedHandle = false;
      if (itBounds.first < bounds.lower()) {
        auto newBounds = DriverBitRange{itBounds.first, bounds.lower() - 1};
        insert(newBounds, existingHandle);
        reusedHandle = true;
        DEBUG_PRINT("Split left {}\n", toString(newBounds));
      }

      // Right part. Every interval owns its own driver list, so the
      // second remainder gets a copy rather than aliasing the first: a
      // later write to one half must not free or rewrite the other's
      // drivers.
      if (itBounds.second > bounds.upper()) {
        auto rightHandle = reusedHandle
                               ? addDriverList(getDriverList(existingHandle))
                               : existingHandle;
        auto newBounds = DriverBitRange{bounds.upper() + 1, itBounds.second};
        insert(newBounds, rightHandle);
        DEBUG_PRINT("Split right {}\n", toString(newBounds));
      }

      // Middle part (with new driver).
      DEBUG_PRINT("Inserting new definition {}\n", toString(bounds));
      insert(bounds, derive(existingHandle));

      // No more intervals to compare against.
      DEBUG_PRINT("{}\n", dump());
      return;
    }

    // The new bounds completely contains an existing entry.
    // Replace: delete that entry.
    // Otherwise: add new driver to that entry.
    //   Existing entry:    [-------]
    //   New bounds:     [---------------]
    if (bounds.contains(ConstantRange(itBounds))) {

      if (replace) {
        erase(it);
        contents->lists.erase(existingHandle);
        it = find(bounds);
        DEBUG_PRINT("Erased existing definition\n");
        continue;
      }

      // Add the new driver to the existing entry and extend the interval
      // down to the start of the new bounds.
      combine(getDriverList(*it));
      DEBUG_PRINT("Merged with existing definition\n");

      // Left part.
      if (itBounds.first > bounds.lower()) {
        auto newBounds = DriverBitRange{bounds.lower(), itBounds.first - 1};
        insert(newBounds, addDriverList(drivers));
        DEBUG_PRINT("Split left {}\n", toString(newBounds));
      }

      // Adjust the bounds to continue searching for overlaps.
      bounds.left = itBounds.second + 1;
      if (bounds.left > bounds.right) {
        // Range fully consumed; nothing left to insert.
        DEBUG_PRINT("{}\n", dump());
        return;
      }
      it = find(bounds);
      continue;
    }

    // Existing entry left-overlaps new bounds.
    //   Existing entry:  [-------]
    //   New bounds:           [-------]
    if (itBounds.first <= bounds.lower() && itBounds.second >= bounds.lower()) {
      erase(it);

      // Left part.
      SLANG_ASSERT(itBounds.first < bounds.lower());
      auto newBounds = DriverBitRange{itBounds.first, bounds.lower() - 1};
      insert(newBounds, existingHandle);
      DEBUG_PRINT("Split left {}\n", toString(newBounds));

      // Overlapping part (with new driver).
      auto overlapBounds = DriverBitRange{bounds.lower(), itBounds.second};
      insert(overlapBounds, derive(existingHandle));
      DEBUG_PRINT("Inserting new definition {}\n", toString(overlapBounds));

      // Adjust the bounds to continue searching for overlaps.
      bounds.left = itBounds.second + 1;
      if (bounds.left > bounds.right) {
        // Range fully consumed; nothing left to insert.
        DEBUG_PRINT("{}\n", dump());
        return;
      }
      it = find(bounds);
      continue;
    }

    // Existing entry right-overlaps new bounds.
    //   Existing entry:         [-------]
    //   New bounds:        [-------]
    if (itBounds.first <= bounds.upper() && itBounds.second >= bounds.upper()) {
      erase(it);

      auto leftHandle = addDriverList(drivers);

      if (replace) {
        // Left part (new drivers).
        insert(bounds, leftHandle);
        DEBUG_PRINT("Inserting new definition {}\n", toString(bounds));

      } else {

        // Left part (new drivers).
        auto leftBounds = DriverBitRange{bounds.lower(), itBounds.first - 1};
        insert(leftBounds, leftHandle);
        DEBUG_PRINT("Inserting new definition {}\n", toString(leftBounds));

        // Middle part (existing + new drivers).
        auto middleBounds = DriverBitRange{itBounds.first, bounds.upper()};
        insert(middleBounds, derive(existingHandle));
        DEBUG_PRINT("Inserting new definition {}\n", toString(middleBounds));
      }

      // Right part (existing drivers).
      SLANG_ASSERT(itBounds.second > bounds.upper());
      auto newBounds = DriverBitRange{bounds.upper() + 1, itBounds.second};
      insert(newBounds, existingHandle);
      DEBUG_PRINT("Split right {}\n", toString(newBounds));

      // No more overlaps possible, so exit here.
      return;
    }

    // Skip interval.
    ++it;
  }

  // Insert the new driver interval (or what remains of it).
  insert(bounds, addDriverList(drivers));
  DEBUG_PRINT("Inserting new definition {}\n", toString(bounds));
  DEBUG_PRINT("{}\n", dump());
}

auto DriverMap::dump() const -> std::string {
  FormatBuffer out;
  for (auto it = begin(); it != end(); it++) {
    out.format("{} {} drivers\n", toString(it.bounds()),
               getDriverList(*it).size());
  }
  return out.str();
}
