#include "NetlistBuilder.hpp"
#include "BitSliceList.hpp"
#include "DataFlowAnalysis.hpp"
#include "common/Wildcard.hpp"

#include "common/Utilities.hpp"

#include "slang/ast/EvalContext.h"
#include "slang/ast/HierarchicalReference.h"
#include "slang/ast/TimingControl.h"
#include "slang/ast/ValuePath.h"
#include "slang/ast/expressions/MiscExpressions.h"
#include "slang/ast/symbols/BlockSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"

#include "slang/util/FlatMap.h"

#include <atomic>
#include <cstdint>

namespace slang::netlist {

namespace {

/// Thread-local cache mapping AST symbols to their interned
/// SymbolReference pointer. Populated lazily by toSymbolRef() to avoid
/// repeated hierarchicalPath string construction and SymbolTable lookups.
///
/// A Symbol address is only meaningful while its Compilation lives, so
/// entries are tagged with the generation of the build that produced
/// them and dropped on first use by a later build.
struct SymbolRefCache {
  uint64_t generation = 0;
  flat_hash_map<const ast::Symbol *, SymbolReference const *> entries;
};

thread_local SymbolRefCache symbolRefCache;

/// Source of build generations. Starts at zero, so the first build takes
/// a generation that no freshly constructed cache can match.
std::atomic<uint64_t> buildGenerationCounter{0};

} // namespace

void NetlistBuilder::beginBuildGeneration() {
  buildGeneration.store(
      buildGenerationCounter.fetch_add(1, std::memory_order_relaxed) + 1,
      std::memory_order_relaxed);
}

NetlistBuilder::NetlistBuilder(ast::Compilation &compilation,
                               analysis::AnalysisManager &analysisManager,
                               NetlistGraph &graph, BuilderOptions options)
    : compilation(compilation), analysisManager(analysisManager), graph(graph),
      options(options) {
  NetlistNode::nextID.store(1, std::memory_order_relaxed);
}

auto NetlistBuilder::toTextLocation(SourceLocation loc) const -> TextLocation {
  if (loc.buffer() == SourceLocation::NoLocation.buffer()) {
    return {};
  }
  auto &sm = *compilation.getSourceManager();
  auto fileIdx = graph.fileTable.addFile(sm.getFileName(loc));
  return {fileIdx, sm.getLineNumber(loc), sm.getColumnNumber(loc), loc};
}

auto NetlistBuilder::toSymbolRef(ast::Symbol const &sym) const
    -> SymbolReference const * {
  auto generation = buildGeneration.load(std::memory_order_relaxed);
  if (symbolRefCache.generation != generation) {
    symbolRefCache.entries.clear();
    symbolRefCache.generation = generation;
  }
  auto it = symbolRefCache.entries.find(&sym);
  if (it != symbolRefCache.entries.end()) {
    return it->second;
  }
  auto const *ref = graph.symbolTable.intern(
      sym.name, sym.getHierarchicalPath(), toTextLocation(sym.location));
  symbolRefCache.entries.emplace(&sym, ref);
  return ref;
}

void NetlistBuilder::build(const ast::Symbol &root) {
  // Entries cached by a prior build() key on Symbol addresses that a
  // since-destroyed Compilation may have released, so tag this build with
  // a fresh generation and let each thread drop its stale entries lazily.
  beginBuildGeneration();
  pipeline.run(root);
}

void NetlistBuilder::finalize() { pipeline.finalize(); }

auto NetlistBuilder::getDriverPathName(ast::ValueSymbol const &symbol,
                                       analysis::ValueDriver const &driver)
    -> std::string {
  ast::EvalContext evalContext(symbol);
  return driver.path.toString(evalContext);
}

auto NetlistBuilder::collectSensitivity(
    ast::ProceduralBlockSymbol const &symbol) -> Sensitivity {
  Sensitivity result;

  if (symbol.procedureKind != ast::ProceduralBlockKind::AlwaysFF &&
      symbol.procedureKind != ast::ProceduralBlockKind::Always) {
    return result;
  }

  if (symbol.getBody().kind == ast::StatementKind::Block) {
    auto const &block = symbol.getBody().as<ast::BlockStatement>();
    if (block.blockKind == ast::StatementBlockKind::Sequential &&
        block.body.kind == ast::StatementKind::ConcurrentAssertion) {
      return result;
    }
  }

  if (symbol.getBody().kind != ast::StatementKind::Timed) {
    return result;
  }

  auto const &timing = symbol.getBody().as<ast::TimedStatement>().timing;

  bool sawCombEvent = false;

  auto recordEvent = [&](ast::SignalEventControl const &sec) {
    // Any unqualified event (`always @(x or y)`) demotes the block to
    // combinational.
    if (sec.edge == ast::EdgeKind::None) {
      sawCombEvent = true;
      return;
    }

    result.isSequential = true;

    // Record each signal over the bits its longest static prefix selects,
    // so an element select or member access covers only its own part of a
    // vector or structure.
    ast::EvalContext evalCtx(symbol);
    auto record = [&](ast::ValuePath const &path, ast::EdgeKind edgeKind) {
      auto const *rootSymbol = path.rootSymbol();
      if (rootSymbol == nullptr || path.lsp == nullptr ||
          rootSymbol->getType().getSelectableWidth() == 0) {
        return;
      }
      result.signals.push_back(
          {rootSymbol, path.lsp, DriverBitRange(path.lspBounds), edgeKind});
    };

    // An event expression that selects no signal, such as `clk & en`, names
    // no clock to wire up, but still leaves the block edge-triggered.
    record(ast::ValuePath(sec.expr, evalCtx), sec.edge);

    // An `iff` condition gates whether the edge is taken rather than being a
    // clock itself, so everything it reads is a plain data dependency.
    if (sec.iffCondition != nullptr) {
      ast::ValuePath::visitPaths(*sec.iffCondition, evalCtx,
                                 [&](ast::ValuePath const &path) {
                                   record(path, ast::EdgeKind::None);
                                 });
    }
  };

  if (timing.kind == ast::TimingControlKind::SignalEvent) {
    recordEvent(timing.as<ast::SignalEventControl>());
  } else if (timing.kind == ast::TimingControlKind::EventList) {
    for (auto const *e : timing.as<ast::EventListControl>().events) {
      recordEvent(e->as<ast::SignalEventControl>());
    }
  }

  if (sawCombEvent) {
    return {};
  }
  return result;
}

void NetlistBuilder::_resolveInterfaceRef(
    BumpAllocator &alloc, std::vector<InterfaceVarBounds> &result,
    ast::EvalContext &evalCtx, ast::ModportPortSymbol const &symbol,
    ast::Expression const &prefixExpr) {

  DEBUG_PRINT("Resolving interface references for symbol {} {} loc={}\n",
              toString(symbol.kind), symbol.name,
              Utilities::locationStr(compilation, symbol.location));

  // Visit all LSPs in the connection expression.
  ast::ValuePath prefixPath(prefixExpr, evalCtx);
  prefixPath.expandIndirectRefs(
      alloc, evalCtx, [&](const ast::ValuePath &path) -> void {
        if (path.empty() || !path.lsp) {
          return;
        }
        auto const *rootSymbol = path.rootSymbol();
        if (rootSymbol == nullptr) {
          return;
        }
        auto const &symbol = *rootSymbol;
        auto bounds = path.lspBounds;
        auto const &lsp = *path.lsp;

        DEBUG_PRINT("Resolved LSP in modport connection expression: "
                    "{} {} bounds={} loc={}\n",
                    toString(symbol.kind), symbol.name, toString(bounds),
                    Utilities::locationStr(compilation, symbol.location));

        if (symbol.kind == ast::SymbolKind::Variable) {
          // This is an interface variable, so add it to the result.
          result.emplace_back(symbol.as<ast::VariableSymbol>(),
                              DriverBitRange(bounds));

        } else if (symbol.kind == ast::SymbolKind::ModportPort) {
          // Recurse to follow a nested modport connection.
          _resolveInterfaceRef(alloc, result, evalCtx,
                               symbol.as<ast::ModportPortSymbol>(), lsp);
        } else {
          // The symbol is not an interface variable or modport port — it is
          // likely a parameter or genvar used as an array index in the access
          // expression.  LSPVisitor visits both the array value and the
          // selector, so index symbols reach this callback.  They are not
          // interface signals and should be ignored.
          DEBUG_PRINT("Ignoring non-interface symbol of kind {}\n",
                      toString(symbol.kind));
        }
      });
}

auto NetlistBuilder::resolveInterfaceRef(ast::EvalContext &evalCtx,
                                         ast::ModportPortSymbol const &symbol,
                                         ast::Expression const &lsp)
    -> std::vector<InterfaceVarBounds> {

  // This method translates references to modport ports found in
  // in expressions via their connection expressions, to follow modport
  // connections back to the base interface. The underlying interface variable
  // symbol and its access bounds can then be resolved, allowing inputs to be
  // matched with outputs and vice versa.

  BumpAllocator alloc;
  std::vector<InterfaceVarBounds> result;
  _resolveInterfaceRef(alloc, result, evalCtx, symbol, lsp);
  return result;
}

void NetlistBuilder::addDriversToNode(DriverList const &drivers,
                                      NetlistNode &node,
                                      SymbolReference const *symbol,
                                      DriverBitRange bounds,
                                      ast::EdgeKind edgeKind) {
  for (auto const &driver : drivers) {
    if (driver.node != nullptr) {
      addDependency(*driver.node, node, symbol, bounds, edgeKind);
    }
  }
}

auto NetlistBuilder::merge(NetlistNode &a, NetlistNode &b) -> NetlistNode & {
  if (a.ID == b.ID) {
    return a;
  }

  auto mergeNode = std::make_unique<Merge>();
  auto &node = graph.addNode(std::move(mergeNode));
  addDependency(a, node);
  addDependency(b, node);
  return node;
}

void NetlistBuilder::addRvalue(ast::EvalContext &evalCtx,
                               ast::ValueSymbol const &symbol,
                               ast::Expression const &lsp,
                               DriverBitRange bounds, NetlistNode *node,
                               ast::EdgeKind edgeKind) {

  // An rvalue via a modport port reads the interface variables it resolves
  // to.
  if (symbol.kind == ast::SymbolKind::ModportPort && node != nullptr) {
    for (auto &var : resolveInterfaceRef(
             evalCtx, symbol.as<ast::ModportPortSymbol>(), lsp)) {
      barrier.deferRvalue(var.symbol, lsp, var.bounds, node, edgeKind);
    }
    return;
  }

  barrier.deferRvalue(symbol, lsp, bounds, node, edgeKind);
}

void NetlistBuilder::hookupOutputPort(ast::ValueSymbol const &symbol,
                                      DriverBitRange bounds,
                                      DriverList const &driverList) {

  // If there is an output port associated with this symbol, then add a
  // dependency from the driver to the port.
  if (auto const *portBackRef = symbol.getFirstPortBackref()) {

    if (portBackRef->getNextBackreference() != nullptr) {
      DEBUG_PRINT("Ignoring symbol with multiple port back refs");
      return;
    }

    // Port nodes and driver intervals are split independently (port nodes at
    // cuts from the parent's connection, driver intervals by overlapping
    // writes), so an interval can lie inside a port node or span several.
    // Connect the drivers to each port node it overlaps, over the shared
    // bits. An exact match is taken alone, since several port nodes can
    // stand for the same range.
    auto const &portSymbol = *portBackRef->port;
    auto symRef = toSymbolRef(symbol);
    auto connect = [&](NetlistNode &portNode, DriverBitRange edgeBounds) {
      for (auto const &driver : driverList) {
        if (driver.node != nullptr) {
          addDependency(*driver.node, portNode, symRef, edgeBounds);
        }
      }
    };
    if (auto *portNode = barrier.lookupPort(portSymbol, bounds)) {
      connect(*portNode, bounds);
      return;
    }
    for (auto const &overlap :
         barrier.lookupPortOverlapping(portSymbol, bounds)) {
      connect(*overlap.node, overlap.bounds);
    }
  }
}

void NetlistBuilder::mergeDrivers(DataFlowAnalysis &dfa,
                                  Sensitivity const &sensitivity) {
  DEBUG_PRINT("Merging procedural drivers\n");

  auto &evalCtx = dfa.getEvalContext();
  auto const &valueDrivers = dfa.getState().valueDrivers;

  // The flow analysis restores any state it moves from before returning.
  // NOLINTNEXTLINE(clang-analyzer-cplusplus.Move)
  for (uint32_t index = 0; index < valueDrivers.size(); ++index) {
    auto const *symbol = &dfa.slots.getSymbol(index);
    DEBUG_PRINT("Symbol {} at index={}\n", symbol->name, index);

    // Merge all of the driver intervals for the symbol into the global map.
    for (auto it = valueDrivers[index].begin(); it != valueDrivers[index].end();
         it++) {

      DEBUG_PRINT("Merging driver interval {}\n", toString(it.bounds()));

      auto const &driverList = valueDrivers[index].getDriverList(*it);
      auto const &valueSymbol = *symbol;

      if (!sensitivity.isSequential) {

        // Combinational block, so just add the interval with the driving
        // node(s).
        driverRecorder.merge(*symbol, it.bounds(), driverList);

        hookupOutputPort(valueSymbol, it.bounds(), driverList);

      } else {

        // Sequential: create a State node, wire data drivers to it, and
        // attach a clock edge per sensitivity entry. The State becomes
        // the new driver for the range.

        auto &stateNode = nodeFactory.createState(valueSymbol, it.bounds());

        auto symRef = toSymbolRef(*symbol);
        for (auto const &driver : driverList) {
          if (driver.node != nullptr) {
            addDependency(*driver.node, stateNode, symRef, it.bounds());
          }
        }

        // Route each clock and enable through the pending-rvalue resolver so
        // input ports, internal wires, named gated clocks, clock dividers and
        // interface signals reached through a modport all hook up via the
        // same driver-walk used for ordinary r-values.
        for (auto const &entry : sensitivity.signals) {
          addRvalue(evalCtx, *entry.signal, *entry.lsp, entry.bounds,
                    &stateNode, entry.edgeKind);
        }

        // The State supersedes the declaration placeholder for this range,
        // so reads of part of the register resolve to it rather than
        // bypassing the flop. Whole-range reads take the exact-match
        // variable lookup instead. Drivers contributed by other blocks
        // writing the same range are kept, so the result does not depend
        // on the order the blocks are processed in.
        supersedeDrivers(valueSymbol, it.bounds(), &stateNode);

        hookupOutputPort(valueSymbol, it.bounds(),
                         {{.node = &stateNode, .lsp = nullptr}});
      }

      auto symRef = toSymbolRef(*symbol);
      for (auto const &driver : driverList) {
        if (driver.node == nullptr) {
          continue;
        }

        // Connect the driver to the node standing for the variable's
        // storage, if one exists over the same range.
        if (symbol->kind == ast::SymbolKind::ModportPort) {
          // Resolve the interface variables that are driven by a modport
          // port symbol, which needs this block's evaluation context.
          for (auto &var : resolveInterfaceRef(
                   evalCtx, symbol->as<ast::ModportPortSymbol>(),
                   *driver.lsp)) {
            barrier.deferVariableHookup(*driver.node, var.symbol, var.bounds,
                                        symRef);
          }
        } else if (symbol->kind == ast::SymbolKind::Variable) {
          barrier.deferVariableHookup(*driver.node, *symbol, it.bounds(),
                                      symRef);
        }
      }
    }
  }
}

void NetlistBuilder::handle(ast::PortSymbol const &symbol) {
  DEBUG_PRINT("PortSymbol {}\n", symbol.name);
  portHandler.materializePortNodes(symbol);
}

void NetlistBuilder::handle(ast::VariableSymbol const &symbol) {

  // Identify interface variables.
  if (auto const *scope = symbol.getParentScope()) {
    auto const *container = scope->getContainingInstance();
    if (container != nullptr && container->parentInstance != nullptr) {
      if (container->parentInstance->isInterface()) {
        DEBUG_PRINT("Interface variable {}\n", symbol.name);

        // Same canonical-body redirect as for port internals; see
        // materializePortNodes for the rationale.
        auto const &driverQuerySymbol =
            canonicalResolver.getCanonicalValueSymbol(symbol);
        auto drivers = analysisManager.getDrivers(driverQuerySymbol);
        for (auto const *driver : drivers) {
          auto bounds = driver->getBounds();

          DEBUG_PRINT("[{}:{}] driven by prefix={}\n", bounds.first,
                      bounds.second, getDriverPathName(symbol, *driver));

          // Create a variable node for the interface member's driven
          // range, and record it as the driver of that range so reads of
          // part of the member (a struct field or part-select) resolve to
          // it as well as whole-range reads.
          auto &node =
              nodeFactory.createVariable(symbol, DriverBitRange(bounds));
          driverRecorder.addPlaceholder(symbol, DriverBitRange(bounds), &node);
        }
      }
    }
  }
}

bool NetlistBuilder::isBlackBoxInstance(
    ast::InstanceSymbol const &symbol) const {
  if (options.blackBoxes.empty()) {
    return false;
  }
  auto const defName = std::string(symbol.getDefinition().name);
  for (auto const &pattern : options.blackBoxes) {
    if (wildcardMatch(defName.c_str(), pattern.c_str())) {
      return true;
    }
  }
  auto const path = symbol.getHierarchicalPath();
  for (auto const &pattern : options.blackBoxes) {
    if (wildcardMatch(path.c_str(), pattern.c_str())) {
      return true;
    }
  }
  return false;
}

void NetlistBuilder::handle(ast::InstanceSymbol const &symbol) {
  DEBUG_PRINT("InstanceSymbol {}\n", symbol.name);

  if (symbol.body.flags.has(ast::InstanceFlags::Uninstantiated)) {
    return;
  }

  // Record cuts before body.visit / port-node materialization so the
  // formal port nodes are split on the same cut grid the parent's
  // concat-shaped actuals expect.
  if (options.propCutsAcrossPorts) {
    portHandler.recordCutsFromPortConnections(symbol);
  }

  bool const blackBox = isBlackBoxInstance(symbol);

  if (blackBox) {
    DEBUG_PRINT("Black-boxing instance {} ({})\n", symbol.name,
                symbol.getDefinition().name);
    // Record the resolved instance path so coverage queries work
    // without the AST or the original patterns.
    graph.addBlackBoxPath(symbol.getHierarchicalPath());
    // Materialize port nodes without descending into the body, so the
    // parent's port wiring has somewhere to terminate but no internal
    // logic contributes nodes or edges.
    for (auto const &member : symbol.body.members()) {
      if (member.kind == ast::SymbolKind::Port) {
        portHandler.materializePortNodes(member.as<ast::PortSymbol>());
      }
    }
  } else {
    symbol.body.visit(*this);
  }

  for (auto const *portConnection : symbol.getPortConnections()) {

    if (portConnection->port.kind == ast::SymbolKind::Port) {
      portHandler.handlePortConnection(symbol, *portConnection);
    } else if (portConnection->port.kind == ast::SymbolKind::InterfacePort) {
      // Interfaces are handled via ModportPorts.
    } else {
      SLANG_UNREACHABLE;
    }
  }
}

void NetlistBuilder::handle(ast::ProceduralBlockSymbol const &symbol) {
  // handle() is only called during Phase 1 (the collecting traversal),
  // so always defer — Phase 2 dispatches via handleProceduralBlock().
  SLANG_ASSERT(pipeline.isCollecting());
  pipeline.deferBlock(symbol);
}

void NetlistBuilder::handle(ast::ContinuousAssignSymbol const &symbol) {
  // handle() is only called during Phase 1 (the collecting traversal),
  // so always defer — Phase 2 dispatches via handleContinuousAssign().
  SLANG_ASSERT(pipeline.isCollecting());
  pipeline.deferBlock(symbol);
}

void NetlistBuilder::handle(ast::NetSymbol const &symbol) {
  // A net declaration assignment is a continuous assignment, but slang
  // keeps the initialiser on the net rather than creating a
  // ContinuousAssignSymbol for it. Synthesise the equivalent assignment
  // so it flows through the same path as an explicit `assign`.
  auto const *initializer = symbol.getInitializer();
  if (initializer == nullptr || initializer->bad()) {
    return;
  }

  SLANG_ASSERT(pipeline.isCollecting());

  auto &lhs = *netInitAllocator.emplace<ast::NamedValueExpression>(
      symbol,
      SourceRange{symbol.location, symbol.location + symbol.name.length()});

  // The initialiser is only ever read through the const AST interface;
  // the cast is needed because assignments hold non-const operands.
  auto &assignment = *netInitAllocator.emplace<ast::AssignmentExpression>(
      std::nullopt, /*nonBlocking=*/false, symbol.getType(), lhs,
      const_cast<ast::Expression &>(*initializer), /*timingControl=*/nullptr,
      initializer->sourceRange);

  pipeline.deferBlock(symbol, &assignment);
}

void NetlistBuilder::runDeferredBlock(ast::Symbol const &symbol,
                                      ast::Expression const *assignment) {
  switch (symbol.kind) {
  case ast::SymbolKind::ProceduralBlock:
    handleProceduralBlock(symbol.as<ast::ProceduralBlockSymbol>());
    break;
  case ast::SymbolKind::ContinuousAssign:
    handleContinuousAssign(symbol.as<ast::ContinuousAssignSymbol>());
    break;
  case ast::SymbolKind::Net:
    SLANG_ASSERT(assignment != nullptr);
    handleNetInitializer(symbol.as<ast::NetSymbol>(), *assignment);
    break;
  default:
    SLANG_UNREACHABLE;
  }
}

void NetlistBuilder::handleProceduralBlock(
    ast::ProceduralBlockSymbol const &symbol) {
  DEBUG_PRINT("ProceduralBlock\n");
  auto sensitivity = collectSensitivity(symbol);
  auto dfa = std::make_shared<DataFlowAnalysis>(analysisManager, symbol, *this);
  dfa->run(symbol.as<ast::ProceduralBlockSymbol>().getBody());
  dfa->finalize();
  mergeDrivers(*dfa, sensitivity);
}

void NetlistBuilder::handleContinuousAssign(
    ast::ContinuousAssignSymbol const &symbol) {
  DEBUG_PRINT("ContinuousAssign\n");
  auto dfa = std::make_shared<DataFlowAnalysis>(analysisManager, symbol, *this);
  dfa->run(symbol.getAssignment());
  mergeDrivers(*dfa, Sensitivity{});
}

void NetlistBuilder::handleNetInitializer(ast::NetSymbol const &symbol,
                                          ast::Expression const &assignment) {
  DEBUG_PRINT("NetInitializer {}\n", symbol.name);
  auto dfa = std::make_shared<DataFlowAnalysis>(analysisManager, symbol, *this);
  dfa->run(assignment);
  mergeDrivers(*dfa, Sensitivity{});
}

void NetlistBuilder::handle(ast::GenerateBlockSymbol const &symbol) {
  if (!symbol.isUninstantiated) {
    visitMembers(symbol);
  }
}

} // namespace slang::netlist
