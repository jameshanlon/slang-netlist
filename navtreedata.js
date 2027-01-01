/*
 @licstart  The following is the entire license notice for the JavaScript code in this file.

 The MIT License (MIT)

 Copyright (C) 1997-2020 by Dimitri van Heesch

 Permission is hereby granted, free of charge, to any person obtaining a copy of this software
 and associated documentation files (the "Software"), to deal in the Software without restriction,
 including without limitation the rights to use, copy, modify, merge, publish, distribute,
 sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is
 furnished to do so, subject to the following conditions:

 The above copyright notice and this permission notice shall be included in all copies or
 substantial portions of the Software.

 THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING
 BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
 DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

 @licend  The above is the entire license notice for the JavaScript code in this file
*/
var NAVTREE =
[
  [ "slang-netlist", "index.html", [
    [ "Features", "index.html#features", null ],
    [ "Support and contributions", "index.html#support-contributions", null ],
    [ "License", "index.html#license", null ],
    [ "User guide", "user-guide.html", [
      [ "Getting started", "user-guide.html#getting-started", [
        [ "Installing the Python package", "user-guide.html#install-pypi", null ],
        [ "Building from source", "user-guide.html#install-source", null ]
      ] ],
      [ "CLI usage", "user-guide.html#cli-usage", [
        [ "General options (slang-netlist)", "user-guide.html#cli-general", null ],
        [ "Query commands", "user-guide.html#cli-queries", null ],
        [ "Reports", "user-guide.html#cli-reports", null ],
        [ "Export and serialization", "user-guide.html#cli-export", null ],
        [ "slang-report", "user-guide.html#cli-report", null ]
      ] ],
      [ "Python bindings", "user-guide.html#python-bindings", [
        [ "Building a graph", "user-guide.html#python-building", null ],
        [ "Querying the graph", "user-guide.html#python-querying", null ],
        [ "Running the slang-netlist queries", "user-guide.html#python-query", null ],
        [ "Path finding", "user-guide.html#python-pathfinding", null ],
        [ "Iterating over nodes", "user-guide.html#python-iterating", null ]
      ] ],
      [ "Performance tuning", "user-guide.html#performance", [
        [ "Threading", "user-guide.html#perf-threads", null ],
        [ "Profiling", "user-guide.html#perf-stats", null ],
        [ "Considerations", "user-guide.html#perf-considerations", null ]
      ] ],
      [ "Analysis model", "user-guide.html#analysis-model", [
        [ "No-synthesis elaboration", "user-guide.html#analysis-no-synthesis", null ],
        [ "Bit dependency resolution", "user-guide.html#bit-dependency-resolution", null ],
        [ "Black-boxed instances", "user-guide.html#black-boxes", null ],
        [ "Glob pattern syntax", "user-guide.html#glob-syntax", null ],
        [ "SystemVerilog support", "user-guide.html#sv-support", null ]
      ] ],
      [ "Potential use cases", "user-guide.html#use-cases", null ]
    ] ],
    [ "Developer guide", "developer-guide.html", [
      [ "Environment", "developer-guide.html#environment", [
        [ "CMake presets", "developer-guide.html#cmake-presets", null ],
        [ "Pre commit", "developer-guide.html#pre-commit", null ],
        [ "Ubuntu Docker environment", "developer-guide.html#ubuntu-docker", null ]
      ] ],
      [ "Testing", "developer-guide.html#testing", [
        [ "Unit tests", "developer-guide.html#unit-tests", null ],
        [ "External tests", "developer-guide.html#external-tests", null ]
      ] ],
      [ "Architecture", "developer-guide.html#architecture", [
        [ "Graph data structures", "developer-guide.html#arch-graph", null ],
        [ "Graph construction", "developer-guide.html#arch-construction", [
          [ "Multithreading", "developer-guide.html#arch-multithreading", null ]
        ] ],
        [ "Analysis and queries", "developer-guide.html#arch-analysis", null ],
        [ "Tooling", "developer-guide.html#arch-tooling", null ],
        [ "Dependencies", "developer-guide.html#arch-deps", null ]
      ] ],
      [ "Internals", "developer-guide.html#internals", [
        [ "Data flow analysis", "developer-guide.html#internals-dfa", null ],
        [ "Graph structure", "developer-guide.html#internals-graph", null ],
        [ "Bit dependency resolution", "developer-guide.html#internals-bit-aligned", null ],
        [ "Cross-port cut propagation", "developer-guide.html#internals-cut-propagation", null ],
        [ "Multi-instantiated modules", "developer-guide.html#internals-canonical-bodies", null ],
        [ "Black-boxed instances", "developer-guide.html#internals-black-boxes", null ],
        [ "Operation nodes", "developer-guide.html#internals-operations", [
          [ "Graph shape", "developer-guide.html#internals-operations-shape", null ],
          [ "The lowering mechanism", "developer-guide.html#internals-operations-mechanism", null ],
          [ "Conditional operators", "developer-guide.html#internals-operations-conditionals", null ],
          [ "Cost", "developer-guide.html#internals-operations-cost", null ]
        ] ],
        [ "Known limitations", "developer-guide.html#internals-limitations", null ]
      ] ]
    ] ],
    [ "Namespaces", "namespaces.html", [
      [ "Namespace List", "namespaces.html", "namespaces_dup" ],
      [ "Namespace Members", "namespacemembers.html", [
        [ "All", "namespacemembers.html", null ],
        [ "Functions", "namespacemembers_func.html", null ],
        [ "Enumerations", "namespacemembers_enum.html", null ]
      ] ]
    ] ],
    [ "Classes", "annotated.html", [
      [ "Class List", "annotated.html", "annotated_dup" ],
      [ "Class Index", "classes.html", null ],
      [ "Class Hierarchy", "hierarchy.html", "hierarchy" ],
      [ "Class Members", "functions.html", [
        [ "All", "functions.html", "functions_dup" ],
        [ "Functions", "functions_func.html", "functions_func" ],
        [ "Variables", "functions_vars.html", null ],
        [ "Typedefs", "functions_type.html", null ],
        [ "Related Symbols", "functions_rela.html", null ]
      ] ]
    ] ],
    [ "Files", "files.html", [
      [ "File List", "files.html", "files_dup" ],
      [ "File Members", "globals.html", [
        [ "All", "globals.html", null ],
        [ "Macros", "globals_defs.html", null ]
      ] ]
    ] ]
  ] ]
];

var NAVTREEINDEX =
[
"BuildProfile_8hpp.html",
"classslang_1_1netlist_1_1NetlistGraph.html#a1ad2d2fce85040c56e183ebe2b918a4a",
"classslang_1_1netlist_1_1Port.html#a07ecac0f96f9daa9813dd76dea8173a7",
"namespaceslang_1_1netlist.html#a82b2f8e2e6e404d274ad42bbf1201a6da7aeb0277500c86e4aa6bd23f9a737942",
"structslang_1_1netlist_1_1VisitAll.html#ae6e68854d321ffc61bcff0134e71a93a"
];

var SYNCONMSG = 'click to disable panel synchronization';
var SYNCOFFMSG = 'click to enable panel synchronization';
var LISTOFALLMEMBERS = 'List of all members';