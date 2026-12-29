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
/// A path passes if it is in or below one of the scopes and matches one of
/// the name globs. An empty list places no restriction.
struct QueryFilters {
  /// Literal hierarchical paths whose subtrees are kept.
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

/// Human-readable description of an operator node: its symbol and kind,
/// followed by the signedness and width of its result.
[[nodiscard]] auto describeOperation(Operation const &op) -> std::string;

/// Human-readable description of a node, naming its kind and, where it has
/// one, its hierarchical path or value.
[[nodiscard]] auto describeNode(NetlistNode const &node) -> std::string;

/// Queries over a netlist that return structured rows.
///
/// Single-node queries return nullopt if the named node does not exist.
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

  /// Named nodes in the combinational fan-out of the node @p name.
  [[nodiscard]] auto fanOut(std::string_view name,
                            QueryFilters const &filters = {}) const
      -> std::optional<std::vector<NodeRow>>;

  /// Named nodes in the combinational fan-in of the node @p name.
  [[nodiscard]] auto fanIn(std::string_view name,
                           QueryFilters const &filters = {}) const
      -> std::optional<std::vector<NodeRow>>;

  /// Clocks and resets gating the nodes matching the glob @p name.
  ///
  /// One name can resolve to several nodes, such as a register and the
  /// output port it drives, so their sensitivity is combined.
  [[nodiscard]] auto sensitivity(std::string_view name,
                                 QueryFilters const &filters = {}) const
      -> std::optional<std::vector<SensitivityRow>>;

  /// Constants driving the node @p name, if it is tied off.
  [[nodiscard]] auto constantDrivers(std::string_view name) const
      -> std::optional<std::vector<ConstantRow>>;

  /// Per-bit drivers of a signal, over its whole width unless @p spec gives
  /// a range.
  [[nodiscard]] auto drivers(NodeSpec const &spec) const
      -> std::optional<std::vector<DriverRow>>;

private:
  NetlistGraph const &graph;

  [[nodiscard]] auto locationOf(NetlistNode const &node) const -> std::string;
  [[nodiscard]] auto nodeRows(std::vector<NetlistNode *> const &nodes,
                              QueryFilters const &filters) const
      -> std::vector<NodeRow>;
};

} // namespace slang::netlist
