#include "PortConnectionHandler.hpp"

#include "BitSliceList.hpp"
#include "NetlistBuilder.hpp"

#include "common/Utilities.hpp"
#include "netlist/Debug.hpp"

#include "slang/analysis/DataFlowAnalysis.h"
#include "slang/analysis/ValueDriver.h"
#include "slang/ast/ASTVisitor.h"
#include "slang/ast/ValuePath.h"
#include "slang/ast/expressions/MiscExpressions.h"
#include "slang/ast/expressions/OperatorExpressions.h"
#include "slang/ast/expressions/SelectExpressions.h"
#include "slang/ast/symbols/ClassSymbols.h"
#include "slang/util/SmallVector.h"

namespace slang::netlist {

namespace {

/// Visits the value paths an expression reads, mirroring slang's
/// `ValuePath::visitPaths`, but skips operands that are never evaluated: the
/// dead arm of a conditional with a constant condition, and the right operand
/// of a logical operator whose constant left operand decides the result.
struct LivePathVisitor {
  ast::EvalContext &evalCtx;
  function_ref<void(ast::ValuePath const &)> callback;

  template <typename T>
    requires(std::is_base_of_v<ast::Expression, T> &&
             !analysis::detail::IsSelectExpr<T>)
  void visit(T const &expr) {
    if constexpr (std::is_same_v<T, ast::Expression>) {
      expr.visit(*this);
    } else if constexpr (requires { expr.visitExprs(*this); }) {
      expr.visitExprs(*this);
    }
  }

  template <typename T>
    requires(analysis::detail::IsSelectExpr<T>)
  void visit(T const &expr) {
    ast::ValuePath path(expr, evalCtx);
    callback(path);
    for (auto const &elem : path) {
      switch (elem.kind) {
      case ast::ExpressionKind::NamedValue:
      case ast::ExpressionKind::HierarchicalValue:
        break;
      case ast::ExpressionKind::ElementSelect:
        visit(elem.as<ast::ElementSelectExpression>().selector());
        break;
      case ast::ExpressionKind::RangeSelect: {
        auto const &rs = elem.as<ast::RangeSelectExpression>();
        visit(rs.left());
        visit(rs.right());
        break;
      }
      case ast::ExpressionKind::MemberAccess: {
        // A static class property ends the path, but its value may still
        // contain selectors.
        auto const &mae = elem.as<ast::MemberAccessExpression>();
        if (mae.member.kind == ast::SymbolKind::ClassProperty &&
            mae.member.as<ast::ClassPropertySymbol>().lifetime ==
                ast::VariableLifetime::Static) {
          visit(mae.value());
        }
        break;
      }
      default:
        visit(elem);
        break;
      }
    }
  }

  void visit(ast::ConditionalExpression const &expr) {
    for (auto const &cond : expr.conditions) {
      visit(*cond.expr);
    }
    if (auto const *known = expr.knownSide()) {
      visit(*known);
    } else {
      visit(expr.left());
      visit(expr.right());
    }
  }

  void visit(ast::BinaryExpression const &expr) {
    visit(expr.left());
    if (!shortCircuits(expr)) {
      visit(expr.right());
    }
  }

  void visit(ast::Pattern const &) {}
  void visit(ast::TimingControl const &) {}
  void visit(ast::Constraint const &) {}
  void visit(ast::AssertionExpr const &) {}

private:
  /// Whether the left operand of @p expr is constant and alone decides the
  /// result, so the right operand is never evaluated.
  auto shortCircuits(ast::BinaryExpression const &expr) -> bool {
    if (!ast::OpInfo::isShortCircuit(expr.op)) {
      return false;
    }
    // A throwaway context keeps the failures of non-constant operands out of
    // the caller's diagnostics.
    ast::EvalContext probe(evalCtx.astCtx);
    auto value = expr.left().eval(probe);
    if (!value) {
      return false;
    }
    return expr.op == ast::BinaryOperator::LogicalOr ? value.isTrue()
                                                     : value.isFalse();
  }
};

/// Invokes @p callback for each value path that @p expr reads when it is
/// evaluated.
void visitLivePaths(ast::Expression const &expr, ast::EvalContext &evalCtx,
                    function_ref<void(ast::ValuePath const &)> callback) {
  LivePathVisitor visitor{evalCtx, callback};
  expr.visit(visitor);
}

/// Append the bit-offset cuts implied by @p expr's structure to
/// @p cuts. LSP-shaped operands also contribute any cuts already
/// registered against their root symbol, propagating cuts down the
/// hierarchy. Endpoints (0, width) are excluded.
void collectActualCuts(ast::Expression const &expr, ast::EvalContext &evalCtx,
                       CutRegistry const &registry, uint64_t baseOffset,
                       std::vector<uint64_t> &cuts) {
  using namespace ast;
  switch (expr.kind) {
  case ExpressionKind::Concatenation: {
    auto const &concat = expr.as<ConcatenationExpression>();
    auto const &operands = concat.operands();
    uint64_t offset = baseOffset;
    // LSB first; LRM lists concat operands MSB-first.
    for (auto it = operands.rbegin(); it != operands.rend(); ++it) {
      auto w = (*it)->type->getSelectableWidth();
      collectActualCuts(**it, evalCtx, registry, offset, cuts);
      offset += w;
      if (offset != baseOffset + expr.type->getSelectableWidth()) {
        cuts.push_back(offset);
      }
    }
    break;
  }
  case ExpressionKind::Replication: {
    auto const &rep = expr.as<ReplicationExpression>();
    auto countConst = rep.count().eval(evalCtx);
    if (!countConst.isInteger()) {
      break;
    }
    auto maybeCount = countConst.integer().as<int64_t>();
    if (!maybeCount || *maybeCount <= 0) {
      break;
    }
    auto unitWidth = rep.concat().type->getSelectableWidth();
    for (int64_t i = 0; i < *maybeCount; ++i) {
      collectActualCuts(rep.concat(), evalCtx, registry,
                        baseOffset + i * unitWidth, cuts);
      uint64_t boundary = baseOffset + (i + 1) * unitWidth;
      if (boundary != baseOffset + expr.type->getSelectableWidth()) {
        cuts.push_back(boundary);
      }
    }
    break;
  }
  case ExpressionKind::Conversion: {
    auto const &conv = expr.as<ConversionExpression>();
    auto const &inner = conv.operand();
    auto outerWidth = expr.type->getSelectableWidth();
    auto innerWidth = inner.type->getSelectableWidth();
    if (outerWidth == innerWidth) {
      collectActualCuts(inner, evalCtx, registry, baseOffset, cuts);
    } else if (outerWidth > innerWidth) {
      collectActualCuts(inner, evalCtx, registry, baseOffset, cuts);
      // Boundary between operand bits and zero/sign-ext padding.
      cuts.push_back(baseOffset + innerWidth);
    }
    break;
  }
  case ExpressionKind::NamedValue:
  case ExpressionKind::HierarchicalValue:
  case ExpressionKind::ElementSelect:
  case ExpressionKind::RangeSelect:
  case ExpressionKind::MemberAccess: {
    // Pull in any cuts already registered against the LSP's root, so
    // they propagate down to the next port boundary.
    ast::ValuePath path(expr, evalCtx);
    auto const *root = path.rootSymbol();
    if (root == nullptr) {
      break;
    }
    auto const *hints = registry.cutsFor(*root);
    if (hints == nullptr) {
      break;
    }
    uint64_t lspLo = static_cast<uint64_t>(path.lspBounds.first);
    uint64_t lspHi = static_cast<uint64_t>(path.lspBounds.second) + 1;
    auto first = std::upper_bound(hints->begin(), hints->end(), lspLo);
    auto last = std::lower_bound(hints->begin(), hints->end(), lspHi);
    for (auto it = first; it != last; ++it) {
      cuts.push_back(baseOffset + (*it - lspLo));
    }
    break;
  }
  default:
    break;
  }
}

} // namespace

void PortConnectionHandler::materializePortNodes(
    ast::PortSymbol const &symbol) {
  if (symbol.internalSymbol == nullptr || !symbol.internalSymbol->isValue()) {
    return;
  }
  auto const &valueSymbol = symbol.internalSymbol->as<ast::ValueSymbol>();
  // AnalysisManager stores drivers against canonical bodies only;
  // redirect lookups for non-canonical bodies to their canonical
  // counterpart so getDrivers returns the right set.
  auto const &driverQuerySymbol =
      builder.canonicalResolver.getCanonicalValueSymbol(valueSymbol);
  auto drivers = builder.analysisManager.getDrivers(driverQuerySymbol);

  // No hints (or feature off) ⇒ one node per driver.
  std::vector<uint64_t> const *hints = nullptr;
  if (builder.options.propCutsAcrossPorts) {
    hints = cutRegistry.cutsFor(valueSymbol);
  }

  for (auto const *driver : drivers) {
    auto bounds = driver->getBounds();
    DEBUG_PRINT("{} driven by prefix={}\n", toString(bounds),
                NetlistBuilder::getDriverPathName(valueSymbol, *driver));

    // Split the driver's range at every cut strictly inside it.
    SmallVector<DriverBitRange, 2> segments;
    if (hints == nullptr) {
      segments.push_back(DriverBitRange(bounds));
    } else {
      uint64_t lo = static_cast<uint64_t>(bounds.first);
      uint64_t hi = static_cast<uint64_t>(bounds.second) + 1;
      auto first = std::upper_bound(hints->begin(), hints->end(), lo);
      auto last = std::lower_bound(hints->begin(), hints->end(), hi);
      uint64_t prev = lo;
      for (auto it = first; it != last; ++it) {
        segments.push_back(DriverBitRange{static_cast<int32_t>(prev),
                                          static_cast<int32_t>(*it - 1)});
        prev = *it;
      }
      segments.push_back(DriverBitRange{static_cast<int32_t>(prev),
                                        static_cast<int32_t>(hi - 1)});
    }
    for (auto seg : segments) {
      auto &node = builder.nodeFactory.createPort(symbol, seg);
      if (driver->isInputPort()) {
        builder.addPlaceholderDriver(valueSymbol, seg, &node);
      }
    }
  }
}

void PortConnectionHandler::recordCutsFromPortConnections(
    ast::InstanceSymbol const &instance) {
  for (auto const *portConnection : instance.getPortConnections()) {
    if (portConnection->port.kind != ast::SymbolKind::Port) {
      continue;
    }
    auto const &port = portConnection->port.as<ast::PortSymbol>();
    auto const *expr = portConnection->getExpression();
    if (expr == nullptr || expr->bad()) {
      continue;
    }
    if (port.internalSymbol == nullptr || !port.internalSymbol->isValue()) {
      continue;
    }
    if (expr->kind == ast::ExpressionKind::Assignment) {
      expr = &expr->as<ast::AssignmentExpression>().left();
    }
    if (!port.getType().isIntegral() || !expr->type->isIntegral() ||
        port.getType().getSelectableWidth() !=
            expr->type->getSelectableWidth()) {
      continue;
    }

    ast::EvalContext evalCtx(instance);
    std::vector<uint64_t> cuts;
    collectActualCuts(*expr, evalCtx, cutRegistry, /*baseOffset=*/0, cuts);
    if (cuts.empty()) {
      continue;
    }
    cutRegistry.addCuts(port.internalSymbol->as<ast::ValueSymbol>(),
                        std::move(cuts));
  }
}

void PortConnectionHandler::handlePortConnection(
    ast::Symbol const &containingSymbol,
    ast::PortConnection const &portConnection) {

  auto const &port = portConnection.port.as<ast::PortSymbol>();
  auto const *expr = portConnection.getExpression();

  if (expr == nullptr || expr->bad()) {
    // Empty port hookup so skip.
    return;
  }

  ast::EvalContext evalCtx(containingSymbol);

  // Remove the assignment from output port connection expressions.
  bool isOutput{false};
  if (expr->kind == ast::ExpressionKind::Assignment) {
    expr = &expr->as<ast::AssignmentExpression>().left();
    isOutput = true;
  }

  // A zero-width port yields no segments, so it records nothing.
  auto alignment = alignBits(
      port.getType(), [&] { return buildPortSliceList(port); }, *expr, evalCtx,
      sliceAllocator, {.enabled = builder.options.resolveAssignBits});
  if (alignment.isFallback()) {
    handlePortConnectionLegacy(port, *expr, isOutput, evalCtx);
    return;
  }

  for (auto const &seg : alignment.segments) {
    drivePortSegment(seg, isOutput, evalCtx);
  }
}

void PortConnectionHandler::handlePortConnectionLegacy(
    ast::PortSymbol const &port, ast::Expression const &expr, bool isOutput,
    ast::EvalContext &evalCtx) {
  auto portNodes = builder.getVariable(port);
  DEBUG_PRINT("Port {} has {} nodes\n", port.name, portNodes.size());

  // Visit all LSPs in the connection expression.
  visitLivePaths(expr, evalCtx, [&](const ast::ValuePath &path) -> void {
    if (path.empty() || !path.lsp) {
      return;
    }
    auto const *rootSymbol = path.rootSymbol();
    if (rootSymbol == nullptr) {
      return;
    }
    auto const &symbol = *rootSymbol;
    auto const &lsp = *path.lsp;

    DEBUG_PRINT("Resolved LSP in port connection expression: {} {} "
                "bounds={}, loc={}\n",
                toString(symbol.kind), symbol.name, toString(path.lspBounds),
                Utilities::locationStr(builder.compilation, symbol.location));

    for (auto *node : portNodes) {
      auto driverBounds = DriverBitRange(path.lspBounds);
      if (isOutput) {
        // If lvalue, then the port defines symbol with bounds.
        // FIXME: *Merge* the driver — there is currently no way to
        // tell what bounds the LSP occupies within the port type and
        // to drive appropriately.
        builder.mergeDrivers(symbol, driverBounds, {DriverInfo(node, &lsp)});
        builder.hookupOutputPort(symbol, driverBounds,
                                 {DriverInfo(node, nullptr)});
      } else {
        // If rvalue, then the port is driven by symbol with bounds.
        builder.addRvalue(evalCtx, symbol, lsp, driverBounds, node);
      }
    }
  });
}

auto PortConnectionHandler::buildPortSliceList(ast::PortSymbol const &symbol)
    -> BitSliceList {
  // Port nodes are created per (driver, bit-range) pair by handle(PortSymbol)
  // and their bit ranges can differ from node to node. An inout port, for
  // example, may register one full-width node for the input-side driver plus
  // N per-bit nodes for the output-side drivers. Build the slicelist over
  // the cut-point grid formed by every node's lower/upper bounds; each
  // segment carries as PortNode sources every node whose bounds fully
  // contain it. Segments with no covering node are left as an Opaque slice
  // referencing a dummy expression — but in practice `handle(PortSymbol)`
  // always registers nodes for the full port type, so such gaps don't occur.
  auto nodes = builder.getVariable(symbol);

  uint64_t fullWidth = symbol.getType().getSelectableWidth();

  BitSliceList list;
  if (fullWidth == 0) {
    return list;
  }

  std::vector<uint64_t> cuts;
  cuts.reserve(nodes.size() * 2 + 2);
  cuts.push_back(0);
  cuts.push_back(fullWidth);
  for (auto *node : nodes) {
    auto bounds = node->getBounds();
    // Nodes registered without bounds are filtered here rather than asserted
    // on: the contract is shaped by callers and a missing-bounds node should
    // degrade gracefully to "this node doesn't cover any range" rather than
    // crash.
    if (!bounds) {
      continue;
    }
    cuts.push_back(static_cast<uint64_t>(bounds->lower()));
    cuts.push_back(static_cast<uint64_t>(bounds->upper()) + 1);
  }
  std::sort(cuts.begin(), cuts.end());
  cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());

  for (size_t i = 0; i + 1 < cuts.size(); ++i) {
    uint64_t segLo = cuts[i];
    uint64_t segHi = cuts[i + 1];
    BitSlice slice{segLo, segHi, {}};
    for (auto *node : nodes) {
      auto bounds = node->getBounds();
      if (!bounds) {
        continue;
      }
      auto nodeLo = static_cast<uint64_t>(bounds->lower());
      auto nodeHi = static_cast<uint64_t>(bounds->upper()) + 1;
      if (nodeLo <= segLo && segHi <= nodeHi) {
        slice.sources.emplace_back(
            BitSliceSource::makePortNode(*node, segLo, segHi));
      }
    }
    list.pushPaddingSlice(std::move(slice));
  }
  return list;
}

void PortConnectionHandler::drivePortSegment(AlignedSegment const &seg,
                                             bool isOutput,
                                             ast::EvalContext &evalCtx) {
  // A segment writes no port node over an unused port-bit range, one for a
  // plain unidirectional port, and two for an inout port (the input-side and
  // output-side nodes registered at identical bounds). Drive every one of
  // them from each read, matching the legacy path.
  SmallVector<NetlistNode *, 2> portNodes;
  for (auto const &write : seg.writes) {
    portNodes.push_back(write.portNode);
  }
  if (portNodes.empty()) {
    return;
  }

  for (auto const &read : seg.reads) {
    switch (read.kind) {
    case SegmentAccess::Kind::Value:
      for (auto *portNode : portNodes) {
        if (isOutput) {
          builder.mergeDrivers(*read.symbol, read.bounds,
                               {DriverInfo(portNode, read.expr)});
          builder.hookupOutputPort(*read.symbol, read.bounds,
                                   {DriverInfo(portNode, nullptr)});
        } else {
          builder.addRvalue(evalCtx, *read.symbol, *read.expr, read.bounds,
                            portNode);
        }
      }
      break;
    case SegmentAccess::Kind::Opaque:
      // Every LSP inside the expression fans into each port node over its
      // whole range; the opaque fallback is coarse by design. A non-constant
      // select reaches here only as an input actual: slang requires the
      // selects of an output or inout connection to be constant.
      visitLivePaths(*read.expr, evalCtx, [&](const ast::ValuePath &path) {
        if (path.empty() || !path.lsp) {
          return;
        }
        auto const *root = path.rootSymbol();
        if (root == nullptr) {
          return;
        }
        for (auto *portNode : portNodes) {
          builder.addRvalue(evalCtx, *root, *path.lsp,
                            DriverBitRange(path.lspBounds), portNode);
        }
      });
      break;
    case SegmentAccess::Kind::Constant: {
      // Only meaningful when driving an input formal; slang rejects output
      // bindings on a literal actual.
      if (isOutput) {
        break;
      }
      auto &constNode = builder.nodeFactory.createSegmentConstant(
          read, seg.width(), TextLocation{});
      for (auto *portNode : portNodes) {
        builder.addDependency(constNode, *portNode);
      }
      break;
    }
    case SegmentAccess::Kind::PortNode:
      SLANG_UNREACHABLE;
    }
  }
}

} // namespace slang::netlist
