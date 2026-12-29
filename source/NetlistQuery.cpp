#include "netlist/NetlistQuery.hpp"

#include "common/Wildcard.hpp"

#include <algorithm>
#include <charconv>
#include <fmt/format.h>

namespace slang::netlist {

namespace {

auto parseInt(std::string_view text) -> std::optional<int32_t> {
  int32_t value = 0;
  auto const *end = text.data() + text.size();
  auto [ptr, ec] = std::from_chars(text.data(), end, value);
  if (ec != std::errc{} || ptr != end) {
    return std::nullopt;
  }
  return value;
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
  if (colon == std::string_view::npos) {
    auto bit = parseInt(inner);
    if (!bit) {
      return whole;
    }
    return {path, DriverBitRange{*bit, *bit}};
  }
  auto hi = parseInt(inner.substr(0, colon));
  auto lo = parseInt(inner.substr(colon + 1));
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

auto describeOperation(Operation const &op) -> std::string {
  return fmt::format("{} ({}, {} {}-bit)", toSymbol(op.op), toString(op.op),
                     op.isSigned ? "signed" : "unsigned", op.width);
}

auto describeNode(NetlistNode const &node) -> std::string {
  switch (node.kind) {
  case NodeKind::Port: {
    auto const &port = node.as<Port>();
    auto const *dir =
        port.isInput() ? "input" : (port.isOutput() ? "output" : "inout");
    return fmt::format("{} port {}", dir, port.hierarchicalPath);
  }
  case NodeKind::Variable:
    return fmt::format("variable {}", node.as<Variable>().hierarchicalPath);
  case NodeKind::State:
    return fmt::format("register {}", node.as<State>().hierarchicalPath);
  case NodeKind::Constant:
    return fmt::format("constant {}", node.as<Constant>().value.toString());
  case NodeKind::Assignment:
    return "assignment";
  case NodeKind::Conditional:
    return "conditional";
  case NodeKind::Case:
    return "case";
  case NodeKind::Operation:
    return fmt::format("operation {}", describeOperation(node.as<Operation>()));
  case NodeKind::Merge:
    return "merge";
  default:
    return "unknown";
  }
}

auto NetlistQuery::locationOf(NetlistNode const &node) const -> std::string {
  auto loc = node.getLocation();
  return loc ? loc->toString(graph.fileTable) : std::string();
}

auto NetlistQuery::nodeRows(std::vector<NetlistNode *> const &nodes,
                            QueryFilters const &filters) const
    -> std::vector<NodeRow> {
  std::vector<NodeRow> rows;
  for (auto const *node : nodes) {
    auto path = node->getHierarchicalPath();
    if (path && filters.matches(*path)) {
      rows.push_back({node, std::string(*path), locationOf(*node)});
    }
  }
  return rows;
}

auto NetlistQuery::registers(QueryFilters const &filters) const
    -> std::vector<NodeRow> {
  std::vector<NetlistNode *> nodes;
  for (auto const &node : graph.filterNodes(NodeKind::State)) {
    nodes.push_back(node.get());
  }
  return nodeRows(nodes, filters);
}

auto NetlistQuery::find(std::string_view pattern,
                        QueryFilters const &filters) const
    -> std::vector<NodeRow> {
  return nodeRows(graph.findNodes(pattern), filters);
}

auto NetlistQuery::findRegex(std::string_view pattern,
                             QueryFilters const &filters) const
    -> std::vector<NodeRow> {
  return nodeRows(graph.findNodesRegex(pattern), filters);
}

auto NetlistQuery::fanOut(std::string_view name,
                          QueryFilters const &filters) const
    -> std::optional<std::vector<NodeRow>> {
  auto *node = graph.lookup(name);
  if (node == nullptr) {
    return std::nullopt;
  }
  return nodeRows(graph.getCombFanOut(*node), filters);
}

auto NetlistQuery::fanIn(std::string_view name,
                         QueryFilters const &filters) const
    -> std::optional<std::vector<NodeRow>> {
  auto *node = graph.lookup(name);
  if (node == nullptr) {
    return std::nullopt;
  }
  return nodeRows(graph.getCombFanIn(*node), filters);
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
                    src.edgeKind, locationOf(*src.source)});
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
                    locationOf(*constant)});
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
  for (auto const &bd : bitDrivers) {
    rows.push_back({bd.bounds, bd.driver, describeNode(*bd.driver),
                    locationOf(*bd.driver)});
  }
  return rows;
}

} // namespace slang::netlist
