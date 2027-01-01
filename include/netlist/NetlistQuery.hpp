#pragma once

#include "netlist/DriverBitRange.hpp"
#include "netlist/NetlistGraph.hpp"
#include "netlist/NetlistNode.hpp"

#include "slang/ast/SemanticFacts.h"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace slang::netlist {

/// A hierarchical node name with an optional bit range.
struct NodeSpec {
  std::string path;
  std::optional<DriverBitRange> range;

  /// Parse `name[hi:lo]` or `name[bit]` into a name and a bit range. A
  /// trailing bracketed expression that is not a range is kept as part of
  /// the name.
  [[nodiscard]] static auto parse(std::string_view spec) -> NodeSpec;
};

/// Filters restricting a listing query by hierarchical path.
///
/// A path passes if it is in or below a path matching one of the scope globs,
/// and matches one of the name globs. An empty list places no restriction.
struct QueryFilters {
  /// Glob patterns, or literal paths, whose subtrees are kept.
  std::vector<std::string> scopes;

  /// Glob patterns, with the syntax of `wildcardMatch`.
  std::vector<std::string> names;

  /// Return true if @p path passes the filters.
  [[nodiscard]] auto matches(std::string_view path) const -> bool;
};

/// A named node and where it is declared.
struct NodeRow {
  NetlistNode const *node;
  std::string name;
  /// Formatted source location, or empty if the node has none.
  std::string location;
};

/// A clock or reset gating a queried node.
struct SensitivityRow {
  NetlistNode const *source;
  std::string name;
  ast::EdgeKind edge;
  /// Formatted source location, or empty if the source has none.
  std::string location;
};

/// A constant value driving a queried node.
struct ConstantRow {
  NetlistNode const *node;
  std::string value;
  /// Formatted source location, or empty if the constant has none.
  std::string location;
};

/// A driver of a range of bits of a queried signal.
struct DriverRow {
  DriverBitRange bounds;
  NetlistNode const *driver;
  /// Human-readable description of the driver.
  std::string description;
  /// Formatted source location, or empty if the driver has none.
  std::string location;
};

/// Queries over a netlist that return structured rows.
///
/// A single-node query names its node with an exact hierarchical path and an
/// optional bit range. Several nodes can share a path, such as the slices of
/// a split signal, or a register and the output port it drives, so the query
/// combines the results over every node with that path whose bits overlap the
/// range. It returns nullopt if there is no such node.
class NetlistQuery {
public:
  /// Query @p graph, which must outlive this object.
  explicit NetlistQuery(NetlistGraph const &graph) : graph(graph) {}

  /// Every register in the design.
  [[nodiscard]] auto registers(QueryFilters const &filters = {}) const
      -> std::vector<NodeRow>;

  /// Named nodes whose path matches the glob @p pattern.
  [[nodiscard]] auto find(std::string_view pattern,
                          QueryFilters const &filters = {}) const
      -> std::vector<NodeRow>;

  /// Named nodes whose path matches the regex @p pattern.
  [[nodiscard]] auto findRegex(std::string_view pattern,
                               QueryFilters const &filters = {}) const
      -> std::vector<NodeRow>;

  /// The nodes a single-node query on @p spec starts from.
  [[nodiscard]] auto resolve(NodeSpec const &spec) const
      -> std::vector<NetlistNode *>;

  /// Named nodes in the combinational fan-out of @p spec.
  [[nodiscard]] auto fanOut(NodeSpec const &spec,
                            QueryFilters const &filters = {}) const
      -> std::optional<std::vector<NodeRow>>;

  /// Named nodes in the combinational fan-in of @p spec.
  [[nodiscard]] auto fanIn(NodeSpec const &spec,
                           QueryFilters const &filters = {}) const
      -> std::optional<std::vector<NodeRow>>;

  /// Clocks and resets gating @p spec.
  [[nodiscard]] auto sensitivity(NodeSpec const &spec,
                                 QueryFilters const &filters = {}) const
      -> std::optional<std::vector<SensitivityRow>>;

  /// Constants driving @p spec, if every node it resolves to is tied off.
  [[nodiscard]] auto constantDrivers(NodeSpec const &spec) const
      -> std::optional<std::vector<ConstantRow>>;

  /// Per-bit drivers of a signal, over its whole width unless @p spec gives
  /// a range.
  [[nodiscard]] auto drivers(NodeSpec const &spec) const
      -> std::optional<std::vector<DriverRow>>;

private:
  using Cone =
      std::vector<NetlistNode *> (NetlistGraph::*)(NetlistNode &) const;

  /// Named nodes in the cone @p cone of every node @p spec resolves to.
  [[nodiscard]] auto coneRows(NodeSpec const &spec, QueryFilters const &filters,
                              Cone cone) const
      -> std::optional<std::vector<NodeRow>>;

  NetlistGraph const &graph;
};

} // namespace slang::netlist
