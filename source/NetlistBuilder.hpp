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
#include "PendingRvalueQueue.hpp"
#include "PortConnectionHandler.hpp"
#include "ValueTracker.hpp"
#include "VariableTracker.hpp"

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

/// A class that manages construction of the netlist graph.
class NetlistBuilder
    : public ast::ASTVisitor<NetlistBuilder, ast::VisitFlags::Expressions |
                                                 ast::VisitFlags::Canonical> {

  friend class DataFlowAnalysis;

  ast::Compilation &compilation;
  analysis::AnalysisManager &analysisManager;

  // The netlist graph itself.
  NetlistGraph &graph;

  // Symbol to bit ranges, mapping to the netlist node(s) that are driving
  // them.
  ValueTracker driverMap{SlotGrowth::Amortised};

  // Storage for the assignment expressions synthesised for net
  // declaration assignments. Only written during the sequential
  // collecting phase, but read by the parallel DFA tasks afterwards.
  BumpAllocator netInitAllocator;

  // Driver maps for each symbol.
  ValueDrivers drivers;

  // Track netlist nodes that represent ranges of variables.
  VariableTracker variables;

  /// Caller-supplied build options.
  BuilderOptions options;

  /// Resolves AST symbols to their canonical counterparts so driver
  /// queries against slang's AnalysisManager redirect correctly.
  CanonicalBodyResolver canonicalResolver;

  /// Allocates netlist nodes and registers them with the graph and
  /// the variable tracker.
  NodeFactory nodeFactory{*this};

  /// Owns the bit-aligned port-connection state (slice allocator and
  /// cut registry) and dispatches port wiring.
  PortConnectionHandler portHandler{*this};

  /// Owns the pending-rvalue queue and resolves it into edges in
  /// Phase 4.
  PendingRvalueQueue pendingQueue{*this};

  /// Orchestrator for the four build phases.
  BuildPipeline pipeline{*this};

  /// Identifies the current build, so thread-local symbol-ref caches can
  /// tell their contents apart from a previous build's. Set on the main
  /// thread before any worker starts and read by all of them.
  std::atomic<uint64_t> buildGeneration{0};

  friend class NodeFactory;
  friend class PortConnectionHandler;
  friend class PendingRvalueQueue;
  friend class BuildPipeline;
  friend class OperationLowering;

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

  /// One clock named by an event list: the signal, the longest static
  /// prefix expression selecting it, the bit range that prefix covers,
  /// and the edge kind.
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

    /// The clocks the event list names. An edge-triggered block has none
    /// of these if its event expressions select no signal.
    SmallVector<SensitivityEntry> clocks;
  };

  /// Collect a procedural block's sensitivity. Combinational for a block
  /// with no timing control or with any unqualified event.
  static auto collectSensitivity(ast::ProceduralBlockSymbol const &symbol)
      -> Sensitivity;

  auto getVariable(ast::Symbol const &symbol, DriverBitRange bounds)
      -> NetlistNode * {
    return variables.lookup(symbol, bounds);
  }

  auto getVariable(ast::Symbol const &symbol) -> std::vector<NetlistNode *> {
    return variables.lookup(symbol);
  }

  /// Add a dependency between two nodes in the netlist.
  void addDependency(NetlistNode &source, NetlistNode &target);

  /// Add a dependency between two nodes in the netlist.
  /// Specify the symbol and bounds that are being driven to annotate the edge.
  void addDependency(NetlistNode &source, NetlistNode &target,
                     SymbolReference const *symbol, DriverBitRange bounds,
                     ast::EdgeKind edgeKind = ast::EdgeKind::None);

  /// Add a list of drivers to the target node. Annotate the edges with the
  /// driven symbol and its bounds.
  void addDriversToNode(DriverList const &drivers, NetlistNode &node,
                        SymbolReference const *symbol, DriverBitRange bounds);

  /// Merge two nodes by creating a new merge node, creating dependencies from
  /// them to the merge and return a reference to the merge node.
  auto merge(NetlistNode &a, NetlistNode &b) -> NetlistNode &;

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

  /// Add an R-value to a pending list to be processed once all drivers have
  /// been visited. Every r-value, including one reached via a modport, is
  /// enqueued onto `pendingQueue` for Phase 4 resolution. @p edgeKind is
  /// forwarded to the resolved edge; it is `None` for ordinary r-values and
  /// the event's edge for procedural-block sensitivity signals.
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
    driverMap.addDrivers(drivers, symbol, bounds, {DriverInfo(node, nullptr)},
                         DriverUpdate::Replace);
  }

  /// Record a State node as a driver of a bit range, displacing the
  /// declaration placeholder so reads resolve to the flop instead of
  /// bypassing it, while keeping drivers contributed by other blocks.
  auto supersedeDrivers(ast::ValueSymbol const &symbol, DriverBitRange bounds,
                        NetlistNode *node) -> void {
    driverMap.addDrivers(drivers, symbol, bounds, {DriverInfo(node, nullptr)},
                         DriverUpdate::Supersede);
  }

  /// Merge a list of drivers for the specified symbol and bit range into the
  /// central driver tracker.
  auto mergeDrivers(ast::ValueSymbol const &symbol, DriverBitRange bounds,
                    DriverList const &driverList) -> void {
    driverMap.addDrivers(drivers, symbol, bounds, driverList,
                         DriverUpdate::Merge);
  }

  /// Merge procedural drivers into the central tracker. A sequential
  /// @p sensitivity gives each driven range a State node, with data edges
  /// from the drivers and a clock edge per sensitivity entry.
  void mergeDrivers(ast::EvalContext &evalCtx, ValueTracker const &valueTracker,
                    ValueDrivers const &valueDrivers,
                    Sensitivity const &sensitivity);
};

} // namespace slang::netlist
