#include <nanobind/make_iterator.h>
#include <nanobind/nanobind.h>
#include <nanobind/stl/optional.h>
#include <nanobind/stl/string.h>
#include <nanobind/stl/string_view.h>
#include <nanobind/stl/variant.h>
#include <nanobind/stl/vector.h>

#include "PyAnalysisManager.h"
#include "slang/analysis/AnalysisManager.h"
#include "slang/ast/Compilation.h"

#include "netlist/BuilderOptions.hpp"
#include "netlist/DriverBitRange.hpp"
#include "netlist/NetlistEdge.hpp"
#include "netlist/NetlistGraph.hpp"
#include "netlist/NetlistNode.hpp"
#include "netlist/NetlistPath.hpp"
#include "netlist/NetlistQuery.hpp"
#include "netlist/PathFinder.hpp"
#include "netlist/VisitAll.hpp"

#include <string>
#include <variant>
#include <vector>

using namespace slang;
namespace nb = nanobind;

namespace {

/// Iterator over the nodes of a graph, yielding node references rather than
/// the owning pointers the graph itself holds.
class NodeIterator {
public:
  NodeIterator(netlist::NetlistGraph const &graph, size_t index)
      : graph(&graph), index(index) {}

  auto operator*() const -> netlist::NetlistNode & {
    return graph->getNode(index);
  }

  auto operator++() -> NodeIterator & {
    ++index;
    return *this;
  }

  auto operator==(NodeIterator const &other) const -> bool {
    return index == other.index;
  }

private:
  netlist::NetlistGraph const *graph;
  size_t index;
};

/// A query result row, holding the query so that the graph whose nodes the
/// row refers to stays alive.
template <typename Row> struct QueryRow {
  Row row;
  nb::object query;
};

/// Getter for a field of a query row.
template <typename Row, typename T> auto field(T Row::*member) {
  return [member](QueryRow<Row> const &self) -> T const & {
    return self.row.*member;
  };
}

/// Getter for a node field of a query row.
template <typename Row>
auto nodeField(netlist::NetlistNode const *Row::*member) {
  return [member](QueryRow<Row> const &self) { return self.row.*member; };
}

/// Convert the rows of a query result to a list.
template <typename Row>
auto toRowList(netlist::NetlistQuery const &query, std::vector<Row> rows)
    -> nb::list {
  auto owner = nb::find(&query);
  nb::list list;
  for (auto &row : rows) {
    list.append(nb::cast(QueryRow<Row>{std::move(row), owner}));
  }
  return list;
}

/// As above, or None if the queried node does not exist.
template <typename Row>
auto toRowList(netlist::NetlistQuery const &query,
               std::optional<std::vector<Row>> rows) -> nb::object {
  if (!rows) {
    return nb::none();
  }
  return toRowList(query, std::move(*rows));
}

/// A single-node query argument: a `name[range]` string or a NodeSpec.
using SpecArg = std::variant<std::string, netlist::NodeSpec>;

auto toSpec(SpecArg const &arg) -> netlist::NodeSpec {
  if (auto const *text = std::get_if<std::string>(&arg)) {
    return netlist::NodeSpec::parse(*text);
  }
  return std::get<netlist::NodeSpec>(arg);
}

} // namespace

NB_MODULE(pyslang_netlist, m) {
  m.doc() = "Slang netlist";

  // Import pyslang to make all of Slang's python types available.
  nb::module_::import_("pyslang");

  // ``DriverBitRange`` is returned from ``Port.bounds``, ``Variable.bounds``,
  // and ``NetlistEdge.bounds``. Deriving the binding from pyslang's
  // ``ConstantRange`` inherits its accessors, and works because both
  // extensions share one nanobind runtime.
  nb::class_<netlist::DriverBitRange, ConstantRange>(m, "DriverBitRange")
      .def(nb::init<int32_t, int32_t>(), nb::arg("lower"), nb::arg("upper"))
      .def(
          "__iter__",
          [](netlist::DriverBitRange const &self) {
            return nb::iter(nb::make_tuple(self.lower(), self.upper()));
          },
          "Iterate as (lower, upper) so callers can write "
          "`lo, hi = port.bounds`.")
      .def("__repr__", [](netlist::DriverBitRange const &self) {
        return netlist::toString(self);
      });

  nb::class_<netlist::VisitAll>(m, "VisitAll")
      .def(nb::init<>())
      .def(
          "run",
          [](netlist::VisitAll &self, ast::Compilation &compilation) {
            compilation.getRoot().visit(self);
          },
          nb::arg("compilation"),
          "Force construction of the whole AST by visiting every node. Must "
          "be called before freezing the compilation and building the "
          "netlist, since AST construction is lazy and visiting a previously "
          "unvisited node can mutate the compilation, which is not "
          "threadsafe.")
      .def_prop_ro(
          "count", [](netlist::VisitAll const &self) { return self.count; },
          "Number of value symbols visited.");

  nb::class_<netlist::NetlistGraph>(m, "NetlistGraph")
      .def(nb::init<>())
      .def(
          "lookup",
          [](const netlist::NetlistGraph &self, std::string_view name) {
            return self.lookup(name);
          },
          nb::arg("name"), nb::rv_policy::reference,
          "Lookup a node by hierarchical name.")
      .def(
          "lookup_by_range",
          [](const netlist::NetlistGraph &self, std::string_view name,
             int32_t lower, int32_t upper) {
            return self.lookup(name, netlist::DriverBitRange(lower, upper));
          },
          nb::arg("name"), nb::arg("lower"), nb::arg("upper"),
          nb::rv_policy::reference,
          "Lookup nodes by hierarchical name and bit range overlap.")
      .def("num_nodes", &netlist::NetlistGraph::numNodes,
           "Get the number of nodes in the graph.")
      .def("num_edges", &netlist::NetlistGraph::numEdges,
           "Get the number of edges in the graph.")
      .def(
          "__iter__",
          [](netlist::NetlistGraph &self) {
            return nb::make_iterator<nb::rv_policy::reference>(
                nb::type<netlist::NetlistGraph>(), "NetlistGraphIterator",
                NodeIterator(self, 0), NodeIterator(self, self.numNodes()));
          },
          nb::keep_alive<0, 1>(),
          "Return an iterator over the nodes in the graph.")
      .def(
          "build",
          [](netlist::NetlistGraph &self, ast::Compilation &compilation,
             PyAnalysisManager &analysisManager, bool parallel,
             unsigned numThreads, bool resolveAssignBits,
             bool propCutsAcrossPorts, std::vector<std::string> blackBoxes,
             bool expandOperations) {
            netlist::BuilderOptions const opts{
                .resolveAssignBits = resolveAssignBits,
                .propCutsAcrossPorts = propCutsAcrossPorts,
                .expandOperations = expandOperations,
                .parallel = parallel,
                .numThreads = numThreads,
                .blackBoxes = std::move(blackBoxes)};
            self.build(compilation, *analysisManager.manager, opts);
          },
          nb::arg("compilation"), nb::arg("analysis_manager"),
          nb::arg("parallel") = true, nb::arg("num_threads") = 0,
          nb::arg("resolve_assign_bits") = true,
          nb::arg("prop_cuts_across_ports") = true,
          nb::arg("black_boxes") = std::vector<std::string>{},
          nb::arg("expand_operations") = false,
          "Build the netlist graph from an elaborated compilation. The "
          "caller is responsible for the full setup pipeline first: "
          "(1) elaborate with `Compilation.getAllDiagnostics()`, "
          "(2) run `VisitAll` to force lazy AST construction, "
          "(3) call `Compilation.freeze()`, "
          "(4) run `AnalysisManager.analyze()`, and "
          "(5) call `Compilation.unfreeze()` so the netlist builder can "
          "keep elaborating the AST. "
          "Set `resolve_assign_bits=False` to disable bit-aligned "
          "dependency resolution (on by default). "
          "Set `prop_cuts_across_ports=False` to disable propagation of "
          "concat-induced cut points across module port boundaries (on by "
          "default). "
          "Pass `black_boxes` as a list of glob patterns matched against "
          "each instance's definition name and hierarchical path; matched "
          "instances skip body traversal and record only port-boundary "
          "connectivity. Patterns support `*` (within a path segment), "
          "`**` or `...` (recursive across `.`), and `?` (single char "
          "within a segment). "
          "Set `expand_operations=True` to expand binary, unary and "
          "conditional operators on the right-hand side of an assignment "
          "into `Operation` nodes (off by default).")
      .def(
          "get_drivers",
          [](const netlist::NetlistGraph &self, netlist::NetlistNode &node) {
            nb::list result;
            for (auto *driver : self.getDrivers(node)) {
              result.append(nb::cast(driver, nb::rv_policy::reference));
            }
            return result;
          },
          nb::arg("node"), "Return driver nodes over full bit range.")
      .def(
          "get_drivers",
          [](const netlist::NetlistGraph &self, std::string_view name,
             int32_t lower, int32_t upper) {
            return self.getDrivers(name, netlist::DriverBitRange(lower, upper));
          },
          nb::arg("name"), nb::arg("lower"), nb::arg("upper"),
          nb::rv_policy::reference,
          "Return driver nodes for the symbol over the given bit range.")
      .def("get_comb_fan_out", &netlist::NetlistGraph::getCombFanOut,
           nb::arg("node"), nb::rv_policy::reference,
           "Return all nodes reachable via combinational edges in the "
           "forward direction. Stops at State nodes.")
      .def("get_comb_fan_in", &netlist::NetlistGraph::getCombFanIn,
           nb::arg("node"), nb::rv_policy::reference,
           "Return all nodes that can reach this node via combinational "
           "edges in the backward direction. Stops at State nodes.")
      .def("find_nodes", &netlist::NetlistGraph::findNodes, nb::arg("pattern"),
           nb::rv_policy::reference,
           "Find named nodes matching a glob pattern. Supports `*` "
           "(within a path segment), `**` or `...` (recursive across "
           "`.`), and `?` (single char within a segment).")
      .def("find_nodes_regex", &netlist::NetlistGraph::findNodesRegex,
           nb::arg("pattern"), nb::rv_policy::reference,
           "Find named nodes matching a regex pattern.")
      .def(
          "get_sensitivity",
          [](const netlist::NetlistGraph &self, netlist::NetlistNode &node) {
            nb::list result;
            for (auto const &s : self.getSensitivity(node)) {
              result.append(nb::make_tuple(
                  nb::cast(s.source, nb::rv_policy::reference), s.edgeKind));
            }
            return result;
          },
          nb::arg("node"),
          "Return the clocks gating the given node as a list of "
          "(source_node, edge_kind) tuples. For a State node, lists its own "
          "clocked in-edges; for any other node, the union of sensitivity "
          "over every State reachable by combinational fan-out. Deduplicated "
          "on (source, edge_kind). `edge_kind` is a `pyslang.ast.EdgeKind`.")
      .def("get_constant_drivers", &netlist::NetlistGraph::getConstantDrivers,
           nb::arg("node"), nb::rv_policy::reference,
           "Return the Constant nodes feeding `node` if its combinational "
           "fan-in bottoms out only at Constants (i.e. the sink is tied off "
           "to literal values). Returns an empty list if any non-constant "
           "source reaches `node` (a State node, or an undriven top-level "
           "input Port) or if `node` has no Constant in its fan-in.");

  nb::enum_<netlist::NodeKind>(m, "NodeKind")
      .value("None", netlist::NodeKind::None)
      .value("Port", netlist::NodeKind::Port)
      .value("Variable", netlist::NodeKind::Variable)
      .value("Assignment", netlist::NodeKind::Assignment)
      .value("Conditional", netlist::NodeKind::Conditional)
      .value("Case", netlist::NodeKind::Case)
      .value("Merge", netlist::NodeKind::Merge)
      .value("State", netlist::NodeKind::State)
      .value("Constant", netlist::NodeKind::Constant)
      .value("Operation", netlist::NodeKind::Operation);

  nb::class_<netlist::NetlistNode>(m, "NetlistNode")
      .def_prop_ro("ID",
                   [](netlist::NetlistNode const &self) { return self.ID; })
      .def_prop_ro("kind",
                   [](netlist::NetlistNode const &self) { return self.kind; })
      .def(
          "get_location",
          [](netlist::NetlistNode const &self) -> nb::object {
            auto location = self.getLocation();
            if (!location) {
              return nb::none();
            }
            return nb::make_tuple(location->fileIndex, location->line,
                                  location->column);
          },
          "Return the node's (file_index, line, column), or None if it has "
          "no associated source location.");

  nb::class_<netlist::Port, netlist::NetlistNode>(m, "Port")
      .def_prop_ro("name", [](netlist::Port const &self) { return self.name; })
      .def_prop_ro(
          "path",
          [](netlist::Port const &self) { return self.hierarchicalPath; })
      .def_prop_ro("direction",
                   [](netlist::Port const &self) { return self.direction; })
      .def_prop_ro("bounds",
                   [](netlist::Port const &self) { return self.bounds; })
      .def("is_input", &netlist::Port::isInput)
      .def("is_output", &netlist::Port::isOutput)
      .def("is_driven", &netlist::Port::isDriven,
           "Return True if any other node drives this port.");

  nb::class_<netlist::Variable, netlist::NetlistNode>(m, "Variable")
      .def_prop_ro("name",
                   [](netlist::Variable const &self) { return self.name; })
      .def_prop_ro(
          "path",
          [](netlist::Variable const &self) { return self.hierarchicalPath; })
      .def_prop_ro("bounds",
                   [](netlist::Variable const &self) { return self.bounds; });

  nb::class_<netlist::State, netlist::NetlistNode>(m, "State")
      .def_prop_ro("name", [](netlist::State const &self) { return self.name; })
      .def_prop_ro(
          "path",
          [](netlist::State const &self) { return self.hierarchicalPath; })
      .def_prop_ro("bounds",
                   [](netlist::State const &self) { return self.bounds; });

  nb::class_<netlist::Assignment, netlist::NetlistNode>(m, "Assignment");

  nb::class_<netlist::Conditional, netlist::NetlistNode>(m, "Conditional");

  nb::class_<netlist::Case, netlist::NetlistNode>(m, "Case");

  nb::class_<netlist::Merge, netlist::NetlistNode>(m, "Merge");

  nb::class_<netlist::Constant, netlist::NetlistNode>(m, "Constant")
      .def_prop_ro("width",
                   [](netlist::Constant const &self) { return self.width; })
      .def_prop_ro("value", [](netlist::Constant const &self) {
        return self.value.toString();
      });

  nb::class_<netlist::Operation, netlist::NetlistNode>(m, "Operation")
      .def_prop_ro(
          "op",
          [](netlist::Operation const &self) {
            return std::string(netlist::toSymbol(self.op));
          },
          "The SystemVerilog operator token, e.g. `&`. Ambiguous between "
          "operators sharing a token, such as bitwise and reduction AND; "
          "use `op_kind` to tell them apart.")
      .def_prop_ro(
          "op_kind",
          [](netlist::Operation const &self) {
            return std::string(netlist::toString(self.op));
          },
          "The operator's unique name, e.g. `BitwiseAnd`, as used in the "
          "serialised graph format.")
      .def_prop_ro(
          "width", [](netlist::Operation const &self) { return self.width; },
          "Bit width of the operator's result.")
      .def_prop_ro(
          "is_signed",
          [](netlist::Operation const &self) { return self.isSigned; },
          "Whether the operator's result is signed.");

  nb::class_<netlist::NetlistEdge>(m, "NetlistEdge")
      .def(nb::init<netlist::NetlistNode &, netlist::NetlistNode &>())
      .def_prop_ro("symbol_name",
                   [](const netlist::NetlistEdge &self) {
                     return self.getSymbol() != nullptr ? self.getSymbol()->name
                                                        : std::string{};
                   })
      .def_prop_ro("symbol_path",
                   [](const netlist::NetlistEdge &self) {
                     return self.getSymbol() != nullptr
                                ? self.getSymbol()->hierarchicalPath
                                : std::string{};
                   })
      .def_prop_ro(
          "bounds",
          [](const netlist::NetlistEdge &self) { return self.getBounds(); })
      .def_prop_ro("disabled", [](const netlist::NetlistEdge &self) {
        return self.isDisabled();
      });

  nb::class_<netlist::NetlistPath>(m, "NetlistPath")
      .def(nb::init<>())
      .def(nb::init<netlist::NetlistPath::NodeListType>())
      .def("size", &netlist::NetlistPath::size)
      .def("empty", &netlist::NetlistPath::empty)
      .def("front", &netlist::NetlistPath::front, nb::rv_policy::reference)
      .def("back", &netlist::NetlistPath::back, nb::rv_policy::reference)
      .def(
          "__getitem__",
          [](const netlist::NetlistPath &self, size_t i) { return self[i]; },
          nb::rv_policy::reference)
      .def("__len__", &netlist::NetlistPath::size)
      .def(
          "__iter__",
          [](const netlist::NetlistPath &self) {
            return nb::make_iterator<nb::rv_policy::reference>(
                nb::type<netlist::NetlistPath>(), "NetlistPathIterator",
                self.begin(), self.end());
          },
          nb::keep_alive<0, 1>());

  nb::class_<netlist::PathFinder>(m, "PathFinder")
      .def(nb::init<>())
      .def("find", &netlist::PathFinder::find, nb::arg("start_node"),
           nb::arg("end_node"),
           "Find a path between two nodes in the netlist and return a "
           "NetlistPath.")
      .def("find_comb", &netlist::PathFinder::findComb, nb::arg("start_node"),
           nb::arg("end_node"),
           "Find a combinatorial path between two nodes that does not pass "
           "through State nodes. Return an empty NetlistPath if no "
           "combinatorial path exists.");

  m.def("describe_node", &netlist::describeNode, nb::arg("node"),
        "Return a human-readable description of a node, naming its kind and, "
        "where it has one, its hierarchical path or value.");

  m.def("describe_operation", &netlist::describeOperation, nb::arg("op"),
        "Return a human-readable description of an `Operation` node: its "
        "symbol and kind, followed by the signedness and width of its "
        "result.");

  nb::class_<netlist::NodeSpec>(m, "NodeSpec")
      .def(
          "__init__",
          [](netlist::NodeSpec *self, std::string path,
             std::optional<netlist::DriverBitRange> range) {
            new (self) netlist::NodeSpec{std::move(path), range};
          },
          nb::arg("path"), nb::arg("range") = nb::none())
      .def_rw("path", &netlist::NodeSpec::path, "Hierarchical node name.")
      .def_rw("range", &netlist::NodeSpec::range,
              "Bit range, or None for the whole signal.")
      .def_static("parse", &netlist::NodeSpec::parse, nb::arg("spec"),
                  "Parse `name[hi:lo]` or `name[bit]` into a name and a bit "
                  "range. A trailing bracketed expression that is not a "
                  "range is kept as part of the name.");

  nb::class_<netlist::QueryFilters>(m, "QueryFilters")
      .def(
          "__init__",
          [](netlist::QueryFilters *self, std::vector<std::string> scopes,
             std::vector<std::string> names) {
            new (self)
                netlist::QueryFilters{std::move(scopes), std::move(names)};
          },
          nb::arg("scopes") = std::vector<std::string>{},
          nb::arg("names") = std::vector<std::string>{},
          "Filters restricting a listing query by hierarchical path. A path "
          "passes if it is in or below a path matching one of the `scopes` "
          "globs, and matches one of the `names` globs. An empty list places "
          "no restriction.")
      .def_rw("scopes", &netlist::QueryFilters::scopes,
              "Glob patterns, or literal paths, whose subtrees are kept.")
      .def_rw("names", &netlist::QueryFilters::names,
              "Glob patterns, with the same syntax as `find_nodes`.")
      .def("matches", &netlist::QueryFilters::matches, nb::arg("path"),
           "Return True if `path` passes the filters.");

  using NodeRow = QueryRow<netlist::NodeRow>;
  nb::class_<NodeRow>(m, "NodeRow", "A named node and where it is declared.")
      .def_prop_ro("node", nodeField(&netlist::NodeRow::node),
                   nb::rv_policy::reference)
      .def_prop_ro("name", field(&netlist::NodeRow::name))
      .def_prop_ro("location", field(&netlist::NodeRow::location),
                   "Formatted source location, or empty if the node has none.");

  using SensitivityRow = QueryRow<netlist::SensitivityRow>;
  nb::class_<SensitivityRow>(m, "SensitivityRow",
                             "A clock or reset gating a queried node.")
      .def_prop_ro("source", nodeField(&netlist::SensitivityRow::source),
                   nb::rv_policy::reference)
      .def_prop_ro("name", field(&netlist::SensitivityRow::name))
      .def_prop_ro("edge", field(&netlist::SensitivityRow::edge),
                   "The `pyslang.ast.EdgeKind` of the gating edge.")
      .def_prop_ro(
          "location", field(&netlist::SensitivityRow::location),
          "Formatted source location, or empty if the source has none.");

  using ConstantRow = QueryRow<netlist::ConstantRow>;
  nb::class_<ConstantRow>(m, "ConstantRow",
                          "A constant value driving a queried node.")
      .def_prop_ro("node", nodeField(&netlist::ConstantRow::node),
                   nb::rv_policy::reference)
      .def_prop_ro("value", field(&netlist::ConstantRow::value))
      .def_prop_ro(
          "location", field(&netlist::ConstantRow::location),
          "Formatted source location, or empty if the constant has none.");

  using DriverRow = QueryRow<netlist::DriverRow>;
  nb::class_<DriverRow>(m, "DriverRow",
                        "A driver of a range of bits of a queried signal.")
      .def_prop_ro("bounds", field(&netlist::DriverRow::bounds))
      .def_prop_ro("driver", nodeField(&netlist::DriverRow::driver),
                   nb::rv_policy::reference)
      .def_prop_ro("description", field(&netlist::DriverRow::description),
                   "Human-readable description of the driver.")
      .def_prop_ro(
          "location", field(&netlist::DriverRow::location),
          "Formatted source location, or empty if the driver has none.");

  nb::class_<netlist::NetlistQuery>(
      m, "NetlistQuery",
      "Queries over a netlist that return structured rows. A single-node "
      "query takes an exact path with an optional bit range, as a "
      "`name[hi:lo]` string or a `NodeSpec`, and combines its results over "
      "every node with that path whose bits overlap the range. It returns "
      "None if there is no such node.")
      .def(nb::init<netlist::NetlistGraph const &>(), nb::arg("graph"),
           nb::keep_alive<1, 2>())
      .def(
          "registers",
          [](netlist::NetlistQuery const &self,
             netlist::QueryFilters const &filters) {
            return toRowList(self, self.registers(filters));
          },
          nb::kw_only(), nb::arg("filters") = netlist::QueryFilters{},
          "Every register in the design.")
      .def(
          "find",
          [](netlist::NetlistQuery const &self, std::string_view pattern,
             netlist::QueryFilters const &filters) {
            return toRowList(self, self.find(pattern, filters));
          },
          nb::arg("pattern"), nb::kw_only(),
          nb::arg("filters") = netlist::QueryFilters{},
          "Named nodes whose path matches the glob `pattern`.")
      .def(
          "find_regex",
          [](netlist::NetlistQuery const &self, std::string_view pattern,
             netlist::QueryFilters const &filters) {
            return toRowList(self, self.findRegex(pattern, filters));
          },
          nb::arg("pattern"), nb::kw_only(),
          nb::arg("filters") = netlist::QueryFilters{},
          "Named nodes whose path matches the regex `pattern`.")
      .def(
          "fan_out",
          [](netlist::NetlistQuery const &self, SpecArg const &name,
             netlist::QueryFilters const &filters) {
            return toRowList(self, self.fanOut(toSpec(name), filters));
          },
          nb::arg("name"), nb::kw_only(),
          nb::arg("filters") = netlist::QueryFilters{},
          "Named nodes in the combinational fan-out of `name`.")
      .def(
          "fan_in",
          [](netlist::NetlistQuery const &self, SpecArg const &name,
             netlist::QueryFilters const &filters) {
            return toRowList(self, self.fanIn(toSpec(name), filters));
          },
          nb::arg("name"), nb::kw_only(),
          nb::arg("filters") = netlist::QueryFilters{},
          "Named nodes in the combinational fan-in of `name`.")
      .def(
          "sensitivity",
          [](netlist::NetlistQuery const &self, SpecArg const &name,
             netlist::QueryFilters const &filters) {
            return toRowList(self, self.sensitivity(toSpec(name), filters));
          },
          nb::arg("name"), nb::kw_only(),
          nb::arg("filters") = netlist::QueryFilters{},
          "Clocks and resets gating `name`.")
      .def(
          "constant_drivers",
          [](netlist::NetlistQuery const &self, SpecArg const &name) {
            return toRowList(self, self.constantDrivers(toSpec(name)));
          },
          nb::arg("name"),
          "Constants driving `name`, if every node it resolves to is tied "
          "off.")
      .def(
          "drivers",
          [](netlist::NetlistQuery const &self, SpecArg const &spec) {
            return toRowList(self, self.drivers(toSpec(spec)));
          },
          nb::arg("spec"),
          "Per-bit drivers of a signal, over its whole width unless `spec` "
          "gives a range.");
}
