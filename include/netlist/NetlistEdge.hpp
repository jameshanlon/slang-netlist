#pragma once

#include "netlist/DirectedGraph.hpp"
#include "netlist/DriverBitRange.hpp"
#include "netlist/SymbolReference.hpp"

#include "slang/ast/SemanticFacts.h"

namespace slang::netlist {

class NetlistNode;

/// A class representing a dependency between two nodes in the netlist.
///
/// An edge with a driven symbol is a data dependency, and one without is a
/// control dependency. Edges are added through NetlistGraph::addDependency,
/// which keeps the two kinds on separate edges.
///
/// The driven symbol annotation is stored as a pointer into the owning
/// NetlistGraph's SymbolTable so that many edges referring to the same
/// hierarchical symbol share a single backing record.
class NetlistEdge : public DirectedEdge<NetlistNode, NetlistEdge> {
public:
  NetlistEdge(NetlistNode &sourceNode, NetlistNode &targetNode)
      : DirectedEdge(sourceNode, targetNode) {}

  /// The clock edge this dependency is sensitive to, if any.
  auto getEdgeKind() const -> ast::EdgeKind { return edgeKind; }

  /// The driven symbol, or nullptr for a control dependency.
  auto getSymbol() const -> SymbolReference const * { return symbol; }

  /// The bit range of the driven symbol. Meaningful only when the edge
  /// carries a symbol.
  auto getBounds() const -> DriverBitRange { return bounds; }

  /// True if this edge carries a symbol annotation.
  auto hasSymbol() const -> bool { return symbol != nullptr; }

  /// True if this edge has been excluded from traversals.
  auto isDisabled() const -> bool { return disabled; }

  /// Exclude this edge from traversals.
  void disable() { disabled = true; }

private:
  friend class NetlistGraph;

  void annotate(SymbolReference const *symbol, DriverBitRange bounds,
                ast::EdgeKind edgeKind) {
    this->symbol = symbol;
    this->bounds = bounds;
    this->edgeKind = edgeKind;
  }

  ast::EdgeKind edgeKind{ast::EdgeKind::None};
  SymbolReference const *symbol{nullptr};
  DriverBitRange bounds;
  bool disabled{false};
};

} // namespace slang::netlist
