#include "DriverMap.hpp"

#include "netlist/DriverBitRange.hpp"
#include "netlist/NetlistNode.hpp"

#include <array>
#include <catch2/catch_test_macros.hpp>
#include <ostream>
#include <set>
#include <vector>

using namespace slang;
using namespace slang::netlist;

namespace {

/// Drivers are named by index; driver 0 is a declaration placeholder.
constexpr int P = 0;
constexpr int A = 1;
constexpr int B = 2;
constexpr int C = 3;

using Ids = std::set<int>;

/// A write of drivers to a range, given as (left, right).
struct Write {
  std::pair<int32_t, int32_t> range;
  Ids drivers;
  DriverUpdate mode;
};

/// An expected interval, given as (lower, upper).
struct Interval {
  std::pair<int32_t, int32_t> bounds;
  Ids drivers;

  auto operator==(Interval const &) const -> bool = default;

  friend auto operator<<(std::ostream &os, Interval const &interval)
      -> std::ostream & {
    os << "[" << interval.bounds.first << ":" << interval.bounds.second << "]{";
    for (auto id : interval.drivers) {
      os << " " << id;
    }
    return os << " }";
  }
};

struct Fixture {
  std::array<Merge, 4> nodes;

  Fixture() { nodes[P].placeholder = true; }

  auto toList(Ids const &ids) -> DriverList {
    DriverList list;
    for (auto id : ids) {
      list.insert(DriverInfo{&nodes[id], nullptr});
    }
    return list;
  }

  auto toId(NetlistNode const *node) const -> int {
    for (size_t i = 0; i < nodes.size(); ++i) {
      if (&nodes[i] == node) {
        return static_cast<int>(i);
      }
    }
    FAIL("unknown driver");
    return -1;
  }

  void apply(DriverMap &map, Write const &write) {
    map.addDrivers(DriverBitRange(write.range.first, write.range.second),
                   toList(write.drivers), write.mode);
  }

  /// The map's contents, with abutting intervals that have the same drivers
  /// joined, so that only the drivers of each bit are compared.
  auto snapshot(DriverMap const &map) const -> std::vector<Interval> {
    std::vector<Interval> result;
    map.forEachInterval([&](DriverBitRange bounds, DriverList const &list) {
      Ids ids;
      for (auto const &driver : list) {
        ids.insert(toId(driver.node));
      }
      if (!result.empty() &&
          result.back().bounds.second + 1 == bounds.lower() &&
          result.back().drivers == ids) {
        result.back().bounds.second = bounds.upper();
      } else {
        result.push_back({bounds.toPair(), ids});
      }
    });
    return result;
  }
};

struct AddCase {
  char const *name;
  std::vector<Write> existing;
  Write write;
  std::vector<Interval> expected;
};

constexpr auto R = DriverUpdate::Replace;
constexpr auto M = DriverUpdate::Merge;
constexpr auto S = DriverUpdate::Supersede;

} // namespace

TEST_CASE("DriverMap addDrivers", "[DriverMap]") {
  std::vector<AddCase> const cases = {
      {"into an empty map", {}, {{7, 0}, {A}, R}, {{{0, 7}, {A}}}},
      {"same range, replace",
       {{{7, 0}, {A}, R}},
       {{7, 0}, {B}, R},
       {{{0, 7}, {B}}}},
      {"same range, merge",
       {{{7, 0}, {A}, R}},
       {{7, 0}, {B}, M},
       {{{0, 7}, {A, B}}}},
      {"inside an existing range, replace",
       {{{7, 0}, {A}, R}},
       {{4, 2}, {B}, R},
       {{{0, 1}, {A}}, {{2, 4}, {B}}, {{5, 7}, {A}}}},
      {"inside an existing range, merge",
       {{{7, 0}, {A}, R}},
       {{4, 2}, {B}, M},
       {{{0, 1}, {A}}, {{2, 4}, {A, B}}, {{5, 7}, {A}}}},
      {"inside an existing range, sharing its lower edge",
       {{{7, 0}, {A}, R}},
       {{3, 0}, {B}, M},
       {{{0, 3}, {A, B}}, {{4, 7}, {A}}}},
      {"inside an existing range, sharing its upper edge",
       {{{7, 0}, {A}, R}},
       {{7, 4}, {B}, R},
       {{{0, 3}, {A}}, {{4, 7}, {B}}}},
      {"covering an existing range, replace",
       {{{4, 2}, {A}, R}},
       {{7, 0}, {B}, R},
       {{{0, 7}, {B}}}},
      {"covering an existing range, merge",
       {{{4, 2}, {A}, R}},
       {{7, 0}, {B}, M},
       {{{0, 1}, {B}}, {{2, 4}, {A, B}}, {{5, 7}, {B}}}},
      {"covering an existing range, sharing its upper edge",
       {{{7, 4}, {A}, R}},
       {{7, 0}, {B}, M},
       {{{0, 3}, {B}}, {{4, 7}, {A, B}}}},
      {"covering an existing range, sharing its lower edge",
       {{{3, 0}, {A}, R}},
       {{7, 0}, {B}, R},
       {{{0, 7}, {B}}}},
      {"overlapping the top of an existing range, replace",
       {{{4, 0}, {A}, R}},
       {{7, 3}, {B}, R},
       {{{0, 2}, {A}}, {{3, 7}, {B}}}},
      {"overlapping the top of an existing range, merge",
       {{{4, 0}, {A}, R}},
       {{7, 3}, {B}, M},
       {{{0, 2}, {A}}, {{3, 4}, {A, B}}, {{5, 7}, {B}}}},
      {"overlapping the bottom of an existing range, replace",
       {{{7, 3}, {A}, R}},
       {{4, 0}, {B}, R},
       {{{0, 4}, {B}}, {{5, 7}, {A}}}},
      {"overlapping the bottom of an existing range, merge",
       {{{7, 3}, {A}, R}},
       {{4, 0}, {B}, M},
       {{{0, 2}, {B}}, {{3, 4}, {A, B}}, {{5, 7}, {A}}}},
      {"spanning separated ranges, merge",
       {{{1, 0}, {A}, R}, {{5, 4}, {B}, R}},
       {{7, 0}, {C}, M},
       {{{0, 1}, {A, C}}, {{2, 3}, {C}}, {{4, 5}, {B, C}}, {{6, 7}, {C}}}},
      {"spanning separated ranges, replace",
       {{{1, 0}, {A}, R}, {{5, 4}, {B}, R}},
       {{7, 1}, {C}, R},
       {{{0, 0}, {A}}, {{1, 7}, {C}}}},
      {"with ascending bounds",
       {{{7, 0}, {A}, R}},
       {{0, 3}, {B}, R},
       {{{0, 3}, {B}}, {{4, 7}, {A}}}},
      {"superseding a placeholder",
       {{{7, 0}, {P}, R}},
       {{7, 0}, {A}, S},
       {{{0, 7}, {A}}}},
      {"superseding a placeholder keeps other drivers",
       {{{7, 0}, {P}, R}, {{7, 0}, {A}, M}},
       {{7, 0}, {B}, S},
       {{{0, 7}, {A, B}}}},
      {"superseding part of a placeholder",
       {{{7, 0}, {P}, R}},
       {{3, 0}, {A}, S},
       {{{0, 3}, {A}}, {{4, 7}, {P}}}},
      {"merging leaves a placeholder in place",
       {{{7, 0}, {P}, R}},
       {{7, 0}, {A}, M},
       {{{0, 7}, {P, A}}}},
      {"replacing one half of a split range",
       {{{7, 0}, {A}, R}, {{3, 3}, {B}, R}},
       {{2, 0}, {C}, R},
       {{{0, 2}, {C}}, {{3, 3}, {B}}, {{4, 7}, {A}}}},
      {"merging into one half of a split range",
       {{{7, 0}, {A}, R}, {{3, 3}, {B}, R}},
       {{7, 4}, {C}, M},
       {{{0, 2}, {A}}, {{3, 3}, {B}}, {{4, 7}, {A, C}}}},
      {"replacing every part of a split range",
       {{{7, 0}, {A}, R}, {{3, 3}, {B}, R}},
       {{7, 0}, {C}, R},
       {{{0, 7}, {C}}}},
      {"overlapping one half of a split range",
       {{{7, 0}, {A}, R}, {{3, 3}, {B}, R}},
       {{5, 2}, {C}, R},
       {{{0, 1}, {A}}, {{2, 5}, {C}}, {{6, 7}, {A}}}},
  };

  for (auto const &c : cases) {
    DYNAMIC_SECTION(c.name) {
      Fixture fixture;
      DriverMap map;
      for (auto const &write : c.existing) {
        fixture.apply(map, write);
      }
      fixture.apply(map, c.write);
      CHECK(fixture.snapshot(map) == c.expected);
    }
  }
}

TEST_CASE("DriverMap starts empty", "[DriverMap]") {
  DriverMap map;
  CHECK(map.empty());
}

TEST_CASE("DriverMap forEachInterval visits only overlapping intervals",
          "[DriverMap]") {
  Fixture fixture;
  DriverMap map;
  fixture.apply(map, {{3, 0}, {A}, R});
  fixture.apply(map, {{7, 4}, {B}, R});
  fixture.apply(map, {{11, 8}, {C}, R});

  std::vector<std::pair<int32_t, int32_t>> visited;
  map.forEachInterval(DriverBitRange(5, 2),
                      [&](DriverBitRange bounds, DriverList const &) {
                        visited.push_back(bounds.toPair());
                      });
  CHECK(visited == std::vector<std::pair<int32_t, int32_t>>{{0, 3}, {4, 7}});
}

TEST_CASE("DriverMap copy is independent", "[DriverMap]") {
  Fixture fixture;
  DriverMap map;
  fixture.apply(map, {{7, 0}, {A}, R});

  auto copy = map;
  fixture.apply(map, {{3, 0}, {B}, R});
  fixture.apply(copy, {{7, 4}, {C}, M});

  CHECK(fixture.snapshot(map) ==
        std::vector<Interval>{{{0, 3}, {B}}, {{4, 7}, {A}}});
  CHECK(fixture.snapshot(copy) ==
        std::vector<Interval>{{{0, 3}, {A}}, {{4, 7}, {A, C}}});
}

TEST_CASE("DriverMap merge unions the drivers of each range", "[DriverMap]") {
  Fixture fixture;
  DriverMap map;
  fixture.apply(map, {{7, 0}, {A}, R});
  auto other = map;
  fixture.apply(other, {{3, 0}, {B}, R});

  map.merge(other);
  CHECK(fixture.snapshot(map) ==
        std::vector<Interval>{{{0, 3}, {A, B}}, {{4, 7}, {A}}});
  CHECK(fixture.snapshot(other) ==
        std::vector<Interval>{{{0, 3}, {B}}, {{4, 7}, {A}}});
}

TEST_CASE("DriverMap merge with an unwritten copy leaves it unchanged",
          "[DriverMap]") {
  Fixture fixture;
  DriverMap map;
  fixture.apply(map, {{7, 0}, {A}, R});
  auto copy = map;

  map.merge(copy);
  CHECK(fixture.snapshot(map) == std::vector<Interval>{{{0, 7}, {A}}});
}

TEST_CASE("DriverMap merge into an empty map copies the other", "[DriverMap]") {
  Fixture fixture;
  DriverMap other;
  fixture.apply(other, {{7, 0}, {A}, R});

  DriverMap map;
  map.merge(other);
  fixture.apply(other, {{3, 0}, {B}, R});
  CHECK(fixture.snapshot(map) == std::vector<Interval>{{{0, 7}, {A}}});
}

namespace {

/// One step of resolving a read: a driven part with its drivers, or an
/// undriven part with none.
struct ReadPart {
  std::pair<int32_t, int32_t> bounds;
  bool driven;
  Ids drivers;

  auto operator==(ReadPart const &) const -> bool = default;

  friend auto operator<<(std::ostream &os, ReadPart const &part)
      -> std::ostream & {
    os << (part.driven ? "driven" : "undriven") << "[" << part.bounds.first
       << ":" << part.bounds.second << "]{";
    for (auto id : part.drivers) {
      os << " " << id;
    }
    return os << " }";
  }
};

struct ReadCase {
  char const *name;
  std::vector<Write> existing;
  std::pair<int32_t, int32_t> read;
  std::vector<ReadPart> expected;
};

} // namespace

TEST_CASE("DriverMap resolveRead", "[DriverMap]") {
  std::vector<ReadCase> const cases = {
      {"from an empty map", {}, {7, 0}, {{{0, 7}, false, {}}}},
      {"inside a definition",
       {{{7, 0}, {A}, R}},
       {5, 2},
       {{{2, 5}, true, {A}}}},
      {"covering a definition",
       {{{5, 2}, {A}, R}},
       {7, 0},
       {{{0, 1}, false, {}}, {{2, 5}, true, {A}}, {{6, 7}, false, {}}}},
      {"overlapping the bottom of a definition",
       {{{5, 2}, {A}, R}},
       {7, 4},
       {{{4, 5}, true, {A}}, {{6, 7}, false, {}}}},
      {"overlapping the top of a definition",
       {{{5, 2}, {A}, R}},
       {3, 0},
       {{{0, 1}, false, {}}, {{2, 3}, true, {A}}}},
      {"disjoint from a definition",
       {{{7, 4}, {A}, R}},
       {3, 0},
       {{{0, 3}, false, {}}}},
      {"spanning several definitions",
       {{{1, 0}, {A}, R}, {{3, 2}, {B}, R}, {{7, 6}, {C}, R}},
       {7, 0},
       {{{0, 1}, true, {A}},
        {{2, 3}, true, {B}},
        {{4, 5}, false, {}},
        {{6, 7}, true, {C}}}},
      {"with ascending bounds",
       {{{5, 2}, {A}, R}},
       {0, 3},
       {{{0, 1}, false, {}}, {{2, 3}, true, {A}}}},
  };

  for (auto const &c : cases) {
    DYNAMIC_SECTION(c.name) {
      Fixture fixture;
      DriverMap map;
      for (auto const &write : c.existing) {
        fixture.apply(map, write);
      }
      std::vector<ReadPart> parts;
      map.resolveRead(
          DriverBitRange(c.read.first, c.read.second),
          [&](DriverBitRange bounds, DriverList const &list) {
            Ids ids;
            for (auto const &driver : list) {
              ids.insert(fixture.toId(driver.node));
            }
            parts.push_back({bounds.toPair(), true, ids});
          },
          [&](DriverBitRange bounds) {
            parts.push_back({bounds.toPair(), false, {}});
          });
      CHECK(parts == c.expected);
    }
  }
}
