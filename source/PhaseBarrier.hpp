#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <vector>

#include <BS_thread_pool.hpp>

#include "PendingRValue.hpp"
#include "ValueTracker.hpp"
#include "VariableTracker.hpp"

#include "netlist/BuildProfile.hpp"
#include "netlist/BuilderOptions.hpp"
#include "netlist/NetlistGraph.hpp"

#include "slang/ast/symbols/PortSymbols.h"

namespace slang::netlist {

/// The part of the PhaseBarrier that code running in any phase may use.
///
/// Phase 2 creates nodes, such as a `State` per register, that other
/// blocks may need to find. A lookup made while blocks are still running
/// would see whichever of those nodes happened to exist yet, so Phase 2
/// code can only queue lookups here, and the PhaseBarrier resolves them
/// into edges once every block has finished. Only nodes Phase 2 never
/// creates, the ports, can be looked up before then.
class DeferredLookups {
public:
  /// Queue a read of @p symbol over @p bounds by @p node, to be resolved
  /// into an edge from each driver of the range. @p edgeKind is stamped on
  /// the resulting edges; it is `None` for ordinary reads and the event's
  /// edge for a sensitivity signal.
  void deferRvalue(ast::ValueSymbol const &symbol, ast::Expression const &lsp,
                   DriverBitRange bounds, NetlistNode *node,
                   ast::EdgeKind edgeKind = ast::EdgeKind::None);

  /// Queue an edge from @p driver to the node that stands for @p variable
  /// over exactly @p bounds, if there is one, annotated with @p edgeSymbol.
  void deferVariableHookup(NetlistNode &driver, ast::Symbol const &variable,
                           DriverBitRange bounds,
                           SymbolReference const *edgeSymbol);

  /// Record that @p node stands for @p symbol over @p bounds. A port may
  /// only be recorded before Phase 2 starts.
  void addVariableNode(ast::Symbol const &symbol, DriverBitRange bounds,
                       NetlistNode &node);

  /// Return the node standing for @p port over exactly @p bounds, or
  /// nullptr. Safe in any phase, since port nodes are all created first.
  auto lookupPort(ast::PortSymbol const &port, DriverBitRange bounds) const
      -> NetlistNode * {
    return variables.lookup(port, bounds);
  }

  /// Return every node standing for bits of @p port within @p bounds, with
  /// the bits of @p bounds each one stands for.
  auto lookupPortOverlapping(ast::PortSymbol const &port,
                             DriverBitRange bounds) const
      -> std::vector<VariableTracker::Overlap> {
    return variables.lookupOverlapping(port, bounds);
  }

  /// Return every node standing for part of @p port.
  auto lookupPort(ast::PortSymbol const &port) const
      -> std::vector<NetlistNode *> {
    return variables.lookup(port);
  }

protected:
  DeferredLookups() = default;
  DeferredLookups(DeferredLookups const &) = delete;
  auto operator=(DeferredLookups const &) -> DeferredLookups & = delete;
  ~DeferredLookups() = default;

  /// Work deferred by one Phase 2 task.
  struct TaskBuffer {
    std::vector<PendingRvalue> rvalues;
    std::vector<PendingVariableHookup> hookups;
  };

  /// The calling thread's buffer while it runs a task on the thread pool,
  /// and nullptr otherwise.
  static auto taskBufferSlot() -> TaskBuffer *&;

  /// The nodes standing for ranges of each variable.
  VariableTracker variables;

  /// Work deferred outside a task, and every task's work once drained.
  TaskBuffer shared;

  /// Set once Phase 2 starts.
  bool tasksStarted = false;

private:
  /// The buffer that work deferred on the calling thread goes to.
  auto currentBuffer() -> TaskBuffer &;
};

/// Separates the parallel Phase 2 of the build from the lookups that must
/// wait until it has finished.
///
/// The barrier runs the Phase 2 tasks, giving each its own buffer for the
/// work it defers to avoid contention, resolves that work into edges in
/// Phase 4, and decides whether each phase uses the thread pool. Code that
/// runs inside a phase is given only the DeferredLookups base.
class PhaseBarrier : public DeferredLookups {
public:
  /// Maps a symbol to its interned reference in the graph.
  using SymbolRefFn =
      std::function<SymbolReference const *(ast::Symbol const &)>;

  PhaseBarrier(NetlistGraph &graph, ValueTracker const &drivers,
               BuilderOptions const &options, SymbolRefFn toSymbolRef);

  /// Run Phase 2: call @p task once for each index below @p count, on the
  /// thread pool when the build is parallel, then gather the work they
  /// deferred. Records the Phase 2 and Phase 3 timings and the per-task
  /// statistics in @p profile. The first exception thrown by a task is
  /// rethrown once every task has finished.
  void runTasks(size_t count, std::function<void(size_t)> const &task,
                BuildProfile &profile);

  /// Run Phase 4: resolve every deferred lookup into edges, then release
  /// the thread pool. Records the Phase 4 timing and the number of
  /// R-values in @p profile.
  void resolve(BuildProfile &profile);

private:
  /// Wall and CPU time taken by one Phase 2 task.
  struct TaskTime {
    double elapsedSeconds = 0;
    double cpuSeconds = 0;
  };

  /// Whether to use the thread pool for @p workSize items, given the
  /// minimum that makes it worthwhile.
  auto useThreadPool(size_t workSize, size_t minimum) const -> bool {
    return options.parallel && workSize >= minimum;
  }

  /// The thread pool, created on first use.
  auto threadPool() -> BS::thread_pool<> &;

  /// Move each task's buffer into the shared one, releasing it as it goes.
  void drain(std::vector<TaskBuffer> &buffers);

  void resolveVariableHookups();
  void resolveRvaluesParallel();

  /// Add the edges implied by one pending R-value.
  void addEdgesFor(PendingRvalue const &pending);

  static void recordTaskStats(std::vector<TaskTime> const &times,
                              BuildProfile &profile);

  NetlistGraph &graph;
  ValueTracker const &drivers;
  BuilderOptions const &options;
  SymbolRefFn toSymbolRef;

  std::unique_ptr<BS::thread_pool<>> pool;
};

} // namespace slang::netlist
