#include "PhaseBarrier.hpp"
#include "Test.hpp"

#include <functional>
#include <string>
#include <tuple>
#include <vector>

namespace {

auto const *const design = R"(
module m;
  logic [7:0] r = 8'h0;
  logic [7:0] s = 8'h0;
endmodule
)";

/// Look up a variable of the test design by hierarchical name.
auto lookupValue(NetlistTest &test, std::string const &name)
    -> ast::ValueSymbol const & {
  test.compilation.unfreeze();
  auto const *sym = test.compilation.getRoot().lookupName(name);
  test.compilation.freeze();
  REQUIRE(sym != nullptr);
  return sym->as<ast::ValueSymbol>();
}

/// A barrier over a fresh graph, with drivers recorded for two variables of
/// the test design, `r` and `s`.
struct BarrierTest {
  ast::ValueSymbol const &r;
  ast::ValueSymbol const &s;
  ast::Expression const &lsp;
  BuilderOptions options;
  NetlistGraph graph;
  ValueTracker drivers;
  PhaseBarrier barrier;

  NetlistNode &lowDriver = addNode("d0", {0, 3});
  NetlistNode &highDriver = addNode("d1", {4, 7});
  NetlistNode &reader0 = addNode("t0", {0, 31});
  NetlistNode &reader1 = addNode("t1", {0, 31});
  NetlistNode &reader2 = addNode("t2", {0, 31});
  NetlistNode &storage = addNode("v", {0, 7});

  BarrierTest(ast::ValueSymbol const &r, ast::ValueSymbol const &s,
              bool parallel)
      : r(r), s(s), lsp(*r.getInitializer()),
        options{
        .parallel = parallel, .numThreads = 4, .parallelRValueThreshold = 0},
        barrier(graph, drivers, options,
                [this](ast::Symbol const &sym) { return symbolRef(sym); }) {
    drivers.addDrivers(r, {0, 3}, {{&lowDriver, nullptr}}, DriverUpdate::Merge);
    drivers.addDrivers(r, {4, 7}, {{&highDriver, nullptr}},
                       DriverUpdate::Merge);
    drivers.addDrivers(s, {0, 7}, {{&lowDriver, nullptr}}, DriverUpdate::Merge);
  }

  auto addNode(std::string const &name, DriverBitRange bounds)
      -> NetlistNode & {
    return graph.addNode(
        std::make_unique<Variable>(name, name, TextLocation{}, bounds));
  }

  auto symbolRef(ast::Symbol const &sym) -> SymbolReference const * {
    return graph.symbolTable.intern(sym.name, sym.getHierarchicalPath(),
                                    TextLocation{});
  }

  /// The Phase 2 work of the test: reads, a clock, a hookup, and the
  /// creation of the node the hookup connects to.
  auto items() -> std::vector<std::function<void()>> {
    auto sink = barrier.sink();
    return {
        [=, this]() mutable { sink.addRvalue(r, lsp, {0, 7}, &reader0); },
        [=, this]() mutable { sink.addRvalue(r, lsp, {2, 5}, &reader1); },
        [=, this]() mutable { sink.addRvalue(s, lsp, {0, 7}, &reader1); },
        [=, this]() mutable {
          sink.addRvalue(r, lsp, {0, 0}, &reader2, ast::EdgeKind::PosEdge);
        },
        [=, this]() mutable {
          sink.addVariableHookup(lowDriver, r, {0, 7}, symbolRef(r));
        },
        [this] { barrier.addVariableNode(r, {0, 7}, storage); },
    };
  }

  /// Run the work items as Phase 2 tasks in the given order, then resolve.
  void run(std::vector<int> const &order) {
    auto work = items();
    BuildProfile profile;
    barrier.runTasks(
        order.size(), [&](size_t i) { work[order[i]](); }, profile);
    barrier.resolve(profile);
    graph.mergeParallelEdges();
  }

  /// Every edge as (source, target, symbol, edge kind, range), sorted.
  auto edgeSet() const {
    using Key = std::tuple<std::string, std::string, std::string, ast::EdgeKind,
                           std::pair<int32_t, int32_t>>;
    std::vector<Key> result;
    for (auto const &node : graph) {
      for (auto const &edge : node->getOutEdges()) {
        result.emplace_back(
            std::string(*edge->getSourceNode().getHierarchicalPath()),
            std::string(*edge->getTargetNode().getHierarchicalPath()),
            edge->hasSymbol() ? edge->symbol->hierarchicalPath : "",
            edge->edgeKind, edge->bounds.toPair());
      }
    }
    std::ranges::sort(result);
    return result;
  }
};

} // namespace

TEST_CASE("Phase barrier: resolved edges do not depend on the order of work",
          "[PhaseBarrier]") {
  NetlistTest test(design);
  auto const &r = lookupValue(test, "m.r");
  auto const &s = lookupValue(test, "m.s");

  BarrierTest reference(r, s, /*parallel=*/false);
  reference.run({0, 1, 2, 3, 4, 5});
  auto const expected = reference.edgeSet();

  // The hookup finds the node created by a later task.
  CHECK(std::ranges::count(expected, std::string("v"), [](auto const &key) {
          return std::get<1>(key);
        }) == 1);

  std::vector<int> order{0, 1, 2, 3, 4, 5};
  do {
    for (bool parallel : {false, true}) {
      BarrierTest barrierTest(r, s, parallel);
      barrierTest.run(order);
      CHECK(barrierTest.edgeSet() == expected);
    }
  } while (std::ranges::next_permutation(order).found);
}

TEST_CASE("Phase barrier: deferred work is resolved only at the barrier",
          "[PhaseBarrier]") {
  NetlistTest test(design);
  auto const &r = lookupValue(test, "m.r");
  auto const &s = lookupValue(test, "m.s");

  for (bool parallel : {false, true}) {
    BarrierTest barrierTest(r, s, parallel);
    auto work = barrierTest.items();
    BuildProfile profile;
    barrierTest.barrier.runTasks(
        work.size(), [&](size_t i) { work[i](); }, profile);
    CHECK(barrierTest.graph.numEdges() == 0);

    barrierTest.barrier.resolve(profile);
    CHECK(barrierTest.graph.numEdges() > 0);
  }
}
