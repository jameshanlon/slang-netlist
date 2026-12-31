#pragma once

#include "DriverMap.hpp"
#include "SymbolSlots.hpp"

#include "netlist/Debug.hpp"

#include "slang/analysis/AbstractFlowAnalysis.h"
#include "slang/analysis/AnalysisManager.h"
#include "slang/analysis/DataFlowAnalysis.h"
#include "slang/ast/ASTVisitor.h"
#include "slang/ast/ValuePath.h"
#include "slang/ast/symbols/ClassSymbols.h"
#include "slang/util/BumpAllocator.h"
#include "slang/util/IntervalMap.h"
#include "slang/util/ScopeGuard.h"

namespace slang::netlist {

class NetlistBuilder;

struct AnalysisState {

  // Each tracked variable has its definitions intervals stored here.
  ValueDrivers valueDrivers;

  // The current control flow node in the graph.
  NetlistNode *node{nullptr};

  // The previous branching condition node in the graph.
  NetlistNode *condition{nullptr};

  // Whether the control flow that arrived at this point is reachable.
  bool reachable = true;

  AnalysisState() = default;
  AnalysisState(AnalysisState &&other) = default;
  auto operator=(AnalysisState &&other) -> AnalysisState & = default;
};

/// An L-value from a non-blocking assignment, applied to the block's
/// definitions once the whole block has been visited.
struct PendingLvalue {
  not_null<const ast::ValueSymbol *> symbol;
  const ast::Expression *lsp;
  DriverBitRange bounds;
  NetlistNode *node{nullptr};
  DriverUpdate mode{DriverUpdate::Replace};

  PendingLvalue(const ast::ValueSymbol *symbol, const ast::Expression *lsp,
                DriverBitRange bounds, NetlistNode *node, DriverUpdate mode)
      : symbol(symbol), lsp(lsp), bounds(bounds), node(node), mode(mode) {}
};

/// A data flow analysis used as part of the netlist graph construction.
struct DataFlowAnalysis
    : public analysis::AbstractFlowAnalysis<DataFlowAnalysis, AnalysisState> {

  using ParentAnalysis =
      analysis::AbstractFlowAnalysis<DataFlowAnalysis, AnalysisState>;

  friend class AbstractFlowAnalysis;
  friend class OperationLowering;

  analysis::AnalysisManager &analysisManager;

  // Slot numbers indexing each state's driver maps. A state's vector only
  // grows to fit the slots written in it.
  SymbolSlots slots;

  // Track attributes of the current assignment expression.
  bool isLValue = false;
  bool isBlocking = false;
  bool prohibitLValue = false;

  // Nesting depth of assignment expressions, used to tell an assignment
  // nested in another's operands from a statement-level one.
  unsigned assignmentDepth = 0;

  // Expressions evaluated only for their side effects, such as expression
  // statements and loop steps, whose value nothing reads.
  SmallVector<ast::Expression const *, 4> discardedExprs;

  // The target of the innermost compound assignment whose right-hand side is
  // being visited, which that side reads implicitly.
  ast::Expression const *compoundTarget = nullptr;

  // A reference to the netlist graph under construction.
  NetlistBuilder &builder;

  // An external node that is used as a root for the the DFA. For example, a
  // port node that is created by the DFA caller to reference port connection
  // lvalues against.
  NetlistNode *externalNode;

  // Pending L-values from non-blocking assignments that need to be processed at
  // the end of the procedural block.
  std::vector<PendingLvalue> pendingLValues;

  // The static loop variables of the loop steps currently being visited.
  // Reads of them are not recorded as dependencies. Automatic ones are
  // skipped in any case.
  SmallVector<ast::Symbol const *, 2> skippedLoopVars;

  // Allocator reused across every BitSliceList::build() invocation within
  // the DFA, for the bit-aligned AssignmentExpression path.
  BumpAllocator sliceAllocator;

  DataFlowAnalysis(analysis::AnalysisManager &analysisManager,
                   ast::Symbol const &symbol, NetlistBuilder &builder,
                   NetlistNode *externalNode = nullptr)
      : AbstractFlowAnalysis(symbol, {}), analysisManager(analysisManager),
        builder(builder), externalNode(externalNode) {}

  auto getState() -> AnalysisState & { return ParentAnalysis::getState(); }
  auto getState() const -> AnalysisState const & {
    return ParentAnalysis::getState();
  }

  [[nodiscard]] auto saveLValueFlag() {
    auto guard =
        ScopeGuard([this, savedLVal = isLValue] { isLValue = savedLVal; });
    isLValue = false;
    return guard;
  }

  //===---------------------------------------------------------===//
  // L- and R-value handling.
  //===---------------------------------------------------------===//

  /// Record @p driverList for @p bounds of @p symbol in the current state.
  void addDrivers(ast::ValueSymbol const &symbol, DriverBitRange bounds,
                  DriverList const &driverList, DriverUpdate mode);

  void handleRvalue(ast::ValueSymbol const &symbol, ast::Expression const &lsp,
                    DriverBitRange bounds);

  /// Record a write to @p bounds of @p symbol. A write that replaces the
  /// range removes the definitions before it; one that may land anywhere in
  /// the range, such as through a non-constant select, is merged with them.
  void handleLvalue(ast::ValueSymbol const &symbol, ast::Expression const &lsp,
                    DriverBitRange bounds,
                    DriverUpdate mode = DriverUpdate::Replace);

  /// As per DataFlowAnalysis in upstream slang, but with custom handling of
  /// L- and R-values.
  void noteReference(ast::ValuePath const &path);

  /// Finalize the analysis by processing any pending non-blocking L-values.
  /// This should be called after the main analysis has completed.
  void finalize();

  //===---------------------------------------------------------===//
  // AST handlers
  //===---------------------------------------------------------===//

  template <typename T>
    requires(analysis::detail::IsSelectExpr<T>)
  void handle(const T &expr) {
    auto clearLValFlag = [this]() {
      auto guard =
          ScopeGuard([this, savedLVal = isLValue] { isLValue = savedLVal; });
      isLValue = false;
      return guard;
    };

    ast::ValuePath path(expr, this->getEvalContext());
    for (auto &elem : path) {
      switch (elem.kind) {
      case ast::ExpressionKind::NamedValue:
      case ast::ExpressionKind::HierarchicalValue:
        break;
      case ast::ExpressionKind::ElementSelect: {
        auto guard = clearLValFlag();
        this->visit(elem.as<ast::ElementSelectExpression>().selector());
        break;
      }
      case ast::ExpressionKind::RangeSelect: {
        auto guard = clearLValFlag();
        auto &rs = elem.as<ast::RangeSelectExpression>();
        this->visit(rs.left());
        this->visit(rs.right());
        break;
      }
      case ast::ExpressionKind::MemberAccess: {
        auto &mae = elem.as<ast::MemberAccessExpression>();
        if (auto prop = mae.member.as_if<ast::ClassPropertySymbol>();
            prop && prop->lifetime == ast::VariableLifetime::Static) {
          auto guard = clearLValFlag();
          this->visit(mae.value());
        }
        break;
      }
      default: {
        auto guard = clearLValFlag();
        this->visit(elem);
        break;
      }
      }
    }

    noteReference(path);
  }

  void updateNode(NetlistNode *node, bool conditional);

  void handle(const ast::ProceduralAssignStatement &stmt);

  void handle(const ast::AssignmentExpression &expr);

  /// Model an increment or decrement as an assignment that reads its operand
  /// and writes it back.
  void handle(const ast::UnaryExpression &expr);

  void handle(const ast::ExpressionStatement &stmt);

  /// Read the target of the enclosing compound assignment.
  void handle(const ast::LValueReferenceExpression &expr);

  /// Legacy whole-expression assignment handler. Used both when
  /// `--resolve-assign-bits` is off and as a fallback when the bit-aligned
  /// path can't align the two sides' widths (e.g. string assignments where
  /// the concatenation is wider than the named value).
  void handleAssignmentLegacy(const ast::AssignmentExpression &expr);

  /// Drive @p target as the L-value of a write, unless writes are prohibited.
  void visitLvalue(ast::Expression const &target, bool blocking);

  /// Visit @p expr in R-value position, expanding its operators into
  /// Operation nodes when that is enabled.
  void visitRvalue(ast::Expression const &expr);

  void handle(ast::ConditionalStatement const &stmt);

  /// Visit a conditional operator. When an arm writes a variable, the
  /// condition is read by a Conditional node that controls those writes.
  void handle(ast::ConditionalExpression const &expr);

  /// Visit a binary operator. When the right operand of a short-circuit
  /// operator writes a variable, the left operand is read by a Conditional
  /// node that controls those writes.
  void handle(ast::BinaryExpression const &expr);

  void handle(ast::CaseStatement const &stmt);

  /// Walk a loop the base class would neither unroll nor decide the
  /// reachability of, so that the drivers in its body are recorded. The base
  /// class leaves such a loop with the state from before the body, which is
  /// enough to tell whether a variable is driven but loses every driver the
  /// body contributes.
  void handle(ast::ForLoopStatement const &stmt);

  /// Walk a conditional whose condition carries a pattern match, taking
  /// over the branch bookkeeping the base class would otherwise do. The
  /// base splits the flow state into branches before visiting the
  /// pattern, and a pattern visit rejoins a split state, which discards
  /// both branches along with the current node and every definition made
  /// earlier in the block. Reading the condition and its pattern while
  /// the state is whole and only then forking the two arms avoids that.
  /// The match itself stays opaque, so both arms contribute. When
  /// @p control is given, the conditions are read by it and it controls the
  /// arms.
  template <typename TConditions, typename TrueFn, typename FalseFn>
  void visitPatternConditional(TConditions const &conditions, TrueFn visitTrue,
                               FalseFn visitFalse,
                               NetlistNode *control = nullptr);

  //===---------------------------------------------------------===//
  // State management
  //===---------------------------------------------------------===//

  auto mergeStates(AnalysisState &result, AnalysisState const &other);

  void joinState(AnalysisState &result, AnalysisState const &other);

  void meetState(AnalysisState &result, AnalysisState const &other);

  auto copyState(AnalysisState const &source) -> AnalysisState;

  static auto unreachableState() -> AnalysisState;
  static auto topState() -> AnalysisState;

private:
  /// Whether the loop's condition can be evaluated before its first
  /// iteration, with each loop variable bound to its initial value under the
  /// same restrictions the base class applies.
  auto canTestFirstIteration(ast::ForLoopStatement const &stmt) -> bool;

  /// Whether the base class's own handling of @p stmt keeps the drivers in
  /// its body.
  auto baseHandlesLoop(ast::ForLoopStatement const &stmt) -> bool;

  /// Whether @p symbol is a loop variable whose reads are being skipped.
  auto isSkippedLoopVar(ast::Symbol const &symbol) const -> bool;

  /// Create the Conditional node for an operator at @p range whose condition
  /// decides whether an operand that writes a variable is evaluated, or
  /// return null when there is no enclosing node for it to feed.
  auto beginGuard(SourceRange range) -> NetlistNode *;

  /// Make @p control the node that reads a guarding condition.
  void enterGuardCondition(NetlistNode &control);

  /// Return to @p enclosing to visit the operands @p control guards.
  void enterGuarded(NetlistNode &control, NetlistNode *enclosing);

  /// Visit the step expressions of a loop walked without unrolling.
  void visitSteps(ast::ForLoopStatement const &stmt);

  void addNonBlockingLvalue(ast::ValueSymbol const &symbol,
                            ast::Expression const &lsp, DriverBitRange bounds,
                            NetlistNode *node, DriverUpdate mode);

  void processNonBlockingLvalues();
};

} // namespace slang::netlist
