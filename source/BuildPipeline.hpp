#pragma once

#include <functional>
#include <vector>

#include "netlist/BuildProfile.hpp"

#include "slang/ast/Expression.h"
#include "slang/ast/Symbol.h"

namespace slang::netlist {

class NetlistBuilder;
class NetlistGraph;
class PhaseBarrier;

/// Orchestrates the five-phase netlist build:
///   1. Sequential AST traversal: ports, variables, instance structure;
///      procedural and continuous-assign blocks are collected for later.
///   2. Parallel (or sequential) dispatch of the deferred DFA blocks.
///   3. Drain per-task buffers of deferred work into a shared one.
///   4. Resolve the deferred work into edges.
///   5. Merge parallel edges carrying contiguous ranges.
///
/// Phases 2 to 4 run through the builder's PhaseBarrier, which only the
/// pipeline is given in full. The pipeline owns the deferred-block list,
/// the collecting-phase flag and the BuildProfile, so the builder itself
/// stays focused on graph mutation and AST visitation.
class BuildPipeline {
public:
  /// Runs the DFA for a deferred block, given the synthesised assignment
  /// for a net declaration assignment and nullptr otherwise.
  using BlockRunner =
      std::function<void(ast::Symbol const &, ast::Expression const *)>;

  BuildPipeline(NetlistBuilder &builder, NetlistGraph &graph,
                PhaseBarrier &barrier, BlockRunner runBlock)
      : builder(builder), graph(graph), barrier(barrier),
        runBlock(std::move(runBlock)) {}

  /// Run phases 1-3.
  void run(ast::Symbol const &root);

  /// Run phases 4 and 5, tearing down the thread pool in between.
  void finalize();

  auto getProfile() const -> BuildProfile const & { return profile; }

  /// Used by NetlistBuilder::handle(ProceduralBlockSymbol) /
  /// handle(ContinuousAssignSymbol) to assert the call happened during
  /// the collecting phase, before deferring.
  auto isCollecting() const -> bool { return collectingPhase; }

  /// Append a block to the work list, with the assignment synthesised for
  /// a net declaration assignment. Called from the builder's
  /// collecting-phase visitors.
  void deferBlock(ast::Symbol const &symbol,
                  ast::Expression const *assignment = nullptr) {
    deferredBlocks.push_back({&symbol, assignment});
  }

private:
  struct DeferredBlock {
    ast::Symbol const *symbol;
    ast::Expression const *assignment;
  };

  void runPhase1(ast::Symbol const &root);

  NetlistBuilder &builder;
  NetlistGraph &graph;
  PhaseBarrier &barrier;
  BlockRunner runBlock;
  std::vector<DeferredBlock> deferredBlocks;
  BuildProfile profile;
  bool collectingPhase = false;
};

} // namespace slang::netlist
