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

void NetlistBuilder::build(const ast::Symbol &root) { pipeline.run(root); }

void NetlistBuilder::finalize() { pipeline.finalize(); }

void NetlistBuilder::addDependency(NetlistNode &source, NetlistNode &target) {
  source.getOrAddEdge(target);
}

void NetlistBuilder::addDependency(NetlistNode &source, NetlistNode &target,
                                   SymbolReference const *symbol,
                                   DriverBitRange bounds,
                                   ast::EdgeKind edgeKind) {

  // Retrieve the bounds of the driving node, if any.
  auto nodeBounds = source.getBounds();

  // By default, use the specified bounds for the edge.
  auto edgeBounds = bounds;

  // If the source node has specific bounds, intersect them with the specified
  // bounds to determine the actual driven range.
  if (nodeBounds.has_value() && bounds.overlaps(ConstantRange(*nodeBounds))) {
    auto newRange = bounds.intersect(ConstantRange(*nodeBounds));
    edgeBounds = {newRange.lower(), newRange.upper()};
  }

  DEBUG_PRINT("New edge {} from node {} to node {} via {}{}\n",
              toString(edgeKind), source.ID, target.ID,
              symbol != nullptr ? symbol->hierarchicalPath : std::string{},
              toString(edgeBounds));

  auto &edge = source.getOrAddEdge(target);
  if (!edge.setVariable(symbol, edgeBounds, edgeKind)) {
    // The existing edge describes a different symbol or edge kind, or a
    // range of this symbol that is not contiguous with it; each of those
    // needs an edge of its own. Phase 5 merges any that turn out to abut.
    source.addEdge(target).setVariable(symbol, edgeBounds, edgeKind);
  }
}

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

  // For rvalues that are via a modport port, resolve the interface variables
  // they are driven from and defer each one to the pending-rvalue queue,
  // like any other r-value (see VariableTracker::lookup for why an eager
  // lookup here would be unsafe).
  if (symbol.kind == ast::SymbolKind::ModportPort && node != nullptr) {
    for (auto &var : resolveInterfaceRef(
             evalCtx, symbol.as<ast::ModportPortSymbol>(), lsp)) {
      pendingQueue.enqueue(var.symbol, lsp, var.bounds, node, edgeKind);
    }
    return;
  }

  pendingQueue.enqueue(symbol, lsp, bounds, node, edgeKind);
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

    // Lookup the port node in the graph. Safe to do eagerly here, unlike
    // the modport lookup above (see VariableTracker::lookup).
    //
    // The interval map may have split a single contiguous driver range into
    // smaller sub-intervals (because another driver overwrote/merged part
    // of it), so an exact-bounds lookup can miss. Fall back to any port
    // node for this port whose bounds contain the sub-interval.
    const ast::PortSymbol *portSymbol = portBackRef->port;
    NetlistNode *portNode = getVariable(*portSymbol, bounds);
    if (portNode == nullptr) {
      for (auto *candidate : getVariable(*portSymbol)) {
        auto candidateBounds = candidate->getBounds();
        if (candidateBounds.has_value() &&
            ConstantRange(*candidateBounds).contains(bounds)) {
          portNode = candidate;
          break;
        }
      }
    }
    if (portNode != nullptr) {

      // Connect the drivers to the port node(s).
      auto symRef = toSymbolRef(symbol);
      for (auto const &driver : driverList) {
        if (driver.node != nullptr) {
          addDependency(*driver.node, *portNode, symRef, bounds);
        }
      }
    }
  }
}

void NetlistBuilder::mergeDrivers(DataFlowAnalysis &dfa,
                                  Sensitivity const &sensitivity) {
  DEBUG_PRINT("Merging procedural drivers\n");

  auto &evalCtx = dfa.getEvalContext();
  auto const &valueDrivers = dfa.getState().valueDrivers;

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
        mergeDrivers(*symbol, it.bounds(), driverList);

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
        // storage, if one exists over the same range. The lookup is
        // deferred because a block still running may be about to create
        // that node, which would otherwise make the result depend on the
        // order Phase 2 happened to schedule the blocks in.
        if (symbol->kind == ast::SymbolKind::ModportPort) {
          // Resolve the interface variables that are driven by a modport
          // port symbol, which needs this block's evaluation context.
          for (auto &var : resolveInterfaceRef(
                   evalCtx, symbol->as<ast::ModportPortSymbol>(),
                   *driver.lsp)) {
            pendingQueue.enqueueVariableHookup(*driver.node, var.symbol,
                                               var.bounds, symRef);
          }
        } else if (symbol->kind == ast::SymbolKind::Variable) {
          pendingQueue.enqueueVariableHookup(*driver.node, *symbol, it.bounds(),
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
          addPlaceholderDriver(symbol, DriverBitRange(bounds), &node);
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
  pipeline.deferBlock(symbol, /*isProcedural=*/true);
}

void NetlistBuilder::handle(ast::ContinuousAssignSymbol const &symbol) {
  // handle() is only called during Phase 1 (the collecting traversal),
  // so always defer — Phase 2 dispatches via handleContinuousAssign().
  SLANG_ASSERT(pipeline.isCollecting());
  pipeline.deferBlock(symbol, /*isProcedural=*/false);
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

  pipeline.deferNetInitializer(symbol, assignment);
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
