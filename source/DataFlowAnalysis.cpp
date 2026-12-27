#include "DataFlowAnalysis.hpp"
#include "BitSliceList.hpp"
#include "DriverMap.hpp"
#include "NetlistBuilder.hpp"
#include "OperationLowering.hpp"

#include "slang/ast/Expression.h"
#include "slang/ast/ValuePath.h"
#include "slang/ast/expressions/OperatorExpressions.h"
#include "slang/ast/statements/MiscStatements.h"
#include "slang/ast/symbols/ValueSymbol.h"
#include "slang/ast/symbols/VariableSymbols.h"
#include "slang/util/SmallVector.h"

namespace slang::netlist {

namespace {

/// Whether any of a conditional's conditions carries a pattern match.
template <typename TConditions>
auto hasPattern(TConditions const &conditions) -> bool {
  return std::any_of(conditions.begin(), conditions.end(),
                     [](auto const &cond) { return cond.pattern != nullptr; });
}

/// Looks for a break that leaves the loop whose body is visited. A break
/// binds to the innermost loop, so a nested loop is not descended into.
struct BreakVisitor
    : public ast::ASTVisitor<BreakVisitor, ast::VisitFlags::Statements> {
  bool found = false;

  void handle(ast::BreakStatement const &) { found = true; }

  void handle(ast::ForLoopStatement const &) {}
  void handle(ast::ForeachLoopStatement const &) {}
  void handle(ast::WhileLoopStatement const &) {}
  void handle(ast::DoWhileLoopStatement const &) {}
  void handle(ast::RepeatLoopStatement const &) {}
  void handle(ast::ForeverLoopStatement const &) {}
};

/// Whether the body @p stmt contains a break that leaves its loop.
auto hasBreak(ast::Statement const &stmt) -> bool {
  BreakVisitor visitor;
  stmt.visit(visitor);
  return visitor.found;
}

/// Whether @p symbol is a variable owned by the current invocation, whose
/// value is therefore not visible to the rest of the design.
auto isAutomaticVar(ast::Symbol const &symbol) -> bool {
  return ast::VariableSymbol::isKind(symbol.kind) &&
         symbol.as<ast::VariableSymbol>().lifetime ==
             ast::VariableLifetime::Automatic;
}

/// The variable @p assign writes, if it writes a named value.
auto assignedVar(ast::AssignmentExpression const &assign)
    -> ast::ValueSymbol const * {
  auto const *named = assign.left().as_if<ast::NamedValueExpression>();
  return named != nullptr ? &named->symbol : nullptr;
}

} // namespace

void DataFlowAnalysis::addNonBlockingLvalue(ast::ValueSymbol const &symbol,
                                            ast::Expression const &lsp,
                                            DriverBitRange bounds,
                                            NetlistNode *node,
                                            DriverUpdate mode) {
  DEBUG_PRINT("Adding pending non-blocking L-value: {}{}\n", symbol.name,
              toString(bounds));
  pendingLValues.emplace_back(&symbol, &lsp, bounds, node, mode);
}

void DataFlowAnalysis::processNonBlockingLvalues() {
  for (auto &pending : pendingLValues) {
    DEBUG_PRINT("Processing pending non-blocking L-value: {}{}\n",
                pending.symbol->name, toString(pending.bounds));
    addDrivers(*pending.symbol, pending.bounds,
               {DriverInfo(pending.node, pending.lsp)}, pending.mode);
  }
  pendingLValues.clear();
}

void DataFlowAnalysis::addDrivers(ast::ValueSymbol const &symbol,
                                  DriverBitRange bounds,
                                  DriverList const &driverList,
                                  DriverUpdate mode) {
  auto slot = slots.getOrAdd(symbol);
  auto &drivers = getState().valueDrivers;
  if (slot >= drivers.size()) {
    drivers.resize(slot + 1);
  }
  drivers[slot].addDrivers(bounds, driverList, mode);
}

void DataFlowAnalysis::handleRvalue(ast::ValueSymbol const &symbol,
                                    ast::Expression const &lsp,
                                    DriverBitRange bounds) {
  DEBUG_PRINT("Handle R-value: {}{}\n", symbol.name, toString(bounds));
  auto &currState = getState();

  // Track which parts of the R-value have been assigned within this
  // procedural block. Only the extent of its intervals matters, not the
  // values they map to.
  DriverMap::IntervalMapType rvalueMap;
  rvalueMap.insert(bounds.toPair(), 0, rvalueMapAllocator);

  auto symbolSlot = slots.find(symbol);

  if (!symbolSlot.has_value() ||
      *symbolSlot >= getState().valueDrivers.size()) {
    // No definitions for this symbol yet, so nothing to do.
    DEBUG_PRINT("No definitions for symbol {}, adding to pending list.\n",
                symbol.name);
    auto *node = currState.node != nullptr ? currState.node : externalNode;
    builder.addRvalue(getEvalContext(), symbol, lsp, bounds, node);
    return;
  }

  auto const &definitions = currState.valueDrivers[*symbolSlot];

  // If there is no current control flow node (eg. inside a conditional with
  // constant conditions), we cannot add edges directly. Fall back to the
  // pending R-value list, which will be resolved after all drivers are visited.
  if (currState.node == nullptr) {
    builder.addRvalue(getEvalContext(), symbol, lsp, bounds, externalNode);
    return;
  }

  // Hoist the SymbolReference construction out of the per-interval loop; it
  // depends only on the symbol and is otherwise a hot source of repeated
  // hierarchicalPath/FileTable work during DFA.
  auto symbolRef = builder.toSymbolRef(symbol);

  for (auto it = definitions.find(bounds); it != definitions.end(); it++) {

    auto itBounds = it.bounds();
    auto handle = *it;
    auto const &driverList = definitions.getDriverList(handle);

    // Definition bounds completely contains R-value bounds.
    // Ie. the definition covers the R-value.
    //   Rvalue       |----|
    //   Definition |----------|
    if (ConstantRange(itBounds).contains(bounds)) {

      // Add an edge from the definition node to the current node
      // using it.
      SLANG_ASSERT(currState.node != nullptr);
      builder.addDriversToNode(driverList, *currState.node, symbolRef, bounds);

      // All done, exit early.
      return;
    }

    // R-value bounds completely contain a definition bounds.
    // Ie. a definition contributes to the R-value.
    //   Rvalue     |----------|
    //   Definition   |----|
    if (bounds.contains(ConstantRange(itBounds))) {

      // Add an edge from the definition node to the current node
      // using it.
      builder.addDriversToNode(driverList, *currState.node, symbolRef, bounds);

      // Examine the next definition in the next iteration.
    }
  }

  // Calculate the difference between the R-value map and the
  // definitions provided in this procedural block. That leaves the
  // parts of the R-value that are defined outside of this procedural
  // block.
  rvalueMap = IntervalMapUtils::difference(rvalueMap, definitions.intervals(),
                                           rvalueMapAllocator);

  // If we get to this point, rvalueMap holds the intervals of the R-value
  // that are assigned outside of this procedural block. Then, we
  // add a pending R-values to the list of pending ones to be
  // processed after all drivers have been visited.

  for (auto it = rvalueMap.begin(); it != rvalueMap.end(); ++it) {
    auto itBounds = it.bounds();
    auto *node = currState.node != nullptr ? currState.node : externalNode;
    builder.addRvalue(getEvalContext(), symbol, lsp,
                      {itBounds.first, itBounds.second}, node);
  }
}

void DataFlowAnalysis::finalize() { processNonBlockingLvalues(); }

void DataFlowAnalysis::handleLvalue(ast::ValueSymbol const &symbol,
                                    ast::Expression const &lsp,
                                    DriverBitRange bounds, DriverUpdate mode) {
  DEBUG_PRINT("Handle lvalue: {}{}\n", symbol.name, toString(bounds));

  // If this is a non-blocking assignment, then the assignment occurs at the
  // end of the block and so the result is not visible within the block.
  // However, the definition may still be used in the block as an initial
  // R-value.

  if (!isBlocking) {
    addNonBlockingLvalue(symbol, lsp, bounds, getState().node, mode);
    return;
  }

  addDrivers(symbol, bounds, {DriverInfo(getState().node, &lsp)}, mode);
}

/// As per DataFlowAnalysis in upstream slang, but with custom handling of
/// L- and R-values.
void DataFlowAnalysis::noteReference(ast::ValuePath const &path) {

  // This feels icky but we don't count a symbol as being referenced in
  // the procedure if it's only used inside an unreachable flow path. The
  // alternative would just frustrate users, but the reason it's icky is
  // because whether a path is reachable is based on whatever level of
  // heuristics we're willing to implement rather than some well defined
  // set of rules in the LRM.

  auto &currState = getState();

  if (!currState.reachable) {
    return;
  }

  if (path.empty() || !path.lsp) {
    return;
  }

  auto const *rootSymbol = path.rootSymbol();
  if (rootSymbol == nullptr) {
    return;
  }
  auto const &symbol = *rootSymbol;

  // Skip automatic variables.
  if (isAutomaticVar(symbol)) {
    return;
  }

  auto bounds = DriverBitRange(path.lspBounds);
  auto const &lsp = *path.lsp;

  if (isLValue) {
    // A non-constant select writes only part of its static prefix, and
    // which part is not known, so the bits it misses keep their earlier
    // definitions.
    handleLvalue(symbol, lsp, bounds,
                 path.isFullyStatic() ? DriverUpdate::Replace
                                      : DriverUpdate::Merge);
  } else {
    // A loop variable read by the step that writes it carries no
    // dependency.
    if (isSkippedLoopVar(symbol)) {
      return;
    }
    handleRvalue(symbol, lsp, bounds);
  }
}

void DataFlowAnalysis::updateNode(NetlistNode *node, bool conditional) {
  auto &currState = getState();

  // If there is a previous conditional node, then add an edge
  if (currState.condition != nullptr) {
    builder.addDependency(*currState.condition, *node);
  }

  // If the new node is a conditional, then
  if (conditional) {
    currState.condition = node;
  } else {
    currState.condition = nullptr;
  }

  // Set the new current node.
  currState.node = node;
}

void DataFlowAnalysis::handle(ast::ProceduralAssignStatement const &stmt) {
  // Procedural force statements don't act as drivers of their lvalue
  // target.
  if (stmt.isForce) {
    prohibitLValue = true;
    visitStmt(stmt);
    prohibitLValue = false;
  } else {
    visitStmt(stmt);
  }
}

void DataFlowAnalysis::visitRvalue(ast::Expression const &expr) {
  if (builder.options.expandOperations) {
    OperationLowering(*this).visitOperand(expr);
  } else {
    visit(expr);
  }

  // A short-circuit operator leaves the state split, and writes to a split
  // state go to a placeholder that is discarded. The assignment's target is
  // written on every path through it, so rejoin before driving it.
  unsplit();
}

void DataFlowAnalysis::handleAssignmentLegacy(
    ast::AssignmentExpression const &expr) {
  auto &node = builder.nodeFactory.createAssignment(expr);
  updateNode(&node, false);

  // Read before writing; see handle(AssignmentExpression).
  if (!expr.isLValueArg()) {
    visitRvalue(expr.right());
    // Rejoining a split state replaces it wholesale, so point the flow state
    // back at this assignment before driving its target.
    getState().node = &node;
  }

  // Note that this method mirrors the logic in the base class handler, but we
  // need to track the LValue status of the lhs, and to read before writing
  // because this analysis tracks reaching definitions rather than only
  // whether a range is driven.
  visitLvalue(expr.left(), expr.isBlocking());
}

void DataFlowAnalysis::visitLvalue(ast::Expression const &target,
                                   bool blocking) {
  if (prohibitLValue) {
    visit(target);
    return;
  }
  SLANG_ASSERT(!isLValue);
  isLValue = true;
  isBlocking = blocking;
  visit(target);
  isLValue = false;
}

void DataFlowAnalysis::handle(ast::AssignmentExpression const &expr) {
  DEBUG_PRINT("AssignmentExpression\n");

  // A short-circuit operator to the left of this assignment leaves the state
  // split, where the current state is a placeholder whose writes are
  // discarded. The assignment runs on every path that reaches it, so rejoin
  // before touching the state at all.
  unsplit();

  // An assignment nested in another's operands must not leave its own node
  // current: the enclosing assignment still has to attribute its reads and
  // its target. A statement-level assignment does leave its node current, so
  // that control-flow joins can connect to it.
  auto guard = ScopeGuard([this, previous = getState().node,
                           nested = assignmentDepth > 0,
                           previousTarget = compoundTarget] {
    assignmentDepth--;
    compoundTarget = previousTarget;
    if (nested) {
      getState().node = previous;
    }
  });
  assignmentDepth++;
  compoundTarget = expr.isCompound() ? &expr.left() : nullptr;

  if (!builder.options.resolveAssignBits) {
    handleAssignmentLegacy(expr);
    return;
  }

  // Bit-aligned decomposition only makes sense for integral types whose
  // selectable width is well-defined. Strings, unpacked aggregates, and
  // other dynamically-sized types all fall through to the legacy walk
  // cheaply rather than paying for a throwaway slicelist build.
  if (!expr.left().type->isIntegral() || !expr.right().type->isIntegral()) {
    handleAssignmentLegacy(expr);
    return;
  }

  // Bit-aligned path. Pass the cut registry so LSPs split at cuts
  // propagated from external concats at port boundaries.
  CutRegistry const *cuts = builder.options.propCutsAcrossPorts
                                ? &builder.portHandler.getCutRegistry()
                                : nullptr;
  auto lhsList = BitSliceList::build(expr.left(), getEvalContext(),
                                     sliceAllocator, /*enabled=*/true, cuts);
  auto rhsList = BitSliceList::build(expr.right(), getEvalContext(),
                                     sliceAllocator, /*enabled=*/true, cuts);
  // The two sides can still disagree on selectable width even when both
  // are integral (e.g. an enum-to-logic coercion at a port connection
  // re-parented here). Fall back rather than asserting.
  if (lhsList.width() != rhsList.width()) {
    handleAssignmentLegacy(expr);
    return;
  }

  // A write through a non-constant select leaves an opaque LHS slice, which
  // the segment walk has no way to drive. The legacy walk drives the
  // select's whole static prefix, keeping its earlier definitions, and reads
  // its selector.
  auto isOpaque = [](BitSliceSource const &src) {
    return src.kind == BitSliceSource::Kind::Opaque;
  };
  if (std::any_of(lhsList.begin(), lhsList.end(), [&](BitSlice const &slice) {
        return std::any_of(slice.sources.begin(), slice.sources.end(),
                           isOpaque);
      })) {
    handleAssignmentLegacy(expr);
    return;
  }

  auto *savedCondition = getState().condition;

  auto segments = alignSegments(lhsList, rhsList);
  SmallVector<NetlistNode *, 4> segNodes;
  segNodes.reserve(segments.size());

  // Read every segment before writing any of them, so that a blocking
  // assignment resolves its reads against the definitions reaching the
  // statement rather than its own, whichever segment performed them.
  for (auto const &seg : segments) {
    // Restore the enclosing condition, which updateNode consumes, so each
    // segment's Assignment node gets its own control edge rather than
    // chaining off the previous segment.
    getState().condition = savedCondition;

    auto &segNode = builder.nodeFactory.createAssignment(expr);
    updateNode(&segNode, false);
    segNodes.push_back(&segNode);

    // Drive RHS: LSPs and opaque sub-visits attach to this segment's node.
    if (!expr.isLValueArg()) {
      for (auto const &src : seg.rhsSources) {
        switch (src.kind) {
        case BitSliceSource::Kind::Lsp:
          driveRhsLspSegment(src, seg);
          break;
        case BitSliceSource::Kind::Opaque: {
          auto savedLVal = isLValue;
          isLValue = false;
          visitRvalue(*src.opaqueExpr);
          isLValue = savedLVal;
          // Rejoining a split state replaces it wholesale, so point the flow
          // state back at this segment for the sources that follow.
          getState().node = &segNode;
          break;
        }
        case BitSliceSource::Kind::Padding:
          // No driver.
          break;
        case BitSliceSource::Kind::Constant: {
          if (getState().node == nullptr) {
            break;
          }
          auto &constNode = builder.nodeFactory.createConstantForSegment(
              src, seg, builder.toTextLocation(expr.sourceRange.start()));
          builder.addDependency(constNode, *getState().node);
          break;
        }
        case BitSliceSource::Kind::PortNode:
          // Not valid on the RHS of an assignment.
          SLANG_UNREACHABLE;
        }
      }
    }
  }

  // Drive LHS: every LSP source emits an lvalue note with the mapped
  // sub-range on its root symbol.
  if (!prohibitLValue) {
    SLANG_ASSERT(!isLValue);
    isLValue = true;
    isBlocking = expr.isBlocking();
    for (size_t i = 0; i < segments.size(); i++) {
      auto const &seg = segments[i];
      // Point the flow state back at the segment that read these bits.
      getState().node = segNodes[i];
      for (auto const &src : seg.lhsSources) {
        if (src.kind == BitSliceSource::Kind::Lsp) {
          driveLhsLspSegment(src, seg);
        }
        // Padding/Opaque on LHS is unreachable — slang rejects them.
      }
    }
    isLValue = false;
  }

  // A statement-level assignment leaves getState().node pointing at the last
  // segment's Assignment so state-merging at control-flow joins can connect
  // this branch's assignment to the merge point. Legacy handleAssignmentLegacy
  // relies on the same invariant via its single createAssignment.
}

void DataFlowAnalysis::handle(ast::ExpressionStatement const &stmt) {
  discardedExprs.push_back(&stmt.expr);
  visitStmt(stmt);
  discardedExprs.pop_back();
}

void DataFlowAnalysis::handle(ast::UnaryExpression const &expr) {
  if (!ast::OpInfo::isLValue(expr.op)) {
    visitExpr(expr);
    return;
  }

  // A write to an automatic variable is not recorded, so neither is the
  // node that performs it. This keeps the steps of unrolled loops out of the
  // graph.
  auto const &operand = expr.operand();
  auto const *root =
      operand.kind == ast::ExpressionKind::NamedValue
          ? &operand.as<ast::NamedValueExpression>().symbol
          : ast::ValuePath(operand, getEvalContext()).rootSymbol();
  if (root == nullptr || isAutomaticVar(*root)) {
    visitExpr(expr);
    return;
  }

  // The write happens on every path that reaches it; see
  // handle(AssignmentExpression).
  unsplit();

  // When an enclosing expression uses the value, it reads the operand
  // either before or after the write, and the write must not displace the
  // enclosing node or the condition that controls it.
  auto used = std::find(discardedExprs.begin(), discardedExprs.end(), &expr) ==
              discardedExprs.end();
  auto isPost = expr.op == ast::UnaryOperator::Postincrement ||
                expr.op == ast::UnaryOperator::Postdecrement;
  if (used && isPost) {
    visitRvalue(operand);
  }

  auto *previous = getState().node;
  auto *previousCondition = getState().condition;

  // In the condition of a branch, the branching node does not control the
  // increment, which runs before the decision is made.
  if (used && previousCondition == previous) {
    getState().condition = nullptr;
  }

  auto &node = builder.nodeFactory.createAssignment(expr);
  updateNode(&node, false);
  visitRvalue(operand);
  // Rejoining a split state replaces it wholesale, so point the flow state
  // back at this node before driving the operand.
  getState().node = &node;
  visitLvalue(operand, /*blocking=*/true);

  if (used) {
    getState().node = previous;
    getState().condition = previousCondition;
    if (!isPost) {
      visitRvalue(operand);
    }
  }
}

void DataFlowAnalysis::handle(ast::LValueReferenceExpression const &) {
  // A compound assignment's right-hand side stands for its target with this
  // placeholder, so the target's current value is read here. Its selectors
  // are evaluated once, when the target is driven.
  if (compoundTarget != nullptr) {
    auto guard = saveLValueFlag();
    ast::ValuePath::visitPaths(
        *compoundTarget, getEvalContext(),
        [this](ast::ValuePath const &path) { noteReference(path); },
        /*skipSelectors=*/true);
  }
}

void DataFlowAnalysis::handle(ast::ConditionalStatement const &stmt) {
  DEBUG_PRINT("ConditionalStatement\n");

  // If all conditions are constant, then there is no need to include this.
  // A pattern match never counts as constant: evaluating the condition
  // yields the subject, which says nothing about whether the match
  // succeeds.
  auto patternBearing = hasPattern(stmt.conditions);
  if (!patternBearing &&
      std::all_of(stmt.conditions.begin(), stmt.conditions.end(),
                  [&](ast::ConditionalStatement::Condition const &cond)
                      -> ConstantValue { return tryEvalBool(*cond.expr); })) {
    visitStmt(stmt);
    return;
  }

  auto &node = builder.nodeFactory.createConditional(stmt);
  updateNode(&node, true);

  if (!patternBearing) {
    visitStmt(stmt);
    return;
  }

  visitPatternConditional(
      stmt.conditions, [&] { visit(stmt.ifTrue); },
      [&] {
        if (stmt.ifFalse != nullptr) {
          visit(*stmt.ifFalse);
        }
      });
}

void DataFlowAnalysis::handle(ast::ConditionalExpression const &expr) {
  DEBUG_PRINT("ConditionalExpression\n");

  if (!hasPattern(expr.conditions)) {
    visitExpr(expr);
    return;
  }

  visitPatternConditional(
      expr.conditions, [&] { visit(expr.left()); },
      [&] { visit(expr.right()); });
}

template <typename TConditions, typename TrueFn, typename FalseFn>
void DataFlowAnalysis::visitPatternConditional(TConditions const &conditions,
                                               TrueFn visitTrue,
                                               FalseFn visitFalse) {
  // Rejoin after every sub-visit. The base class only rejoins on its own
  // behalf outside a condition, so a short-circuit operator in the
  // subject, or an arm that branches, can leave the state split, and the
  // fork below needs it whole.
  for (auto const &cond : conditions) {
    visit(*cond.expr);
    unsplit();
    if (cond.pattern != nullptr) {
      visit(*cond.pattern);
      unsplit();
    }
  }

  auto initial = copyState(getState());
  visitTrue();
  unsplit();
  auto trueState = std::move(getState());
  setState(std::move(initial));
  visitFalse();
  unsplit();
  joinState(getState(), trueState);
}

auto DataFlowAnalysis::canTestFirstIteration(ast::ForLoopStatement const &stmt)
    -> bool {
  auto &evalCtx = getEvalContext();
  SmallVector<ast::ValueSymbol const *, 2> locals;
  auto guard = ScopeGuard([&] {
    for (auto const *var : locals) {
      evalCtx.deleteLocal(var);
    }
  });

  auto bind = [&](ast::ValueSymbol const &var,
                  ast::Expression const *init) -> bool {
    ConstantValue value;
    if (init != nullptr) {
      value = init->eval(evalCtx);
      if (!value) {
        return false;
      }
    }
    evalCtx.createLocal(&var, std::move(value));
    locals.push_back(&var);
    return true;
  };

  // A variable declared in the loop header starts at its initial value, or
  // at its type's default when it has none.
  for (auto const *var : stmt.loopVars) {
    if (!bind(*var, var->getInitializer())) {
      return false;
    }
  }

  // One declared outside it only has a known value if the header assigns it
  // a constant one, and if it is automatic: a static variable can be
  // written from anywhere in the design.
  for (auto const *init : stmt.initializers) {
    auto const *assign = init->as_if<ast::AssignmentExpression>();
    if (assign == nullptr || assign->isCompound()) {
      return false;
    }
    auto const *var = assignedVar(*assign);
    if (var == nullptr || !isAutomaticVar(*var) ||
        !bind(*var, &assign->right())) {
      return false;
    }
  }

  return static_cast<bool>(stmt.stopExpr->eval(evalCtx));
}

auto DataFlowAnalysis::baseHandlesLoop(ast::ForLoopStatement const &stmt)
    -> bool {
  // Without a stop expression the loop never exits, and with a constant one
  // the base class already knows whether the body runs. Either way it walks
  // the body in the state that reaches it.
  if (stmt.stopExpr == nullptr || tryEvalBool(*stmt.stopExpr)) {
    return true;
  }

  // Otherwise it keeps the body's drivers only once it knows that the body
  // runs at least once, which it decides by testing the condition against
  // the loop variables' initial values. A loop it can test that way either
  // unrolls, keeps the drivers of a single iteration, or stops before its
  // first iteration and so has none to keep.
  return canTestFirstIteration(stmt);
}

auto DataFlowAnalysis::isSkippedLoopVar(ast::Symbol const &symbol) const
    -> bool {
  return std::find(skippedLoopVars.begin(), skippedLoopVars.end(), &symbol) !=
         skippedLoopVars.end();
}

void DataFlowAnalysis::handle(ast::ForLoopStatement const &stmt) {
  DEBUG_PRINT("ForLoopStatement\n");

  auto savedDiscarded = discardedExprs.size();
  auto guard = ScopeGuard(
      [this, savedDiscarded] { discardedExprs.resize(savedDiscarded); });
  discardedExprs.append(stmt.steps.begin(), stmt.steps.end());

  // A break leaves the loop through state that slang keeps private, so such
  // a loop keeps the base handling.
  if (baseHandlesLoop(stmt) || hasBreak(stmt.body)) {
    visitStmt(stmt);
    return;
  }

  for (auto const *init : stmt.initializers) {
    visit(*init);
  }

  // The condition decides how many times the body runs, so everything it
  // reads, the loop variables the header set up included, reaches whatever
  // the body drives.
  auto &node = builder.nodeFactory.createConditional(stmt);
  updateNode(&node, true);
  visit(*stmt.stopExpr);
  unsplit();

  // Walk the body once, with no back edge to model a second iteration, and
  // join with the state that skips it since the body may not run at all.
  auto skipState = copyState(getState());
  visit(stmt.body);
  visitSteps(stmt);
  unsplit();
  joinState(getState(), skipState);
}

void DataFlowAnalysis::visitSteps(ast::ForLoopStatement const &stmt) {
  // A step reads the loop variable it writes, and in a single walk that read
  // resolves to the step's own write. Stepping a loop variable is
  // bookkeeping rather than a dependency of the design, so the read is
  // skipped. A variable declared in the loop header is automatic and so is
  // skipped in any case; one declared outside it needs recording.
  auto savedLoopVars = skippedLoopVars.size();
  auto guard = ScopeGuard(
      [this, savedLoopVars] { skippedLoopVars.resize(savedLoopVars); });
  for (auto const *init : stmt.initializers) {
    auto const *assign = init->as_if<ast::AssignmentExpression>();
    auto const *var = assign != nullptr ? assignedVar(*assign) : nullptr;
    if (var != nullptr) {
      skippedLoopVars.push_back(var);
    }
  }

  for (auto const *step : stmt.steps) {
    visit(*step);
  }
}

void DataFlowAnalysis::handle(ast::CaseStatement const &stmt) {
  DEBUG_PRINT("CaseStatement\n");
  auto &node = builder.nodeFactory.createCase(stmt);
  updateNode(&node, true);
  visitStmt(stmt);
}

auto DataFlowAnalysis::mergeStates(AnalysisState &result,
                                   AnalysisState const &other) {

  // Merge in other definitions to result.
  if (result.valueDrivers.size() < other.valueDrivers.size()) {
    result.valueDrivers.resize(other.valueDrivers.size());
  }
  for (size_t i = 0; i < other.valueDrivers.size(); i++) {
    auto &target = result.valueDrivers[i];
    auto const &source = other.valueDrivers[i];
    // A map that neither path has written since they forked merges to
    // itself, and an empty one merges to a copy of the other.
    if (target.sharesContents(source)) {
      continue;
    }
    if (target.empty()) {
      target = source.clone();
      continue;
    }
    source.forEachInterval(
        [&](DriverBitRange bounds, DriverList const &driverList) {
          target.addDrivers(bounds, driverList, DriverUpdate::Merge);
        });
  }

  // Combine the node pointers of two paths. A node both paths reached is kept
  // when keepShared; distinct nodes need a Merge to stand for the branch.
  auto mergeNodes = [&](NetlistNode *a, NetlistNode *b,
                        bool keepShared) -> NetlistNode * {
    if (a == b) {
      return keepShared ? a : nullptr;
    }

    if (a == nullptr) {
      return b;
    }

    if (b == nullptr) {
      return a;
    }

    return &builder.merge(*a, *b);
  };

  // The current node survives a join, but a pending control edge does not: it
  // is scoped to the branch both paths have now left.
  result.node = mergeNodes(result.node, other.node, /*keepShared=*/true);
  result.condition =
      mergeNodes(result.condition, other.condition, /*keepShared=*/false);

  DEBUG_PRINT("Merged states: a.defs.size={}, b.defs.size={}, "
              "result.defs.size={}\n",
              result.valueDrivers.size(), other.valueDrivers.size(),
              result.valueDrivers.size());
}

void DataFlowAnalysis::joinState(AnalysisState &result,
                                 AnalysisState const &other) {
  DEBUG_PRINT("joinState\n");
  if (result.reachable == other.reachable) {
    mergeStates(result, other);
  } else if (!result.reachable) {
    result = copyState(other);
  }
}

void DataFlowAnalysis::meetState(AnalysisState &result,
                                 AnalysisState const &other) {
  DEBUG_PRINT("meetState\n");
  if (!other.reachable) {
    result.reachable = false;
    return;
  }
  mergeStates(result, other);
}

auto DataFlowAnalysis::copyState(AnalysisState const &source) -> AnalysisState {
  DEBUG_PRINT("copyState\n");
  AnalysisState result;
  result.reachable = source.reachable;
  result.node = source.node;
  result.condition = source.condition;
  result.valueDrivers.reserve(source.valueDrivers.size());
  for (const auto &definition : source.valueDrivers) {
    result.valueDrivers.emplace_back(definition.clone());
  }
  return result;
}

auto DataFlowAnalysis::unreachableState() -> AnalysisState {
  DEBUG_PRINT("unreachableState\n");
  AnalysisState result;
  result.reachable = false;
  return result;
}

auto DataFlowAnalysis::topState() -> AnalysisState { return {}; }

void DataFlowAnalysis::driveLhsLspSegment(const BitSliceSource &src,
                                          const Segment &seg) {
  SLANG_ASSERT(src.kind == BitSliceSource::Kind::Lsp);
  SLANG_ASSERT(seg.concatLo >= src.srcLo);
  auto const &path = *src.path;
  auto const &symbol = *path.rootSymbol();
  auto const *lsp = path.lsp;
  // Offset of this segment's LSB within the LSP's concat range.
  auto offset = seg.concatLo - src.srcLo;
  auto width = seg.width();
  auto lo = static_cast<int32_t>(path.lspBounds.first + offset);
  // `width - 1` because `DriverBitRange` is inclusive on both ends.
  auto hi = static_cast<int32_t>(path.lspBounds.first + offset + width - 1);
  DriverBitRange bounds{lo, hi};
  handleLvalue(symbol, *lsp, bounds);
}

void DataFlowAnalysis::driveRhsLspSegment(const BitSliceSource &src,
                                          const Segment &seg) {
  SLANG_ASSERT(src.kind == BitSliceSource::Kind::Lsp);
  SLANG_ASSERT(seg.concatLo >= src.srcLo);
  auto const &path = *src.path;
  auto const &symbol = *path.rootSymbol();
  auto const *lsp = path.lsp;
  // Offset of this segment's LSB within the LSP's concat range.
  auto offset = seg.concatLo - src.srcLo;
  auto width = seg.width();
  auto lo = static_cast<int32_t>(path.lspBounds.first + offset);
  // `width - 1` because `DriverBitRange` is inclusive on both ends.
  auto hi = static_cast<int32_t>(path.lspBounds.first + offset + width - 1);
  DriverBitRange bounds{lo, hi};
  handleRvalue(symbol, *lsp, bounds);
}

} // namespace slang::netlist
