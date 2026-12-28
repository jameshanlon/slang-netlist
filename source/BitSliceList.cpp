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

/// Whether evaluating @p expr writes a variable. Such an expression must be
/// visited exactly once, so it cannot be split or masked away.
auto hasWrite(const Expression &expr) -> bool {
  WriteVisitor visitor;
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

/// Make the sign-extension bits of @p list read the operand they extend. They
/// have no driver of their own, but a value they are combined with must not
/// lose the dependency.
auto readSignExtension(const BitSliceList &list) -> BitSliceList {
  BitSliceList result;
  for (auto slice : list) {
    for (auto &src : slice.sources) {
      if (src.kind == BitSliceSource::Kind::Padding) {
        src = BitSliceSource::makeOpaque(*src.opaqueExpr);
      }
    }
    result.pushPaddingSlice(std::move(slice));
  }
  return result;
}

/// The expression @p src reads in full whichever bit of its slice is asked
/// for, or nullptr if the bits of the slice differ in what they read.
auto wholeExpr(const BitSliceSource &src) -> const Expression * {
  if (src.kind == BitSliceSource::Kind::Opaque) {
    return src.opaqueExpr;
  }
  if (src.kind == BitSliceSource::Kind::Lsp && src.srcHi - src.srcLo == 1) {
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
        src = BitSliceSource::makeOpaque(*wholeExpr(src));
      }
    }
    result.pushPaddingSlice(std::move(slice));
    i = end;
  }
  return result;
}

/// Combine two operands of equal width bit by bit. Each slice of the result
/// takes the sources of both operands, except that a constant contributes no
/// source of its own and, where it decides the result, removes the other's.
/// Stops early once the result has more than maxBitwiseSlices slices.
auto combineBitwise(BinaryOperator op, const BitSliceList &left,
                    const BitSliceList &right) -> BitSliceList {
  auto dominating = dominatingBit(op);
  BitSliceList result;

  auto pushConstant = [&](SVInt value, uint64_t lo, uint64_t hi) {
    BitSlice slice{lo, hi, {}};
    slice.sources.emplace_back(
        BitSliceSource::makeConstant(std::move(value), lo, hi));
    result.pushPaddingSlice(std::move(slice));
  };

  auto cuts = mergeCuts(collectCuts(left), collectCuts(right));
  for (size_t i = 0; i + 1 < cuts.size() && result.size() <= maxBitwiseSlices;
       ++i) {
    auto lo = cuts[i];
    auto hi = cuts[i + 1];
    auto const &l = *findSliceContaining(left, lo);
    auto const &r = *findSliceContaining(right, lo);
    auto lconst = constantBits(l, lo, hi);
    auto rconst = constantBits(r, lo, hi);

    if (lconst && rconst) {
      pushConstant(foldBitwise(op, *lconst, *rconst), lo, hi);
      continue;
    }

    if (!lconst && !rconst) {
      BitSlice slice{lo, hi, l.sources};
      slice.sources.append(r.sources.begin(), r.sources.end());
      result.pushPaddingSlice(std::move(slice));
      continue;
    }

    auto const &mask = lconst ? *lconst : *rconst;
    auto const &sources = lconst ? r.sources : l.sources;
    auto isDominated = [&](uint64_t bit) {
      return dominating &&
             exactlyEqual(mask[static_cast<int32_t>(bit - lo)], *dominating);
    };

    // Split the slice into runs of bits that the constant does or does not
    // decide.
    for (auto runLo = lo; runLo < hi && result.size() <= maxBitwiseSlices;) {
      auto dominated = isDominated(runLo);
      auto runHi = runLo + 1;
      while (runHi < hi && isDominated(runHi) == dominated) {
        ++runHi;
      }
      if (dominated) {
        pushConstant(mask.slice(static_cast<int32_t>(runHi - lo - 1),
                                static_cast<int32_t>(runLo - lo)),
                     runLo, runHi);
      } else {
        result.pushPaddingSlice(BitSlice{runLo, runHi, sources});
      }
      runLo = runHi;
    }
  }
  return result;
}

/// Decompose a bitwise expression, or an operand of one, into a list that
/// starts at bit 0.
auto buildBitwise(const Expression &expr, EvalContext &evalCtx,
                  BumpAllocator &alloc, CutRegistry const *cuts)
    -> BitSliceList {
  BitSliceList result;

  if (!isBitwise(expr)) {
    // Fold constants first, as a parameter used as a mask is otherwise a
    // named value like any other.
    ConstantValue cv = expr.eval(evalCtx);
    if (cv && cv.isInteger() && cv.integer().getBitWidth() == exprWidth(expr)) {
      result.pushConstant(std::move(cv), expr);
      return result;
    }
    return joinRepeatedSlices(readSignExtension(
        BitSliceList::build(expr, evalCtx, alloc, /*enabled=*/true, cuts)));
  }

  if (expr.kind == ExpressionKind::UnaryOp) {
    auto operand = buildBitwise(expr.as<UnaryExpression>().operand(), evalCtx,
                                alloc, cuts);
    for (auto slice : operand) {
      if (auto bits = constantBits(slice, slice.concatLo, slice.concatHi)) {
        slice.sources[0] = BitSliceSource::makeConstant(~*bits, slice.concatLo,
                                                        slice.concatHi);
      }
      result.pushPaddingSlice(std::move(slice));
    }
  } else {
    auto const &binary = expr.as<BinaryExpression>();
    auto left = buildBitwise(binary.left(), evalCtx, alloc, cuts);
    auto right = buildBitwise(binary.right(), evalCtx, alloc, cuts);
    if (left.width() == right.width()) {
      result = combineBitwise(binary.op, left, right);
    }
  }

  if (result.size() > maxBitwiseSlices || result.width() != exprWidth(expr)) {
    BitSliceList opaque;
    opaque.pushOpaque(expr);
    return opaque;
  }
  return result;
}

void buildInto(BitSliceList &out, const Expression &expr, EvalContext &evalCtx,
               BumpAllocator &alloc, CutRegistry const *cuts,
               bool splitBitwise) {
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
      buildInto(out, **it, evalCtx, alloc, cuts, splitBitwise);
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
      buildInto(out, rep.concat(), evalCtx, alloc, cuts, splitBitwise);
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
    }
    if (outerWidth == innerWidth) {
      buildInto(out, inner, evalCtx, alloc, cuts, splitBitwise);
      break;
    }
    if (outerWidth > innerWidth) {
      // Emit operand's slices first (LSB), then padding (MSB).
      buildInto(out, inner, evalCtx, alloc, cuts, splitBitwise);
      uint64_t lo = out.width();
      uint64_t padWidth = outerWidth - innerWidth;
      BitSlice pad{lo, lo + padWidth, {}};
      // The operand's own type decides how it is extended, except that a
      // conversion propagated from the enclosing expression uses the
      // propagated type (LRM 11.8.2).
      bool isSignExt = conv.conversionKind == ConversionKind::Propagated
                           ? conv.type->isSigned()
                           : inner.type->isSigned();
      if (isSignExt) {
        pad.sources.emplace_back(BitSliceSource::makePadding(isSignExt, inner));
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
      buildInto(out, *known, evalCtx, alloc, cuts, splitBitwise);
      break;
    }
    BitSliceList l = readSignExtension(BitSliceList::build(
        left, evalCtx, alloc, /*enabled=*/true, cuts, splitBitwise));
    BitSliceList r = readSignExtension(BitSliceList::build(
        right, evalCtx, alloc, /*enabled=*/true, cuts, splitBitwise));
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
    if (splitBitwise && isBitwise(expr) && !hasWrite(expr)) {
      auto baseOffset = out.width();
      for (auto slice : buildBitwise(expr, evalCtx, alloc, cuts)) {
        slice.concatLo += baseOffset;
        slice.concatHi += baseOffset;
        for (auto &src : slice.sources) {
          src = translate(std::move(src), baseOffset);
        }
        out.pushPaddingSlice(std::move(slice));
      }
      break;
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
                         BumpAllocator &alloc, bool enabled,
                         CutRegistry const *cuts, bool splitBitwise)
    -> BitSliceList {
  BitSliceList result;
  if (!enabled) {
    result.pushOpaque(expr);
    return result;
  }
  buildInto(result, expr, evalCtx, alloc, cuts, splitBitwise);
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

} // namespace slang::netlist
