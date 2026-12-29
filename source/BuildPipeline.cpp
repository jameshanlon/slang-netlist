#include "BuildPipeline.hpp"

#include <chrono>

#include "NetlistBuilder.hpp"

#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/MemberSymbols.h"

namespace slang::netlist {

void BuildPipeline::deferBlock(ast::Symbol const &symbol, bool isProcedural) {
  deferredBlocks.push_back(
      {&symbol, isProcedural ? DeferredBlock::Kind::Procedural
                             : DeferredBlock::Kind::ContinuousAssign});
}

void BuildPipeline::deferNetInitializer(ast::NetSymbol const &symbol,
                                        ast::Expression const &assignment) {
  deferredBlocks.push_back(
      {&symbol, DeferredBlock::Kind::NetInitializer, &assignment});
}

void BuildPipeline::runBlock(DeferredBlock const &block) {
  switch (block.kind) {
  case DeferredBlock::Kind::Procedural:
    builder.handleProceduralBlock(
        block.symbol->as<ast::ProceduralBlockSymbol>());
    break;
  case DeferredBlock::Kind::ContinuousAssign:
    builder.handleContinuousAssign(
        block.symbol->as<ast::ContinuousAssignSymbol>());
    break;
  case DeferredBlock::Kind::NetInitializer:
    builder.handleNetInitializer(block.symbol->as<ast::NetSymbol>(),
                                 *block.assignment);
    break;
  }
}

void BuildPipeline::runPhase1(ast::Symbol const &root) {
  using Clock = std::chrono::steady_clock;

  // Entries cached by a prior build() key on Symbol addresses that a
  // since-destroyed Compilation may have released, so tag this build with
  // a fresh generation and let each thread drop its stale entries lazily.
  builder.beginBuildGeneration();

  auto t0 = Clock::now();
  collectingPhase = true;
  root.visit(builder);
  collectingPhase = false;
  auto t1 = Clock::now();

  profile.phase1_collectSeconds =
      std::chrono::duration<double>(t1 - t0).count();
  profile.deferredBlockCount = deferredBlocks.size();
  profile.numThreads = builder.options.numThreads;
}

void BuildPipeline::run(ast::Symbol const &root) {
  runPhase1(root);
  builder.barrier.runTasks(
      deferredBlocks.size(),
      [this](size_t index) { runBlock(deferredBlocks[index]); }, profile);
  deferredBlocks.clear();
}

void BuildPipeline::finalize() {
  using Clock = std::chrono::steady_clock;
  auto t0 = Clock::now();
  builder.barrier.resolve(profile);
  auto t1 = Clock::now();
  profile.phase4_rvalueSeconds = std::chrono::duration<double>(t1 - t0).count();

  builder.graph.mergeParallelEdges();
  profile.phase5_mergeEdgesSeconds =
      std::chrono::duration<double>(Clock::now() - t1).count();
}

} // namespace slang::netlist
