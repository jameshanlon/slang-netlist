
# Change log

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](http://keepachangelog.com/)
and this project adheres to [Semantic Versioning](http://semver.org/).

## [Unreleased]

## [v0.15.0]

Library features:
* Add `NetlistQuery`, which runs the `slang-netlist` queries (registers,
  find, fan-in and fan-out, sensitivity, constant and per-bit drivers) and
  returns structured rows, so they can be used without the CLI.
  `QueryFilters` applies the `--scope` and `--name` filters and `NodeSpec`
  parses `name[hi:lo]`. A single-node query takes a `NodeSpec` and combines
  its results over every node with that exact path whose bits overlap the
  range.
* Add `NetlistGraph::lookupAll`, returning every node with a given path.

Python bindings:
* Expose `NetlistQuery`, `QueryFilters`, `NodeSpec`, the query row types,
  `describe_node` and `describe_operation`, so the `slang-netlist` queries
  can be run from Python. A single-node query takes a `name[hi:lo]` string
  or a `NodeSpec`.

Driver changes:
* `--scope` in `slang-netlist` accepts a glob as well as a literal path, as
  it does in `slang-report`, and keeps everything in or below a matching
  scope.
* `--fan-out`, `--fan-in`, `--sensitivity` and `--constant-drivers` take an
  exact path with an optional bit range, like `--drivers`, and combine their
  results over every node with that path. `--from` and `--to` take the same
  form, and a path search tries each node an endpoint resolves to. A name or
  range that matches no node is an error. `--sensitivity` no longer treats
  its argument as a glob. `--fan-out` and `--fan-in` previously followed only
  one of the nodes sharing a path, so the cone from a signal split at port
  connection boundaries was incomplete.
* `--scope` and `--name` are rejected by commands that do not list nodes,
  rather than silently ignored.

Library changes:
* Keep a control dependency and a data dependency between the same pair of
  nodes on separate edges. The control dependency was absorbed into the data
  edge, so it could not be told apart from it.
* Remove the `drain_pending_rvalues_seconds` and `drain_merges_seconds`
  fields from `--stats-json`, which were always zero.
* Share driver maps between the flow states of a procedural block until one
  of them is written, so a branch no longer copies every value the block has
  seen. Blocks with many branches, such as unrolled nested loops, build
  several times faster.
* Decompose a replication once rather than once per copy, and align the two
  sides of an assignment in a single pass, so that wide replications such as
  `{65536{s}}` no longer take seconds to build. (#195, @xzifork)

Bug fixes:
* Read an assignment's right-hand side before driving its target, so
  `t = t & b` no longer reports a false self-loop.
* Fix a false dependency on a later write when a block defines the top bit
  of a value on its own, as in `p[2] = 1'b0`.
* Treat a block clocked by a select, member or expression event, such as
  `@(posedge clks[0])`, as sequential rather than combinational.
* Keep only the selected arm of a `?:` with a constant condition when
  resolving assignments bit by bit.
* Record the drivers in the body of a `for` loop that the data flow analysis
  cannot unroll, such as one over a static loop variable or with a
  non-constant bound. The body was analysed and then discarded, so
  `b = 8'd0; for (i = 0; i < 8; i = i + 1) b[i] = ^(g >> i);` reported no
  path from `g` to `b` and reported the loop's own header assignments as
  combinational loops. Such a loop is now walked once, and reads of its loop
  variables are no longer recorded. A loop broken out of with `break` keeps
  the earlier behaviour.
* Record the sensitivity of a block clocked through a modport port, such as
  `always_ff @(posedge b.clk)`. The clock was looked up on the port rather
  than on the interface variable it refers to, so the flop had no clock edge.
  (#181, @ozkanerbatuhan)
* Model `x++`, `++x`, `x--` and `--x` as writes of their operand. They were
  recorded only as reads, so `t = a; t++; y = t;` reported a combinational
  loop through `t = a` and left the increment out of the path to `y`.
* Make a write on one side of a `?:`, or in the right operand of `&&`, `||`
  or `->`, depend on the condition that decides whether it runs. In
  `t = a; y = c ? t++ : a; z = t;`, `z` had no dependency on `c`.
* Read the target of a compound assignment such as `x += y`.
* Drive a read from an earlier definition in the block that only partly
  overlaps it.
* Resolve `&`, `|`, `^`, `~^` and `~` bit by bit, and drop the operands of
  `&` and `|` at bits where a constant decides the result. Every bit of a
  masked expression such as `({2{p}} & 2'b01) | ({2{q}} & 2'b10)` depended on
  every bit of its operands, which reported false combinational loops. With
  `--expand-operations` these operators are still treated as a whole.
  (#190, @xzifork)
* Sign extend a signed operand that is cast to a wider unsigned type, as in
  `t4'(n)`. Its extension bits were recorded as constant zeros and now have no
  driver, as for other sign extensions. (#190, @xzifork)
* Keep the dependencies of a streaming concatenation, string or unpacked value
  that is cast to an integral type, as in `t8'({<<{b}})`. (#190, @xzifork)
* Connect the signals an `iff` qualifier reads, as in
  `@(posedge clk iff en)`, to the register it gates.
* Skip dead operands of constant `?:`, `&&`, `||` and `->` expressions in
  port connections.
* Connect a driver of an output port to every port node it overlaps. When a
  concatenation in the parent split the port into several nodes, a driver
  covering more than one of them, such as `assign o = i + 1'b1;` with
  `--no-resolve-assign-bits`, was not connected to the port at all.

## [v0.14.0]

Python bindings:
* The Python package depends on the matching `pyslang` release from PyPI
  instead of bundling its own copy, and installs only the `pyslang_netlist`
  extension.
* Build `cp311-abi3` wheels for Linux, macOS and Windows and publish them to
  PyPI as `pyslang-netlist` on release. The minimum supported Python version
  is now 3.11.

Library changes:
* Pin slang to the v12.2 release.

Bug fixes:
* Report the project version from `--version` in `slang-netlist` and
  `slang-report`, instead of slang's version.

## [v0.13.0]

Library features:
* Add an `Operation` netlist node naming the operator applied at a point in
  an expression, together with its result width and signedness. Enabled by
  `BuilderOptions::expandOperations` (off by default), which expands binary,
  unary and conditional operators on the right-hand side of an assignment
  into operator nodes upstream of the segment's `Assignment`.

Library changes:
* Bump the netlist JSON format to version 4: `Operation` nodes are
  serialised with `op`, `width` and `signed` fields. Version 3 files are
  rejected, so serialised graphs must be regenerated.
* Rename the edge-reusing `addEdge` on `DirectedGraph` and `Node` to
  `getOrAddEdge`, and the unconditional `addNewEdge` to `addEdge`. The
  callerless `NetlistGraph::addEdge` is removed in favour of the base-class
  overloads.
* Merge parallel edges that carry contiguous ranges of the same symbol into a
  single edge once construction has finished
  (`NetlistGraph::mergeParallelEdges`), so the edge set no longer depends on
  the order in which ranges were emitted. Edge counts are now reproducible
  across runs at a fixed thread count.

Driver features:
* Add `--expand-operations`, reporting each operator along a traced path
  instead of a single `assignment` note.

Driver changes:
* Report the new edge-merging phase in `--stats` and `--stats-json`.
* Accept `--save-netlist` alongside `--load-netlist`, writing the loaded graph
  back out instead of reporting that no action was specified.

Python bindings:
* Add `NodeKind.Operation` and the `Operation` class exposing `op`,
  `op_kind`, `width` and `is_signed`, plus the `expand_operations` keyword
  on `NetlistGraph.build`.

Bug fixes:
* Depend on the index of a non-constant select, and on every bit it may
  address: `assign y = r[sel]` previously depended only on `r[0]`, and
  `q[i*8 +: 8] <= d` drove only `q[7:0]`. (#138, @raylei50653)
* Keep earlier definitions of a vector written through a non-constant select
  in a procedural block, since such a write may leave any bit untouched.
  (#138, @raylei50653)
* Fix a crash, and drivers reported against the wrong bits, when a write
  lands inside an already-driven range and a later write overlaps part of it.
* Escape special characters in DOT labels, so designs using escaped
  identifiers render correctly.
* Fix `matches` conditions dropping drivers: `assign y = v matches P ? a : b`
  left `y` undriven.
* Stop folding `if (C matches P)` to one arm when `C` is constant, since the
  outcome still depends on the pattern.
* Keep dependencies on operands that follow a `?:` in an expression:
  `(c ? a : b) & mask` previously lost `mask`.
* Make the netlist independent of the order procedural blocks are processed,
  so every thread count yields the same graph. Edges were lost when several
  blocks drove the same register, such as one initialised in an `initial`
  block and driven by a clocked block.
* Keep the edges from every block driving part of a register, rather than
  only the one writing all of it.
* Fix a deadlock when two threads add reciprocal edges between the same pair
  of nodes.
* Preserve the driven symbol on every edge when one node drives another
  through more than one symbol.
* Preserve parallel edges when loading a netlist from JSON. Saved netlists
  need only be reloaded, not regenerated.

## [v0.12.0]

Library features:
* Add `NetlistGraph::getDrivers(NetlistNode const&)`, returning the unique
  immediate drivers of any node, including those without a symbol and bit
  range such as `Assignment` and `Conditional`. (#96, @Intuity)

Driver features:
* Report netlist node and edge counts in `--stats` and `--stats-json`.

Python bindings:
* Port the bindings from pybind11 to nanobind, matching pyslang, so slang
  objects can be passed between the two extensions. The `nanobind-backend`
  package is now a runtime dependency.
* Add a `pyproject.toml` so the bindings can be built and installed as a
  Python package dependency. (#92, @Intuity)
* Add `NetlistGraph.get_drivers(node)`. (#96, @Intuity)
* Add `NetlistNode.get_location()`, returning a `(file, line, column)` tuple
  or `None`. (#98, @Intuity)

Bug fixes:
* Create dependency edges for nets declared with an initialiser
  (`wire w = expr;`), which were previously unconnected.
* Resolve partial reads of registers (bit-selects and concatenations of
  selects, e.g. in port connections) to their `State` node.
* Resolve partial reads of interface members, such as struct fields or
  part-selects in port connections.

## [v0.11.0]

Library features:
* Record the resolved hierarchical path of each black-boxed instance on the
  graph (`NetlistGraph::getBlackBoxPaths`) and add
  `NetlistGraph::getBlackBoxCoverage(NetlistNode const&)`, which classifies
  any node as outside, on the boundary of, or contained in a black box.
* Add `NetlistGraph::getBitDrivers(name, bounds)`, returning the per-bit
  drivers of a symbol (one entry per contributing edge, clipped to the
  queried range), unlike `getDrivers` which returns the deduplicated node
  set.

Library changes:
* Bump the netlist JSON format to version 3: black-box instance paths are
  serialised in a new `blackBoxes` field.

Driver features:
* Add `--sensitivity <name>`, reporting the clocks and resets gating a named
  node (a register's own clocking edges, or the union over registers in a
  combinational node's fan-out).
* Add `--constant-drivers <name>`, reporting the constant values driving a
  named node when it is tied off to literals.
* Add `--format <table|json>` and `-o`/`--output <file>` to the tabular query
  commands (`--report-registers`, `--find`, `--find-regex`, `--fan-out`,
  `--fan-in`, `--sensitivity`, `--constant-drivers`); `json` emits an array of
  objects keyed by the column headers.
* Add `--drivers <name[bit-range]>`, reporting per bit which node drives a
  named signal. An optional bit-range suffix (`m.sig[3:0]`, `m.sig[2]`)
  narrows the query; without one the whole signal is reported.
* `--netlist-dot` can now be scoped: combined with `--fan-out`, `--fan-in`, or
  `--from`/`--to` it renders only that cone or path (the induced subgraph)
  instead of the whole netlist.
* `--from` and `--to` may now be used on their own: a lone `--from` reports the
  combinational fan-out cone (like `--fan-out`) and a lone `--to` the fan-in
  cone (like `--fan-in`), for both tabular output and scoped `--netlist-dot`.
* Add `--scope <path>` and `--name <pattern>` filters to the node-listing query
  commands (`--report-registers`, `--find`, `--find-regex`, `--fan-out`,
  `--fan-in`, `--sensitivity`). `--scope` restricts output to a hierarchical
  subtree (segment-aware, so `top.cpu` excludes `top.cpu2`); `--name` restricts
  to nodes whose path matches a glob. Both are repeatable and combine as
  in-scope AND name-match.

## [v0.10.0]

Library features:
* Add `NetlistGraph::getConstantDrivers(NetlistNode&)`, which returns the
  `Constant` nodes feeding a node when its combinational fan-in bottoms out
  only at constants, and an empty result otherwise (e.g. when a `State` node
  or an undriven top-level input reaches it).
* Extend the wildcard syntax used by symbol-selection and report filters:
  `*` matches a single `.`-separated segment, `**`/`...` match recursively
  across segments, and `?` matches a single non-`.` character.

Library changes:
* Black-box matching now uses the wildcard syntax against module definition
  names and hierarchical instance paths, rather than plain name/path matching.

Driver features:
* Add `slang-report` CLI, a companion to `slang-netlist` that surfaces
  AST-level information during design exploration without re-compiling.
  The equivalent `--report-*` flags (and `--ast-json`) are removed from
  `slang-netlist`.
  - The `--ports`, `--variables`, and `--drivers` modes accept
    `--format=<table|json>` (default `table`); JSON is emitted via slang's
    `JsonWriter`.
  - Enrich the tabular reports: `--ports` gains width and net-type columns;
    `--variables` gains type, width, kind, and driver-count columns and now
    lists nets alongside variables.
  - `--scope <path>` restricts all four modes to one or more named
    hierarchical scopes.
  - `--name <pattern>` filters the tabular modes by hierarchical-path glob;
    multiple patterns combine with OR semantics.
  - `-o,--output <file>` writes output to a file instead of stdout (`-`
    for stdout).

Python bindings:
* Add `NetlistGraph.get_constant_drivers()`.
* Remove `ReportDrivers` and `ReportVariables`; use `slang-report` instead.

## [v0.9.0] 2026-05-08

Library features:
* Add a black-box mechanism (`BuilderOptions::blackBoxes`,
  `--black-box`, `black_boxes=` in Python) that skips body traversal
  for matched instances, keeping only port-boundary connectivity.
  Names match either a module definition or a hierarchical instance
  path.

Library changes:
* Reduce peak memory and improve build throughput. Cumulative effect on
  RTLMeter designs: roughly 19% lower peak RSS and 5% lower netlist-build
  wall time (Phase 4 alone runs ~30% faster):
  - `SymbolReference` is interned per graph in a new `SymbolTable` and
    edges hold a pointer into it instead of copies of the name/path/location.
  - `DirectedGraph` edges are owned by their source node via `unique_ptr`,
    with the target storing a raw pointer (replacing `shared_ptr` on both
    ends and dropping the per-edge control block + atomic refcount).
  - Per-node `outEdgeIndex` is allocated lazily, only once a node's
    out-degree exceeds 16.
  - `PendingRvalueQueue::resolveParallel` partitions by target via an
    in-place sort + run-start vector instead of an
    `unordered_map<NetlistNode*, vector<size_t>>`.
  - `drain` now releases per-task buffers as it consumes them.

## [v0.8.0] 2026-05-06

Library features:
* Add `NetlistGraph::getSensitivity(NetlistNode)` to query the clock/edge
  sensitivity of a node from the graph itself, rather than reaching into
  builder-internal pending-r-value state.

Python bindings:
* Expose `VisitAll` for forcing lazy AST construction before freezing.
* Expose `unfreeze_compilation()` wrapping slang's `Compilation::unfreeze()`,
  which pyslang does not bind.

Bug fixes:
* Fix a ternary nested inside an outer concatenation losing edges from
  its arms when `baseOffset > 0`.
* Fix non-canonical sibling instance pairing so driver lookups resolve
  through to the truly canonical body instead of a stale alias.

Library changes:
* Internal refactor of `NetlistBuilder`: extracted `BuildPipeline`,
  `CanonicalBodyResolver`, `NodeFactory`, `PendingRvalueQueue` and
  `PortConnectionHandler` into their own translation units. No
  observable behaviour change.

## [v0.7.0] 2026-04-29

Library features:
* Represent constant-value drivers as a new `Constant` netlist node kind.
  These are inferred for pure-literal RHSs, constant-foldable expressions
  (including narrowing conversions of literals like `b = 1`), zero-extension bits
  of widening conversions, literal port connections, and constant arms of
  conditional operators.  Sign-extension padding still produces no driver. The
  `NetlistDot`, `NetlistSerializer` (best-effort integer round-trip via
  `SVInt::fromString`) and `NodeKind::Constant` filter paths all handle the new
  kind.
* Propagate concat-induced cut points across module port boundaries so that
  paths through concatenated ports stay bit-precise. The formal port nodes
  and the module-internal assignments are split at the same bit boundaries
  as the actual concat, removing cross-bit edges through patterns like
  `sub u(.x({b,a}), .y({d,c}))`. Cut hints flow down the hierarchy via
  pass-through ports. Enabled by default; set
  `BuilderOptions::propCutsAcrossPorts = false` to restore the legacy
  whole-word port behaviour.

Driver features:
* Add `--no-prop-cuts-across-ports` to disable cross-port cut propagation.

Bug fixes:
* Fix a bug where every non-canonical instance of a
  multi-instantiated module was left without per-bit connectivity. Slang's
  `AnalysisManager` deduplicates equivalent instance bodies and stores drivers
  only against the canonical one, so previously only one instance of each module
  received port-node and internal-assignment wiring; every other instance appeared
  as dangling nodes and any path through it was silently dropped. `NetlistBuilder`
  now redirects driver lookups for non-canonical bodies to their canonical
  counterpart so each instance gets its own independent subgraph.

Library changes:
* Move parallel-execution settings (`parallel`, `numThreads`,
  `parallelRValueThreshold`) into `BuilderOptions`. `NetlistGraph::build`
  now takes a single `BuilderOptions` argument instead of separate parameters.

## [v0.6.0] 2026-04-24

Library features:
* Preserve bit alignment across concatenations, replications, same-width and
  widening conversions, and equal-width conditional operators on both the
  assignment and port-connection paths. Enabled by default; set
  `BuilderOptions::resolveAssignBits = false` to restore the legacy
  whole-expression behaviour where each LSP on one side of an assignment fans
  into every LSP on the other side. Expression shapes the decomposition cannot
  handle (width-mismatched assignments or port connections, narrowing
  conversions, non-integral types, etc.) transparently fall back to the legacy
  walk.

Driver features:
* Add `--no-resolve-assign-bits` to restore the legacy whole-expression driver
  fan-out behaviour.

Python bindings:
* Add `resolve_assign_bits` kwarg to `NetlistGraph.build`.

## [v0.5.1] 2026-04-19

Library features:
* Attempt to improve parallel performance with threads:
  - Parallelise Phase 4 R-value resolution across a thread pool.
  - Restructure parallel Phase 2 DFA to use slang's `AnalysisManager` directly.
  - Make `DirectedGraph`, `ValueTracker`, and `VariableTracker` thread-safe with
    fine-grained per-node and per-key locking.
  - Add per-slot allocators in `ValueTracker` and `VariableTracker` to eliminate
    allocator contention.
  - Eliminate `FileTable` contention in the phase-two builder path.
  - Cache `SymbolReference` construction and hoist per-rvalue `BumpAllocator` to
    `DataFlowAnalysis` member to reduce allocations in hot paths.
* Update slang dependency and refactor `LSPUtilities`.

Driver features:
* Add build profiling instrumentation and `--stats` reporting with per-phase
  timing breakdowns.

Bug fixes:
* Fix thread-unsafe lazy AST resolution in parallel DFA pass by forcing
  statement visiting in the sequential `VisitAll` phase.
* Fix null `DriverInfo::node` in `addDriversToNode`.
* Fix handling of always blocks with non-timed bodies.
* Fix assertion in `setVariable` for non-contiguous ranges.

## [v0.5.0] 2026-04-12

Library features:
* Add combinational fan-in and fan-out queries on `NetlistGraph`.
* Add wildcard and regex node search via `findNodes()` and `findNodesRegex()`.
* Add support for finding combinational paths between netlist nodes.
* Add lookup of netlist nodes by name and bit range.
* Resolve `getDrivers()` via `NetlistGraph` rather than builder-internal state.
* Make `NetlistBuilder` and supporting classes private implementation details behind a `NetlistGraph::build()` method.
* Skip uninstantiated instances in `VisitAll` to avoid spurious elaboration.

Driver features:
* Add `--fan-out` and `--fan-in` commands to report combinational fan cones.
* Add `--find` and `--find-regex` commands to search for named nodes.
* Report execution time and peak memory statistics.

Python bindings:
* Expose `build()`, `get_drivers()`, `get_comb_fan_out()`, `get_comb_fan_in()`,
  `find_nodes()`, and `find_nodes_regex()` on `NetlistGraph`.

Bug fixes:
* Fix non-blocking assignment assertion.
* Fix Python netlist builder setup. (#63, @sai-cogni)
* Fix GCC build.

## [v0.4.0] 2026-03-15

Library features:
* Remove slang AST references from the netlist graph, replacing `SourceLocation`
  with a self-contained `TextLocation` type. This decouples the graph from the
  compilation object and enables serialisation.
* Add JSON serialisation and deserialisation of `NetlistGraph` via
  `NetlistSerializer`. The CLI exposes `--save-netlist` and `--load-netlist`
  flags.
* Eliminate all mutexes from the parallel netlist build by restructuring shared
  state.

Testing:
* Expand unit test suite, adding dedicated test files for diagnostics, driver
  map, DOT rendering, report visitors, serialisation round-trips, path finding, and value tracker edge cases.

## [v0.3.0] 2026-03-02

Library features:
* Parallelise `NetlistBuilder` using a two-phase approach: phase 1 sequentially
  visits the AST to build ports, variables and instance structure; phase 2
  dispatches procedural-block and continuous-assignment analysis to a thread
  pool. Thread safety is provided by a concurrent map in `ValueTracker` and
  internal mutexes in `NetlistGraph` and `VariableTracker`.

Bug fixes:
* Fix crashes in `DriverMap` and `ValueTracker` when handling split driver
  intervals.
* Fix crash due to null current-state node in `DataFlowAnalysis`.
* Fix `IntervalMap::difference` when the subtracted range starts at the current
  iterator position.
* Fix `IntervalMap` assertion triggered by `DriverBitRange` with descending
  bounds (e.g. `[3:0]` stored as `ConstantRange{3, 0}`).
* Propagate return code correctly after a parsing or elaboration error.
* Skip automatic variables in data-flow analysis.
* Remove spurious `UNREACHABLE` for non-interface variables and modport ports.

## [v0.2.0] 2025-12-28

Library features:
* Improve the performance of merging drivers by avoiding cloning interval maps and adding a special case for matching ranges.
* Improve labeling of the bit ranges on netlist edges.
* Add basic combinational loop detection.

Driver features:
* Add options to report variables, ports and registers to stdout, formatted as tabular data.

Python bindings:
* Add binding to iterate over nodes in the netlist.

Bug fixes:
* Handling of driver overlap cases.

## [v0.1.0] 2025-11-22

This is the initial release of slang netlist. It represents an early milestone
in the project since it was separated from upstream slang and mostly rewritten
on the way, but includes a baseline set of features, infrastructure and
documentation.
