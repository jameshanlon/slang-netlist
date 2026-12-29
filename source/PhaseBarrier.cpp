#include "PhaseBarrier.hpp"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <exception>
#include <mutex>
#include <numeric>

#include "netlist/Debug.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace slang::netlist {

namespace {

using Clock = std::chrono::steady_clock;

auto secondsSince(Clock::time_point start) -> double {
  return std::chrono::duration<double>(Clock::now() - start).count();
}

/// CPU time consumed by the calling thread so far, used to separate the
/// cost of a task from the wall time it spent sharing a core.
auto threadCpuSeconds() -> double {
#ifdef _WIN32
  FILETIME creation, exit, kernel, user;
  if (!GetThreadTimes(GetCurrentThread(), &creation, &exit, &kernel, &user)) {
    return 0.0;
  }
  // FILETIME counts 100-nanosecond intervals.
  auto ticks = [](FILETIME const &ft) {
    ULARGE_INTEGER value;
    value.LowPart = ft.dwLowDateTime;
    value.HighPart = ft.dwHighDateTime;
    return value.QuadPart;
  };
  return static_cast<double>(ticks(kernel) + ticks(user)) * 1e-7;
#else
  timespec ts{};
  if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0) {
    return 0.0;
  }
  return static_cast<double>(ts.tv_sec) +
         static_cast<double>(ts.tv_nsec) * 1e-9;
#endif
}

/// Keeps the first exception thrown by any of a set of concurrent tasks.
class FirstException {
public:
  /// Run @p fn, capturing anything it throws.
  template <typename Fn> void capture(Fn &&fn) {
    SLANG_TRY { fn(); }
    SLANG_CATCH(const std::exception &) {
      std::lock_guard<std::mutex> lock(mutex);
      if (!exception) {
        exception = std::current_exception();
      }
    }
  }

  /// Rethrow the captured exception, if any.
  void rethrow() const {
    if (exception) {
      std::rethrow_exception(exception);
    }
  }

private:
  std::mutex mutex;
  std::exception_ptr exception;
};

} // namespace

void DeferredSink::addRvalue(ast::ValueSymbol const &symbol,
                             ast::Expression const &lsp, DriverBitRange bounds,
                             NetlistNode *node, ast::EdgeKind edgeKind) {
  if (node == nullptr) {
    // A read with no consumer can never produce an edge.
    DEBUG_PRINT("Pending R-value {}{} has no node\n", symbol.name,
                toString(bounds));
    return;
  }
  barrier->currentBuffer().rvalues.emplace_back(&symbol, &lsp, bounds, node,
                                                edgeKind);
}

void DeferredSink::addVariableHookup(NetlistNode &driver,
                                     ast::Symbol const &variable,
                                     DriverBitRange bounds,
                                     SymbolReference const *edgeSymbol) {
  barrier->currentBuffer().hookups.push_back({.driver = &driver,
                                              .variable = &variable,
                                              .bounds = bounds,
                                              .edgeSymbol = edgeSymbol});
}

PhaseBarrier::PhaseBarrier(NetlistGraph &graph, ValueTracker const &drivers,
                           BuilderOptions const &options,
                           SymbolRefFn toSymbolRef)
    : graph(graph), drivers(drivers), options(options),
      toSymbolRef(std::move(toSymbolRef)) {}

void PhaseBarrier::addVariableNode(ast::Symbol const &symbol,
                                   DriverBitRange bounds, NetlistNode &node) {
  // Ports are looked up eagerly, which is only safe if none are added once
  // the blocks start running.
  SLANG_ASSERT(symbol.kind != ast::SymbolKind::Port || !tasksStarted);
  variables.insert(symbol, bounds, node);
}

auto PhaseBarrier::threadPool() -> BS::thread_pool<> & {
  if (!pool) {
    pool = std::make_unique<BS::thread_pool<>>(options.numThreads);
  }
  return *pool;
}

auto PhaseBarrier::taskBufferSlot() -> TaskBuffer *& {
  thread_local TaskBuffer *buffer = nullptr;
  return buffer;
}

auto PhaseBarrier::currentBuffer() -> TaskBuffer & {
  auto *buffer = taskBufferSlot();
  return buffer != nullptr ? *buffer : shared;
}

void PhaseBarrier::runTasks(size_t count,
                            std::function<void(size_t)> const &task,
                            BuildProfile &profile) {
  tasksStarted = true;
  std::vector<TaskTime> times(count);

  auto timed = [&](size_t index) {
    auto start = Clock::now();
    auto cpuStart = threadCpuSeconds();
    task(index);
    times[index] = {.elapsedSeconds = secondsSince(start),
                    .cpuSeconds = threadCpuSeconds() - cpuStart};
  };

  auto start = Clock::now();
  if (!useThreadPool(count, 1)) {
    // Run inline, deferring straight to the shared buffer.
    for (size_t i = 0; i < count; ++i) {
      timed(i);
    }
    profile.phase2_parallelSeconds = secondsSince(start);
    recordTaskStats(times, profile);
    return;
  }

  // One task per item rather than per block of items, since the cost of a
  // procedural block varies widely.
  std::vector<TaskBuffer> buffers(count);
  FirstException failure;
  auto &workers = threadPool();
  for (size_t i = 0; i < count; ++i) {
    workers.detach_task([&, i] {
      taskBufferSlot() = &buffers[i];
      failure.capture([&] { timed(i); });
      taskBufferSlot() = nullptr;
    });
  }
  workers.wait();
  profile.phase2_parallelSeconds = secondsSince(start);
  failure.rethrow();
  recordTaskStats(times, profile);

  start = Clock::now();
  drain(buffers);
  profile.phase3_drainSeconds = secondsSince(start);
}

void PhaseBarrier::recordTaskStats(std::vector<TaskTime> const &times,
                                   BuildProfile &profile) {
  if (times.empty()) {
    return;
  }
  std::vector<double> elapsed;
  elapsed.reserve(times.size());
  double cpuTotal = 0;
  for (auto const &time : times) {
    elapsed.push_back(time.elapsedSeconds);
    cpuTotal += time.cpuSeconds;
  }
  profile.taskCpuTotalSeconds = cpuTotal;
  std::ranges::sort(elapsed);
  profile.taskMinSeconds = elapsed.front();
  profile.taskMaxSeconds = elapsed.back();
  profile.taskTotalSeconds =
      std::accumulate(elapsed.begin(), elapsed.end(), 0.0);
  profile.taskMeanSeconds =
      profile.taskTotalSeconds / static_cast<double>(elapsed.size());
  auto mid = elapsed.size() / 2;
  profile.taskMedianSeconds = (elapsed.size() % 2 == 0)
                                  ? (elapsed[mid - 1] + elapsed[mid]) / 2.0
                                  : elapsed[mid];
}

void PhaseBarrier::drain(std::vector<TaskBuffer> &buffers) {
  // Reserve in one shot so that moving the buffers in does not reallocate,
  // which would briefly hold both the old and new backing storage.
  auto reserveFor = [&](auto &dest, auto TaskBuffer::*member) {
    size_t total = dest.size();
    for (auto const &buffer : buffers) {
      total += (buffer.*member).size();
    }
    dest.reserve(total);
  };
  reserveFor(shared.rvalues, &TaskBuffer::rvalues);
  reserveFor(shared.hookups, &TaskBuffer::hookups);

  // Release each buffer as it is consumed, so that its storage is not held
  // alongside the shared copy until every buffer has been moved.
  auto moveIn = [](auto &dest, auto &src) {
    dest.insert(dest.end(), std::make_move_iterator(src.begin()),
                std::make_move_iterator(src.end()));
    std::decay_t<decltype(src)>().swap(src);
  };
  for (auto &buffer : buffers) {
    moveIn(shared.rvalues, buffer.rvalues);
    moveIn(shared.hookups, buffer.hookups);
  }
}

void PhaseBarrier::addEdgesFor(PendingRvalue const &pending) {
  DEBUG_PRINT("Processing pending R-value {}{}\n", pending.symbol->name,
              toString(pending.bounds));

  auto const *symRef = toSymbolRef(*pending.symbol);

  // Add an edge from every driver of each interval overlapping the read,
  // annotated with the part of the interval that is read. Walking the
  // drivers keeps the ranges exact: a node covering the whole range is
  // itself recorded as a driver of it, so stopping at one would hide the
  // blocks that co-drive part of the range. Where the interval map has
  // split one driver's range into abutting intervals, the edges for them
  // are merged back into one.
  drivers.forEachDriverInterval(
      *pending.symbol, pending.bounds,
      [&](DriverBitRange intervalBounds, DriverList const &driverList) {
        auto edgeBounds = intervalBounds.intersection(pending.bounds);
        if (!edgeBounds.has_value()) {
          return;
        }
        for (auto const &source : driverList) {
          if (source.node != nullptr) {
            graph.addDependency(*source.node, *pending.node, symRef,
                                *edgeBounds, pending.edgeKind);
          }
        }
      });
}

void PhaseBarrier::resolveVariableHookups() {
  for (auto const &hookup : shared.hookups) {
    if (auto *varNode = variables.lookup(*hookup.variable, hookup.bounds)) {
      graph.addDependency(*hookup.driver, *varNode, hookup.edgeSymbol,
                          hookup.bounds);
    }
  }
  shared.hookups.clear();
}

void PhaseBarrier::resolveRvaluesSequential() {
  for (auto const &pending : shared.rvalues) {
    addEdgesFor(pending);
  }
}

void PhaseBarrier::resolveRvaluesParallel() {
  // Group the R-values by target node so that each target's incoming edges
  // are added from a single thread. Sorting in place and recording where
  // each run starts avoids a per-target index list, which on large designs
  // can take many MB.
  auto &queue = shared.rvalues;
  std::ranges::sort(queue, std::less<NetlistNode *>{}, &PendingRvalue::node);

  // Run r covers queue[runStarts[r] .. runStarts[r + 1]).
  std::vector<size_t> runStarts{0};
  for (size_t i = 1; i < queue.size(); ++i) {
    if (queue[i].node != queue[i - 1].node) {
      runStarts.push_back(i);
    }
  }
  runStarts.push_back(queue.size());

  FirstException failure;
  auto &workers = threadPool();
  workers.detach_blocks(
      size_t{0}, runStarts.size() - 1, [&](size_t begin, size_t end) {
        for (size_t r = begin; r < end; ++r) {
          for (size_t i = runStarts[r]; i < runStarts[r + 1]; ++i) {
            failure.capture([&] { addEdgesFor(queue[i]); });
          }
        }
      });
  workers.wait();
  failure.rethrow();
}

void PhaseBarrier::resolve(BuildProfile &profile) {
  profile.deferredPendingRValueCount = shared.rvalues.size();

  resolveVariableHookups();

  if (useThreadPool(shared.rvalues.size(), options.parallelRValueThreshold)) {
    resolveRvaluesParallel();
  } else {
    resolveRvaluesSequential();
  }
  shared.rvalues.clear();
  pool.reset();
}

} // namespace slang::netlist
