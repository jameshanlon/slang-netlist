#include "Test.hpp"

#include <string>
#include <tuple>
#include <utility>
#include <vector>

//===----------------------------------------------------------------------===//
// Helpers
//===----------------------------------------------------------------------===//

namespace {

using Range = std::pair<int32_t, int32_t>;

/// A graph holding two variables and one interned symbol, with edges added
/// verbatim rather than through the builder so that the order in which
/// ranges arrive can be controlled exactly.
struct MergeTest {
  NetlistGraph graph;
  NetlistNode &a;
  NetlistNode &b;
  SymbolReference const *symbol;

  MergeTest() : a(addVariable("a")), b(addVariable("b")), symbol(intern("a")) {}

  auto addVariable(std::string_view name) -> NetlistNode & {
    return graph.addNode(
        std::make_unique<Variable>(std::string(name), std::string(name),
                                   TextLocation{}, DriverBitRange{0, 31}));
  }

  auto intern(std::string_view name) -> SymbolReference const * {
    return graph.symbolTable.intern(name, name, TextLocation{});
  }

  void addAnnotatedEdge(NetlistNode &source, NetlistNode &target,
                        SymbolReference const *edgeSymbol, Range range,
                        ast::EdgeKind edgeKind = ast::EdgeKind::None) {
    graph.replayEdge(source, target, edgeSymbol,
                     DriverBitRange{range.first, range.second}, edgeKind,
                     false);
  }

  void addAnnotatedEdge(Range range) { addAnnotatedEdge(a, b, symbol, range); }

  void addUnannotatedEdge() {
    graph.replayEdge(a, b, nullptr, {}, ast::EdgeKind::None, false);
  }

  /// Ranges carried by the annotated outgoing edges of @p node, in ascending
  /// order.
  auto outEdgeRanges(NetlistNode const &node) const -> std::vector<Range> {
    std::vector<Range> result;
    for (auto const &edge : node.getOutEdges()) {
      if (edge->hasSymbol()) {
        result.push_back(edge->getBounds().toPair());
      }
    }
    std::ranges::sort(result);
    return result;
  }
};

} // namespace

//===----------------------------------------------------------------------===//
// Tests
//===----------------------------------------------------------------------===//

TEST_CASE("Merge edges: contiguous ranges collapse whatever the arrival order",
          "[MergeEdges]") {
  std::vector<Range> arrival{{0, 3}, {4, 7}, {8, 11}, {16, 19}};
  std::vector<Range> const expected{{0, 11}, {16, 19}};

  // next_permutation enumerates all orderings only from the sorted one.
  std::ranges::sort(arrival);
  do {
    MergeTest test;
    for (auto range : arrival) {
      test.addAnnotatedEdge(range);
    }

    test.graph.mergeParallelEdges();

    CHECK(test.outEdgeRanges(test.a) == expected);
    CHECK(test.b.inDegree() == expected.size());
  } while (std::ranges::next_permutation(arrival).found);
}

TEST_CASE("Merge edges: overlapping ranges collapse", "[MergeEdges]") {
  MergeTest test;
  test.addAnnotatedEdge({4, 11});
  test.addAnnotatedEdge({0, 7});

  test.graph.mergeParallelEdges();

  CHECK(test.outEdgeRanges(test.a) == std::vector<Range>{{0, 11}});
}

TEST_CASE("Merge edges: edges differing in more than range are kept apart",
          "[MergeEdges]") {
  MergeTest test;

  SECTION("distinct symbols") {
    test.addAnnotatedEdge(test.a, test.b, test.symbol, {0, 3});
    test.addAnnotatedEdge(test.a, test.b, test.intern("b"), {4, 7});
  }

  SECTION("distinct edge kinds") {
    test.addAnnotatedEdge(test.a, test.b, test.symbol, {0, 3},
                          ast::EdgeKind::None);
    test.addAnnotatedEdge(test.a, test.b, test.symbol, {4, 7},
                          ast::EdgeKind::PosEdge);
  }

  test.graph.mergeParallelEdges();

  CHECK(test.outEdgeRanges(test.a) == std::vector<Range>{{0, 3}, {4, 7}});
  CHECK(test.b.inDegree() == 2);
}

TEST_CASE("Merge edges: an unannotated edge is left alone", "[MergeEdges]") {
  MergeTest test;
  test.addUnannotatedEdge();
  test.addAnnotatedEdge({0, 3});
  test.addAnnotatedEdge({4, 7});

  test.graph.mergeParallelEdges();

  // The two annotated edges collapse, the unannotated one survives.
  CHECK(test.outEdgeRanges(test.a) == std::vector<Range>{{0, 7}});
  CHECK(test.a.outDegree() == 2);
  CHECK(test.b.inDegree() == 2);
}

TEST_CASE("Merge edges: distinct targets are kept apart", "[MergeEdges]") {
  MergeTest test;
  auto &c = test.addVariable("c");
  test.addAnnotatedEdge(test.a, test.b, test.symbol, {0, 3});
  test.addAnnotatedEdge(test.a, c, test.symbol, {4, 7});

  test.graph.mergeParallelEdges();

  CHECK(test.graph.numEdges() == 2);
  CHECK(test.b.inDegree() == 1);
  CHECK(c.inDegree() == 1);
}

TEST_CASE("Merge edges: duplicate unannotated edges collapse", "[MergeEdges]") {
  MergeTest test;
  test.addUnannotatedEdge();
  test.addUnannotatedEdge();

  test.graph.mergeParallelEdges();

  CHECK(test.a.outDegree() == 1);
  CHECK(test.b.inDegree() == 1);
}

TEST_CASE("Add dependency: annotated and unannotated edges are kept apart",
          "[MergeEdges]") {
  MergeTest test;

  SECTION("unannotated first") {
    test.graph.addDependency(test.a, test.b);
    test.graph.addDependency(test.a, test.b, test.symbol, {0, 3});
  }

  SECTION("annotated first") {
    test.graph.addDependency(test.a, test.b, test.symbol, {0, 3});
    test.graph.addDependency(test.a, test.b);
  }

  CHECK(test.outEdgeRanges(test.a) == std::vector<Range>{{0, 3}});
  CHECK(test.a.outDegree() == 2);
}

TEST_CASE("Add dependency: the range is clipped to the source's bounds",
          "[MergeEdges]") {
  MergeTest test;
  auto &slice = test.graph.addNode(std::make_unique<Variable>(
      "s", "s", TextLocation{}, DriverBitRange{4, 7}));
  test.graph.addDependency(slice, test.b, test.symbol, {0, 15});

  CHECK(test.outEdgeRanges(slice) == std::vector<Range>{{4, 7}});
}

TEST_CASE("Add dependency: the edge set does not depend on insertion order",
          "[MergeEdges]") {
  SymbolReference const *other = nullptr;

  // Indices into the dependencies added by `add`, permuted below.
  std::vector<int> order{0, 1, 2, 3, 4, 5};
  auto add = [&](MergeTest &test, int index) {
    auto &g = test.graph;
    switch (index) {
    case 0:
      g.addDependency(test.a, test.b);
      break;
    case 1:
      g.addDependency(test.a, test.b, test.symbol, {0, 3});
      break;
    case 2:
      g.addDependency(test.a, test.b, test.symbol, {8, 11});
      break;
    case 3:
      g.addDependency(test.a, test.b, test.symbol, {4, 7});
      break;
    case 4:
      g.addDependency(test.a, test.b, other, {0, 3});
      break;
    default:
      g.addDependency(test.a, test.b, test.symbol, {0, 0},
                      ast::EdgeKind::PosEdge);
      break;
    }
  };

  // Each edge as (has symbol, symbol path, edge kind, range), sorted.
  using Key = std::tuple<bool, std::string, ast::EdgeKind, Range>;
  auto edgeSet = [](NetlistNode const &node) {
    std::vector<Key> result;
    for (auto const &edge : node.getOutEdges()) {
      result.emplace_back(
          edge->hasSymbol(),
          edge->hasSymbol() ? edge->getSymbol()->hierarchicalPath
                            : std::string{},
          edge->getEdgeKind(),
          edge->hasSymbol() ? edge->getBounds().toPair() : Range{});
    }
    std::ranges::sort(result);
    return result;
  };

  std::vector<Key> expected;
  do {
    MergeTest test;
    other = test.intern("b");
    for (auto index : order) {
      add(test, index);
    }
    test.graph.mergeParallelEdges();

    auto actual = edgeSet(test.a);
    if (expected.empty()) {
      expected = actual;
      // One unannotated edge, a's merged range, b, and the clock edge.
      CHECK(expected.size() == 4);
    }
    CHECK(actual == expected);
  } while (std::ranges::next_permutation(order).found);
}
