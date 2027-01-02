#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <numeric>
#include <vector>

#include <BS_thread_pool.hpp>

#include "BitSliceList.hpp"
#include "BuildPipeline.hpp"
#include "CanonicalBodyResolver.hpp"
#include "NodeFactory.hpp"
#include "PhaseBarrier.hpp"
#include "PortConnectionHandler.hpp"
#include "ValueTracker.hpp"

#include "netlist/BuildProfile.hpp"
#include "netlist/BuilderOptions.hpp"
#include "netlist/Debug.hpp"
#include "netlist/NetlistGraph.hpp"

#include "slang/analysis/AnalysisManager.h"
#include "slang/ast/ASTVisitor.h"
#include "slang/ast/Compilation.h"
#include "slang/ast/EvalContext.h"
#include "slang/ast/Expression.h"
#include "slang/ast/Symbol.h"
#include "slang/ast/ValuePath.h"
#include "slang/ast/symbols/MemberSymbols.h"
#include "slang/ast/symbols/PortSymbols.h"
#include "slang/ast/symbols/ValueSymbol.h"
#include "slang/ast/symbols/VariableSymbols.h"
#include "slang/util/BumpAllocator.h"
#include "slang/util/FlatMap.h"
#include "slang/util/IntervalMap.h"
#include "slang/util/SmallVector.h"

namespace slang::netlist {

struct DataFlowAnalysis;

/// A class that manages construction of the netlist graph.
class NetlistBuilder
    : public ast::ASTVisitor<NetlistBuilder, ast::VisitFlags::Expressions |
                                                 ast::VisitFlags::Canonical> {

  ast::Compilation &compilation;
  analysis::AnalysisManager &analysisManager;

  // The netlist graph itself.
  NetlistGraph &graph;

  // Symbol to bit ranges, mapping to the netlist node(s) that are driving
  // them.
  ValueTracker drivers;

  // Storage for the assignment expressions synthesised for net
  // declaration assignments. Only written during the sequential
  // collecting phase, but read by the parallel DFA tasks afterwards.
  BumpAllocator netInitAllocator;

  /// Caller-supplied build options.
  BuilderOptions options;

  /// Resolves AST symbols to their canonical counterparts so driver
  /// queries against slang's AnalysisManager redirect correctly.
  CanonicalBodyResolver canonicalResolver;

  /// Holds the nodes standing for each variable and the lookups of them
  /// deferred until every block has run.
  PhaseBarrier barrier{graph, drivers, options, [this](ast::Symbol const &sym) {
                         return toSymbolRef(sym);
                       }};

  /// Allocates netlist nodes and registers them with the graph and
  /// the variable tracker.
  NodeFactory nodeFactory{*this, graph, barrier};

  /// Owns the bit-aligned port-connection state (slice allocator and
  /// cut registry) and dispatches port wiring.
  PortConnectionHandler portHandler{*this, compilation, analysisManager,
                                    canonicalResolver, barrier};

  /// Orchestrator for the five build phases.
  BuildPipeline pipeline{*this, graph, barrier};

  /// Identifies the current build, so thread-local symbol-ref caches can
  /// tell their contents apart from a previous build's. Set on the main
  /// thread before any worker starts and read by all of them.
  std::atomic<uint64_t> buildGeneration{0};

public:
  NetlistBuilder(ast::Compilation &compilation,
                 analysis::AnalysisManager &analysisManager,
                 NetlistGraph &graph, BuilderOptions options = {});

  /// Convert a slang SourceLocation to a TextLocation using the
  /// compilation's SourceManager and the graph's FileTable.
  auto toTextLocation(SourceLocation loc) const -> TextLocation;

  /// Extract a SymbolReference from a live AST symbol. The returned
  /// pointer references the canonical record interned in the graph's
  /// SymbolTable and is stable for the graph's lifetime.
  auto toSymbolRef(ast::Symbol const &sym) const -> SymbolReference const *;

  /// Build the netlist graph from the given root symbol using a two-phase
  /// collect-then-dispatch approach. Phase 1 visits the AST sequentially to
  /// create ports, variables, and instance structure. Phase 2 dispatches
  /// deferred DFA work items in parallel when `options.parallel` is true.
  /// `options.numThreads` specifies the thread pool size; 0 means use
  /// hardware concurrency.
  void build(const ast::Symbol &root);

  /// Finalize the netlist graph after construction is complete.
  void finalize();

  /// Return the profiling data collected during build().
  auto getBuildProfile() const -> BuildProfile const & {
    return pipeline.getProfile();
  }

  void handle(ast::PortSymbol const &symbol);
  void handle(ast::VariableSymbol const &symbol);
  void handle(ast::InstanceSymbol const &symbol);

  /// Whether @p symbol matches any glob pattern in
  /// `options.blackBoxes`, tried against both the definition name
  /// and the hierarchical path.
  bool isBlackBoxInstance(ast::InstanceSymbol const &symbol) const;
  void handle(ast::ProceduralBlockSymbol const &symbol);
  void handle(ast::ContinuousAssignSymbol const &symbol);
  void handle(ast::NetSymbol const &symbol);
  void handle(ast::GenerateBlockSymbol const &symbol);

  /// Execute the DFA for a procedural block.
  void handleProceduralBlock(ast::ProceduralBlockSymbol const &symbol);

  /// Execute the DFA for a continuous assignment.
  void handleContinuousAssign(ast::ContinuousAssignSymbol const &symbol);

  /// Execute the DFA for a net declaration assignment, using the
  /// assignment expression synthesised for it in the collecting phase.
  void handleNetInitializer(ast::NetSymbol const &symbol,
                            ast::Expression const &assignment);

  /// Return a string representation of a driver's LSP.
  static auto getDriverPathName(ast::ValueSymbol const &symbol,
                                analysis::ValueDriver const &driver)
      -> std::string;

  /// The options this build was configured with.
  auto getOptions() const -> BuilderOptions const & { return options; }

  /// The factory that creates and registers the graph's nodes.
  auto getNodeFactory() -> NodeFactory & { return nodeFactory; }

  /// The cut points propagated from port connections, for splitting
  /// assignments at the same bits.
  auto getCutRegistry() const -> CutRegistry const & {
    return portHandler.getCutRegistry();
  }

  /// Add an unannotated dependency between two nodes in the netlist.
  void addDependency(NetlistNode &source, NetlistNode &target) {
    graph.addDependency(source, target);
  }

  /// Add a dependency between two nodes in the netlist, annotated with the
  /// symbol and bounds being driven.
  void addDependency(NetlistNode &source, NetlistNode &target,
                     SymbolReference const *symbol, DriverBitRange bounds,
                     ast::EdgeKind edgeKind = ast::EdgeKind::None) {
    graph.addDependency(source, target, symbol, bounds, edgeKind);
  }

  /// Add a list of drivers to the target node. Annotate the edges with the
  /// driven symbol, its bounds and @p edgeKind.
  void addDriversToNode(DriverList const &drivers, NetlistNode &node,
                        SymbolReference const *symbol, DriverBitRange bounds,
                        ast::EdgeKind edgeKind = ast::EdgeKind::None);

  /// Merge two nodes by creating a new merge node, creating dependencies from
  /// them to the merge and return a reference to the merge node.
  auto merge(NetlistNode &a, NetlistNode &b) -> NetlistNode &;

  /// Defer an R-value until every block has contributed its drivers. An
  /// R-value reached via a modport is deferred for each interface variable
  /// it resolves to. @p edgeKind is forwarded to the resolved edge; it is
  /// `None` for ordinary r-values and the event's edge for procedural-block
  /// sensitivity signals.
  void addRvalue(ast::EvalContext &evalCtx, ast::ValueSymbol const &symbol,
                 ast::Expression const &lsp, DriverBitRange bounds,
                 NetlistNode *node,
                 ast::EdgeKind edgeKind = ast::EdgeKind::None);

  /// If the specified symbol has an output port back reference, then connect
  /// the drivers to the port node. This is called when merging driver into
  /// the graph.
  void hookupOutputPort(ast::ValueSymbol const &symbol, DriverBitRange bounds,
                        DriverList const &driverList);

  /// Record the declaration-level stand-in driver for a bit range, used
  /// where a node represents the storage itself rather than a write to it.
  /// Registered before any procedural block runs, and displaced by a State
  /// node if one later covers the range.
  auto addPlaceholderDriver(ast::ValueSymbol const &symbol,
                            DriverBitRange bounds, NetlistNode *node) -> void {
    node->placeholder = true;
    drivers.addDrivers(symbol, bounds, {DriverInfo(node, nullptr)},
                       DriverUpdate::Replace);
  }

  /// Merge a list of drivers for the specified symbol and bit range into the
  /// central driver tracker.
  auto mergeDrivers(ast::ValueSymbol const &symbol, DriverBitRange bounds,
                    DriverList const &driverList) -> void {
    drivers.addDrivers(symbol, bounds, driverList, DriverUpdate::Merge);
  }

private:
  /// Helper function to visit members of a symbol.
  template <typename T> void visitMembers(const T &symbol) {
    for (auto &member : symbol.members()) {
      member.visit(*this);
    }
  }

  /// Start a new build generation, so that each thread discards any
  /// symbol-ref cache entries left over from an earlier build before
  /// reusing the cache.
  void beginBuildGeneration();

  /// One signal read by an event list: the signal, the longest static
  /// prefix expression selecting it, the bit range that prefix covers,
  /// and the edge kind, which is `None` for an `iff` condition.
  struct SensitivityEntry {
    ast::ValueSymbol const *signal;
    ast::Expression const *lsp;
    DriverBitRange bounds;
    ast::EdgeKind edgeKind;
  };

  /// The sensitivity of a procedural block, taken from its event list.
  struct Sensitivity {
    /// Whether the block is edge-triggered, so that what it drives is
    /// registered rather than combinational.
    bool isSequential{false};

    /// The signals the event list reads: each clock with its edge, and each
    /// signal an `iff` condition reads with no edge.
    SmallVector<SensitivityEntry> signals;
  };

  /// Collect a procedural block's sensitivity. Combinational for a block
  /// with no timing control or with any unqualified event.
  static auto collectSensitivity(ast::ProceduralBlockSymbol const &symbol)
      -> Sensitivity;

  struct InterfaceVarBounds {
    ast::VariableSymbol const &symbol;
    DriverBitRange bounds;
  };

  /// Helper method for resolving a modport port symbol LSP to interface
  /// variables and their bounds.
  void _resolveInterfaceRef(BumpAllocator &alloc,
                            std::vector<InterfaceVarBounds> &result,
                            ast::EvalContext &evalCtx,
                            ast::ModportPortSymbol const &symbol,
                            ast::Expression const &prefixExpr);

  /// Given a modport port symbol LSP, return a list of interface symbols and
  /// their bounds that the value resolves to.
  auto resolveInterfaceRef(ast::EvalContext &evalCtx,
                           ast::ModportPortSymbol const &symbol,
                           ast::Expression const &lsp)
      -> std::vector<InterfaceVarBounds>;

  /// Record a State node as a driver of a bit range, displacing the
  /// declaration placeholder so reads resolve to the flop instead of
  /// bypassing it, while keeping drivers contributed by other blocks.
  auto supersedeDrivers(ast::ValueSymbol const &symbol, DriverBitRange bounds,
                        NetlistNode *node) -> void {
    drivers.addDrivers(symbol, bounds, {DriverInfo(node, nullptr)},
                       DriverUpdate::Supersede);
  }

  /// Merge procedural drivers into the central tracker. A sequential
  /// @p sensitivity gives each driven range a State node, with data edges
  /// from the drivers and an edge per sensitivity entry.
  void mergeDrivers(DataFlowAnalysis &dfa, Sensitivity const &sensitivity);
};

} // namespace slang::netlist
