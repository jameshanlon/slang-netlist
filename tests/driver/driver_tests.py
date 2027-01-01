import contextlib
import json
import os
import re
import subprocess
import sys
import tempfile
import unittest

from utilities import fuzzy_compare_strings

FANOUT_SV = """\
module m(input logic a, output logic x, output logic y);
  assign x = a;
  assign y = a;
endmodule
"""

FANIN_SV = """\
module m(input logic a, input logic b, output logic y);
  assign y = a + b;
endmodule
"""

SENS_SV = """\
module m(input logic clk, input logic rst_n,
         input logic d, output logic q);
  always_ff @(posedge clk or negedge rst_n)
    if (!rst_n) q <= 1'b0;
    else q <= d;
endmodule
"""

CONST_SV = """\
module m(input logic a, output logic [3:0] y,
         output logic w);
  assign y = 4'hA;
  assign w = a;
endmodule
"""

EXPAND_OPS_SV = """\
module m(input logic [7:0] a, input logic [7:0] b, input logic [7:0] c,
         output logic [7:0] y);
  assign y = (a & b) | c;
endmodule
"""

DOT_SCOPE_SV = """\
module m(input logic a, input logic b, output logic x, output logic y);
  assign x = a;
  assign y = b;
endmodule
"""

SENS_SIMPLE_SV = """\
module m(input logic clk, input logic d, output logic q);
  always_ff @(posedge clk) q <= d;
endmodule
"""

CONST_SIMPLE_SV = """\
module m(output logic [3:0] y);
  assign y = 4'hA;
endmodule
"""

DRIVERS_SV = """\
module m(input logic [3:0] a, input logic [3:0] b, output logic [3:0] y);
  assign y[1:0] = a[1:0];
  assign y[3:2] = b[1:0];
endmodule
"""

# Two instances of the same submodule (cpu and cpu2) so scope-boundary tests
# can distinguish top.cpu from top.cpu2.
FILTER_SV = """\
module sub(input logic clk, input logic d, output logic q);
  logic r;
  always_ff @(posedge clk) r <= d;
  assign q = r;
endmodule
module top(input logic clk, input logic d,
           output logic q1, output logic q2);
  sub cpu(.clk, .d, .q(q1));
  sub cpu2(.clk, .d, .q(q2));
endmodule
"""

# The concatenated actual splits the formal sub.p into one node per operand.
SPLIT_SV = """\
module sub(input logic [3:0] p, output logic [3:0] q);
  assign q = p;
endmodule
module top(input logic [1:0] a, input logic [1:0] b, output logic [3:0] y);
  sub s(.p({a, b}), .q(y));
endmodule
"""


class DriverTests(unittest.TestCase):
    executable = ...

    def run_tool(self, *args, source=None, check=True):
        """Invoke slang-netlist with the given arguments.

        If source is given, write it to a temporary .sv file and pass its
        path as the first argument. Assert a zero exit status unless
        check is False. Return the CompletedProcess.
        """
        with contextlib.ExitStack() as stack:
            if source is not None:
                sv = tempfile.NamedTemporaryFile(suffix=".sv", mode="w", delete=False)
                stack.callback(os.unlink, sv.name)
                sv.write(source)
                sv.close()
                args = (sv.name, *args)
            result = subprocess.run(
                [self.executable, *args], capture_output=True, text=True
            )
        if check:
            self.assertEqual(result.returncode, 0, result.stderr)
        return result

    def assert_fails(self, *args):
        """Assert the tool exits non-zero for the given arguments."""
        self.assertNotEqual(self.run_tool(*args, check=False).returncode, 0)

    @staticmethod
    @contextlib.contextmanager
    def temp_path(suffix):
        """Yield a temporary file path, removed on exit."""
        f = tempfile.NamedTemporaryFile(suffix=suffix, delete=False)
        f.close()
        try:
            yield f.name
        finally:
            os.unlink(f.name)

    @staticmethod
    def _canonical_netlist(netlist):
        """
        Renumber node IDs by position so that two netlists compare equal
        regardless of how IDs happened to be allocated.
        """
        ordinals = {}
        for ordinal, node in enumerate(netlist["nodes"]):
            ordinals[node["id"]] = ordinal
            node["id"] = ordinal
        for edge in netlist["edges"]:
            edge["source"] = ordinals[edge["source"]]
            edge["target"] = ordinals[edge["target"]]
        return netlist

    @staticmethod
    def _parse_stats(stdout):
        """Extract and parse the JSON stats line from stdout."""
        for line in stdout.splitlines():
            line = line.strip()
            if line.startswith("{") and "time_seconds" in line:
                return json.loads(line)
        return None

    def test_help(self):
        self.assertIn("USAGE:", self.run_tool("--help").stdout)

    def test_version(self):
        self.assertRegex(
            self.run_tool("--version").stdout,
            rf"^slang-netlist version {re.escape(os.environ['PROJECT_VERSION'])}\b",
        )

    def test_rca_path(self):
        r = self.run_tool(
            "rca.sv", "--from", "rca.i_op0", "--to", "rca.o_sum", "--no-colours"
        )
        # The exact path found depends on node ordering, which is
        # non-deterministic with parallel DFA execution. Verify that a valid
        # path was found by checking the start, end, and key intermediate
        # elements.
        self.assertIn("note: input port i_op0", r.stdout)
        self.assertIn("note: output port o_sum", r.stdout)
        self.assertIn("note: assignment", r.stdout)
        self.assertIn("rca.sum_q", r.stdout)
        self.assertIn("rca.o_sum", r.stdout)

    def test_rca_registers(self):
        r = self.run_tool("rca.sv", "--report-registers")
        self.assertTrue(
            fuzzy_compare_strings(
                """
Name       Location
rca.sum_q  rca.sv:12:23
rca.co_q   rca.sv:13:23
""",
                r.stdout,
            )
        )

    def test_comb_loop(self):
        r = self.run_tool("comb-loop.sv", "--comb-loops", "--no-colours")
        self.assertTrue(
            fuzzy_compare_strings(
                """
Combinational loop detected:

comb-loop.sv:3:16: note: input port x
module t(input x, output y);
               ^
comb-loop.sv:3:16: note: value m.t.x[0]
module t(input x, output y);
               ^
comb-loop.sv:4:10: note: assignment
  assign y = x;
         ^
comb-loop.sv:3:26: note: value m.t.y[0]
module t(input x, output y);
                         ^
comb-loop.sv:3:26: note: output port y
module t(input x, output y);
                         ^
comb-loop.sv:8:11: note: value m.b[0]
  wire a, b;
          ^
comb-loop.sv:10:10: note: assignment
  assign a = b;
         ^
""",
                r.stdout,
            )
        )

    def test_no_comb_loop(self):
        r = self.run_tool("rca.sv", "--comb-loops", "--no-colours")
        self.assertIn("No combinational loops detected in the design.", r.stdout)

    def test_save_netlist(self):
        with self.temp_path(".json") as netlist:
            self.run_tool("rca.sv", "--save-netlist", netlist)
            with open(netlist) as f:
                data = json.load(f)
        self.assertEqual(data["version"], 4)
        self.assertIn("fileTable", data)
        self.assertIn("nodes", data)
        self.assertIn("edges", data)
        self.assertGreater(len(data["nodes"]), 0)
        self.assertGreater(len(data["edges"]), 0)

    def test_load_netlist_path(self):
        with self.temp_path(".json") as netlist:
            self.run_tool("rca.sv", "--save-netlist", netlist)
            r = self.run_tool(
                "--load-netlist", netlist, "--from", "rca.i_op0", "--to", "rca.o_sum"
            )
        self.assertIn("input port i_op0", r.stdout)
        self.assertIn("output port o_sum", r.stdout)

    def test_load_netlist_comb_loops(self):
        with self.temp_path(".json") as netlist:
            self.run_tool("comb-loop.sv", "--save-netlist", netlist)
            r = self.run_tool("--load-netlist", netlist, "--comb-loops")
        self.assertIn("Combinational loop detected:", r.stdout)

    def test_load_netlist_registers(self):
        with self.temp_path(".json") as netlist:
            self.run_tool("rca.sv", "--save-netlist", netlist)
            r = self.run_tool("--load-netlist", netlist, "--report-registers")
        self.assertIn("rca.sum_q", r.stdout)
        self.assertIn("rca.co_q", r.stdout)

    def test_save_after_load_round_trip(self):
        """Reloading a saved netlist and saving it again reproduces it."""
        with self.temp_path(".json") as first, self.temp_path(".json") as second:
            self.run_tool("rca.sv", "--save-netlist", first)
            self.run_tool("--load-netlist", first, "--save-netlist", second)
            with open(first) as f:
                original = self._canonical_netlist(json.load(f))
            with open(second) as f:
                reloaded = self._canonical_netlist(json.load(f))
        self.assertEqual(original, reloaded)

    def test_stats_json_full_build(self):
        r = self.run_tool("rca.sv", "--report-registers", "--stats-json")
        stats = self._parse_stats(r.stdout)
        self.assertIsNotNone(stats)
        times = stats["time_seconds"]
        for phase in ("parsing", "elaboration", "analysis", "netlist"):
            self.assertIsInstance(times[phase], float)
            self.assertGreater(times[phase], 0)
        self.assertIsInstance(stats["peak_rss_bytes"], int)
        self.assertGreater(stats["peak_rss_bytes"], 0)
        # Register output should still be present.
        self.assertIn("rca.sum_q", r.stdout)

    def test_stats_json_not_present_without_flag(self):
        """Stats JSON is not emitted when --stats-json is not specified."""
        r = self.run_tool("rca.sv", "--report-registers")
        self.assertIsNone(self._parse_stats(r.stdout))

    def test_find_wildcard(self):
        r = self.run_tool("rca.sv", "--find", "rca.i_*")
        for name in ("rca.i_clk", "rca.i_rst", "rca.i_op0", "rca.i_op1"):
            self.assertIn(name, r.stdout)
        self.assertNotIn("rca.o_sum", r.stdout)

    def test_find_wildcard_no_match(self):
        # A pattern with no matches is not an error.
        self.run_tool("rca.sv", "--find", "nonexistent.*")

    def test_find_regex(self):
        r = self.run_tool("rca.sv", "--find-regex", r"rca\.o_.*")
        self.assertIn("rca.o_sum", r.stdout)
        self.assertIn("rca.o_co", r.stdout)
        self.assertNotIn("rca.i_clk", r.stdout)

    def test_fan_out(self):
        r = self.run_tool("--fan-out", "m.a", source=FANOUT_SV)
        self.assertIn("m.x", r.stdout)
        self.assertIn("m.y", r.stdout)

    def test_fan_in(self):
        r = self.run_tool("--fan-in", "m.y", source=FANIN_SV)
        self.assertIn("m.a", r.stdout)
        self.assertIn("m.b", r.stdout)

    def test_fan_out_nonexistent(self):
        self.assert_fails("rca.sv", "--fan-out", "rca.nonexistent")

    def test_fan_in_nonexistent(self):
        self.assert_fails("rca.sv", "--fan-in", "rca.nonexistent")

    def _write_sv(self, source):
        """Write source to a temp .sv file, returning its path; unlinked on
        test teardown."""
        sv = tempfile.NamedTemporaryFile(suffix=".sv", mode="w", delete=False)
        sv.write(source)
        sv.close()
        self.addCleanup(os.unlink, sv.name)
        return sv.name

    def test_from_alone_aliases_fan_out(self):
        # A lone --from reports the fan-out cone, exactly like --fan-out. Reuse
        # one file so the location column matches; compare as line sets to stay
        # robust to row ordering.
        path = self._write_sv(FANOUT_SV)
        from_out = self.run_tool(path, "--from", "m.a").stdout
        fan_out = self.run_tool(path, "--fan-out", "m.a").stdout
        self.assertEqual(set(from_out.splitlines()), set(fan_out.splitlines()))

    def test_to_alone_aliases_fan_in(self):
        # A lone --to reports the fan-in cone, exactly like --fan-in.
        path = self._write_sv(FANIN_SV)
        to_out = self.run_tool(path, "--to", "m.y").stdout
        fan_in = self.run_tool(path, "--fan-in", "m.y").stdout
        self.assertEqual(set(to_out.splitlines()), set(fan_in.splitlines()))

    def test_from_alone_nonexistent(self):
        self.assert_fails("rca.sv", "--from", "rca.nonexistent")

    def test_scope_restricts_to_subtree(self):
        # --scope keeps only nodes within the subtree, segment-aware so
        # top.cpu excludes the sibling top.cpu2.
        r = self.run_tool("--report-registers", "--scope", "top.cpu", source=FILTER_SV)
        self.assertIn("top.cpu.r", r.stdout)
        self.assertNotIn("top.cpu2.r", r.stdout)

    def test_name_glob_filter(self):
        r = self.run_tool("--report-registers", "--name", "**.cpu2.*", source=FILTER_SV)
        self.assertIn("top.cpu2.r", r.stdout)
        self.assertNotIn("top.cpu.r", r.stdout)

    def test_scope_and_name_combine(self):
        # Both filters apply: a node must be in-scope AND match the name.
        r = self.run_tool(
            "--report-registers",
            "--scope",
            "top.cpu2",
            "--name",
            "**.r",
            source=FILTER_SV,
        )
        self.assertIn("top.cpu2.r", r.stdout)
        self.assertNotIn("top.cpu.r", r.stdout)

    def test_scope_no_match_is_empty(self):
        # A scope matching nothing yields an empty table and exits zero.
        r = self.run_tool(
            "--report-registers", "--scope", "top.nonexistent", source=FILTER_SV
        )
        self.assertNotIn("top.cpu.r", r.stdout)
        self.assertNotIn("top.cpu2.r", r.stdout)

    def test_scope_filters_fan_out(self):
        # The filters also apply to the cone commands.
        r = self.run_tool(
            "--fan-out", "top.cpu.r", "--scope", "top.cpu", source=FILTER_SV
        )
        self.assertNotIn("top.cpu2", r.stdout)

    def test_scope_glob(self):
        # A glob scope keeps the subtree of every path it matches.
        r = self.run_tool("--report-registers", "--scope", "top.cpu*", source=FILTER_SV)
        self.assertIn("top.cpu.r", r.stdout)
        self.assertIn("top.cpu2.r", r.stdout)
        r = self.run_tool("--report-registers", "--scope", "*.cpu2", source=FILTER_SV)
        self.assertIn("top.cpu2.r", r.stdout)
        self.assertNotIn("top.cpu.r", r.stdout)

    def test_filters_rejected_by_non_listing_queries(self):
        # --scope and --name apply only to the queries that list nodes.
        for args in (
            ("--drivers", "top.q1"),
            ("--constant-drivers", "top.q1"),
            ("--from", "top.d", "--to", "top.q1"),
            ("--comb-loops",),
        ):
            for flag in ("--scope", "--name"):
                with self.subTest(args=args, flag=flag):
                    r = self.run_tool(*args, flag, "top", source=FILTER_SV, check=False)
                    self.assertNotEqual(r.returncode, 0)
                    self.assertIn("apply only to", r.stderr)

    def test_fan_in_combines_nodes_sharing_a_name(self):
        # Every node named top.s.p contributes to the cone, and a range
        # narrows it to the nodes it overlaps.
        r = self.run_tool("--fan-in", "top.s.p", source=SPLIT_SV)
        self.assertIn("top.a", r.stdout)
        self.assertIn("top.b", r.stdout)
        r = self.run_tool("--fan-in", "top.s.p[3:2]", source=SPLIT_SV)
        self.assertIn("top.a", r.stdout)
        self.assertNotIn("top.b", r.stdout)

    def test_path_tries_every_node_sharing_a_name(self):
        # Each endpoint may resolve to several nodes, or be narrowed by a range.
        for args in (
            ("--from", "top.a", "--to", "top.s.p"),
            ("--from", "top.b", "--to", "top.s.p"),
            ("--from", "top.s.p[1:0]", "--to", "top.y"),
        ):
            with self.subTest(args=args):
                self.run_tool(*args, source=SPLIT_SV)
                self.run_tool(*args, "--netlist-dot", "-", source=SPLIT_SV)
        r = self.run_tool(
            "--from", "top.a", "--to", "top.s.p[1:0]", source=SPLIT_SV, check=False
        )
        self.assertIn("no path", r.stderr)

    def test_sensitivity_exact_name(self):
        # --sensitivity looks up an exact path rather than a glob.
        r = self.run_tool("--sensitivity", "m.*", source=SENS_SV, check=False)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("could not find node", r.stderr)

    def test_sensitivity(self):
        r = self.run_tool("--sensitivity", "m.q", source=SENS_SV)
        self.assertIn("m.clk", r.stdout)
        self.assertIn("PosEdge", r.stdout)
        self.assertIn("m.rst_n", r.stdout)
        self.assertIn("NegEdge", r.stdout)

    def test_sensitivity_nonexistent(self):
        self.assert_fails("rca.sv", "--sensitivity", "rca.nonexistent")

    def test_constant_drivers(self):
        # A tied-off output reports its constant value.
        r = self.run_tool("--constant-drivers", "m.y", source=CONST_SV)
        self.assertIn("4'b1010", r.stdout)
        # An output driven by an input is not constant-driven.
        r = self.run_tool("--constant-drivers", "m.w", source=CONST_SV)
        self.assertNotIn("'b", r.stdout)

    def test_constant_drivers_nonexistent(self):
        self.assert_fails("rca.sv", "--constant-drivers", "rca.nonexistent")

    def test_expand_operations_in_path(self):
        r = self.run_tool(
            "--expand-operations",
            "--from",
            "m.a",
            "--to",
            "m.y",
            "--no-colours",
            source=EXPAND_OPS_SV,
        )
        self.assertIn("note: operation & (BitwiseAnd, unsigned 8-bit)", r.stdout)
        self.assertIn("note: operation | (BitwiseOr, unsigned 8-bit)", r.stdout)

    def test_operations_absent_without_flag(self):
        r = self.run_tool(
            "--from", "m.a", "--to", "m.y", "--no-colours", source=EXPAND_OPS_SV
        )
        self.assertNotIn("note: operation", r.stdout)
        self.assertIn("note: assignment", r.stdout)

    def test_find_format_json(self):
        r = self.run_tool("rca.sv", "--find", "rca.o_sum", "--format", "json")
        data = json.loads(r.stdout)
        self.assertTrue(any(entry["name"] == "rca.o_sum" for entry in data))
        self.assertIn("location", data[0])

    def test_report_registers_format_json(self):
        r = self.run_tool("rca.sv", "--report-registers", "--format", "json")
        data = json.loads(r.stdout)
        self.assertEqual({entry["name"] for entry in data}, {"rca.sum_q", "rca.co_q"})

    def test_sensitivity_format_json(self):
        r = self.run_tool(
            "--sensitivity", "m.q", "--format", "json", source=SENS_SIMPLE_SV
        )
        data = json.loads(r.stdout)
        self.assertEqual(len(data), 1)
        self.assertEqual(data[0]["name"], "m.clk")
        self.assertEqual(data[0]["edge"], "PosEdge")

    def test_constant_drivers_format_json(self):
        r = self.run_tool(
            "--constant-drivers", "m.y", "--format", "json", source=CONST_SIMPLE_SV
        )
        data = json.loads(r.stdout)
        self.assertEqual(len(data), 1)
        self.assertEqual(data[0]["value"], "4'b1010")

    def test_format_output_file(self):
        with self.temp_path(".json") as outfile:
            self.run_tool(
                "rca.sv", "--report-registers", "--format", "json", "-o", outfile
            )
            with open(outfile) as f:
                data = json.load(f)
        self.assertEqual({entry["name"] for entry in data}, {"rca.sum_q", "rca.co_q"})

    def test_format_invalid(self):
        r = self.run_tool(
            "rca.sv", "--find", "rca.o_sum", "--format", "yaml", check=False
        )
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("unknown --format value", r.stderr)

    def test_drivers(self):
        # Each contiguous slice of the signal is reported with its driver.
        r = self.run_tool("--drivers", "m.y", source=DRIVERS_SV)
        self.assertIn("[1:0]", r.stdout)
        self.assertIn("[3:2]", r.stdout)
        self.assertIn("assignment", r.stdout)

    def test_drivers_bit_range(self):
        # A bit-range suffix narrows and clips the reported ranges.
        r = self.run_tool("--drivers", "m.y[2]", source=DRIVERS_SV)
        self.assertIn("[2]", r.stdout)
        self.assertNotIn("[1:0]", r.stdout)

    def test_drivers_format_json(self):
        r = self.run_tool("--drivers", "m.y", "--format", "json", source=DRIVERS_SV)
        data = json.loads(r.stdout)
        self.assertEqual({entry["bits"] for entry in data}, {"[1:0]", "[3:2]"})
        self.assertTrue(all(entry["driver"] == "assignment" for entry in data))

    def test_drivers_nonexistent(self):
        self.assert_fails("rca.sv", "--drivers", "rca.nonexistent")

    def test_netlist_dot_full(self):
        # Without a scope selector the whole graph is rendered.
        r = self.run_tool("--netlist-dot", "-", source=DOT_SCOPE_SV)
        self.assertIn("digraph", r.stdout)
        for name in ("port a", "port b", "port x", "port y"):
            self.assertIn(name, r.stdout)

    def test_netlist_dot_scoped_fan_out(self):
        # Scoping to a fan-out cone excludes the independent b -> y cone.
        r = self.run_tool("--netlist-dot", "-", "--fan-out", "m.a", source=DOT_SCOPE_SV)
        self.assertIn("port a", r.stdout)
        self.assertIn("port x", r.stdout)
        self.assertNotIn("port b", r.stdout)
        self.assertNotIn("port y", r.stdout)

    def test_netlist_dot_scoped_fan_in(self):
        r = self.run_tool("--netlist-dot", "-", "--fan-in", "m.x", source=DOT_SCOPE_SV)
        self.assertIn("port a", r.stdout)
        self.assertIn("port x", r.stdout)
        self.assertNotIn("port y", r.stdout)

    def test_netlist_dot_scoped_path(self):
        r = self.run_tool(
            "--netlist-dot", "-", "--from", "m.a", "--to", "m.x", source=DOT_SCOPE_SV
        )
        self.assertIn("port a", r.stdout)
        self.assertIn("port x", r.stdout)
        self.assertNotIn("port y", r.stdout)

    def test_netlist_dot_scoped_no_path(self):
        r = self.run_tool(
            "--netlist-dot",
            "-",
            "--from",
            "m.a",
            "--to",
            "m.y",
            source=DOT_SCOPE_SV,
            check=False,
        )
        self.assertNotEqual(r.returncode, 0)

    def test_netlist_dot_scoped_from_alone(self):
        # A lone --from scopes the DOT output to the reachable fan-out cone.
        r = self.run_tool("--netlist-dot", "-", "--from", "m.a", source=DOT_SCOPE_SV)
        self.assertIn("port a", r.stdout)
        self.assertIn("port x", r.stdout)
        self.assertNotIn("port b", r.stdout)
        self.assertNotIn("port y", r.stdout)

    def test_netlist_dot_scoped_to_alone(self):
        # A lone --to scopes the DOT output to the reachable fan-in cone.
        r = self.run_tool("--netlist-dot", "-", "--to", "m.x", source=DOT_SCOPE_SV)
        self.assertIn("port a", r.stdout)
        self.assertIn("port x", r.stdout)
        self.assertNotIn("port y", r.stdout)


if __name__ == "__main__":
    if len(sys.argv) > 1:
        DriverTests.executable = sys.argv.pop(1)
    unittest.main()
