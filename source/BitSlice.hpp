#pragma once

#include "slang/numeric/ConstantValue.h"
#include "slang/util/SmallVector.h"

#include <cstdint>
#include <memory>

namespace slang::ast {
class Expression;
class ValuePath;
} // namespace slang::ast

namespace slang::netlist {

class NetlistNode;

/// One contributing source for a bit slice.
///
/// A slice from a concatenation or replication of static values has exactly
/// one source; a slice coming from a conditional-operator whose arms have
/// been re-segmented onto a common cut-point grid has multiple sources
/// (one per arm, plus an opaque source carrying the condition expression).
struct BitSliceSource {
  enum class Kind {
    /// The source is an LSP expression (a NamedValue / HierarchicalValue /
    /// select / member-access path that resolves to a ValueSymbol root).
    Lsp,
    /// The source is the sign bit (sign-extension) of a widening
    /// conversion. Produces no dependency edges. Zero-extension is
    /// represented as `Constant` instead.
    Padding,
    /// The source is the top bit of an LSP expression, read by every bit of
    /// the owning slice, as in a replicated bit. Used in place of `Padding`
    /// where sign-extension bits are combined with other bits.
    TopBit,
    /// The source is an arbitrary expression (arithmetic, call, streaming
    /// concat, non-constant select, or a conditional operator's condition).
    /// Any LSPs inside fan into the full bit range of the slice owning
    /// this source.
    Opaque,
    /// The source is a pre-existing netlist Port node. Used on the formal
    /// side of port connections so that port bit layout aligns with the
    /// actual expression's slicelist.
    PortNode,
    /// The source is a literal or constant-foldable expression. Drives the
    /// owning slice with a known value; consumers materialize a Constant
    /// netlist node and an edge into the consuming sink.
    Constant,
  };

  Kind kind = Kind::Opaque;
  const ast::ValuePath *path = nullptr;        // Lsp, TopBit
  const ast::Expression *opaqueExpr = nullptr; // Opaque
  NetlistNode *portNode = nullptr;             // PortNode
  bool padIsSignExtension = false;             // Padding
  // Constant: shared between copies, and held by pointer so that sources of
  // other kinds stay cheap to move.
  std::shared_ptr<const ConstantValue> constantValue;
  // Constant: optional source expression for diagnostics/location. Null
  // for synthetic constants (e.g. zero-extension padding).
  const ast::Expression *constantExpr = nullptr;

  /// For Lsp and PortNode sources, the source's original bit range in
  /// concat space. Preserved when a source is copied into a re-segmented
  /// unified slice or referred to by an `alignSegments` Segment; the owning
  /// slice or segment range narrows independently, and
  /// `seg.concatLo - src.srcLo` recovers the segment's offset into the root
  /// symbol's bit range.
  uint64_t srcLo = 0;
  uint64_t srcHi = 0;

  static auto makeLsp(const ast::ValuePath &path, uint64_t srcLo,
                      uint64_t srcHi) -> BitSliceSource {
    BitSliceSource s;
    s.kind = Kind::Lsp;
    s.path = &path;
    s.srcLo = srcLo;
    s.srcHi = srcHi;
    return s;
  }

  static auto makeOpaque(const ast::Expression &expr) -> BitSliceSource {
    BitSliceSource s;
    s.kind = Kind::Opaque;
    s.opaqueExpr = &expr;
    return s;
  }

  static auto makePadding(bool isSignExtension) -> BitSliceSource {
    BitSliceSource s;
    s.kind = Kind::Padding;
    s.padIsSignExtension = isSignExtension;
    return s;
  }

  static auto makePortNode(NetlistNode &node, uint64_t srcLo, uint64_t srcHi)
      -> BitSliceSource {
    BitSliceSource s;
    s.kind = Kind::PortNode;
    s.portNode = &node;
    s.srcLo = srcLo;
    s.srcHi = srcHi;
    return s;
  }

  static auto makeConstant(ConstantValue value, uint64_t srcLo, uint64_t srcHi,
                           const ast::Expression *expr = nullptr)
      -> BitSliceSource {
    BitSliceSource s;
    s.kind = Kind::Constant;
    s.constantValue = std::make_shared<const ConstantValue>(std::move(value));
    s.srcLo = srcLo;
    s.srcHi = srcHi;
    s.constantExpr = expr;
    return s;
  }
};

/// A half-open bit range `[concatLo, concatHi)` within a concatenated value,
/// carrying one or more contributing sources.
struct BitSlice {
  uint64_t concatLo;
  uint64_t concatHi;
  SmallVector<BitSliceSource, 2> sources;
};

} // namespace slang::netlist
