#include "BitSliceList.hpp"

#include "CutRegistry.hpp"

#include "slang/ast/ASTVisitor.h"
#include "slang/ast/EvalContext.h"
#include "slang/ast/Expression.h"
#include "slang/ast/ValuePath.h"
#include "slang/ast/expressions/ConversionExpression.h"
#include "slang/ast/expressions/OperatorExpressions.h"
#include "slang/ast/symbols/ValueSymbol.h"
#include "slang/ast/types/Type.h"
#include "slang/numeric/ConstantValue.h"
#include "slang/numeric/SVInt.h"
#include "slang/util/BumpAllocator.h"

#include <algorithm>
#include <cassert>
#include <optional>
#include <utility>
#include <vector>

using namespace slang;
using namespace slang::ast;

namespace slang::netlist {

namespace {

/// Return the selectable bit width of @p expr's type.
auto exprWidth(const Expression &expr) -> uint64_t {
  return expr.type->getSelectableWidth();
}

auto collectCuts(const BitSliceList &list) -> std::vector<uint64_t> {
  std::vector<uint64_t> cuts;
  cuts.reserve(list.size() + 1);
  cuts.push_back(0);
  for (auto const &s : list) {
    cuts.push_back(s.concatHi);
  }
  return cuts;
}

auto mergeCuts(std::vector<uint64_t> a, std::vector<uint64_t> const &b)
    -> std::vector<uint64_t> {
  a.insert(a.end(), b.begin(), b.end());
  std::sort(a.begin(), a.end());
  a.erase(std::unique(a.begin(), a.end()), a.end());
  return a;
}

/// Return the slice in @p list whose range contains bit @p bit, or nullptr.
auto findSliceContaining(const BitSliceList &list, uint64_t bit)
    -> const BitSlice * {
  for (auto const &s : list) {
    if (bit >= s.concatLo && bit < s.concatHi) {
      return &s;
    }
  }
  return nullptr;
}

/// A bitwise expression split into more slices than this is kept opaque.
constexpr size_t maxBitwiseSlices = 64;

/// Move @p src from a list built at bit 0 to one where it starts at
/// @p offset.
auto translate(BitSliceSource src, uint64_t offset) -> BitSliceSource {
  if (src.kind == BitSliceSource::Kind::Lsp ||
      src.kind == BitSliceSource::Kind::PortNode ||
      src.kind == BitSliceSource::Kind::Constant) {
    src.srcLo += offset;
    src.srcHi += offset;
  }
  return src;
}

/// How bitwise operators are treated when an expression is decomposed.
enum class BitwiseMode {
  /// Keep them opaque.
  Keep,
  /// Resolve them bit by bit.
  Split,
  /// As Split, for an expression whose bits are combined with others by an
  /// enclosing operator. Masks are looked for in it, and its sign-extension
  /// bits read the sign bit.
  Combine,
};

/// Whether bit i of @p expr's result depends only on bit i of its operands.
auto isBitwise(const Expression &expr) -> bool {
  if (!expr.type->isIntegral()) {
    return false;
  }
  if (expr.kind == ExpressionKind::UnaryOp) {
    auto const &unary = expr.as<UnaryExpression>();
    return unary.op == UnaryOperator::BitwiseNot &&
           exprWidth(unary.operand()) == exprWidth(expr);
  }
  if (expr.kind == ExpressionKind::BinaryOp) {
    auto const &binary = expr.as<BinaryExpression>();
    switch (binary.op) {
    case BinaryOperator::BinaryAnd:
    case BinaryOperator::BinaryOr:
    case BinaryOperator::BinaryXor:
    case BinaryOperator::BinaryXnor:
      return exprWidth(binary.left()) == exprWidth(expr) &&
             exprWidth(binary.right()) == exprWidth(expr);
    default:
      return false;
    }
  }
  return false;
}

/// Looks for an operand that writes a variable.
struct WriteVisitor : public ASTVisitor<WriteVisitor, VisitFlags::Expressions> {
  bool found = false;

  void handle(const AssignmentExpression &) { found = true; }

  void handle(const UnaryExpression &expr) {
    if (OpInfo::isLValue(expr.op)) {
      found = true;
    } else {
      visitDefault(expr);
    }
  }
};

/// Looks for a bitwise operator that is resolved bit by bit.
struct BitwiseVisitor
    : public ASTVisitor<BitwiseVisitor, VisitFlags::Expressions> {
  bool found = false;

  void handle(const UnaryExpression &expr) { check(expr); }
  void handle(const BinaryExpression &expr) { check(expr); }

private:
  template <typename T> void check(const T &expr) {
    found = found || isBitwise(expr);
    if (!found) {
      visitDefault(expr);
    }
  }
};

auto hasBitwise(const Expression &expr) -> bool {
  BitwiseVisitor visitor;
  expr.visit(visitor);
  return visitor.found;
}

/// The value of bits [lo, hi) of @p slice if they are known.
auto constantBits(const BitSlice &slice, uint64_t lo, uint64_t hi)
    -> std::optional<SVInt> {
  if (slice.sources.size() != 1 ||
      slice.sources[0].kind != BitSliceSource::Kind::Constant) {
    return std::nullopt;
  }
  auto const &src = slice.sources[0];
  return src.constantValue.integer().slice(
      static_cast<int32_t>(hi - src.srcLo - 1),
      static_cast<int32_t>(lo - src.srcLo));
}

auto foldBitwise(BinaryOperator op, const SVInt &left, const SVInt &right)
    -> SVInt {
  switch (op) {
  case BinaryOperator::BinaryAnd:
    return left & right;
  case BinaryOperator::BinaryOr:
    return left | right;
  case BinaryOperator::BinaryXor:
    return left ^ right;
  case BinaryOperator::BinaryXnor:
    return left.xnor(right);
  default:
    SLANG_UNREACHABLE;
  }
}

/// The bit value that decides the result of @p op whatever the other operand
/// is, if there is one.
auto dominatingBit(BinaryOperator op) -> std::optional<logic_t> {
  switch (op) {
  case BinaryOperator::BinaryAnd:
    return logic_t(false);
  case BinaryOperator::BinaryOr:
    return logic_t(true);
  default:
    return std::nullopt;
  }
}

/// The sources of @p width sign-extension bits above @p top, the highest slice
/// of the extended operand.
auto signBitSources(const BitSlice &top, uint64_t width)
    -> SmallVector<BitSliceSource, 2> {
  auto lo = top.concatHi;
  SmallVector<BitSliceSource, 2> sources;
  if (auto bit = constantBits(top, lo - 1, lo)) {
    SVInt count(static_cast<bitwidth_t>(32), width, /*isSigned=*/false);
    sources.emplace_back(BitSliceSource::makeConstant(
        bit->replicate(count), lo, lo + width, top.sources[0].constantExpr));
    return sources;
  }
  for (auto src : top.sources) {
    if (src.kind == BitSliceSource::Kind::Constant) {
      continue;
    }
    // An LSP is never cut short, so the operand's top bit is also its own.
    if (src.kind == BitSliceSource::Kind::Lsp) {
      src.kind = BitSliceSource::Kind::TopBit;
    }
    sources.emplace_back(std::move(src));
  }
  return sources;
}

/// Remove the constants that share a slice with other sources, such as a
/// constant arm of `?:`. They add no dependency, and an operator applied to
/// the slice would leave them with the wrong value.
auto dropPartialConstants(const BitSliceList &list) -> BitSliceList {
  BitSliceList result;
  for (auto const &slice : list) {
    BitSlice kept{slice.concatLo, slice.concatHi, {}};
    for (auto const &src : slice.sources) {
      if (slice.sources.size() == 1 ||
          src.kind != BitSliceSource::Kind::Constant) {
        kept.sources.emplace_back(src);
      }
    }
    result.pushPaddingSlice(std::move(kept));
  }
  return result;
}

/// The expression @p src reads in full whichever bit of its slice is asked
/// for, or nullptr if the bits of the slice differ in what they read.
auto wholeExpr(const BitSliceSource &src) -> const Expression * {
  if (src.kind == BitSliceSource::Kind::Opaque) {
    return src.opaqueExpr;
  }
  if (src.kind == BitSliceSource::Kind::TopBit ||
      (src.kind == BitSliceSource::Kind::Lsp && src.srcHi - src.srcLo == 1)) {
    return src.path->lsp;
  }
  return nullptr;
}

/// Join adjacent slices that read the same expressions in full, such as the
/// copies in `{64{sel}}`, so that a replicated select does not split the
/// operands it is combined with into single bits.
auto joinRepeatedSlices(const BitSliceList &list) -> BitSliceList {
  auto repeats = [](const BitSlice &a, const BitSlice &b) {
    return !a.sources.empty() &&
           std::equal(a.sources.begin(), a.sources.end(), b.sources.begin(),
                      b.sources.end(), [](auto const &x, auto const &y) {
                        auto const *expr = wholeExpr(x);
                        return expr != nullptr && expr == wholeExpr(y);
                      });
  };

  BitSliceList result;
  for (size_t i = 0; i < list.size();) {
    size_t end = i + 1;
    while (end < list.size() && repeats(list[i], list[end])) {
      ++end;
    }
    BitSlice slice = list[i];
    if (end - i > 1) {
      slice.concatHi = list[end - 1].concatHi;
      for (auto &src : slice.sources) {
        if (src.kind == BitSliceSource::Kind::Lsp) {
          src.kind = BitSliceSource::Kind::TopBit;
        }
      }
    }
    result.pushPaddingSlice(std::move(slice));
    i = end;
  }
  return result;
}

/// Collect the operands of a chain of one bitwise operator, as in `a | b | c`.
void collectOperands(const Expression &expr, BinaryOperator op,
                     std::vector<const Expression *> &operands) {
  if (expr.kind == ExpressionKind::BinaryOp && isBitwise(expr)) {
    auto const &binary = expr.as<BinaryExpression>();
    if (binary.op == op) {
      collectOperands(binary.left(), op, operands);
      collectOperands(binary.right(), op, operands);
      return;
    }
  }
  operands.push_back(&expr);
}

/// Combine operands of equal width bit by bit. Each slice of the result takes
/// the sources of every operand, except that constants contribute no source of
/// their own and, where they decide the result, replace the others. Stops
/// early once the result has more than maxBitwiseSlices slices.
auto combineBitwise(BinaryOperator op,
                    const std::vector<BitSliceList> &operands) -> BitSliceList {
  auto dominating = dominatingBit(op);
  BitSliceList result;

  std::vector<uint64_t> cuts;
  for (auto const &operand : operands) {
    cuts = mergeCuts(std::move(cuts), collectCuts(operand));
  }

  for (size_t i = 0; i + 1 < cuts.size() && result.size() <= maxBitwiseSlices;
       ++i) {
    auto lo = cuts[i];
    auto hi = cuts[i + 1];
    std::vector<std::pair<SVInt, const Expression *>> constants;
    BitSlice slice{lo, hi, {}};
    for (auto const &operand : operands) {
      auto const *part = findSliceContaining(operand, lo);
      SLANG_ASSERT(part != nullptr);
      if (auto bits = constantBits(*part, lo, hi)) {
        constants.emplace_back(std::move(*bits), part->sources[0].constantExpr);
      } else {
        slice.sources.append(part->sources.begin(), part->sources.end());
      }
    }
    if (constants.empty()) {
      result.pushPaddingSlice(std::move(slice));
      continue;
    }

    auto known = constants[0].first;
    for (size_t j = 1; j < constants.size(); ++j) {
      known = foldBitwise(op, known, constants[j].first);
    }
    auto isConstant = [&](uint64_t bit) {
      return slice.sources.empty() ||
             (dominating &&
              exactlyEqual(known[static_cast<int32_t>(bit - lo)], *dominating));
    };
    // The expression of the constant that a known bit came from.
    auto originOf = [&](uint64_t bit) {
      auto index = static_cast<int32_t>(bit - lo);
      auto it = std::ranges::find_if(constants, [&](auto const &constant) {
        return exactlyEqual(constant.first[index], known[index]);
      });
      return it != constants.end() ? it->second : constants[0].second;
    };

    // Split the slice into runs of bits that are constant or not.
    for (auto runLo = lo; runLo < hi && result.size() <= maxBitwiseSlices;) {
      auto constant = isConstant(runLo);
      auto runHi = runLo + 1;
      while (runHi < hi && isConstant(runHi) == constant) {
        ++runHi;
      }
      BitSlice run{runLo, runHi, {}};
      if (constant) {
        run.sources.emplace_back(BitSliceSource::makeConstant(
            known.slice(static_cast<int32_t>(runHi - lo - 1),
                        static_cast<int32_t>(runLo - lo)),
            runLo, runHi, originOf(runLo)));
      } else {
        run.sources = slice.sources;
      }
      result.pushPaddingSlice(std::move(run));
      runLo = runHi;
    }
  }
  return result;
}

/// Invert the constants of @p list. Other sources are unaffected.
auto complement(const BitSliceList &list) -> BitSliceList {
  BitSliceList result;
  for (auto slice : list) {
    if (auto bits = constantBits(slice, slice.concatLo, slice.concatHi)) {
      slice.sources[0] =
          BitSliceSource::makeConstant(~*bits, slice.concatLo, slice.concatHi,
                                       slice.sources[0].constantExpr);
    }
    result.pushPaddingSlice(std::move(slice));
  }
  return result;
}

void buildInto(BitSliceList &out, const Expression &expr, EvalContext &evalCtx,
               BumpAllocator &alloc, CutRegistry const *cuts, BitwiseMode mode);

/// Decompose an operand of a bitwise operator into a list starting at bit 0.
auto buildBitwiseOperand(const Expression &expr, EvalContext &evalCtx,
                         BumpAllocator &alloc, CutRegistry const *cuts)
    -> BitSliceList {
  BitSliceList result;
  buildInto(result, expr, evalCtx, alloc, cuts, BitwiseMode::Combine);
  return joinRepeatedSlices(dropPartialConstants(result));
}

/// Decompose a bitwise expression into a list starting at bit 0, or return
/// nullopt if it is to be kept opaque.
auto buildBitwise(const Expression &expr, EvalContext &evalCtx,
                  BumpAllocator &alloc, CutRegistry const *cuts)
    -> std::optional<BitSliceList> {
  BitSliceList result;
  if (expr.kind == ExpressionKind::UnaryOp) {
    result = complement(buildBitwiseOperand(
        expr.as<UnaryExpression>().operand(), evalCtx, alloc, cuts));
  } else {
    auto op = expr.as<BinaryExpression>().op;
    std::vector<const Expression *> operands;
    collectOperands(expr, op, operands);
    std::vector<BitSliceList> lists;
    lists.reserve(operands.size());
    for (auto const *operand : operands) {
      lists.push_back(buildBitwiseOperand(*operand, evalCtx, alloc, cuts));
      if (lists.back().width() != exprWidth(expr)) {
        return std::nullopt;
      }
    }
    result = combineBitwise(op, lists);
  }
  if (result.size() > maxBitwiseSlices || result.width() != exprWidth(expr)) {
    return std::nullopt;
  }
  return result;
}

void buildInto(BitSliceList &out, const Expression &expr, EvalContext &evalCtx,
               BumpAllocator &alloc, CutRegistry const *cuts,
               BitwiseMode mode) {
  // Fold constants first when they may be a mask, as a parameter is otherwise a
  // named value like any other.
  if (mode == BitwiseMode::Combine && expr.type->isIntegral()) {
    ConstantValue cv = expr.eval(evalCtx);
    if (cv && cv.isInteger() && cv.integer().getBitWidth() == exprWidth(expr)) {
      out.pushConstant(std::move(cv), expr);
      return;
    }
  }
  switch (expr.kind) {
  case ExpressionKind::NamedValue:
  case ExpressionKind::HierarchicalValue:
  case ExpressionKind::ElementSelect:
  case ExpressionKind::RangeSelect:
  case ExpressionKind::MemberAccess:
    out.pushLsp(expr, evalCtx, alloc, cuts);
    break;
  case ExpressionKind::Concatenation: {
    // Per LRM, operands of a packed concatenation are listed MSB-first;
    // walk in reverse so the LSB operand is appended first and concatLo
    // == 0 is the LSB. Unpacked-array/struct/string concats reuse this
    // path and rely on getSelectableWidth() for per-operand sizing.
    auto const &concat = expr.as<ConcatenationExpression>();
    auto const &operands = concat.operands();
    for (auto it = operands.rbegin(); it != operands.rend(); ++it) {
      buildInto(out, **it, evalCtx, alloc, cuts, mode);
    }
    break;
  }
  case ExpressionKind::Replication: {
    auto const &rep = expr.as<ReplicationExpression>();
    auto countConst = rep.count().eval(evalCtx);
    if (!countConst.isInteger()) {
      // Non-constant count — treat as opaque.
      out.pushOpaque(expr);
      break;
    }
    auto maybeCount = countConst.integer().as<int64_t>();
    if (!maybeCount) {
      // Count overflowed int64_t — fall back to opaque so the slice
      // list width still matches the expression's selectable width.
      out.pushOpaque(expr);
      break;
    }
    int64_t count = *maybeCount;
    // Zero-count replications are legal SV and produce no bits;
    // negative counts shouldn't reach here post-elaboration but are
    // defended against.
    if (count <= 0) {
      break;
    }
    for (int64_t i = 0; i < count; ++i) {
      buildInto(out, rep.concat(), evalCtx, alloc, cuts, mode);
    }
    break;
  }
  case ExpressionKind::Conversion: {
    auto const &conv = expr.as<ConversionExpression>();
    auto const &inner = conv.operand();
    auto outerWidth = exprWidth(expr);
    auto innerWidth = exprWidth(inner);
    // Fold a constant operand straight to a Constant slice. Catches
    // narrowing conversions of literals (e.g. `b = 1` where b is 1
    // bit; the parser inserts a 32-bit int -> 1-bit logic narrowing
    // conversion) which would otherwise fall through to pushOpaque.
    if (expr.type != nullptr && expr.type->isIntegral()) {
      ConstantValue cv = expr.eval(evalCtx);
      if (cv && cv.isInteger() && cv.integer().getBitWidth() == outerWidth) {
        out.pushConstant(std::move(cv), expr);
        break;
      }
      // The bits of a streaming concat, string or unpacked operand do not map
      // one to one onto the result.
      if (!inner.type->isIntegral()) {
        out.pushOpaque(expr);
        break;
      }
    }
    if (outerWidth == innerWidth) {
      buildInto(out, inner, evalCtx, alloc, cuts, mode);
      break;
    }
    if (outerWidth > innerWidth) {
      // Emit operand's slices first (LSB), then padding (MSB).
      buildInto(out, inner, evalCtx, alloc, cuts, mode);
      uint64_t lo = out.width();
      uint64_t padWidth = outerWidth - innerWidth;
      BitSlice pad{lo, lo + padWidth, {}};
      // The operand's own type decides how it is extended, except that a
      // conversion propagated from the enclosing expression uses the
      // propagated type (LRM 11.8.2).
      bool isSignExt = conv.conversionKind == ConversionKind::Propagated
                           ? conv.type->isSigned()
                           : inner.type->isSigned();
      if (isSignExt && mode == BitwiseMode::Combine && lo > 0) {
        pad.sources = signBitSources(out[out.size() - 1], padWidth);
      } else if (isSignExt) {
        pad.sources.emplace_back(BitSliceSource::makePadding(isSignExt));
      } else {
        // Zero-extension drives the padding bits with a constant zero.
        ConstantValue zero =
            SVInt(static_cast<bitwidth_t>(padWidth), 0u, /*isSigned=*/false);
        pad.sources.emplace_back(
            BitSliceSource::makeConstant(std::move(zero), lo, lo + padWidth));
      }
      out.pushPaddingSlice(std::move(pad));
      break;
    }
    // Narrowing conversion — the upper bits are dropped, which we can't
    // easily represent in a pass-through slicelist. Fall back to opaque
    // for correctness.
    out.pushOpaque(expr);
    break;
  }
  case ExpressionKind::ConditionalOp: {
    auto const &cond = expr.as<ConditionalExpression>();
    auto const &left = cond.left();
    auto const &right = cond.right();
    if (exprWidth(left) != exprWidth(right) ||
        exprWidth(left) != exprWidth(expr)) {
      out.pushOpaque(expr);
      break;
    }
    // Pattern-bearing conditions (`x matches P ? a : b`) would drop
    // dependency edges inside the pattern if we only attributed the
    // predicate expression, so fall back to opaque when any condition
    // has a pattern. The SV grammar does not allow multi-condition `?:`
    // but we defend against it symmetrically.
    if (cond.conditions.size() != 1 || cond.conditions[0].pattern != nullptr) {
      out.pushOpaque(expr);
      break;
    }
    // A known condition with no X bits selects one arm; the other is dead.
    if (auto const *known = cond.knownSide()) {
      buildInto(out, *known, evalCtx, alloc, cuts, mode);
      break;
    }
    // The flow analysis tracks which arm a write runs in only when it visits
    // the whole operator. An expression split bitwise has no writes.
    if (mode != BitwiseMode::Split && armsWrite(cond)) {
      out.pushOpaque(expr);
      break;
    }
    // The high bits of a sign-extended arm depend on its sign bit. They have
    // no driver, but an opaque arm reading the same value would still give the
    // dependency. Splitting that arm would lose it, so read the sign bit.
    if (mode == BitwiseMode::Split && (hasBitwise(left) || hasBitwise(right))) {
      mode = BitwiseMode::Combine;
    }
    BitSliceList l;
    BitSliceList r;
    buildInto(l, left, evalCtx, alloc, cuts, mode);
    buildInto(r, right, evalCtx, alloc, cuts, mode);
    if (l.width() != r.width()) {
      out.pushOpaque(expr);
      break;
    }
    auto unifiedCuts = mergeCuts(collectCuts(l), collectCuts(r));
    // Condition-opaque source, shared by every unified slice. For a
    // plain `?:` the `conditions` span has exactly one entry whose
    // `expr` is the predicate.
    auto condSource = BitSliceSource::makeOpaque(*cond.conditions[0].expr);
    uint64_t baseOffset = out.width();
    // Inner-arm slicelists `l` and `r` are built in their own coordinate
    // frame starting at 0; translate their sources into the parent's frame
    // so consumers' `seg.concatLo - src.srcLo` math still recovers the
    // correct LSP-internal offset when the conditional is nested inside an
    // outer concat (baseOffset > 0).
    for (size_t i = 0; i + 1 < unifiedCuts.size(); ++i) {
      BitSlice unified{
          baseOffset + unifiedCuts[i], baseOffset + unifiedCuts[i + 1], {}};
      uint64_t mid = unifiedCuts[i];
      if (auto const *ls = findSliceContaining(l, mid)) {
        for (auto const &src : ls->sources) {
          unified.sources.emplace_back(translate(src, baseOffset));
        }
      }
      if (auto const *rs = findSliceContaining(r, mid)) {
        for (auto const &src : rs->sources) {
          unified.sources.emplace_back(translate(src, baseOffset));
        }
      }
      unified.sources.emplace_back(condSource);
      out.pushPaddingSlice(std::move(unified));
    }
    break;
  }
  default:
    // Try constant-folding the expression. A successful fold produces a
    // Constant slice; the consumer materializes a Constant netlist node
    // and an edge into the consuming sink. Restricted to integral types
    // so the slice width matches the expression's selectable width.
    if (expr.type != nullptr && expr.type->isIntegral()) {
      ConstantValue cv = expr.eval(evalCtx);
      if (cv && cv.isInteger() &&
          cv.integer().getBitWidth() == exprWidth(expr)) {
        out.pushConstant(std::move(cv), expr);
        break;
      }
    }
    if (mode != BitwiseMode::Keep && isBitwise(expr)) {
      if (auto list = buildBitwise(expr, evalCtx, alloc, cuts)) {
        auto baseOffset = out.width();
        for (auto slice : *list) {
          slice.concatLo += baseOffset;
          slice.concatHi += baseOffset;
          for (auto &src : slice.sources) {
            src = translate(std::move(src), baseOffset);
          }
          out.pushPaddingSlice(std::move(slice));
        }
        break;
      }
    }
    out.pushOpaque(expr);
    break;
  }
}

} // namespace

auto BitSliceList::width() const -> uint64_t {
  return slices.empty() ? 0 : slices.back().concatHi;
}

void BitSliceList::pushOpaque(const Expression &expr) {
  auto w = exprWidth(expr);
  if (w == 0) {
    return;
  }
  auto lo = width();
  BitSlice slice{lo, lo + w, {}};
  slice.sources.emplace_back(BitSliceSource::makeOpaque(expr));
  slices.emplace_back(std::move(slice));
}

void BitSliceList::pushLsp(const Expression &expr, EvalContext &evalCtx,
                           BumpAllocator &alloc, CutRegistry const *cuts) {
  auto w = exprWidth(expr);
  if (w == 0) {
    return;
  }
  auto *path = alloc.emplace<ValuePath>(expr, evalCtx);

  // A select with a non-constant index stops the static prefix short of the
  // expression, so the LSP is wider than the bits being read and the
  // selector is itself a dependency. Mapping the expression's bits onto the
  // LSP would pin them to its low bits and drop the selector; an opaque
  // slice is read through the select visitor, which reads both the selector
  // and the whole LSP.
  if (!path->isFullyStatic()) {
    pushOpaque(expr);
    return;
  }

  auto lo = width();

  // Split the LSP at any cut hints that fall inside its bounds. Each
  // sub-slice keeps the full-LSP `srcLo`/`srcHi` so consumers can
  // still recover the LSP-internal bit via `seg.concatLo - src.srcLo`.
  auto const *rootSymbol = cuts ? path->rootSymbol() : nullptr;
  auto const *hints = rootSymbol ? cuts->cutsFor(*rootSymbol) : nullptr;
  if (hints != nullptr) {
    uint64_t lspLo = static_cast<uint64_t>(path->lspBounds.first);
    uint64_t lspHi = static_cast<uint64_t>(path->lspBounds.second) + 1;
    auto first = std::upper_bound(hints->begin(), hints->end(), lspLo);
    auto last = std::lower_bound(hints->begin(), hints->end(), lspHi);
    if (first != last) {
      uint64_t srcLo = lo;
      uint64_t srcHi = lo + (lspHi - lspLo);
      uint64_t prev = lspLo;
      auto emit = [&](uint64_t segLo, uint64_t segHi) {
        uint64_t outLo = lo + (segLo - lspLo);
        uint64_t outHi = lo + (segHi - lspLo);
        BitSlice slice{outLo, outHi, {}};
        slice.sources.emplace_back(
            BitSliceSource::makeLsp(*path, srcLo, srcHi));
        slices.emplace_back(std::move(slice));
      };
      for (auto it = first; it != last; ++it) {
        emit(prev, *it);
        prev = *it;
      }
      emit(prev, lspHi);
      return;
    }
  }

  BitSlice slice{lo, lo + w, {}};
  slice.sources.emplace_back(BitSliceSource::makeLsp(*path, lo, lo + w));
  slices.emplace_back(std::move(slice));
}

void BitSliceList::pushPaddingSlice(BitSlice slice) {
  slices.emplace_back(std::move(slice));
}

void BitSliceList::pushConstant(ConstantValue value, const Expression &expr) {
  auto w = exprWidth(expr);
  if (w == 0) {
    return;
  }
  auto lo = width();
  BitSlice slice{lo, lo + w, {}};
  slice.sources.emplace_back(
      BitSliceSource::makeConstant(std::move(value), lo, lo + w, &expr));
  slices.emplace_back(std::move(slice));
}

auto BitSliceList::build(const Expression &expr, EvalContext &evalCtx,
                         BumpAllocator &alloc, CutRegistry const *cuts,
                         bool splitBitwise) -> BitSliceList {
  BitSliceList result;
  buildInto(result, expr, evalCtx, alloc, cuts,
            splitBitwise && !hasWrite(expr) ? BitwiseMode::Split
                                            : BitwiseMode::Keep);
  return result;
}

auto alignSegments(const BitSliceList &lhs, const BitSliceList &rhs)
    -> std::vector<Segment> {
  assert(lhs.width() == rhs.width());
  std::vector<Segment> result;
  auto cuts = mergeCuts(collectCuts(lhs), collectCuts(rhs));
  // collectCuts always seeds with 0, so cuts has >= 1 element and
  // cuts.size() - 1 is safe.
  result.reserve(cuts.size() - 1);
  for (size_t i = 0; i + 1 < cuts.size(); ++i) {
    Segment seg{cuts[i], cuts[i + 1], {}, {}};
    uint64_t mid = cuts[i];
    if (auto const *ls = findSliceContaining(lhs, mid)) {
      for (auto const &src : ls->sources) {
        seg.lhsSources.emplace_back(src);
      }
    }
    if (auto const *rs = findSliceContaining(rhs, mid)) {
      for (auto const &src : rs->sources) {
        seg.rhsSources.emplace_back(src);
      }
    }
    result.emplace_back(std::move(seg));
  }
  return result;
}

auto hasWrite(const Expression &expr) -> bool {
  WriteVisitor visitor;
  expr.visit(visitor);
  return visitor.found;
}

auto armsWrite(const ConditionalExpression &expr) -> bool {
  return hasWrite(expr.left()) || hasWrite(expr.right());
}

} // namespace slang::netlist
