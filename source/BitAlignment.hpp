#pragma once

#include "BitSliceList.hpp"
#include "netlist/DriverBitRange.hpp"

#include "slang/numeric/ConstantValue.h"
#include "slang/util/Function.h"
#include "slang/util/SmallVector.h"

#include <cstdint>
#include <vector>

namespace slang {
class BumpAllocator;
} // namespace slang

namespace slang::ast {
class EvalContext;
class Expression;
class Type;
class ValueSymbol;
} // namespace slang::ast

namespace slang::netlist {

class CutRegistry;
class NetlistNode;

/// Why the two sides of an assignment or port connection cannot be resolved
/// bit by bit, so that the caller must use the whole-expression walk instead.
enum class AlignFallback {
  /// The two sides were aligned.
  None,
  /// Bit-aligned resolution is switched off.
  Disabled,
  /// One side does not have an integral type.
  NotIntegral,
  /// The two sides decompose to different widths.
  WidthMismatch,
  /// The target is written through a non-constant select.
  OpaqueWrite,
};

/// One read or write performed by an aligned segment.
struct SegmentAccess {
  enum class Kind {
    /// A bit range of a value symbol, reached through an LSP expression.
    Value,
    /// Every value an expression reads, each over its whole static prefix.
    Opaque,
    /// A literal driving the segment, sliced to the segment's bits.
    Constant,
    /// A port node on the formal side of a port connection.
    PortNode,
  };

  Kind kind = Kind::Opaque;

  /// Value: the root symbol.
  ast::ValueSymbol const *symbol = nullptr;

  /// Value: the LSP expression. Opaque: the expression read. Constant: the
  /// literal's expression, or null for a synthetic constant such as
  /// zero-extension padding.
  ast::Expression const *expr = nullptr;

  /// Value: the bits of the symbol accessed.
  DriverBitRange bounds;

  /// Constant: the segment's bits of the literal.
  ConstantValue value;

  /// PortNode: the port node.
  NetlistNode *portNode = nullptr;
};

/// One bit range `[concatLo, concatHi)` of an aligned assignment or port
/// connection, with the writes of its target and the reads of its source.
struct AlignedSegment {
  uint64_t concatLo = 0;
  uint64_t concatHi = 0;
  SmallVector<SegmentAccess, 2> writes;
  SmallVector<SegmentAccess, 2> reads;

  auto width() const -> uint64_t { return concatHi - concatLo; }
};

/// The result of aligning an assignment or port connection: either a reason
/// to fall back, or the segments in ascending bit order.
struct BitAlignment {
  AlignFallback fallback = AlignFallback::None;
  std::vector<AlignedSegment> segments;

  auto isFallback() const -> bool { return fallback != AlignFallback::None; }
};

/// Options controlling how the two sides are decomposed.
struct AlignOptions {
  /// When false, always fall back.
  bool enabled = true;
  /// Cut points at which to split the source's LSPs, and the target's when it
  /// is an expression, or null for none.
  CutRegistry const *cuts = nullptr;
  /// When false, bitwise operators in the source are kept opaque.
  bool splitBitwise = true;
};

/// Align the target @p lhs of an assignment with its source @p rhs, using
/// @p alloc for the decomposition's intermediate storage.
auto alignBits(ast::Expression const &lhs, ast::Expression const &rhs,
               ast::EvalContext &evalCtx, BumpAllocator &alloc,
               AlignOptions const &options) -> BitAlignment;

/// Align a target of type @p lhsType, decomposed by @p buildLhs, with the
/// source @p rhs. Used where the target is not an expression, such as the
/// formal side of a port connection. @p buildLhs is called only once the
/// types are known to be integral.
///
/// A target of zero width, such as an unused port, yields no segments rather
/// than a fallback.
auto alignBits(ast::Type const &lhsType, function_ref<BitSliceList()> buildLhs,
               ast::Expression const &rhs, ast::EvalContext &evalCtx,
               BumpAllocator &alloc, AlignOptions const &options)
    -> BitAlignment;

} // namespace slang::netlist
