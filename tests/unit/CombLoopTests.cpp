#include "Test.hpp"
#include "netlist/CombLoops.hpp"

#include <catch2/generators/catch_generators.hpp>

TEST_CASE("A simple combinational loop", "[CombLoop]") {
  auto const &tree = (R"(
module t(input x, output y);
  assign y = x;
endmodule

module m;
  wire a, b;
  t t(.x(a), .y(b));
  assign a = b;
endmodule
)");
  const NetlistTest test(tree);
  CombLoops combLoops(test.graph);
  auto cycles = combLoops.getAllLoops();
  CHECK(cycles.size() == 1);
  CHECK(cycles[0].size() == 4);
  CHECK(std::count_if(cycles[0].begin(), cycles[0].end(),
                      [](NetlistNode const *node) {
                        return node->kind == NodeKind::Assignment;
                      }) == 2);
}

TEST_CASE("No combinational loop with a single posedge DFF path",
          "[CombLoop]") {
  // Test that a DFF in a closed path prevents the loop from being counted
  // as combinational.
  auto const &tree = (R"(
module t(input clk, input x, output reg z);
  always @(posedge clk)
    z <= x;
endmodule

module m(input clk);
  wire a, b;
  t t(.clk(clk), .x(a), .z(b));
  assign a = b;
endmodule
)");
  const NetlistTest test(tree);
  CombLoops combLoops(test.graph);
  auto cycles = combLoops.getAllLoops();
  CHECK(cycles.empty());
}

TEST_CASE("No combinational loop with multiple edges DFF path", "[CombLoop]") {
  // As previous test, but with both posedge and negedge in the sensitivity
  // list.
  auto const &tree = (R"(
module t(input clk, input rst, input x, output reg z);
  always @(posedge clk or negedge rst)
    if (!rst)
      z <= 1'b0;
    else
      z <= x;
endmodule

module m(input clk, input rst);
  wire a, b;
  t t(.clk(clk), .rst(rst), .x(a), .z(b));
  assign a = b;
endmodule
)");
  const NetlistTest test(tree);
  CombLoops combLoops(test.graph);
  auto cycles = combLoops.getAllLoops();
  CHECK(cycles.empty());
}

TEST_CASE("A combinational loop with a combinational event list",
          "[CombLoop]") {
  // Test that a sensitivity list with a non-edge signal in the
  // sensitivity list is detected as a combinational loop.
  auto const &tree = (R"(
module t(input clk, input rst, input x, output reg z);
  always @(posedge clk or x)
    z <= x;
endmodule

module m(input clk, input rst);
  wire a, b;
  t t(.clk(clk), .rst(rst), .x(a), .z(b));
  assign a = b;
endmodule
)");
  const NetlistTest test(tree);
  CombLoops combLoops(test.graph);
  auto cycles = combLoops.getAllLoops();
  CHECK(cycles.size() == 1);
}

TEST_CASE("No combinational loop with self assignment", "[CombLoop]") {
  // Test that a self assignment does not create a combinational loop.
  auto const &tree = (R"(
module m();
  wire [10:0] w;
  assign w[0] = w[3];
endmodule
)");
  const NetlistTest test(tree);
  CombLoops combLoops(test.graph);
  auto cycles = combLoops.getAllLoops();
  CHECK(cycles.empty());
}

TEST_CASE("No combinational loop with inout port", "[CombLoop]") {
  // Test that a self assignment does not create a combinational loop.
  auto const &tree = (R"(
module t(wire w);
endmodule
module m(input w);
  t tt(.w(w));
endmodule
)");
  const NetlistTest test(tree);
  CombLoops combLoops(test.graph);
  auto cycles = combLoops.getAllLoops();
  CHECK(cycles.empty());
}

TEST_CASE("No combinational loop with sequential assignments", "[CombLoop]") {
  // Test that sequential assignments do not create a combinational loop.
  auto const &tree = (R"(
module aes_key_mem1(input wire key);
  reg key_mem_new;
  always_comb
    begin: round_key_gen
      key_mem_new = key;
      key_mem_new = key;
     end
endmodule
)");
  const NetlistTest test(tree);
  CombLoops combLoops(test.graph);
  auto cycles = combLoops.getAllLoops();
  CHECK(cycles.empty());
}

TEST_CASE("No combinational loop in expression", "[CombLoop]") {
  // Test that a variable appearing in an expression does not create a
  // combinational loop.
  auto const &tree = (R"(
module m();
   int apb_xx_paddr;
   assign psel_s5 = apb_xx_paddr>=1 && apb_xx_paddr <=6;
endmodule
)");
  const NetlistTest test(tree);
  CombLoops combLoops(test.graph);
  auto cycles = combLoops.getAllLoops();
  CHECK(cycles.empty());
}

TEST_CASE("No combinational loop through the dead arm of a constant ?:",
          "[CombLoop]") {
  auto const &tree = (R"(
module m #(parameter bit LATE = 1)
          (input logic clk, input logic a, output logic y);
  logic gnt_q, done, crdt;
  always_ff @(posedge clk) gnt_q <= done;
  assign crdt = LATE ? gnt_q : done;
  assign done = a & crdt;
  assign y = done;
endmodule
)");
  const NetlistTest test(tree);
  CombLoops combLoops(test.graph);
  CHECK(combLoops.getAllLoops().empty());
}

TEST_CASE("No combinational loop through the dead arm of a constant ?: in a "
          "port connection",
          "[CombLoop]") {
  auto const &tree = (R"(
module t(input logic x, output logic z);
  assign z = x;
endmodule
module m #(parameter bit LATE = 1)
          (input logic clk, input logic a, output logic y);
  logic gnt_q, done;
  always_ff @(posedge clk) gnt_q <= done;
  t u(.x((LATE ? gnt_q : done) & a), .z(done));
  assign y = done;
endmodule
)");
  auto resolveAssignBits = GENERATE(true, false);
  const NetlistTest test(
      tree, BuilderOptions{.resolveAssignBits = resolveAssignBits});
  CombLoops combLoops(test.graph);
  CHECK(combLoops.getAllLoops().empty());
  CHECK(test.pathExists("m.gnt_q", "m.u.x"));
}

TEST_CASE("No combinational loop through a short-circuited operand in a "
          "port connection",
          "[CombLoop]") {
  auto const &tree = (R"(
module t(input logic x, output logic z);
  assign z = x;
endmodule
module m #(parameter bit EN = 0)
          (input logic a, output logic y);
  logic done;
  t u(.x((EN && done) || a), .z(done));
  assign y = done;
endmodule
)");
  auto resolveAssignBits = GENERATE(true, false);
  const NetlistTest test(
      tree, BuilderOptions{.resolveAssignBits = resolveAssignBits});
  CombLoops combLoops(test.graph);
  CHECK(combLoops.getAllLoops().empty());
  CHECK(test.pathExists("m.a", "m.u.x"));
}

TEST_CASE("No combinational loop through masked-off bits", "[CombLoop]") {
  auto const &tree = (R"(
module m(input logic clk, input logic [1:0] d, output logic y);
  logic sel, sel_q;
  logic [1:0] o;
  always_ff @(posedge clk) sel_q <= sel;
  assign o = ({2{sel}} & d & 2'b01) | ({2{sel_q}} & d & 2'b10);
  assign sel = o[1];
  assign y = o[0];
endmodule
)");
  const NetlistTest test(tree);
  CombLoops combLoops(test.graph);
  CHECK(combLoops.getAllLoops().empty());
  CHECK(test.combPathExists("m.d", "m.y"));
}

TEST_CASE("A loop through unmasked bits is still reported", "[CombLoop]") {
  // As above, but the bit that feeds the live select also reads it.
  auto const &tree = (R"(
module m(input logic clk, input logic [1:0] d, output logic y);
  logic sel, sel_q;
  logic [1:0] o;
  always_ff @(posedge clk) sel_q <= sel;
  assign o = ({2{sel}} & d & 2'b10) | ({2{sel_q}} & d & 2'b01);
  assign sel = o[1];
  assign y = o[0];
endmodule
)");
  const NetlistTest test(tree);
  CombLoops combLoops(test.graph);
  CHECK(combLoops.getAllLoops().size() == 1);
}

TEST_CASE("A loop through each bitwise operator is reported", "[CombLoop]") {
  std::vector<std::string> const cases = {
      "{o[0], o[1]} & d",  "d | {o[0], o[1]}", "{o[0], o[1]} ^ 2'b11",
      "{o[0], o[1]} ~^ d", "~{o[0], o[1]}",    "~(d & ~{o[0], o[1]})"};
  for (auto const &rhs : cases) {
    DYNAMIC_SECTION(rhs) {
      const NetlistTest test(
          "module m(input logic [1:0] d, output logic [1:0] o);"
          "  assign o = " +
          rhs + "; endmodule");
      CombLoops combLoops(test.graph);
      CHECK(combLoops.getAllLoops().size() == 1);
    }
  }
}

TEST_CASE("A loop through the sign extension of a bitwise operand is reported",
          "[CombLoop]") {
  auto const &tree = (R"(
module m(input logic signed [3:0] d, output logic signed [3:0] o);
  logic signed [1:0] s;
  assign s[0] = d[0];
  assign s[1] = o[3];
  assign o = s & d;
endmodule
)");
  const NetlistTest test(tree);
  CombLoops combLoops(test.graph);
  CHECK(combLoops.getAllLoops().size() == 1);
}

TEST_CASE("A loop through a signed operand cast to a wider unsigned type is "
          "reported",
          "[CombLoop]") {
  auto const &tree = (R"(
module m(input logic en, output logic [3:0] o);
  typedef logic [3:0] t4;
  logic signed [1:0] n;
  assign n = {o[3], en};
  assign o = t4'(n) & 4'b1000;
endmodule
)");
  const NetlistTest test(tree);
  CombLoops combLoops(test.graph);
  CHECK(combLoops.getAllLoops().size() == 1);
}

TEST_CASE("Sign extension reads only the sign bit", "[CombLoop]") {
  std::vector<std::string> const cases = {"c ? n : p", "c ? n : (p & q)",
                                          "n & p"};
  for (auto const &rhs : cases) {
    DYNAMIC_SECTION(rhs) {
      auto const tree = R"(
module m(input logic c, input logic signed [3:0] p, q,
         output logic signed [3:0] y);
  logic signed [1:0] n;
  assign n = {p[0], y[3]};
  assign y = )" + rhs + R"(;
endmodule
)";
      const NetlistTest test(tree);
      CombLoops combLoops(test.graph);
      CHECK(combLoops.getAllLoops().empty());
    }
  }
}

TEST_CASE("A loop through a replicated automatic select is reported",
          "[CombLoop]") {
  auto const &tree = (R"(
module m(input logic [3:0] d, output logic [3:0] o);
  always_comb begin
    automatic logic sel;
    sel = o[3];
    o = {4{sel}} & d;
  end
endmodule
)");
  const NetlistTest test(tree);
  CombLoops combLoops(test.graph);
  CHECK(combLoops.getAllLoops().size() == 1);
}
