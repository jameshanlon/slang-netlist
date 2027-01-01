#include "BitAlignment.hpp"

#include "slang/ast/EvalContext.h"
#include "slang/ast/Expression.h"
#include "slang/ast/ValuePath.h"
#include "slang/ast/types/Type.h"

#include <algorithm>
#include <optional>

namespace slang::netlist {

namespace {

/// Map the bits of segment @p seg that LSP source @p src covers back onto the
/// LSP's own bit range.
auto valueAccess(BitSliceSource const &src, Segment const &seg)
    -> std::optional<SegmentAccess> {
  auto const &path = *src.path;
  auto const *root = path.rootSymbol();
  if (root == nullptr) {
    return std::nullopt;
  }
  SLANG_ASSERT(seg.width() > 0 && seg.concatLo >= src.srcLo);
  SegmentAccess access;
  access.kind = SegmentAccess::Kind::Value;
  access.symbol = root;
  access.expr = path.lsp;
  if (src.kind == BitSliceSource::Kind::TopBit) {
    auto bit = static_cast<int32_t>(path.lspBounds.second);
    access.bounds = {bit, bit};
  } else {
    auto lo = path.lspBounds.first + (seg.concatLo - src.srcLo);
    access.bounds = {static_cast<int32_t>(lo),
                     static_cast<int32_t>(lo + seg.width() - 1)};
  }
  return access;
}

/// Slice constant source @p src down to the bits of segment @p seg.
auto constantAccess(BitSliceSource const &src, Segment const &seg)
    -> SegmentAccess {
  SegmentAccess access;
  access.kind = SegmentAccess::Kind::Constant;
  access.expr = src.constantExpr;
  auto const &value = *src.constantValue;
  if (value.isInteger() && value.integer().getBitWidth() != seg.width()) {
    auto offset = seg.concatLo - src.srcLo;
    access.value = ConstantValue(
        value.integer().slice(static_cast<int32_t>(offset + seg.width() - 1),
                              static_cast<int32_t>(offset)));
  } else {
    access.value = value;
  }
  return access;
}

void addWrites(BitSliceSource const &src, Segment const &seg,
               AlignedSegment &out) {
  switch (src.kind) {
  case BitSliceSource::Kind::Lsp:
    if (auto access = valueAccess(src, seg)) {
      out.writes.push_back(std::move(*access));
    }
    break;
  case BitSliceSource::Kind::PortNode: {
    SegmentAccess access;
    access.kind = SegmentAccess::Kind::PortNode;
    access.portNode = src.portNode;
    out.writes.push_back(std::move(access));
    break;
  }
  default:
    // Nothing else can be written.
    break;
  }
}

void addReads(BitSliceSource const &src, Segment const &seg,
              AlignedSegment &out) {
  switch (src.kind) {
  case BitSliceSource::Kind::Lsp:
  case BitSliceSource::Kind::TopBit:
    if (auto access = valueAccess(src, seg)) {
      out.reads.push_back(std::move(*access));
    }
    break;
  case BitSliceSource::Kind::Opaque: {
    SegmentAccess access;
    access.kind = SegmentAccess::Kind::Opaque;
    access.expr = src.opaqueExpr;
    out.reads.push_back(std::move(access));
    break;
  }
  case BitSliceSource::Kind::Constant:
    out.reads.push_back(constantAccess(src, seg));
    break;
  case BitSliceSource::Kind::Padding:
    // Sign-extension bits add no read of their own.
    break;
  case BitSliceSource::Kind::PortNode:
    // Only a target is a port.
    SLANG_UNREACHABLE;
  }
}

auto hasOpaqueSlice(BitSliceList const &list) -> bool {
  return std::any_of(list.begin(), list.end(), [](BitSlice const &slice) {
    return std::any_of(slice.sources.begin(), slice.sources.end(),
                       [](BitSliceSource const &src) {
                         return src.kind == BitSliceSource::Kind::Opaque;
                       });
  });
}

/// Align the two sides. A target of zero width yields no segments when
/// @p skipEmptyTarget is set, and is otherwise a width mismatch.
auto align(ast::Type const &lhsType, function_ref<BitSliceList()> buildLhs,
           ast::Expression const &rhs, ast::EvalContext &evalCtx,
           BumpAllocator &alloc, AlignOptions const &options,
           bool skipEmptyTarget) -> BitAlignment {
  if (!options.enabled) {
    return {.fallback = AlignFallback::Disabled};
  }

  // Only integral types have a well-defined selectable width. Strings,
  // unpacked aggregates and the like fall back before building anything.
  if (!lhsType.isIntegral() || !rhs.type->isIntegral()) {
    return {.fallback = AlignFallback::NotIntegral};
  }

  auto lhsList = buildLhs();
  if (skipEmptyTarget && lhsList.width() == 0) {
    return {};
  }

  // A write through a non-constant select has no static bit range to drive.
  if (hasOpaqueSlice(lhsList)) {
    return {.fallback = AlignFallback::OpaqueWrite};
  }

  auto rhsList = BitSliceList::build(rhs, evalCtx, alloc, options.cuts,
                                     options.splitBitwise);

  // Integral sides can still disagree on width, for example an
  // instance-array port sliced per instance, or an enum coerced to a
  // narrower type.
  if (lhsList.width() != rhsList.width()) {
    return {.fallback = AlignFallback::WidthMismatch};
  }

  BitAlignment result;
  auto segments = alignSegments(lhsList, rhsList);
  result.segments.reserve(segments.size());
  for (auto const &seg : segments) {
    AlignedSegment out;
    out.concatLo = seg.concatLo;
    out.concatHi = seg.concatHi;
    for (auto const &src : seg.lhsSources) {
      addWrites(src, seg, out);
    }
    for (auto const &src : seg.rhsSources) {
      addReads(src, seg, out);
    }
    result.segments.push_back(std::move(out));
  }
  return result;
}

} // namespace

auto alignBits(ast::Expression const &lhs, ast::Expression const &rhs,
               ast::EvalContext &evalCtx, BumpAllocator &alloc,
               AlignOptions const &options) -> BitAlignment {
  return align(
      *lhs.type,
      [&] { return BitSliceList::build(lhs, evalCtx, alloc, options.cuts); },
      rhs, evalCtx, alloc, options, /*skipEmptyTarget=*/false);
}

auto alignBits(ast::Type const &lhsType, function_ref<BitSliceList()> buildLhs,
               ast::Expression const &rhs, ast::EvalContext &evalCtx,
               BumpAllocator &alloc, AlignOptions const &options)
    -> BitAlignment {
  return align(lhsType, buildLhs, rhs, evalCtx, alloc, options,
               /*skipEmptyTarget=*/true);
}

} // namespace slang::netlist
