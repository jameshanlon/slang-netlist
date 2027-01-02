#include "Test.hpp"

#include <catch2/generators/catch_generators.hpp>

TEST_CASE("Multiple assignments to an output port", "[Ports]") {
  auto const &tree = (R"(
module m(input in, output [1:0] out);
   assign out[0] = in;
   assign out[1] = in;
endmodule
)");
  const NetlistTest test(tree);
  CHECK(test.pathExists("m.in", "m.out"));
}

TEST_CASE("Multiple assignments from an input port", "[Ports]") {
  auto const &tree = (R"(
module m(input [1:0] in, output out);
   assign out = {in[0], in[1]};
endmodule
)");
  const NetlistTest test(tree);
  CHECK(test.pathExists("m.in", "m.out"));
}

TEST_CASE("Multiple assignments to internal port", "[Ports]") {
  auto const &tree = R"(
module foo(output logic [1:0] out);
  assign out[0] = 1'b0;
  assign out[1] = 1'b1;
endmodule
module bar(input logic [1:0] in);
  logic a;
  logic b;
  assign a = in[0];
  assign b = in[1];
endmodule
module m();
  logic [1:0] baz;
  foo u_foo(.out(baz));
  bar u_bar(.in(baz));
endmodule
)";
  const NetlistTest test(tree);
  // Internal signal 'baz' has two drivers.
  CHECK(test.renderDot() == R"(digraph {
  node [shape=record];
  N1 [label="Out port out"]
  N2 [label="Out port out"]
  N3 [label="In port in"]
  N4 [label="Assignment"]
  N5 [label="Const 1'b0"]
  N6 [label="Assignment"]
  N7 [label="Const 1'b1"]
  N8 [label="Assignment"]
  N9 [label="Assignment"]
  N1 -> N3 [label="baz[0]"]
  N2 -> N3 [label="baz[1]"]
  N3 -> N8 [label="in[0]"]
  N3 -> N9 [label="in[1]"]
  N4 -> N1 [label="out[0]"]
  N5 -> N4
  N6 -> N2 [label="out[1]"]
  N7 -> N6
}
)");
}

TEST_CASE("Sign-extended bitwise operand in a port connection", "[Ports]") {
  // The mask clears the bits that n drives directly, leaving only its sign
  // extension, which reads n[1]. Without it, both reads of n would merge into
  // one edge, as the port is a single node.
  auto const &tree = (R"(
module sub(input logic signed [3:0] i, output logic signed [3:0] o);
  assign o = i;
endmodule

module m(input logic signed [1:0] n, input logic signed [3:0] p,
         output logic signed [3:0] y);
  sub u(.i(n & p & 4'sb1100), .o(y));
endmodule
)");
  const NetlistTest test(tree);
  REQUIRE(test.pathExists("m.n", "m.y"));
  REQUIRE(test.pathExists("m.p", "m.y"));
  // The bits read by each edge out of a port of m.
  auto bitsRead = [&](std::string const &name) {
    std::vector<std::string> bits;
    for (auto const &edge : test.graph.lookup(name)->getOutEdges()) {
      bits.push_back(toString(edge->getBounds()));
    }
    return bits;
  };
  CHECK(bitsRead("m.n") == std::vector<std::string>{"[1]"});
  CHECK(bitsRead("m.p") == std::vector<std::string>{"[3:2]"});
}

TEST_CASE("Registered output port", "[Ports]") {
  auto const &tree = (R"(
module m(input logic clk, input logic rst, input logic foo, output logic foo_q);
  always_ff @(posedge clk or posedge rst)
    if (rst)
      foo_q <= 0;
    else
      foo_q <= foo;
endmodule
)");
  const NetlistTest test(tree);
  CHECK(test.pathExists("m.foo", "m.foo_q"));
  CHECK(test.pathExists("m.rst", "m.foo_q"));
  CHECK(test.renderDot() == R"(digraph {
  node [shape=record];
  N1 [label="In port clk"]
  N2 [label="In port rst"]
  N3 [label="In port foo"]
  N4 [label="Out port foo_q"]
  N5 [label="Conditional"]
  N6 [label="Assignment"]
  N7 [label="Const 1'b0"]
  N8 [label="Assignment"]
  N9 [label="Merge"]
  N10 [label="foo_q [0]"]
  N1 -> N10 [label="clk[0]"]
  N2 -> N5 [label="rst[0]"]
  N2 -> N10 [label="rst[0]"]
  N3 -> N8 [label="foo[0]"]
  N5 -> N6
  N5 -> N8
  N6 -> N9
  N7 -> N6
  N8 -> N9
  N8 -> N10 [label="foo_q[0]"]
  N10 -> N4 [label="foo_q[0]"]
}
)");
}

TEST_CASE("Variable with multiple port back-references", "[Ports]") {
  // Exercises hookupOutputPort's early return for symbols with multiple
  // port back-references: two explicit output ports alias the same
  // internal variable, producing two PortBackref entries.
  auto const &tree = R"(
module m(.a(x), .b(x));
  output logic x;
  assign x = 1;
endmodule
)";
  const NetlistTest test(tree);
  CHECK(test.graph.numNodes() > 0);
}

TEST_CASE("Output port driver spanning several port nodes", "[Ports]") {
  // A concat actual splits the output port into one node per bit, while a
  // whole-word driver of the port's internal variable covers both. The
  // driver must reach each port node, over just that node's bits.
  auto const *body = GENERATE(
      "assign o = i + 1'b1;", "always_comb o = i + 1'b1;",
      "always_ff @(posedge clk) o <= o + i;", "always_latch if (clk) o = i;");
  auto tree = std::string(R"(
module sub(input clk, input logic [1:0] i, output logic [1:0] o);
  )") + body + R"(
endmodule

module m(input clk, a, b, output logic c, d);
  sub u(.clk(clk), .i({b, a}), .o({d, c}));
endmodule
)";
  INFO(body);
  auto parallel = GENERATE(false, true);
  const NetlistTest test(
      tree, BuilderOptions{.resolveAssignBits = false, .parallel = parallel});
  CHECK(test.pathExists("m.a", "m.c"));
  CHECK(test.pathExists("m.b", "m.d"));

  size_t portEdges = 0;
  for (auto const &port : test.graph.filterNodes(NodeKind::Port)) {
    auto portBounds = port->getBounds();
    REQUIRE(portBounds.has_value());
    for (auto const *edge : port->getInEdges()) {
      if (edge->getSymbol() != nullptr &&
          edge->getSymbol()->hierarchicalPath == "m.u.o") {
        CHECK(portBounds->contains(edge->getBounds()));
        ++portEdges;
      }
    }
  }
  CHECK(portEdges == 2);
}
