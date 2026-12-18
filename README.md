[![Build and test](https://github.com/jameshanlon/slang-netlist/actions/workflows/build.yml/badge.svg)](https://github.com/jameshanlon/slang-netlist/actions/workflows/build.yml)
[![Documentation](https://github.com/jameshanlon/slang-netlist/actions/workflows/docs.yml/badge.svg)](https://github.com/jameshanlon/slang-netlist/actions/workflows/docs.yml)
[![codecov](https://codecov.io/gh/jameshanlon/slang-netlist/graph/badge.svg?token=ZLC0ZNECXJ)](https://codecov.io/gh/jameshanlon/slang-netlist)
[![PyPI](https://img.shields.io/pypi/v/pyslang-netlist.svg)](https://pypi.org/project/pyslang-netlist/)

# Slang Netlist

Slang Netlist is built on top of [slang](https://sv-lang.com) for analysing the
source-level static connectivity of a SystemVerilog design. It uses slang's AST
and data-flow analyses to construct a dependency graph of operations and
provides facilities for interacting with this data structure.

Slang Netlist is a C++ library and provides a command-line tool for interactive
use, and a Python module for straightforward integration into scripts.  Possible
applications include connectivity checks, CDC checks and timing path estimation.


## Features

- Bit-level resolution of data dependencies across continuous and procedural
  assignments.
- Procedural flow analysis in always blocks, including evaluation of
  constant-valued conditions, unrolling of static loops, and tracking of
  non-blocking assignments.
- Path finding and combinational loop detection.
- Driver, port, and register reporting.
- Multithreaded netlist construction for large designs.
- A command-line tool (``slang-netlist``) for interactive use, plus a
  companion tool (``slang-report``) that surfaces the underlying AST
  information, such as port declarations, typed variables and nets,
  drivers, and the elaborated AST as JSON. Both tools have shared
  glob-aware ``--scope`` and ``--name`` filters.
- Python bindings for scripting.

## Example

Here's how to trace a path in a ripple-carry adder using the command-line tool:

```systemverilog
module rca
  #(parameter p_width = 8)
  (input  logic               i_clk,
   input  logic               i_rst,
   input  logic [p_width-1:0] i_op0,
   input  logic [p_width-1:0] i_op1,
   output logic [p_width-1:0] o_sum,
   output logic               o_co);

  logic [p_width-1:0] carry;
  logic [p_width-1:0] sum;
  logic [p_width-1:0] sum_q;
  logic               co_q;

  assign carry[0] = 1'b0;
  assign {o_co, o_sum} = {co_q, sum_q};

  for (genvar i = 0; i < p_width - 1; i++) begin
    assign {carry[i+1], sum[i]} = i_op0[i] + i_op1[i] + carry[i];
  end

  always_ff @(posedge i_clk or posedge i_rst)
    if (i_rst) begin
      sum_q <= {p_width{1'b0}};
      co_q  <= 1'b0;
    end else begin
      sum_q <= sum;
      co_q  <= carry[p_width-1];
    end

endmodule
```

Specifying start and end points for a path, ``slang-netlist`` searches for paths
between these points and returns information about a path, if it finds one.

```sh
slang-netlist rca.sv --from rca.i_op1 --to rca.o_sum
```

Example output:

```
tests/driver/rca.sv:6:31: note: input port i_op1
   input  logic [p_width-1:0] i_op1,
                              ^
tests/driver/rca.sv:6:31: note: value rca.i_op1[0]
   input  logic [p_width-1:0] i_op1,
                              ^
tests/driver/rca.sv:19:12: note: assignment
    assign {carry[i+1], sum[i]} = i_op0[i] + i_op1[i] + carry[i];
           ^
tests/driver/rca.sv:10:23: note: value rca.carry[1]
  logic [p_width-1:0] carry;
                      ^
...
tests/driver/rca.sv:28:7: note: assignment
      co_q  <= carry[p_width-1];
      ^
tests/driver/rca.sv:13:23: note: value rca.co_q[0]
  logic               co_q;
                      ^
tests/driver/rca.sv:13:23: note: value rca.co_q[0]
  logic               co_q;
                      ^
tests/driver/rca.sv:16:10: note: assignment
  assign {o_co, o_sum} = {co_q, sum_q};
         ^
tests/driver/rca.sv:7:31: note: value rca.o_sum[7:0]
   output logic [p_width-1:0] o_sum,
                              ^
tests/driver/rca.sv:7:31: note: output port o_sum
```

### Python bindings

The same kind of analysis can be performed using the Python bindings. The
following example builds a netlist for a small ALU and checks connectivity
between ports (see [examples/connectivity_check.py](examples/connectivity_check.py)):

```python
import pyslang
import pyslang_netlist

# Compile the design.
tree = pyslang.syntax.SyntaxTree.fromText(r"""
  module alu(
    input  logic [7:0] a, b,
    input  logic       sel,
    output logic [7:0] result
  );
    assign result = sel ? (a + b) : (a - b);
  endmodule
""")
comp = pyslang.ast.Compilation()
comp.addSyntaxTree(tree)

# Elaborate the design (getAllDiagnostics does this), then freeze it for
# analysis.
assert not any(d.isError() for d in comp.getAllDiagnostics())
pyslang_netlist.VisitAll().run(comp)
comp.freeze()

# Run analysis, then unfreeze so the builder can keep elaborating.
am = pyslang.analysis.AnalysisManager()
am.analyze(comp)
comp.unfreeze()

# Build the netlist.
graph = pyslang_netlist.NetlistGraph()
graph.build(comp, am)

# Check connectivity between two ports.
finder = pyslang_netlist.PathFinder()
path = finder.find(graph.lookup("alu.a"), graph.lookup("alu.result"))
assert not path.empty()
```

## Installation

### Python package

The Python bindings are published on PyPI as
[`pyslang-netlist`](https://pypi.org/project/pyslang-netlist/):

```sh
pip install pyslang-netlist
```

This installs the `pyslang_netlist` module along with the matching `pyslang`
release it depends on. Pre-built wheels are available for Linux (x86_64 and
aarch64), macOS and Windows, and require Python 3.11 or later. The package
contains only the Python module; the `slang-netlist` and `slang-report`
command-line tools must be built from source.

### Building from source

Prerequisites:
- CMake >= 3.20
- Python 3
- C++20 compiler:
  - GCC 13 or later
  - Clang 17 or later
  - Apple Clang 17 or later (Xcode 16.4 or later)

```sh
git clone https://github.com/jameshanlon/slang-netlist.git
cd slang-netlist
cmake -B build \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX=$PWD/install \
    -DENABLE_PY_BINDINGS=ON
cmake --build build -j --target install
ctest --test-dir build
```

The Python bindings can also be built and installed from a source checkout
with `pip install .`, which depends on the matching `pyslang` release. A CMake
build's `pyslang_netlist` must be
used with the `pyslang` from that same build.

## Related Projects

- [Slang](https://github.com/MikePopoloski/slang) 'SystemVerilog compiler and
  language services' is the main library this project depends upon to provide
  access to an elaborated AST with facilities for code evaluation and data flow
  analysis.

- [Netlist Paths](https://github.com/jameshanlon/netlist-paths) is a previous
  iteration of this project, but it instead used Verilator to provide access an
  elaborated AST. This approach had limitations in the way variable selections
  were represented, making it possible only to trace dependencies between named
  variables.

## Contributing

Contributions are welcome, check the [contributor
guidelines](https://github.com/jameshanlon/slang-netlist/blob/main/CONTRIBUTING.md).

## License

Slang Netlist is licensed under the MIT license. See [LICENSE](LICENSE) for details.
