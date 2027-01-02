#include "netlist/NetlistQuery.hpp"

#include "common/Wildcard.hpp"
#include "slang/util/String.h"

#include <algorithm>
#include <unordered_set>

namespace slang::netlist {

namespace {

/// Parse @p text as a decimal integer, failing unless all of it is consumed.
auto parseInt(std::string_view text) -> std::optional<int32_t> {
  size_t pos = 0;
  auto value = strToInt(text, &pos);
  if (!value || pos != text.size()) {
    return std::nullopt;
  }
  return value;
}

auto locationOf(NetlistGraph const &graph, NetlistNode const &node)
    -> std::string {
  auto loc = node.getLocation();
  return loc ? loc->toString(graph.fileTable) : std::string();
}

/// Rows for the named nodes in @p nodes that pass @p filters.
auto nodeRows(NetlistGraph const &graph, auto &&nodes,
              QueryFilters const &filters) -> std::vector<NodeRow> {
  std::vector<NodeRow> rows;
  for (auto const &node : nodes) {
    auto path = node->getHierarchicalPath();
    if (path && filters.matches(*path)) {
      rows.push_back({&*node, std::string(*path), locationOf(graph, *node)});
    }
  }
  return rows;
}

/// The union of the nodes @p query returns for each of @p nodes, in
/// first-seen order.
auto combine(std::vector<NetlistNode *> const &nodes, auto &&query)
    -> std::vector<NetlistNode *> {
  std::vector<NetlistNode *> result;
  std::unordered_set<NetlistNode const *> seen;
  for (auto *node : nodes) {
    for (auto *value : query(*node)) {
      if (seen.insert(value).second) {
        result.push_back(value);
      }
    }
  }
  return result;
}

} // namespace

auto NodeSpec::parse(std::string_view spec) -> NodeSpec {
  NodeSpec whole{std::string(spec), std::nullopt};
  if (spec.empty() || spec.back() != ']') {
    return whole;
  }
  auto open = spec.rfind('[');
  if (open == std::string_view::npos) {
    return whole;
  }
  auto inner = spec.substr(open + 1, spec.size() - open - 2);
  auto path = std::string(spec.substr(0, open));
  auto colon = inner.find(':');
  auto hi = parseInt(inner.substr(0, colon));
  auto lo =
      colon == std::string_view::npos ? hi : parseInt(inner.substr(colon + 1));
  if (!hi || !lo) {
    return whole;
  }
  return {path, DriverBitRange{*hi, *lo}};
}

auto QueryFilters::matches(std::string_view path) const -> bool {
  if (!scopes.empty() && std::ranges::none_of(scopes, [&](auto const &scope) {
        return pathInScope(path, scope);
      })) {
    return false;
  }
  if (!names.empty()) {
    std::string subject(path);
    if (std::ranges::none_of(names, [&](auto const &pattern) {
          return wildcardMatch(subject.c_str(), pattern.c_str());
        })) {
      return false;
    }
  }
  return true;
}

auto NetlistQuery::registers(QueryFilters const &filters) const
    -> std::vector<NodeRow> {
  return nodeRows(graph, graph.filterNodes(NodeKind::State), filters);
}

auto NetlistQuery::find(std::string_view pattern,
                        QueryFilters const &filters) const
    -> std::vector<NodeRow> {
  return nodeRows(graph, graph.findNodes(pattern), filters);
}

auto NetlistQuery::findRegex(std::string_view pattern,
                             QueryFilters const &filters) const
    -> std::vector<NodeRow> {
  return nodeRows(graph, graph.findNodesRegex(pattern), filters);
}

auto NetlistQuery::resolve(NodeSpec const &spec) const
    -> std::vector<NetlistNode *> {
  return spec.range ? graph.lookup(spec.path, *spec.range)
                    : graph.lookupAll(spec.path);
}

auto NetlistQuery::fanOut(NodeSpec const &spec,
                          QueryFilters const &filters) const
    -> std::optional<std::vector<NodeRow>> {
  return coneRows(spec, filters, &NetlistGraph::getCombFanOut);
}

auto NetlistQuery::fanIn(NodeSpec const &spec,
                         QueryFilters const &filters) const
    -> std::optional<std::vector<NodeRow>> {
  return coneRows(spec, filters, &NetlistGraph::getCombFanIn);
}

auto NetlistQuery::coneRows(NodeSpec const &spec, QueryFilters const &filters,
                            Cone cone) const
    -> std::optional<std::vector<NodeRow>> {
  auto nodes = resolve(spec);
  if (nodes.empty()) {
    return std::nullopt;
  }
  return nodeRows(
      graph,
      combine(nodes, [&](NetlistNode &node) { return (graph.*cone)(node); }),
      filters);
}

auto NetlistQuery::sensitivity(NodeSpec const &spec,
                               QueryFilters const &filters) const
    -> std::optional<std::vector<SensitivityRow>> {
  auto nodes = resolve(spec);
  if (nodes.empty()) {
    return std::nullopt;
  }
  std::vector<NetlistGraph::SensitivitySource> sources;
  for (auto *node : nodes) {
    for (auto const &src : graph.getSensitivity(*node)) {
      if (std::ranges::find(sources, src) == sources.end()) {
        sources.push_back(src);
      }
    }
  }
  std::vector<SensitivityRow> rows;
  for (auto const &src : sources) {
    auto path = src.source->getHierarchicalPath();
    if (!filters.matches(path.value_or(""))) {
      continue;
    }
    rows.push_back({src.source, std::string(path.value_or("(unnamed)")),
                    src.edgeKind, locationOf(graph, *src.source)});
  }
  return rows;
}

auto NetlistQuery::constantDrivers(NodeSpec const &spec) const
    -> std::optional<std::vector<ConstantRow>> {
  auto nodes = resolve(spec);
  if (nodes.empty()) {
    return std::nullopt;
  }
  // A signal is tied off only if every node it resolves to is.
  std::vector<NetlistNode *> constants;
  std::unordered_set<NetlistNode const *> seen;
  for (auto *node : nodes) {
    auto drivers = graph.getConstantDrivers(*node);
    if (drivers.empty()) {
      return std::vector<ConstantRow>{};
    }
    for (auto *constant : drivers) {
      if (seen.insert(constant).second) {
        constants.push_back(constant);
      }
    }
  }
  std::vector<ConstantRow> rows;
  for (auto const *constant : constants) {
    rows.push_back({constant, constant->as<Constant>().value.toString(),
                    locationOf(graph, *constant)});
  }
  return rows;
}

auto NetlistQuery::drivers(NodeSpec const &spec) const
    -> std::optional<std::vector<DriverRow>> {
  if (resolve(spec).empty()) {
    return std::nullopt;
  }
  auto bitDrivers = spec.range ? graph.getBitDrivers(spec.path, *spec.range)
                               : graph.getBitDrivers(spec.path);
  std::vector<DriverRow> rows;
  rows.reserve(bitDrivers.size());
  for (auto const &bd : bitDrivers) {
    rows.push_back({bd.bounds, bd.driver, describeNode(*bd.driver),
                    locationOf(graph, *bd.driver)});
  }
  return rows;
}

} // namespace slang::netlist
