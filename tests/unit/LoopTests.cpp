#include "Test.hpp"
#include "netlist/CombLoops.hpp"

TEST_CASE("Chain of assignments through a procedural loop", "[Loop]") {
  auto const &tree = (R"(
module m(input logic a, output logic b);
  localparam N=4;
  logic [N-1:0] p;
  assign b = p[N-1];
  always_comb begin
    p[0] = a;
    for (int i=0; i<N-1; i++)
      p[i+1] = p[i];
  end
endmodule
  )");
  const NetlistTest test(tree);
  CHECK(test.pathExists("m.a", "m.b"));
  CHECK(test.renderDot() == R"(digraph {
  node [shape=record];
  N1 [label="In port a"]
  N2 [label="Out port b"]
  N3 [label="Assignment"]
  N4 [label="Assignment"]
  N5 [label="Assignment"]
  N6 [label="Assignment"]
  N7 [label="Assignment"]
  N8 [label="Merge"]
  N1 -> N4 [label="a[0]"]
  N3 -> N2 [label="b[0]"]
  N4 -> N5 [label="p[0]"]
  N4 -> N8
  N5 -> N6 [label="p[1]"]
  N6 -> N7 [label="p[2]"]
  N7 -> N8
  N7 -> N3 [label="p[3]"]
}
)");
}

TEST_CASE("Nested for loops", "[Loop]") {
  auto const &tree = R"(
module m(input logic [3:0] a, output logic [3:0] b);
  logic [3:0] t;
  always_comb begin
    for (int i = 0; i < 2; i++)
      for (int j = 0; j < 2; j++)
        t[i*2+j] = a[i*2+j];
  end
  assign b = t;
endmodule
)";
  const NetlistTest test(tree);
  CHECK(test.pathExists("m.a", "m.b"));
}

TEST_CASE("Loop body depends on external signal", "[Loop]") {
  auto const &tree = R"(
module m(input logic [3:0] a, input logic sel, output logic [3:0] b);
  logic [3:0] t;
  always_comb begin
    for (int i = 0; i < 4; i++) begin
      if (sel)
        t[i] = a[i];
      else
        t[i] = 1'b0;
    end
  end
  assign b = t;
endmodule
)";
  const NetlistTest test(tree);
  CHECK(test.pathExists("m.a", "m.b"));
  CHECK(test.pathExists("m.sel", "m.b"));
}

TEST_CASE("While loop with assignments", "[Loop]") {
  // Known limitation: while loops are not unrolled by the data flow analysis,
  // so assignments inside the loop body are not tracked as dependencies.
  auto const &tree = R"(
module m(input logic [7:0] a, output logic [7:0] b);
  logic [7:0] t;
  always_comb begin
    int i;
    i = 0;
    t = '0;
    while (i < 8) begin
      t[i] = a[i];
      i = i + 1;
    end
  end
  assign b = t;
endmodule
)";
  const NetlistTest test(tree);
  CHECK(!test.pathExists("m.a", "m.b"));
}

TEST_CASE("For loop over a static loop variable", "[Loop]") {
  // A static loop variable stops the data flow analysis unrolling the loop,
  // so the body is walked once instead.
  auto const &tree = R"(
module m(input logic [7:0] g, output logic [7:0] b);
  integer i;
  always_comb begin
    b = 8'd0;
    for (i = 0; i < 8; i = i + 1)
      b[i] = ^(g >> i);
  end
endmodule
)";
  const NetlistTest test(tree);
  CHECK(test.pathExists("m.g", "m.b"));
  CombLoops combLoops(test.graph);
  CHECK(combLoops.getAllLoops().empty());
}

TEST_CASE("Unrolled read-modify-write is not a combinational loop", "[Loop]") {
  // Each iteration reads the definition the previous one wrote, so the
  // iterations chain rather than each looping back on itself.
  auto const &tree = R"(
module m(input logic [7:0] g, output logic [7:0] b);
  always_comb begin
    b = 8'd0;
    for (int i = 0; i < 4; i = i + 1)
      b = b ^ g;
  end
endmodule
)";
  for (auto resolveAssignBits : {false, true}) {
    NetlistTest test(tree,
                     BuilderOptions{.resolveAssignBits = resolveAssignBits});
    CHECK(test.pathExists("m.g", "m.b"));
    CombLoops combLoops(test.graph);
    CHECK(combLoops.getAllLoops().empty());
  }
}

TEST_CASE("For loop with a non-constant bound", "[Loop]") {
  auto const &tree = R"(
module m(input logic [7:0] g, input logic [3:0] n, output logic [7:0] b);
  always_comb begin
    b = 8'd0;
    for (int i = 0; i < n; i = i + 1)
      b = b ^ g;
  end
endmodule
)";
  const NetlistTest test(tree);
  CHECK(test.pathExists("m.g", "m.b"));
  CHECK(test.pathExists("m.n", "m.b"));
}

TEST_CASE("For loop that may not execute keeps earlier drivers", "[Loop]") {
  auto const &tree = R"(
module m(input logic [7:0] g, input logic [7:0] h, input logic [3:0] n,
         output logic [7:0] b);
  always_comb begin
    b = g;
    for (int i = 0; i < n; i = i + 1)
      b = h;
  end
endmodule
)";
  const NetlistTest test(tree);
  CHECK(test.pathExists("m.g", "m.b"));
  CHECK(test.pathExists("m.h", "m.b"));
}

TEST_CASE("Unrollable loop nested in a non-unrollable one", "[Loop]") {
  auto const &tree = R"(
module m(input logic [3:0] g, input logic [3:0] n, output logic [3:0] b);
  integer i;
  always_comb begin
    b = 4'd0;
    for (i = 0; i < n; i = i + 1)
      for (int j = 0; j < 4; j++)
        b[j] = g[j];
  end
endmodule
)";
  NetlistTest test(tree);
  CHECK(test.pathExists("m.g", "m.b"));
  // The inner loop is still unrolled, so each bit of b keeps a driver of
  // its own rather than one driver for the whole of it.
  auto drivers = test.getBitDrivers("m.b", {3, 0});
  for (int32_t bit = 0; bit < 4; bit++) {
    CHECK(std::any_of(drivers.begin(), drivers.end(), [&](auto const &driver) {
      return driver.bounds.lower() == bit && driver.bounds.upper() == bit;
    }));
  }
}

TEST_CASE("For loop that never runs drives nothing", "[Loop]") {
  auto const &tree = R"(
module m(input logic [7:0] g, output logic [7:0] b);
  localparam N = 0;
  always_comb begin
    b = 8'd0;
    for (int i = 0; i < N; i = i + 1)
      b[i] = g[i];
  end
endmodule
)";
  const NetlistTest test(tree);
  CHECK(!test.pathExists("m.g", "m.b"));
}

TEST_CASE("For loop containing a break", "[Loop]") {
  // Known limitation: the state of a break is private to slang's flow
  // analysis, so a loop broken out of keeps the base handling and its body
  // drivers are lost.
  auto const &tree = R"(
module m(input logic [7:0] g, input logic [3:0] n, output logic [7:0] b);
  always_comb begin
    b = 8'd0;
    for (int i = 0; i < n; i = i + 1) begin
      if (g[i])
        break;
      b[i] = g[i];
    end
  end
endmodule
)";
  const NetlistTest test(tree);
  CHECK(!test.pathExists("m.g", "m.b"));
}

TEST_CASE("Non-blocking assignment in a non-unrollable loop", "[Loop]") {
  auto const &tree = R"(
module m(input logic clk, input logic [7:0] g, input logic [3:0] n,
         output logic [7:0] b);
  always_ff @(posedge clk)
    for (int i = 0; i < n; i = i + 1)
      b[i] <= g[i];
endmodule
)";
  const NetlistTest test(tree);
  CHECK(test.pathExists("m.g", "m.b"));
}

TEST_CASE("For loop containing a return", "[Loop]") {
  auto const &tree = R"(
module m(input logic [7:0] g, input logic [3:0] n, output logic [7:0] b);
  function automatic logic [7:0] f(input logic [7:0] x, input int count);
    logic [7:0] r;
    r = 8'd0;
    for (int i = 0; i < count; i = i + 1) begin
      if (x[i])
        return r;
      r = r | x;
    end
    return r;
  endfunction
  always_comb b = f(g, n);
endmodule
)";
  const NetlistTest test(tree);
  CHECK(test.pathExists("m.g", "m.b"));
}

TEST_CASE("Break in a loop nested in a non-unrollable one", "[Loop]") {
  // The break belongs to the inner loop, which the base class unrolls and
  // handles correctly, so the outer loop is still walked.
  auto const &tree = R"(
module m(input logic [7:0] g, input logic [3:0] n, output logic [7:0] b);
  integer i;
  always_comb begin
    b = 8'd0;
    for (i = 0; i < n; i = i + 1)
      for (int j = 0; j < 8; j++) begin
        if (g[j])
          break;
        b[j] = g[j];
      end
  end
endmodule
)";
  const NetlistTest test(tree);
  CHECK(test.pathExists("m.g", "m.b"));
}

TEST_CASE("For loop containing a conditional continue", "[Loop]") {
  auto const &tree = R"(
module m(input logic [7:0] g, input logic [3:0] n, output logic [7:0] b);
  always_comb begin
    b = 8'd0;
    for (int i = 0; i < n; i = i + 1) begin
      if (g[i])
        continue;
      b[i] = g[i];
    end
  end
endmodule
)";
  const NetlistTest test(tree);
  CHECK(test.pathExists("m.g", "m.b"));
}

TEST_CASE("For loop bounds reach what the body drives", "[Loop]") {
  auto const &tree = R"(
module m(input logic [7:0] g, input integer start, input integer stop,
         output logic [7:0] b);
  integer i;
  always_comb begin
    b = 8'd0;
    for (i = start; i < stop; i = i + 1)
      b = b | g;
  end
endmodule
)";
  const NetlistTest test(tree);
  CHECK(test.pathExists("m.start", "m.b"));
  CHECK(test.pathExists("m.stop", "m.b"));
}
