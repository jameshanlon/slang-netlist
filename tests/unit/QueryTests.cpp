#include "Test.hpp"

#include "netlist/NetlistQuery.hpp"

#include <set>
#include <string>

namespace {

auto rowNames(std::vector<NodeRow> const &rows) -> std::set<std::string> {
  std::set<std::string> names;
  for (auto const &row : rows) {
    names.insert(row.name);
  }
  return names;
}

} // namespace

TEST_CASE("Parse a node name with a bit range", "[Query]") {
  auto spec = NodeSpec::parse("m.a[7:4]");
  CHECK(spec.path == "m.a");
  REQUIRE(spec.range);
  CHECK(spec.range->upper() == 7);
  CHECK(spec.range->lower() == 4);
}

TEST_CASE("Parse a node name with a single bit", "[Query]") {
  auto spec = NodeSpec::parse("m.a[2]");
  CHECK(spec.path == "m.a");
  REQUIRE(spec.range);
  CHECK(spec.range->upper() == 2);
  CHECK(spec.range->lower() == 2);
}

TEST_CASE("Parse a node name without a bit range", "[Query]") {
  for (auto const *text : {"m.a", "m.a[x]", "m.a[1:y]", "m.a]", ""}) {
    auto spec = NodeSpec::parse(text);
    CHECK(spec.path == text);
    CHECK_FALSE(spec.range);
  }
}

TEST_CASE("Query filters", "[Query]") {
  CHECK(QueryFilters{}.matches("top.x"));

  QueryFilters scoped{.scopes = {"top.cpu"}};
  CHECK(scoped.matches("top.cpu"));
  CHECK(scoped.matches("top.cpu.alu.x"));
  CHECK_FALSE(scoped.matches("top.cpu2.x"));

  QueryFilters globbed{.scopes = {"top.cpu*"}};
  CHECK(globbed.matches("top.cpu2.x"));
  CHECK_FALSE(globbed.matches("top.mem.x"));

  QueryFilters named{.names = {"**.x"}};
  CHECK(named.matches("top.cpu.x"));
  CHECK_FALSE(named.matches("top.cpu.y"));

  QueryFilters both{.scopes = {"top.cpu", "top.mem"}, .names = {"*.*.x"}};
  CHECK(both.matches("top.mem.x"));
  CHECK_FALSE(both.matches("top.mem.y"));
  CHECK_FALSE(both.matches("top.io.x"));
}

TEST_CASE("Query registers and find nodes", "[Query]") {
  auto const &tree = R"(
  module sub(input logic clk, input logic d, output logic q);
    always_ff @(posedge clk) q <= d;
  endmodule
  module top(input logic clk, input logic d, output logic q0, output logic q1);
    sub u0(.clk(clk), .d(d), .q(q0));
    sub u1(.clk(clk), .d(d), .q(q1));
  endmodule
  )";
  const NetlistTest test(tree);
  NetlistQuery const query(test.graph);

  auto registers = query.registers();
  CHECK(rowNames(registers) == std::set<std::string>{"top.u0.q", "top.u1.q"});
  for (auto const &row : registers) {
    CHECK(row.node->kind == NodeKind::State);
    CHECK_FALSE(row.location.empty());
  }
  CHECK(rowNames(query.registers({.scopes = {"top.u1"}})) ==
        std::set<std::string>{"top.u1.q"});

  CHECK(rowNames(query.find("top.*.d")) ==
        std::set<std::string>{"top.u0.d", "top.u1.d"});
  CHECK(rowNames(query.find("top.*.d", {.names = {"top.u0.*"}})) ==
        std::set<std::string>{"top.u0.d"});
  CHECK(rowNames(query.findRegex("top\\.u.\\.clk")) ==
        std::set<std::string>{"top.u0.clk", "top.u1.clk"});
}

TEST_CASE("Query combinational fan-out and fan-in", "[Query]") {
  auto const &tree = R"(
  module m(input logic a, input logic b, output logic x, output logic y);
    assign x = a & b;
    assign y = a;
  endmodule
  )";
  const NetlistTest test(tree);
  NetlistQuery const query(test.graph);

  auto fanOut = query.fanOut(NodeSpec::parse("m.a"));
  REQUIRE(fanOut);
  CHECK(rowNames(*fanOut) == std::set<std::string>{"m.a", "m.x", "m.y"});

  auto filtered = query.fanOut(NodeSpec::parse("m.a"), {.names = {"m.x"}});
  REQUIRE(filtered);
  CHECK(rowNames(*filtered) == std::set<std::string>{"m.x"});

  auto fanIn = query.fanIn(NodeSpec::parse("m.x"));
  REQUIRE(fanIn);
  CHECK(rowNames(*fanIn) == std::set<std::string>{"m.a", "m.b", "m.x"});

  CHECK_FALSE(query.fanOut(NodeSpec::parse("m.missing")));
  CHECK_FALSE(query.fanIn(NodeSpec::parse("m.missing")));
}

TEST_CASE("Query sensitivity combines nodes sharing a name", "[Query]") {
  auto const &tree = R"(
  module m(input logic clk, input logic rst, input logic d, output logic q);
    always_ff @(posedge clk or negedge rst)
      if (!rst) q <= 0;
      else q <= d;
  endmodule
  )";
  const NetlistTest test(tree);
  NetlistQuery const query(test.graph);

  auto rows = query.sensitivity(NodeSpec::parse("m.q"));
  REQUIRE(rows);
  std::set<std::pair<std::string, ast::EdgeKind>> sources;
  for (auto const &row : *rows) {
    sources.emplace(row.name, row.edge);
  }
  CHECK(sources ==
        std::set<std::pair<std::string, ast::EdgeKind>>{
        {"m.clk", ast::EdgeKind::PosEdge}, {"m.rst", ast::EdgeKind::NegEdge}});

  auto filtered =
      query.sensitivity(NodeSpec::parse("m.q"), {.names = {"m.clk"}});
  REQUIRE(filtered);
  REQUIRE(filtered->size() == 1);
  CHECK(filtered->front().name == "m.clk");

  CHECK_FALSE(query.sensitivity(NodeSpec::parse("m.missing")));
}

TEST_CASE("Single-node queries combine nodes sharing a path", "[Query]") {
  // The concatenated actual splits the formal into one node per operand.
  auto const &tree = R"(
  module sub(input logic [3:0] p, output logic [3:0] q);
    assign q = p;
  endmodule
  module top(input logic [1:0] a, input logic [1:0] b, output logic [3:0] y);
    sub s(.p({a, b}), .q(y));
  endmodule
  )";
  const NetlistTest test(tree);
  NetlistQuery const query(test.graph);

  auto whole = query.fanIn(NodeSpec::parse("top.s.p"));
  REQUIRE(whole);
  CHECK(rowNames(*whole) == std::set<std::string>{"top.s.p", "top.a", "top.b"});

  auto upper = query.fanIn(NodeSpec::parse("top.s.p[3:2]"));
  REQUIRE(upper);
  CHECK(rowNames(*upper) == std::set<std::string>{"top.s.p", "top.a"});

  auto fanOut = query.fanOut(NodeSpec::parse("top.s.p[1:0]"));
  REQUIRE(fanOut);
  CHECK(rowNames(*fanOut) ==
        std::set<std::string>{"top.s.p", "top.s.q", "top.y"});

  CHECK_FALSE(query.fanIn(NodeSpec::parse("top.s.p[9:8]")));
}

TEST_CASE("Single-node queries take an exact path", "[Query]") {
  auto const &tree = R"(
  module m(input logic clk, input logic d, output logic q);
    always_ff @(posedge clk) q <= d;
  endmodule
  )";
  const NetlistTest test(tree);
  NetlistQuery const query(test.graph);

  CHECK(query.sensitivity(NodeSpec::parse("m.q")));
  CHECK_FALSE(query.sensitivity(NodeSpec::parse("m.*")));
  CHECK_FALSE(query.fanIn(NodeSpec::parse("m.?")));
}

TEST_CASE("Query constant drivers", "[Query]") {
  auto const &tree = R"(
  module m(input logic a, output logic [3:0] tied, output logic live);
    assign tied = 4'b1010;
    assign live = a;
  endmodule
  )";
  const NetlistTest test(tree);
  NetlistQuery const query(test.graph);

  auto tied = query.constantDrivers(NodeSpec::parse("m.tied"));
  REQUIRE(tied);
  REQUIRE(tied->size() == 1);
  CHECK(tied->front().node->kind == NodeKind::Constant);
  CHECK(tied->front().value == "4'b1010");

  auto live = query.constantDrivers(NodeSpec::parse("m.live"));
  REQUIRE(live);
  CHECK(live->empty());

  CHECK_FALSE(query.constantDrivers(NodeSpec::parse("m.missing")));
}

TEST_CASE("Query constant drivers of a partly tied signal", "[Query]") {
  auto const &tree = R"(
  module sub(input logic [3:0] p, output logic [3:0] q);
    assign q = p;
  endmodule
  module top(input logic [1:0] a, output logic [3:0] y);
    sub s(.p({a, 2'b01}), .q(y));
  endmodule
  )";
  const NetlistTest test(tree);
  NetlistQuery const query(test.graph);

  auto whole = query.constantDrivers(NodeSpec::parse("top.s.p"));
  REQUIRE(whole);
  CHECK(whole->empty());

  auto lower = query.constantDrivers(NodeSpec::parse("top.s.p[1:0]"));
  REQUIRE(lower);
  REQUIRE(lower->size() == 1);
  CHECK(lower->front().value == "2'b1");
}

TEST_CASE("Query per-bit drivers", "[Query]") {
  auto const &tree = R"(
  module m(input logic [1:0] a, input logic [1:0] b, output logic [3:0] y);
    assign y = {a, b};
  endmodule
  )";
  const NetlistTest test(tree);
  NetlistQuery const query(test.graph);

  auto whole = query.drivers(NodeSpec::parse("m.y"));
  REQUIRE(whole);
  REQUIRE(whole->size() == 2);
  CHECK(toString((*whole)[0].bounds) == "[1:0]");
  CHECK(toString((*whole)[1].bounds) == "[3:2]");
  for (auto const &row : *whole) {
    CHECK(row.description == describeNode(*row.driver));
  }

  auto upper = query.drivers(NodeSpec::parse("m.y[3]"));
  REQUIRE(upper);
  REQUIRE(upper->size() == 1);
  CHECK(toString(upper->front().bounds) == "[3]");

  CHECK_FALSE(query.drivers(NodeSpec::parse("m.missing[1:0]")));
}

TEST_CASE("Describe nodes", "[Query]") {
  auto const &tree = R"(
  module m(input logic a, output logic y);
    assign y = a;
  endmodule
  )";
  const NetlistTest test(tree);
  auto *input = test.graph.lookup("m.a");
  REQUIRE(input);
  CHECK(describeNode(*input) == "input port m.a");
}
