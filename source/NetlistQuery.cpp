#include "netlist/NetlistQuery.hpp"

#include "common/Wildcard.hpp"
#include "slang/util/String.h"

#include <algorithm>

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

auto NetlistQuery::fanOut(std::string_view name,
                          QueryFilters const &filters) const
    -> std::optional<std::vector<NodeRow>> {
  auto *node = graph.lookup(name);
  if (node == nullptr) {
    return std::nullopt;
  }
  return nodeRows(graph, graph.getCombFanOut(*node), filters);
}

auto NetlistQuery::fanIn(std::string_view name,
                         QueryFilters const &filters) const
    -> std::optional<std::vector<NodeRow>> {
  auto *node = graph.lookup(name);
  if (node == nullptr) {
    return std::nullopt;
  }
  return nodeRows(graph, graph.getCombFanIn(*node), filters);
}

auto NetlistQuery::sensitivity(std::string_view name,
                               QueryFilters const &filters) const
    -> std::optional<std::vector<SensitivityRow>> {
  auto nodes = graph.findNodes(name);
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

auto NetlistQuery::constantDrivers(std::string_view name) const
    -> std::optional<std::vector<ConstantRow>> {
  auto *node = graph.lookup(name);
  if (node == nullptr) {
    return std::nullopt;
  }
  std::vector<ConstantRow> rows;
  for (auto const *constant : graph.getConstantDrivers(*node)) {
    rows.push_back({constant, constant->as<Constant>().value.toString(),
                    locationOf(graph, *constant)});
  }
  return rows;
}

auto NetlistQuery::drivers(NodeSpec const &spec) const
    -> std::optional<std::vector<DriverRow>> {
  if (graph.lookup(spec.path) == nullptr) {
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
