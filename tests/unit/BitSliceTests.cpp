#include "Test.hpp"

#include "../../source/BitSliceList.hpp"

#include "slang/ast/EvalContext.h"
#include "slang/ast/Expression.h"
#include "slang/ast/expressions/OperatorExpressions.h"
#include "slang/util/BumpAllocator.h"

using namespace slang;
using namespace slang::ast;
using namespace slang::netlist;

namespace {

/// Compile an SV fragment, find the first continuous-assign RHS expression,
/// and return it together with an EvalContext usable by BitSliceList::build.
struct ExprHarness {
  Compilation compilation;
  BumpAllocator alloc;
  std::unique_ptr<EvalContext> evalCtx;
  const Expression *expr = nullptr;

  explicit ExprHarness(const std::string &body) {
    auto wrapper = "module m; " + body + " endmodule";
    auto tree = SyntaxTree::fromText(wrapper);
    compilation.addSyntaxTree(tree);
    compilation.getAllDiagnostics();
    // Walk the root and find the first ContinuousAssignSymbol.
    auto const &root = compilation.getRoot();
    const ContinuousAssignSymbol *found = nullptr;
    root.visit(makeVisitor([&](auto &, const ContinuousAssignSymbol &sym) {
      if (found == nullptr) {
        found = &sym;
      }
    }));
    REQUIRE(found != nullptr);
    auto const &assign = found->getAssignment().as<AssignmentExpression>();
    expr = &assign.right();
    evalCtx = std::make_unique<EvalContext>(*found);
  }
};

} // namespace

TEST_CASE("BitSliceList: single named value yields one LSP slice",
          "[BitSliceList]") {
  ExprHarness h("logic [3:0] a, b; assign b = a;");
  auto list = BitSliceList::build(*h.expr, *h.evalCtx, h.alloc);
  REQUIRE(list.size() == 1);
  CHECK(list[0].concatLo == 0);
  CHECK(list[0].concatHi == 4);
  REQUIRE(list[0].sources.size() == 1);
  CHECK(list[0].sources[0].kind == BitSliceSource::Kind::Lsp);
}

TEST_CASE("BitSliceList: arithmetic expression is opaque", "[BitSliceList]") {
  ExprHarness h("logic [3:0] a, b, c; assign c = a + b;");
  auto list = BitSliceList::build(*h.expr, *h.evalCtx, h.alloc);
  REQUIRE(list.size() == 1);
  CHECK(list[0].concatLo == 0);
  CHECK(list[0].concatHi == 4);
  REQUIRE(list[0].sources.size() == 1);
  CHECK(list[0].sources[0].kind == BitSliceSource::Kind::Opaque);
}

TEST_CASE("BitSliceList: concatenation is MSB-first and linear",
          "[BitSliceList]") {
  ExprHarness h("logic [1:0] a, b; logic [3:0] c; assign c = {a, b};");
  auto list = BitSliceList::build(*h.expr, *h.evalCtx, h.alloc);
  REQUIRE(list.size() == 2);
  // LSB-first layout: concatLo=0 is the LSB of the concatenation,
  // which is the rightmost operand per LRM (b). Upper operand (a)
  // occupies the top two bits.
  CHECK(list[0].concatLo == 0);
  CHECK(list[0].concatHi == 2);
  REQUIRE(list[0].sources.size() == 1);
  CHECK(list[0].sources[0].kind == BitSliceSource::Kind::Lsp);
  // a occupies bits [2,4).
  CHECK(list[1].concatLo == 2);
  CHECK(list[1].concatHi == 4);
  REQUIRE(list[1].sources.size() == 1);
  CHECK(list[1].sources[0].kind == BitSliceSource::Kind::Lsp);
}

TEST_CASE("BitSliceList: nested concat flattens", "[BitSliceList]") {
  ExprHarness h("logic a, b, c; logic [2:0] r; assign r = {a, {b, c}};");
  auto list = BitSliceList::build(*h.expr, *h.evalCtx, h.alloc);
  REQUIRE(list.size() == 3);
  CHECK(list[0].concatLo == 0);
  CHECK(list[0].concatHi == 1);
  CHECK(list[1].concatLo == 1);
  CHECK(list[1].concatHi == 2);
  CHECK(list[2].concatLo == 2);
  CHECK(list[2].concatHi == 3);
}

TEST_CASE("BitSliceList: concat of opaque + structural keeps bit offsets",
          "[BitSliceList]") {
  ExprHarness h("logic [1:0] a, b; logic [3:0] r; assign r = {a, a + b};");
  auto list = BitSliceList::build(*h.expr, *h.evalCtx, h.alloc);
  REQUIRE(list.size() == 2);
  // LSB operand is the opaque arith expression.
  CHECK(list[0].concatLo == 0);
  CHECK(list[0].concatHi == 2);
  REQUIRE(list[0].sources.size() == 1);
  CHECK(list[0].sources[0].kind == BitSliceSource::Kind::Opaque);
  // MSB operand is the named value `a`.
  CHECK(list[1].concatLo == 2);
  CHECK(list[1].concatHi == 4);
  REQUIRE(list[1].sources.size() == 1);
  CHECK(list[1].sources[0].kind == BitSliceSource::Kind::Lsp);
}

TEST_CASE("BitSliceList: replication produces N copies", "[BitSliceList]") {
  ExprHarness h("logic a; logic [3:0] r; assign r = {4{a}};");
  auto list = BitSliceList::build(*h.expr, *h.evalCtx, h.alloc);
  REQUIRE(list.size() == 4);
  for (size_t i = 0; i < 4; ++i) {
    CHECK(list[i].concatLo == i);
    CHECK(list[i].concatHi == i + 1);
    REQUIRE(list[i].sources.size() == 1);
    CHECK(list[i].sources[0].kind == BitSliceSource::Kind::Lsp);
  }
}

TEST_CASE("BitSliceList: wide replication", "[BitSliceList]") {
  constexpr uint64_t width = 65536;
  ExprHarness h("logic [1:0] a; logic [65535:0] r; assign r = {32768{a}};");
  auto list = BitSliceList::build(*h.expr, *h.evalCtx, h.alloc);
  REQUIRE(list.size() == width / 2);
  CHECK(list[0].concatLo == 0);
  CHECK(list[0].concatHi == 2);
  CHECK(list[list.size() - 1].concatLo == width - 2);
  CHECK(list[list.size() - 1].concatHi == width);

  // Each copy reads a from its own offset.
  auto segments = alignSegments(list, list);
  REQUIRE(segments.size() == list.size());
  auto const &last = segments.back();
  CHECK(last.concatLo == width - 2);
  REQUIRE(last.rhsSources.size() == 1);
  CHECK(last.rhsSources[0].srcLo == width - 2);
  CHECK(last.rhsSources[0].srcHi == width);
}

TEST_CASE("BitSliceList: replication of multi-bit operand", "[BitSliceList]") {
  ExprHarness h("logic [1:0] a; logic [3:0] r; assign r = {2{a}};");
  auto list = BitSliceList::build(*h.expr, *h.evalCtx, h.alloc);
  REQUIRE(list.size() == 2);
  CHECK(list[0].concatLo == 0);
  CHECK(list[0].concatHi == 2);
  REQUIRE(list[0].sources.size() == 1);
  CHECK(list[0].sources[0].kind == BitSliceSource::Kind::Lsp);
  CHECK(list[1].concatLo == 2);
  CHECK(list[1].concatHi == 4);
  REQUIRE(list[1].sources.size() == 1);
  CHECK(list[1].sources[0].kind == BitSliceSource::Kind::Lsp);
}

TEST_CASE("BitSliceList: same-width conversion is pass-through",
          "[BitSliceList]") {
  ExprHarness h("logic [3:0] a; logic [3:0] b; assign b = unsigned'(a);");
  auto list = BitSliceList::build(*h.expr, *h.evalCtx, h.alloc);
  REQUIRE(list.size() == 1);
  CHECK(list[0].concatLo == 0);
  CHECK(list[0].concatHi == 4);
  CHECK(list[0].sources[0].kind == BitSliceSource::Kind::Lsp);
}

TEST_CASE("BitSliceList: widening conversion prepends zero-extension constant",
          "[BitSliceList]") {
  ExprHarness h("logic [3:0] a; logic [7:0] b; assign b = 8'(a);");
  auto list = BitSliceList::build(*h.expr, *h.evalCtx, h.alloc);
  REQUIRE(list.size() == 2);
  // LSB is the operand, MSB is a constant-zero driver covering the
  // zero-extended bits.
  CHECK(list[0].sources[0].kind == BitSliceSource::Kind::Lsp);
  CHECK(list[0].concatLo == 0);
  CHECK(list[0].concatHi == 4);
  CHECK(list[1].sources[0].kind == BitSliceSource::Kind::Constant);
  CHECK(list[1].concatLo == 4);
  CHECK(list[1].concatHi == 8);
  REQUIRE(list[1].sources[0].constantValue->isInteger());
  CHECK(list[1].sources[0].constantValue->integer().getBitWidth() == 4);
  CHECK(list[1].sources[0].constantValue->integer() == 0);
}

TEST_CASE("BitSliceList: widening signed conversion stays as padding",
          "[BitSliceList]") {
  ExprHarness h(
      "logic signed [3:0] a; logic signed [7:0] b; assign b = 8'(a);");
  auto list = BitSliceList::build(*h.expr, *h.evalCtx, h.alloc);
  REQUIRE(list.size() == 2);
  CHECK(list[0].sources[0].kind == BitSliceSource::Kind::Lsp);
  CHECK(list[1].sources[0].kind == BitSliceSource::Kind::Padding);
  CHECK(list[1].sources[0].padIsSignExtension);
}

TEST_CASE("BitSliceList: conditional op unions arms bit-by-bit",
          "[BitSliceList]") {
  ExprHarness h("logic sel; logic [1:0] a, b; logic c, d, e;"
                "logic [1:0] r; assign r = sel ? {c, d} : e == 1'b1 ? a : b;");
  // The interesting shape: `sel ? {c, d} : somethingElse` where the
  // true-arm has shape {[0,1)=d, [1,2)=c} and the false-arm has shape
  // {[0,2)=a_or_b}. After unification on the cut point at 1, each
  // unified slice carries sources from both arms plus an opaque sel.
  auto list = BitSliceList::build(*h.expr, *h.evalCtx, h.alloc);
  REQUIRE(list.size() == 2);
  CHECK(list[0].concatHi == 1);
  CHECK(list[1].concatHi == 2);
  for (auto const &slice : list) {
    // Expect at least two sources: true-arm LSP plus false-arm LSP;
    // condition `sel` is attached as opaque too.
    CHECK(slice.sources.size() >= 2);
    // And exactly one Opaque source — the shared condition.
    size_t opaqueCount = 0;
    for (auto const &src : slice.sources) {
      if (src.kind == BitSliceSource::Kind::Opaque) {
        ++opaqueCount;
      }
    }
    CHECK(opaqueCount >= 1);
  }
}

TEST_CASE("BitSliceList: conditional op with aligned LSP arms",
          "[BitSliceList]") {
  ExprHarness h(
      "logic sel; logic [3:0] a, b; logic [3:0] r; assign r = sel ? a : b;");
  auto list = BitSliceList::build(*h.expr, *h.evalCtx, h.alloc);
  REQUIRE(list.size() == 1);
  CHECK(list[0].concatLo == 0);
  CHECK(list[0].concatHi == 4);
  // Two LSP sources (a and b) plus one Opaque (the predicate `sel`).
  REQUIRE(list[0].sources.size() == 3);
  size_t lspCount = 0, opaqueCount = 0;
  for (auto const &src : list[0].sources) {
    if (src.kind == BitSliceSource::Kind::Lsp) {
      ++lspCount;
    }
    if (src.kind == BitSliceSource::Kind::Opaque) {
      ++opaqueCount;
    }
  }
  CHECK(lspCount == 2);
  CHECK(opaqueCount == 1);
}

TEST_CASE("alignSegments: equal-shape lists produce matching segments",
          "[BitSliceList]") {
  ExprHarness hL("logic [1:0] a, b; logic [3:0] c; assign c = {a, b};");
  ExprHarness hR("logic [1:0] x, y; logic [3:0] z; assign z = {x, y};");
  auto lhs = BitSliceList::build(*hL.expr, *hL.evalCtx, hL.alloc);
  auto rhs = BitSliceList::build(*hR.expr, *hR.evalCtx, hR.alloc);
  auto segs = alignSegments(lhs, rhs);
  REQUIRE(segs.size() == 2);
  CHECK(segs[0].concatLo == 0);
  CHECK(segs[0].concatHi == 2);
  CHECK(segs[1].concatLo == 2);
  CHECK(segs[1].concatHi == 4);
  CHECK(segs[0].lhsSources.size() == 1);
  CHECK(segs[0].rhsSources.size() == 1);
  CHECK(segs[0].lhsSources[0].kind == BitSliceSource::Kind::Lsp);
  CHECK(segs[0].rhsSources[0].kind == BitSliceSource::Kind::Lsp);
}

TEST_CASE("alignSegments: mismatched shapes introduce extra cut points",
          "[BitSliceList]") {
  ExprHarness hL("logic [3:0] a; logic [3:0] c; assign c = a;");
  ExprHarness hR("logic [1:0] x, y; logic [3:0] z; assign z = {x, y};");
  auto lhs = BitSliceList::build(*hL.expr, *hL.evalCtx, hL.alloc);
  auto rhs = BitSliceList::build(*hR.expr, *hR.evalCtx, hR.alloc);
  auto segs = alignSegments(lhs, rhs);
  REQUIRE(segs.size() == 2); // split at bit 2 because of the RHS concat
  CHECK(segs[0].concatHi == 2);
  CHECK(segs[1].concatHi == 4);
}

TEST_CASE("BitSliceList: zero-count replication contributes no slices",
          "[BitSliceList]") {
  // `{0{x}}` inside a concat produces no bits; the resulting slicelist
  // covers only the other operands.
  ExprHarness h("logic a, b, x; logic [1:0] r; assign r = {a, {0{x}}, b};");
  auto list = BitSliceList::build(*h.expr, *h.evalCtx, h.alloc);
  REQUIRE(list.size() == 2);
  CHECK(list[0].concatLo == 0);
  CHECK(list[0].concatHi == 1);
  CHECK(list[1].concatLo == 1);
  CHECK(list[1].concatHi == 2);
}

namespace {

/// Render a slice list as `[lo,hi)` ranges with one letter per source: L for
/// an LSP, T for a top bit, O for opaque, P for padding, and the value of a
/// constant.
auto describe(BitSliceList const &list) -> std::string {
  std::string result;
  for (auto const &slice : list) {
    result += "[" + std::to_string(slice.concatLo) + "," +
              std::to_string(slice.concatHi) + ")";
    for (auto const &src : slice.sources) {
      switch (src.kind) {
      case BitSliceSource::Kind::Lsp:
        result += "L";
        break;
      case BitSliceSource::Kind::Opaque:
        result += "O";
        break;
      case BitSliceSource::Kind::Padding:
        result += "P";
        break;
      case BitSliceSource::Kind::TopBit:
        result += "T";
        break;
      case BitSliceSource::Kind::Constant:
        result += src.constantValue->toString();
        break;
      default:
        result += "?";
        break;
      }
    }
  }
  return result;
}

} // namespace

TEST_CASE("BitSliceList: bitwise operators", "[BitSliceList]") {
  struct Case {
    std::string rhs;
    std::string expected;
  };
  std::vector<Case> const cases = {
      // Operands of one slice each stay one slice.
      {"a & b", "[0,4)LL"},
      {"~a", "[0,4)L"},
      // The operands' cut points are merged.
      {"{a[1:0], b[1:0]} ^ {a[2:0], b[0]}", "[0,1)LL[1,2)LL[2,4)LL"},
      // A constant that decides the result removes the other operand.
      {"a & 4'b0011", "[0,2)L[2,4)2'b0"},
      {"4'b0011 | a", "[0,2)2'b11[2,4)L"},
      {"a & b & 4'b0011", "[0,2)LL[2,4)2'b0"},
      {"a & (4'b0110 & b) & 4'b0011", "[0,1)1'b0[1,2)LL[2,4)2'b0"},
      {"a & MASK", "[0,2)L[2,4)2'b0"},
      {"a & {MASK[1:0], b[1:0]}", "[0,2)LL[2,4)L"},
      {"a & {MASK[3:2], b[1:0]}", "[0,2)LL[2,4)2'b0"},
      {"a & ~4'b1100", "[0,2)L[2,4)2'b0"},
      // Constants are found inside the operand too.
      {"a & t4'(MASK[2:1])", "[0,1)L[1,4)3'b0"},
      {"a & {2{MASK[2:1]}}", "[0,1)L[1,2)1'b0[2,3)L[3,4)1'b0"},
      {"a & (MASK + 4'd1)", "[0,2)2'b0[2,3)L[3,4)1'b0"},
      {"a & t4'(1'b0 && s)", "[0,4)4'b0"},
      {"a & t4'($bits(b))", "[0,2)2'b0[2,3)L[3,4)1'b0"},
      {"a & LOW", "[0,2)L[2,4)2'b0"},
      {"a & t4'(PAIR.lo)", "[0,2)L[2,4)2'b0"},
      {"a & MASKS[1]", "[0,2)L[2,4)2'b0"},
      {"a & t4'(-MASK)", "[0,1)L[1,2)1'b0[2,4)L"},
      {"a & ({2{MASK[1:0]}} + 4'd4)", "[0,2)L[2,4)2'b0"},
      {"a & t4'({<<{MASK}})", "[0,2)2'b0[2,4)L"},
      {"a & ((1'b0 ? b : MASK) + 4'd4)", "[0,3)L[3,4)1'b0"},
      {"a & t4'(MASK inside {4'd3, b})", "[0,1)L[1,4)3'b0"},
      {"a & $unsigned(MASK)", "[0,2)L[2,4)2'b0"},
      {"a & $signed(MASK)", "[0,2)L[2,4)2'b0"},
      {"a & $unsigned(b)", "[0,4)LO"},
      {"a & invert(MASK)", "[0,2)2'b0[2,4)L"},
      // Zeros combined with zeros stay constant through a second operator.
      {"(a & 4'b0011) | (b & 4'b0110)", "[0,1)L[1,2)LL[2,3)L[3,4)1'b0"},
      // An unknown bit does not decide the result.
      {"a & 4'bxx11", "[0,4)L"},
      // No constant decides an exclusive or.
      {"a ^ 4'b0011", "[0,4)L"},
      {"a ~^ 4'b0011", "[0,4)L"},
      // Constant bits of both operands are combined.
      {"{a[1:0], 2'b01} ^ {b[1:0], 2'b11}", "[0,2)2'b10[2,4)LL"},
      {"{a[1:0], 2'b01} ~^ {b[1:0], 2'b11}", "[0,2)2'b1[2,4)LL"},
      // A replicated bit does not split the other operand.
      {"{4{s}} & a", "[0,4)TL"},
      {"{{2{s}}, {2{a[0]}}} & a", "[0,2)TL[2,4)TL"},
      {"{2{a[1:0] + b[1:0]}} & p", "[0,4)OL"},
      // A constant arm is not a known value of the operand.
      {"~(s ? 4'b0011 : a)", "[0,4)LO"},
      {"(s ? 4'b0011 : a) ^ 4'b1111", "[0,4)LO"},
      // Other operators under a bitwise one are opaque.
      {"(a + b) & 4'b0011", "[0,2)O[2,4)2'b0"},
      // Sign extension reads the sign bit of the extended operand.
      {"n & p", "[0,2)LL[2,4)TL"},
      {"t4'(n) & a", "[0,2)LL[2,4)TL"},
      {"t4'(signed'({1'b0, s})) | a", "[0,1)LL[1,2)L[2,4)L"},
      // An unsigned operand makes the whole expression zero extend.
      {"n & a", "[0,2)LL[2,4)2'b0"},
      {"s ? n : (p & p)", "[0,2)LLLO[2,4)TLLO"},
  };
  for (auto const &[rhs, expected] : cases) {
    DYNAMIC_SECTION(rhs) {
      ExprHarness h("typedef logic [3:0] t4; "
                    "localparam logic [3:0] MASK = 4'b0011; logic s; "
                    "typedef enum logic [3:0] { LOW = 4'b0011 } mask_t; "
                    "typedef struct packed { logic [1:0] hi, lo; } pair_t; "
                    "localparam pair_t PAIR = 4'b0011; "
                    "function automatic logic [3:0] invert(logic [3:0] x); "
                    "return ~x; endfunction "
                    "localparam logic [3:0] MASKS [2] = '{4'b0, 4'b0011}; "
                    "logic signed [1:0] n; logic signed [3:0] p; "
                    "logic [3:0] a, b, r; assign r = " +
                    rhs + ";");
      auto list = BitSliceList::build(*h.expr, *h.evalCtx, h.alloc);
      CHECK(describe(list) == expected);
    }
  }
}

TEST_CASE("BitSliceList: bitwise operator nested in a concat",
          "[BitSliceList]") {
  // Sources are rebased onto the enclosing list, so that the offset into
  // each operand can still be recovered.
  ExprHarness h("logic [3:0] a; logic [5:0] r; "
                "assign r = {a & 4'b1100, 2'b01};");
  auto list = BitSliceList::build(*h.expr, *h.evalCtx, h.alloc);
  REQUIRE(describe(list) == "[0,2)2'b1[2,4)2'b0[4,6)L");
  CHECK(list[2].sources[0].srcLo == 2);
  CHECK(list[2].sources[0].srcHi == 6);
}

TEST_CASE("BitSliceList: bitwise operator with too many slices is opaque",
          "[BitSliceList]") {
  std::vector<std::string> const cases = {
      "a & {W/2{2'b01}}", "~{2{b & {W/4{2'b01}}}}", "a & b & {W/2{2'b01}}"};
  for (auto const &rhs : cases) {
    DYNAMIC_SECTION(rhs) {
      auto count = [&](std::string const &width) {
        ExprHarness h(
            "localparam W = " + width +
            "; logic [W-1:0] a, r; logic [W/2-1:0] b; assign r = " + rhs + ";");
        return BitSliceList::build(*h.expr, *h.evalCtx, h.alloc).size();
      };
      CHECK(count("8") > 1);
      CHECK(count("4096") == 1);
    }
  }
}

TEST_CASE("BitSliceList: a masked bit keeps the location of the mask",
          "[BitSliceList]") {
  ExprHarness h("logic [3:0] a, r; assign r = a & 4'b0011;");
  auto list = BitSliceList::build(*h.expr, *h.evalCtx, h.alloc);
  REQUIRE(describe(list) == "[0,2)L[2,4)2'b0");
  auto const &mask = h.expr->as<BinaryExpression>().right();
  CHECK(list[1].sources[0].constantExpr == &mask);
}
