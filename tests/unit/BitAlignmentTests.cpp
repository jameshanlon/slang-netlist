#include "Test.hpp"

#include "../../source/BitAlignment.hpp"

#include "slang/ast/EvalContext.h"
#include "slang/ast/Expression.h"
#include "slang/ast/expressions/AssignmentExpressions.h"
#include "slang/ast/statements/MiscStatements.h"
#include "slang/ast/symbols/BlockSymbols.h"
#include "slang/ast/symbols/MemberSymbols.h"
#include "slang/ast/symbols/ValueSymbol.h"
#include "slang/util/BumpAllocator.h"

#include <fmt/format.h>

using namespace slang;
using namespace slang::ast;
using namespace slang::netlist;

namespace {

/// Compiles an SV fragment and exposes the two sides of its first continuous
/// assignment, or of its first procedural block if it is a single assignment.
struct AssignHarness {
  Compilation compilation;
  BumpAllocator alloc;
  std::unique_ptr<EvalContext> evalCtx;
  const Expression *lhs = nullptr;
  const Expression *rhs = nullptr;

  explicit AssignHarness(const std::string &body) {
    auto tree = SyntaxTree::fromText("module m; " + body + " endmodule");
    compilation.addSyntaxTree(tree);
    compilation.getAllDiagnostics();
    const AssignmentExpression *assign = nullptr;
    compilation.getRoot().visit(makeVisitor(
        [&](auto &, const ContinuousAssignSymbol &sym) {
          if (assign == nullptr) {
            assign = &sym.getAssignment().as<AssignmentExpression>();
            evalCtx = std::make_unique<EvalContext>(sym);
          }
        },
        [&](auto &, const ProceduralBlockSymbol &sym) {
          auto const &stmt = sym.getBody();
          if (assign == nullptr &&
              stmt.kind == StatementKind::ExpressionStatement) {
            assign =
                &stmt.as<ExpressionStatement>().expr.as<AssignmentExpression>();
            evalCtx = std::make_unique<EvalContext>(sym);
          }
        }));
    REQUIRE(assign != nullptr);
    lhs = &assign->left();
    rhs = &assign->right();
  }

  auto align(AlignOptions const &options = {}) -> BitAlignment {
    return alignBits(*lhs, *rhs, *evalCtx, alloc, options);
  }
};

auto render(SegmentAccess const &access) -> std::string {
  switch (access.kind) {
  case SegmentAccess::Kind::Value:
    return fmt::format("{}[{}:{}]", access.symbol->name, access.bounds.upper(),
                       access.bounds.lower());
  case SegmentAccess::Kind::Opaque:
    return "opaque";
  case SegmentAccess::Kind::Constant:
    return access.value.toString();
  case SegmentAccess::Kind::PortNode:
    return "port";
  }
  return "?";
}

/// Render each segment as `[lo,hi) writes <- reads`, one per line.
auto render(BitAlignment const &alignment) -> std::string {
  std::string out;
  for (auto const &seg : alignment.segments) {
    out += fmt::format("[{},{})", seg.concatLo, seg.concatHi);
    for (auto const &write : seg.writes) {
      out += " " + render(write);
    }
    out += " <-";
    for (auto const &read : seg.reads) {
      out += " " + render(read);
    }
    out += "\n";
  }
  return out;
}

} // namespace

TEST_CASE("BitAlignment: segments map back to driven ranges",
          "[BitAlignment]") {
  struct Case {
    const char *name;
    const char *body;
    const char *expected;
  };
  auto cases = std::to_array<Case>({
      {"whole value", "logic [3:0] a, y; assign y = a;",
       "[0,4) y[3:0] <- a[3:0]\n"},
      {"concat on both sides",
       "logic [2:0] a; logic b; logic [1:0] c, d; assign {c, d} = {a, b};",
       "[0,1) d[0:0] <- b[0:0]\n"
       "[1,2) d[1:1] <- a[0:0]\n"
       "[2,4) c[1:0] <- a[2:1]\n"},
      {"replication", "logic [1:0] a; logic [3:0] y; assign y = {2{a}};",
       "[0,2) y[1:0] <- a[1:0]\n"
       "[2,4) y[3:2] <- a[1:0]\n"},
      {"partial selects", "logic [7:0] a, y; assign {y[7:6], y[1:0]} = a[5:2];",
       "[0,2) y[1:0] <- a[3:2]\n"
       "[2,4) y[7:6] <- a[5:4]\n"},
      {"zero extension", "logic [1:0] a; logic [3:0] y; assign y = a;",
       "[0,2) y[1:0] <- a[1:0]\n"
       "[2,4) y[3:2] <- 2'b0\n"},
      {"sign extension",
       "logic signed [1:0] a; logic signed [3:0] y; assign y = a;",
       "[0,2) y[1:0] <- a[1:0]\n"
       "[2,4) y[3:2] <-\n"},
      {"sign extension under a bitwise operator",
       "logic signed [1:0] a; logic signed [3:0] b, y; assign y = a & b;",
       "[0,2) y[1:0] <- a[1:0] b[1:0]\n"
       "[2,4) y[3:2] <- a[1:1] b[3:2]\n"},
      {"constant sliced per segment",
       "logic [1:0] c, d; assign {c, d} = 4'b1001;",
       "[0,2) d[1:0] <- 2'b1\n"
       "[2,4) c[1:0] <- 2'b10\n"},
      {"opaque source", "logic [3:0] a, b, y; assign y = a + b;",
       "[0,4) y[3:0] <- opaque\n"},
  });

  for (auto const &c : cases) {
    DYNAMIC_SECTION(c.name) {
      AssignHarness h(c.body);
      auto alignment = h.align();
      CHECK(alignment.fallback == AlignFallback::None);
      CHECK(render(alignment) == c.expected);
    }
  }
}

TEST_CASE("BitAlignment: fallback rules", "[BitAlignment]") {
  struct Case {
    const char *name;
    const char *body;
    bool enabled;
    AlignFallback expected;
  };
  auto cases = std::to_array<Case>({
      {"disabled", "logic [3:0] a, y; assign y = a;", false,
       AlignFallback::Disabled},
      {"not integral", "logic [3:0] a [2], y [2]; assign y = a;", true,
       AlignFallback::NotIntegral},
      {"write through a non-constant select",
       "logic [3:0] y; logic [1:0] i; logic a; always_comb y[i] = a;", true,
       AlignFallback::OpaqueWrite},
  });

  for (auto const &c : cases) {
    DYNAMIC_SECTION(c.name) {
      AssignHarness h(c.body);
      auto alignment = h.align({.enabled = c.enabled});
      CHECK(alignment.fallback == c.expected);
      CHECK(alignment.segments.empty());
    }
  }
}

TEST_CASE("BitAlignment: target decomposed by the caller", "[BitAlignment]") {
  AssignHarness h("logic [3:0] a, y; assign y = a;");
  auto align = [&](auto buildLhs) {
    return alignBits(*h.lhs->type, buildLhs, *h.rhs, *h.evalCtx, h.alloc, {});
  };

  SECTION("width mismatch") {
    auto alignment = align([&] {
      BitSliceList list;
      list.pushPaddingSlice({0, 2, {}});
      return list;
    });
    CHECK(alignment.fallback == AlignFallback::WidthMismatch);
  }

  SECTION("zero width target") {
    auto alignment = align([] { return BitSliceList(); });
    CHECK(alignment.fallback == AlignFallback::None);
    CHECK(alignment.segments.empty());
  }

  SECTION("port nodes") {
    Assignment lo{TextLocation{}};
    Assignment hi{TextLocation{}};
    auto alignment = align([&] {
      BitSliceList list;
      BitSlice low{0, 1, {}};
      low.sources.push_back(BitSliceSource::makePortNode(lo, 0, 1));
      list.pushPaddingSlice(std::move(low));
      BitSlice high{1, 4, {}};
      high.sources.push_back(BitSliceSource::makePortNode(hi, 1, 4));
      list.pushPaddingSlice(std::move(high));
      return list;
    });
    CHECK(render(alignment) == "[0,1) port <- a[0:0]\n"
                               "[1,4) port <- a[3:1]\n");
    REQUIRE(alignment.segments.size() == 2);
    CHECK(alignment.segments[0].writes[0].portNode == &lo);
    CHECK(alignment.segments[1].writes[0].portNode == &hi);
  }
}
