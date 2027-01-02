#pragma once

#include "netlist/DriverBitRange.hpp"
#include "netlist/NetlistNode.hpp"
#include "netlist/TextLocation.hpp"

#include "slang/ast/expressions/AssignmentExpressions.h"
#include "slang/ast/statements/ConditionalStatements.h"
#include "slang/ast/symbols/PortSymbols.h"
#include "slang/ast/symbols/ValueSymbol.h"
#include "slang/ast/symbols/VariableSymbols.h"
#include "slang/numeric/ConstantValue.h"

namespace slang::netlist {

class DeferredLookups;
class NetlistBuilder;
class NetlistGraph;
struct SegmentAccess;

/// Centralizes creation of netlist nodes. Each method allocates the
/// appropriate node, registers it with the builder's `NetlistGraph`,
/// and (for the value-bearing kinds) records the (symbol, bounds) →
/// node mapping in the builder's `VariableTracker`. All location and
/// SymbolReference materialization goes through the builder's
/// thread-local-cached helpers (`toTextLocation`, `toSymbolRef`).
class NodeFactory {
public:
  NodeFactory(NetlistBuilder const &builder, NetlistGraph &graph,
              DeferredLookups &lookups)
      : builder(builder), graph(graph), lookups(lookups) {}

  /// Create a port node and register it under @p symbol's bounds.
  auto createPort(ast::PortSymbol const &symbol, DriverBitRange bounds)
      -> NetlistNode &;

  /// Create a variable node and register it under @p symbol's bounds.
  auto createVariable(ast::VariableSymbol const &symbol, DriverBitRange bounds)
      -> NetlistNode &;

  /// Create a state node (sequential persistent value) and register it
  /// under @p symbol's bounds.
  auto createState(ast::ValueSymbol const &symbol, DriverBitRange bounds)
      -> NetlistNode &;

  /// Create an assignment node for an expression that writes a variable.
  auto createAssignment(ast::Expression const &expr) -> NetlistNode &;

  /// Create a constant-driver node.
  auto createConstant(ConstantValue value, uint64_t width,
                      TextLocation location) -> NetlistNode &;

  /// Create a Constant node for a constant read by an aligned segment of
  /// width @p width. The node is located at the literal, or at
  /// @p fallbackLoc for a synthetic constant such as zero-extension padding.
  auto createSegmentConstant(SegmentAccess const &access, uint64_t width,
                             TextLocation fallbackLoc) -> NetlistNode &;

  /// Create an operator node for a single expression operator.
  auto createOperation(OperationKind op, uint64_t width, bool isSigned,
                       TextLocation location) -> NetlistNode &;

  /// Create a conditional node for a branching statement or for an operator
  /// that evaluates an operand conditionally, located at @p range.
  auto createConditional(SourceRange range) -> NetlistNode &;

  /// Create a case node.
  auto createCase(ast::CaseStatement const &stmt) -> NetlistNode &;

private:
  /// Converts AST symbols and locations for the nodes created.
  NetlistBuilder const &builder;
  NetlistGraph &graph;
  DeferredLookups &lookups;
};

} // namespace slang::netlist
