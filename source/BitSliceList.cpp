#include "BitSliceList.hpp"

#include "CutRegistry.hpp"

#include "slang/ast/ASTVisitor.h"
#include "slang/ast/EvalContext.h"
#include "slang/ast/Expression.h"
#include "slang/ast/ValuePath.h"
#include "slang/ast/expressions/CallExpression.h"
#include "slang/ast/expressions/ConversionExpression.h"
#include "slang/ast/expressions/OperatorExpressions.h"
#include "slang/ast/symbols/ValueSymbol.h"
#include "slang/ast/types/Type.h"
#include "slang/numeric/ConstantValue.h"
#include "slang/numeric/SVInt.h"
#include "slang/parsing/KnownSystemName.h"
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

/// Finds the operators in an expression that decide how it is decomposed.
struct OperatorVisitor
    : public ASTVisitor<OperatorVisitor, VisitFlags::Expressions> {
  /// A bitwise operator that can be resolved bit by bit.
  bool hasBitwise = false;
  /// An operator that writes a variable. Each write must be visited exactly
  /// once, so it cannot be split or masked away.
  bool hasWrite = false;

  void handle(const AssignmentExpression &expr) {
    hasWrite = true;
    visitDefault(expr);
  }

  void handle(const UnaryExpression &expr) {
    hasWrite = hasWrite || OpInfo::isLValue(expr.op);
    hasBitwise = hasBitwise || isBitwise(expr);
    visitDefault(expr);
  }

  void handle(const BinaryExpression &expr) {
    hasBitwise = hasBitwise || isBitwise(expr);
    visitDefault(expr);
  }
};

auto findOperators(const Expression &expr) -> OperatorVisitor {
  OperatorVisitor visitor;
  expr.visit(visitor);
  return visitor;
}

/// Whether @p expr could fold to a constant. Evaluating one that reads a
/// variable of unknown value fails, but only after building a diagnostic, so
/// rule those out first. Answering true when unsure only costs time, whereas a
/// wrong false loses a mask.
auto mayBeConstant(const Expression &expr, EvalContext &evalCtx) -> bool {
  switch (expr.kind) {
  case ExpressionKind::NamedValue:
  case ExpressionKind::HierarchicalValue: {
    auto const &symbol = expr.as<ValueExpressionBase>().symbol;
    return symbol.kind == SymbolKind::Parameter ||
           symbol.kind == SymbolKind::EnumValue ||
           evalCtx.findLocal(&symbol) != nullptr;
  }
  case ExpressionKind::ElementSelect:
    return mayBeConstant(expr.as<ElementSelectExpression>().value(), evalCtx);
  case ExpressionKind::RangeSelect:
    return mayBeConstant(expr.as<RangeSelectExpression>().value(), evalCtx);
  case ExpressionKind::MemberAccess:
    return mayBeConstant(expr.as<MemberAccessExpression>().value(), evalCtx);
  case ExpressionKind::Conversion:
    return mayBeConstant(expr.as<ConversionExpression>().operand(), evalCtx);
  case ExpressionKind::UnaryOp:
    return mayBeConstant(expr.as<UnaryExpression>().operand(), evalCtx);
  case ExpressionKind::BinaryOp: {
    auto const &binary = expr.as<BinaryExpression>();
    return mayBeConstant(binary.left(), evalCtx) &&
           (OpInfo::isShortCircuit(binary.op) ||
            mayBeConstant(binary.right(), evalCtx));
  }
  case ExpressionKind::Concatenation:
    return std::ranges::all_of(
        expr.as<ConcatenationExpression>().operands(),
        [&](auto const *operand) { return mayBeConstant(*operand, evalCtx); });
  case ExpressionKind::Replication:
    return mayBeConstant(expr.as<ReplicationExpression>().concat(), evalCtx);
  case ExpressionKind::ConditionalOp:
    return mayBeConstant(*expr.as<ConditionalExpression>().conditions[0].expr,
                         evalCtx);
  case ExpressionKind::Call: {
    // Other calls may be constant even when an argument is not, as in $bits.
    auto const &call = expr.as<CallExpression>();
    auto name = call.getKnownSystemName();
    return (name != parsing::KnownSystemName::Signed &&
            name != parsing::KnownSystemName::Unsigned) ||
           mayBeConstant(*call.arguments()[0], evalCtx);
  }
  default:
    return true;
  }
}

/// The value of @p expr if it is an integral constant.
auto foldConstant(const Expression &expr, EvalContext &evalCtx)
    -> ConstantValue {
  if (!expr.type->isIntegral() || !mayBeConstant(expr, evalCtx)) {
    return nullptr;
  }
  ConstantValue cv = expr.eval(evalCtx);
  if (!cv.isInteger() || cv.integer().getBitWidth() != exprWidth(expr)) {
    return nullptr;
  }
  return cv;
}

/// Whether an expression of this kind keeps its own slices when it is constant,
/// unless it may be a mask.
auto foldsOnlyAsMask(ExpressionKind kind) -> bool {
  switch (kind) {
  case ExpressionKind::NamedValue:
  case ExpressionKind::HierarchicalValue:
  case ExpressionKind::ElementSelect:
  case ExpressionKind::RangeSelect:
  case ExpressionKind::MemberAccess:
  case ExpressionKind::Concatenation:
  case ExpressionKind::Replication:
  case ExpressionKind::ConditionalOp:
    return true;
  default:
    return false;
  }
}

/// The value of bits [lo, hi) of @p slice if they are known.
auto constantBits(const BitSlice &slice, uint64_t lo, uint64_t hi)
    -> std::optional<SVInt> {
  if (slice.sources.size() != 1 ||
      slice.sources[0].kind != BitSliceSource::Kind::Constant) {
    return std::nullopt;
  }
  auto const &src = slice.sources[0];
  return src.constantValue->integer().slice(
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
auto joinRepeatedSlices(BitSliceList list) -> BitSliceList {
  auto repeats = [](const BitSlice &a, const BitSlice &b) {
    return !a.sources.empty() &&
           std::equal(a.sources.begin(), a.sources.end(), b.sources.begin(),
                      b.sources.end(), [](auto const &x, auto const &y) {
                        auto const *expr = wholeExpr(x);
                        return expr != nullptr && expr == wholeExpr(y);
                      });
  };

  if (std::ranges::adjacent_find(list, repeats) == list.end()) {
    return list;
  }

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

  // The next slice of each operand.
  std::vector<const BitSlice *> next;
  next.reserve(operands.size());
  for (auto const &operand : operands) {
    next.push_back(&operand[0]);
  }

  auto width = operands[0].width();
  for (uint64_t lo = 0, hi = 0; lo < width && result.size() <= maxBitwiseSlices;
       lo = hi) {
    hi = width;
    for (auto const *part : next) {
      hi = std::min(hi, part->concatHi);
    }
    std::vector<std::pair<SVInt, const Expression *>> constants;
    BitSlice slice{lo, hi, {}};
    for (auto const *&part : next) {
      if (auto bits = constantBits(*part, lo, hi)) {
        constants.emplace_back(std::move(*bits), part->sources[0].constantExpr);
      } else {
        slice.sources.append(part->sources.begin(), part->sources.end());
      }
      if (part->concatHi == hi) {
        ++part;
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

void buildInto(BitSliceList &out, const Expression &expr, EvalContext &evalCtx,
               BumpAllocator &alloc, CutRegistry const *cuts, BitwiseMode mode);

/// Decompose an operand of a bitwise operator into a list starting at bit 0.
auto buildBitwiseOperand(const Expression &expr, EvalContext &evalCtx,
                         BumpAllocator &alloc, CutRegistry const *cuts)
    -> BitSliceList {
  BitSliceList result;
  buildInto(result, expr, evalCtx, alloc, cuts, BitwiseMode::Combine);
  result.dropPartialConstants();
  return joinRepeatedSlices(std::move(result));
}

/// Decompose a bitwise expression into a list starting at bit 0, or return
/// nullopt if it is to be kept opaque.
auto buildBitwise(const Expression &expr, EvalContext &evalCtx,
                  BumpAllocator &alloc, CutRegistry const *cuts)
    -> std::optional<BitSliceList> {
  BitSliceList result;
  if (expr.kind == ExpressionKind::UnaryOp) {
    result = buildBitwiseOperand(expr.as<UnaryExpression>().operand(), evalCtx,
                                 alloc, cuts);
    result.complementConstants();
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
  // Fold a constant to a Constant slice; the consumer materializes a Constant
  // netlist node and an edge into the consuming sink.
  if (mode == BitwiseMode::Combine || !foldsOnlyAsMask(expr.kind)) {
    if (auto cv = foldConstant(expr, evalCtx)) {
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
    BitSliceList copy;
    buildInto(copy, rep.concat(), evalCtx, alloc, cuts, mode);
    for (int64_t i = 0; i < count; ++i) {
      out.append(copy);
    }
    break;
  }
  case ExpressionKind::Conversion: {
    auto const &conv = expr.as<ConversionExpression>();
    auto const &inner = conv.operand();
    auto outerWidth = exprWidth(expr);
    auto innerWidth = exprWidth(inner);
    // The bits of a streaming concat, string or unpacked operand do not map
    // one to one onto the result.
    if (expr.type->isIntegral() && !inner.type->isIntegral()) {
      out.pushOpaque(expr);
      break;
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
    // An arm without a bitwise operator needs no further search for one.
    if (mode == BitwiseMode::Split) {
      mode = findOperators(left).hasBitwise || findOperators(right).hasBitwise
                 ? BitwiseMode::Combine
                 : BitwiseMode::Keep;
    }
    BitSliceList l;
    BitSliceList r;
    buildInto(l, left, evalCtx, alloc, cuts, mode);
    buildInto(r, right, evalCtx, alloc, cuts, mode);
    if (l.width() != r.width()) {
      out.pushOpaque(expr);
      break;
    }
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
    for (auto const &seg : alignSegments(l, r)) {
      BitSlice unified{
          baseOffset + seg.concatLo, baseOffset + seg.concatHi, {}};
      for (auto const &src : seg.lhsSources) {
        unified.sources.emplace_back(translate(src, baseOffset));
      }
      for (auto const &src : seg.rhsSources) {
        unified.sources.emplace_back(translate(src, baseOffset));
      }
      unified.sources.emplace_back(condSource);
      out.pushPaddingSlice(std::move(unified));
    }
    break;
  }
  default:
    if (mode != BitwiseMode::Keep && isBitwise(expr)) {
      if (auto list = buildBitwise(expr, evalCtx, alloc, cuts)) {
        out.append(std::move(*list));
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

void BitSliceList::append(BitSliceList list) {
  auto offset = width();
  for (auto &slice : list.slices) {
    slice.concatLo += offset;
    slice.concatHi += offset;
    for (auto &src : slice.sources) {
      src = translate(std::move(src), offset);
    }
    pushPaddingSlice(std::move(slice));
  }
}

void BitSliceList::pushPaddingSlice(BitSlice slice) {
  assert(slice.concatLo == width() && slice.concatHi > slice.concatLo);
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

void BitSliceList::dropPartialConstants() {
  for (auto &slice : slices) {
    if (slice.sources.size() > 1) {
      auto constants = std::ranges::remove(
          slice.sources, BitSliceSource::Kind::Constant, &BitSliceSource::kind);
      slice.sources.erase(constants.begin(), constants.end());
    }
  }
}

void BitSliceList::complementConstants() {
  for (auto &slice : slices) {
    if (auto bits = constantBits(slice, slice.concatLo, slice.concatHi)) {
      slice.sources[0] =
          BitSliceSource::makeConstant(~*bits, slice.concatLo, slice.concatHi,
                                       slice.sources[0].constantExpr);
    }
  }
}

auto BitSliceList::build(const Expression &expr, EvalContext &evalCtx,
                         BumpAllocator &alloc, CutRegistry const *cuts,
                         bool splitBitwise) -> BitSliceList {
  BitSliceList result;
  auto mode = BitwiseMode::Keep;
  if (splitBitwise) {
    auto operators = findOperators(expr);
    if (operators.hasBitwise && !operators.hasWrite) {
      mode = BitwiseMode::Split;
    }
  }
  buildInto(result, expr, evalCtx, alloc, cuts, mode);
  return result;
}

auto alignSegments(const BitSliceList &lhs, const BitSliceList &rhs)
    -> std::vector<Segment> {
  assert(lhs.width() == rhs.width());
  std::vector<Segment> result;
  result.reserve(std::max(lhs.size(), rhs.size()));
  auto left = lhs.begin();
  auto right = rhs.begin();
  for (uint64_t lo = 0; lo < lhs.width();) {
    auto hi = std::min(left->concatHi, right->concatHi);
    result.push_back({lo, hi, left->sources, right->sources});
    if (left->concatHi == hi) {
      ++left;
    }
    if (right->concatHi == hi) {
      ++right;
    }
    lo = hi;
  }
  return result;
}

auto hasWrite(const Expression &expr) -> bool {
  return findOperators(expr).hasWrite;
}

auto armsWrite(const ConditionalExpression &expr) -> bool {
  return hasWrite(expr.left()) || hasWrite(expr.right());
}

} // namespace slang::netlist
