import gc
import json
import os
import subprocess
import tempfile
import unittest

import pyslang
import pyslang_netlist
import test_netlistgraph

DESIGN = """
module sub(input logic clk, input logic rst, input logic [3:0] d,
           output logic [3:0] q);
  always_ff @(posedge clk or posedge rst)
    if (rst) q <= 0;
    else q <= d;
endmodule

module top(input logic clk, input logic rst, input logic [3:0] a,
           input logic [3:0] b, output logic [3:0] q0, output logic [3:0] q1,
           output logic [7:0] y, output logic t);
  sub u0(.clk, .rst, .d(a), .q(q0));
  sub u1(.clk, .rst, .d(b), .q(q1));
  assign y = {a, b};
  assign t = 1'b0;
endmodule
"""

# The slang-netlist binary, when the tests run from the build tree.
SLANG_NETLIST = os.environ.get("SLANG_NETLIST")


def node_rows(rows):
    """
    Convert node-listing rows to the objects slang-netlist emits as JSON.
    """
    return [{"name": r.name, "location": r.location} for r in rows]


class TestNetlistQuery(unittest.TestCase):

    @classmethod
    def setUpClass(cls):
        cls.tmpdir = tempfile.TemporaryDirectory()
        cls.path = os.path.join(cls.tmpdir.name, "design.sv")
        with open(cls.path, "w") as f:
            f.write(DESIGN)

        cls.design = test_netlistgraph.NetlistGraphTest(path=cls.path)
        cls.query = pyslang_netlist.NetlistQuery(cls.design.graph)

    @classmethod
    def tearDownClass(cls):
        cls.tmpdir.cleanup()

    def assertMatchesCli(self, rows, *args):
        """
        Check that @p rows equal slang-netlist's JSON output for @p args.
        Skipped when the binary is not available.
        """
        if SLANG_NETLIST is None:
            return
        result = subprocess.run(
            [SLANG_NETLIST, self.path, "--format", "json", *args],
            capture_output=True,
            text=True,
            check=True,
        )
        self.assertEqual(rows, json.loads(result.stdout))

    def test_registers_filtered(self):
        filters = pyslang_netlist.QueryFilters(scopes=["top.u1"])
        rows = self.query.registers(filters=filters)
        self.assertEqual([r.name for r in rows], ["top.u1.q"])
        self.assertIsInstance(rows[0].node, pyslang_netlist.State)
        self.assertMatchesCli(
            node_rows(rows), "--report-registers", "--scope", "top.u1"
        )

    def test_find(self):
        filters = pyslang_netlist.QueryFilters(names=["*.q*"])
        rows = self.query.find("top.*", filters=filters)
        names = [r.name for r in rows]
        self.assertIn("top.q0", names)
        self.assertNotIn("top.a", names)
        self.assertMatchesCli(node_rows(rows), "--find", "top.*", "--name", "*.q*")

    def test_find_regex(self):
        rows = self.query.find_regex(r"top\.u0\..*")
        self.assertTrue(rows)
        self.assertTrue(all(r.name.startswith("top.u0.") for r in rows))
        self.assertMatchesCli(node_rows(rows), "--find-regex", r"top\.u0\..*")

    def test_fan_out(self):
        rows = self.query.fan_out("top.a")
        self.assertIn("top.y", [r.name for r in rows])
        self.assertMatchesCli(node_rows(rows), "--fan-out", "top.a")

    def test_fan_in_filtered(self):
        filters = pyslang_netlist.QueryFilters(scopes=["top"], names=["top.a"])
        rows = self.query.fan_in("top.y", filters=filters)
        self.assertEqual([r.name for r in rows], ["top.a"])
        self.assertMatchesCli(
            node_rows(rows), "--fan-in", "top.y", "--scope", "top", "--name", "top.a"
        )

    def test_sensitivity(self):
        rows = self.query.sensitivity("top.u0.q")
        self.assertEqual(
            {(r.name, r.edge) for r in rows},
            {
                ("top.u0.clk", pyslang.ast.EdgeKind.PosEdge),
                ("top.u0.rst", pyslang.ast.EdgeKind.PosEdge),
            },
        )
        self.assertMatchesCli(
            [
                {"name": r.name, "edge": r.edge.name, "location": r.location}
                for r in rows
            ],
            "--sensitivity",
            "top.u0.q",
        )

    def test_single_node_range(self):
        # A `name[range]` string and a NodeSpec name the same nodes.
        rows = self.query.fan_in("top.y[7:4]")
        self.assertIn("top.a", [r.name for r in rows])
        spec = pyslang_netlist.NodeSpec.parse("top.y[7:4]")
        self.assertEqual(node_rows(self.query.fan_in(spec)), node_rows(rows))
        self.assertMatchesCli(node_rows(rows), "--fan-in", "top.y[7:4]")

    def test_sensitivity_exact_name(self):
        self.assertIsNone(self.query.sensitivity("top.u*.q"))

    def test_constant_drivers(self):
        rows = self.query.constant_drivers("top.t")
        self.assertEqual(len(rows), 1)
        self.assertIsInstance(rows[0].node, pyslang_netlist.Constant)
        self.assertEqual(rows[0].value, rows[0].node.value)
        self.assertMatchesCli(
            [{"value": r.value, "location": r.location} for r in rows],
            "--constant-drivers",
            "top.t",
        )

    def test_drivers_range(self):
        spec = pyslang_netlist.NodeSpec.parse("top.y[7:4]")
        self.assertEqual(spec.path, "top.y")
        self.assertEqual(tuple(spec.range), (4, 7))
        rows = self.query.drivers(spec)
        self.assertTrue(rows)
        for r in rows:
            lo, hi = r.bounds
            self.assertGreaterEqual(lo, 4)
            self.assertLessEqual(hi, 7)
            self.assertEqual(r.description, pyslang_netlist.describe_node(r.driver))
        self.assertMatchesCli(
            [
                {
                    "bits": repr(r.bounds),
                    "driver": r.description,
                    "location": r.location,
                }
                for r in rows
            ],
            "--drivers",
            "top.y[7:4]",
        )

    def test_missing_node_returns_none(self):
        self.assertIsNone(self.query.fan_out("top.missing"))
        self.assertIsNone(self.query.fan_in("top.missing"))
        self.assertIsNone(self.query.sensitivity("top.missing"))
        self.assertIsNone(self.query.constant_drivers("top.missing"))
        self.assertIsNone(self.query.drivers(pyslang_netlist.NodeSpec("top.missing")))

    def test_node_spec(self):
        whole = pyslang_netlist.NodeSpec.parse("top.y")
        self.assertEqual(whole.path, "top.y")
        self.assertIsNone(whole.range)
        bit = pyslang_netlist.NodeSpec.parse("top.y[3]")
        self.assertEqual(tuple(bit.range), (3, 3))
        self.assertIsNone(pyslang_netlist.NodeSpec.parse("top.y[i]").range)

    def test_query_filters_matches(self):
        filters = pyslang_netlist.QueryFilters(scopes=["top.u0"])
        self.assertTrue(filters.matches("top.u0.q"))
        self.assertFalse(filters.matches("top.u1.q"))

    def test_registers_glob_scope(self):
        filters = pyslang_netlist.QueryFilters(scopes=["*.u1"])
        self.assertTrue(filters.matches("top.u1.q"))
        self.assertFalse(filters.matches("top.u0.q"))
        rows = self.query.registers(filters=filters)
        self.assertEqual([r.name for r in rows], ["top.u1.q"])
        self.assertMatchesCli(node_rows(rows), "--report-registers", "--scope", "*.u1")

    def test_describe_operation(self):
        test = test_netlistgraph.NetlistGraphTest(
            "module m(input logic [7:0] a, input logic [7:0] b,"
            "         output logic [7:0] y);"
            "  assign y = a + b;"
            "endmodule",
            expand_operations=True,
        )
        ops = [n for n in test.graph if n.kind == pyslang_netlist.NodeKind.Operation]
        self.assertEqual(len(ops), 1)
        description = pyslang_netlist.describe_operation(ops[0])
        self.assertIn(ops[0].op, description)
        self.assertEqual(
            pyslang_netlist.describe_node(ops[0]), f"operation {description}"
        )

    def test_query_keeps_graph_alive(self):
        test = test_netlistgraph.NetlistGraphTest(
            "module m(input logic clk, input logic d);"
            "  logic r; always_ff @(posedge clk) r <= d;"
            "endmodule"
        )
        query = pyslang_netlist.NetlistQuery(test.graph)
        test.graph = None
        self.assertEqual([r.name for r in query.registers()], ["m.r"])

    def test_rows_keep_graph_alive(self):
        test = test_netlistgraph.NetlistGraphTest(
            "module m(input logic clk, input logic d);"
            "  logic r; always_ff @(posedge clk) r <= d;"
            "endmodule"
        )
        rows = pyslang_netlist.NetlistQuery(test.graph).registers()
        test.graph = None
        gc.collect()
        self.assertEqual(rows[0].node.name, "r")


if __name__ == "__main__":
    unittest.main()
