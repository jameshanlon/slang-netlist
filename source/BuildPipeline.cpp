#include "BuildPipeline.hpp"

#include <chrono>

#include "NetlistBuilder.hpp"

namespace slang::netlist {

void BuildPipeline::runPhase1(ast::Symbol const &root) {
  using Clock = std::chrono::steady_clock;

  auto t0 = Clock::now();
  collectingPhase = true;
  root.visit(builder);
  collectingPhase = false;
  auto t1 = Clock::now();

  profile.phase1_collectSeconds =
      std::chrono::duration<double>(t1 - t0).count();
  profile.deferredBlockCount = deferredBlocks.size();
  profile.numThreads = builder.getOptions().numThreads;
}

void BuildPipeline::run(ast::Symbol const &root) {
  runPhase1(root);
  barrier.runTasks(
      deferredBlocks.size(),
      [this](size_t index) {
        auto const &block = deferredBlocks[index];
        runBlock(*block.symbol, block.assignment);
      },
      profile);
  deferredBlocks.clear();
}

void BuildPipeline::finalize() {
  using Clock = std::chrono::steady_clock;
  barrier.resolve(profile);

  auto t1 = Clock::now();
  graph.mergeParallelEdges();
  profile.phase5_mergeEdgesSeconds =
      std::chrono::duration<double>(Clock::now() - t1).count();
}

} // namespace slang::netlist
