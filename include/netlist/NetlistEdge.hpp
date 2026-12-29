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
  ast::EdgeKind edgeKind{ast::EdgeKind::None};
  SymbolReference const *symbol{nullptr};
  DriverBitRange bounds;
  bool disabled{false};

  NetlistEdge(NetlistNode &sourceNode, NetlistNode &targetNode)
      : DirectedEdge(sourceNode, targetNode) {}

  auto setEdgeKind(ast::EdgeKind kind) { this->edgeKind = kind; }

  /// True if this edge carries a symbol annotation.
  auto hasSymbol() const -> bool { return symbol != nullptr; }

  void disable() { disabled = true; }
};

} // namespace slang::netlist
