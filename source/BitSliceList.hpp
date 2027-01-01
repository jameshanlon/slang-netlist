#pragma once

#include "BitSlice.hpp"

#include <cstdint>
#include <span>
#include <vector>

namespace slang {
class BumpAllocator;
} // namespace slang

namespace slang::ast {
class ConditionalExpression;
class EvalContext;
class Expression;
} // namespace slang::ast

namespace slang::netlist {

class CutRegistry;

/// A flat list of BitSlices covering a contiguous bit range
/// `[0, width())` of some decomposed expression.
class BitSliceList {
public:
  /// Decomposes @p expr into a list of bit slices covering its full width.
  ///
  /// Recognised structural kinds (Concatenation, Replication, Conversion,
  /// equal-width ConditionalOp, and the bitwise operators) are walked and
  /// their operands inlined.
  /// Everything else produces a single Opaque slice covering the
  /// expression's full `getSelectableWidth()`.
  ///
  /// The caller owns @p alloc; every `ValuePath` referenced by an LSP
  /// source in the returned list is allocated from it and remains valid
  /// for the allocator's lifetime.
  ///
  /// When @p cuts is non-null, `pushLsp` splits LSPs whose root symbol
  /// has registered cut hints (see CutRegistry).
  ///
  /// When @p splitBitwise is false, bitwise operators are kept opaque so that
  /// operator expansion sees them whole. They are also kept opaque when
  /// @p expr writes a variable, as each write must be visited once.
  static auto build(const ast::Expression &expr, ast::EvalContext &evalCtx,
                    BumpAllocator &alloc, CutRegistry const *cuts = nullptr,
                    bool splitBitwise = true) -> BitSliceList;

  auto size() const -> size_t { return slices.size(); }
  auto width() const -> uint64_t;

  auto operator[](size_t i) const -> const BitSlice & { return slices[i]; }
  auto begin() const { return slices.begin(); }
  auto end() const { return slices.end(); }

  // Helpers used by build() — see BitSliceList.cpp.
  void pushOpaque(const ast::Expression &expr);
  void pushLsp(const ast::Expression &expr, ast::EvalContext &evalCtx,
               BumpAllocator &alloc, CutRegistry const *cuts = nullptr);
  void pushPaddingSlice(BitSlice slice);
  /// Appends the slices of @p list above those already present.
  void append(BitSliceList list);
  void pushConstant(ConstantValue value, const ast::Expression &expr);
  /// Removes the constants that share a slice with other sources, such as a
  /// constant arm of `?:`. They add no dependency, and an operator applied to
  /// the slice would leave them with the wrong value.
  void dropPartialConstants();
  /// Inverts the slices that are constant. Other slices are unaffected.
  void complementConstants();

  // Public so callers outside `build()` (e.g. NetlistBuilder's formal-side
  // port slicelist construction) can build lists imperatively via the
  // push* helpers.
  BitSliceList() = default;

private:
  std::vector<BitSlice> slices;
};

/// Whether evaluating @p expr writes a variable. Each write must be visited
/// exactly once, so it cannot be split or masked away.
auto hasWrite(ast::Expression const &expr) -> bool;

/// Whether either arm of @p expr writes a variable, so that the write runs
/// only when its arm is selected.
auto armsWrite(ast::ConditionalExpression const &expr) -> bool;

/// A zipped segment covering `[concatLo, concatHi)` in a common bit
/// space. `lhsSources` / `rhsSources` refer to the sources of whichever
/// slice in each input list contained this segment's low bit, so the lists
/// must outlive the segment. LSP-typed sources retain their original
/// concat-space bounds, so that the bits a segment covers can be mapped back
/// onto the LSP.
struct Segment {
  uint64_t concatLo;
  uint64_t concatHi;
  std::span<const BitSliceSource> lhsSources;
  std::span<const BitSliceSource> rhsSources;

  auto width() const -> uint64_t { return concatHi - concatLo; }
};

/// Align two slicelists of equal total width onto a common cut-point
/// grid. Each resulting segment carries sources from whichever slice
/// in each side covers its low bit. The lists must have equal widths, which
/// the caller has to check, as they are walked together to the end.
auto alignSegments(const BitSliceList &lhs, const BitSliceList &rhs)
    -> std::vector<Segment>;

} // namespace slang::netlist
