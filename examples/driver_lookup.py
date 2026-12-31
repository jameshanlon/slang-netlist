#!/usr/bin/env python3
"""
Driver lookup by bit range using pyslang_netlist.

Answers "who writes bits [hi:lo] of <hierarchical signal>?" — the typical
question when chasing down a multi-driver signal or trying to understand
which always_ff block is responsible for a specific bit of a register.

The slang-netlist builder resolves assignments and port connections at
bit granularity, so a wide signal whose slices come from different
sources is represented by separate edges per slice.
``NetlistQuery.drivers`` does the lookup, as ``slang-netlist --drivers``
does: given a ``NodeSpec`` such as ``top.mixed[5:2]``, it returns one row
per driver and contiguous range of bits it drives, with a description of
the driver.

The example builds a small design with three patterns:

* ``mixed`` — bottom and top halves driven by separate ``assign``
  statements.
* ``concat`` — driven by a single concat (``{hi, lo}``) which the
  builder splits into two per-slice edges.
* ``reg_q`` — a register where different branches of an ``always_ff``
  write different bit ranges, so different bit ranges resolve to
  different sources.
"""

import sys

import pyslang_netlist
from common import Netlist
from tabulate import tabulate


def drivers(query, spec: str):
    """
    Return the driver rows for the signal and bit range named by ``spec``,
    such as ``top.mixed[5:2]``.
    """
    rows = query.drivers(pyslang_netlist.NodeSpec.parse(spec))
    if rows is None:
        raise ValueError(f"Node not found: {spec}")
    return rows


def print_driver_table(query, title, specs):
    """
    Print one row per query, driver and range of bits it drives.
    """
    print(title)
    rows = [
        (spec, repr(r.bounds), r.description)
        for spec in specs
        for r in drivers(query, spec)
    ]
    print(tabulate(rows, headers=("Query", "Bits", "Driver"), tablefmt="simple"))
    print()


def main():
    sv_code = r"""
    module top(
        input  logic [3:0] a,
        input  logic [3:0] b,
        input  logic       sel,
        input  logic       clk,
        input  logic       rstn,
        output logic [7:0] mixed,
        output logic [7:0] concat,
        output logic [7:0] reg_q
    );
        // Two separate assigns into disjoint halves of `mixed`.
        assign mixed[3:0] = a;
        assign mixed[7:4] = b;

        // Concat into `concat`: builder splits this into two per-slice
        // edges, one for each operand of the {b, a}.
        assign concat = {b, a};

        // Register with branch-dependent bit ranges. `reg_q[3:0]` and
        // `reg_q[7:4]` are written in different branches of the ff.
        always_ff @(posedge clk or negedge rstn) begin
            if (!rstn)    reg_q <= 8'h00;
            else if (sel) reg_q[3:0] <= a;
            else          reg_q[7:4] <= b;
        end
    endmodule
    """

    nl = Netlist(sv_code)
    print(f"Netlist: {nl.graph.num_nodes()} nodes, " f"{nl.graph.num_edges()} edges\n")

    query = pyslang_netlist.NetlistQuery(nl.graph)

    # `mixed`: two disjoint halves -> the two halves resolve to different
    # drivers; a query covering both halves returns both, each with the
    # bits it drives.
    print_driver_table(
        query,
        "mixed:",
        ["top.mixed[3:0]", "top.mixed[7:4]", "top.mixed", "top.mixed[5:2]"],
    )

    # `concat`: one assign, but the builder makes one edge per operand of
    # the concat, so the two halves resolve to distinct drivers.
    print_driver_table(query, "concat (built via {b, a}):", ["top.concat"])

    # `reg_q`: a registered signal. The drivers are the State node and
    # the branches of the always_ff that write into it. Different bit
    # ranges resolve to different upstream sources.
    print_driver_table(
        query,
        "reg_q (registered, branch-conditional bit slices):",
        ["top.reg_q[0]", "top.reg_q[3:0]", "top.reg_q[7:4]", "top.reg_q"],
    )

    # Sanity check on the headline case: the bottom half of `mixed`
    # should NOT have any driver in common with the top half (different
    # `assign` statements compile to different source nodes).
    bot = {r.driver.ID for r in drivers(query, "top.mixed[3:0]")}
    top = {r.driver.ID for r in drivers(query, "top.mixed[7:4]")}
    if not bot or not top:
        print("\nExpected drivers on both halves of `mixed`.")
        sys.exit(1)
    if bot & top:
        print(f"\nUnexpected shared driver between halves: {sorted(bot & top)}")
        sys.exit(1)
    # And straddling [5:2] should hit both, each over its own bits.
    straddle = {(r.driver.ID, repr(r.bounds)) for r in drivers(query, "top.mixed[5:2]")}
    expected = {(d, "[3:2]") for d in bot} | {(d, "[5:4]") for d in top}
    if straddle != expected:
        print("\nStraddling query should split between the two halves.")
        sys.exit(1)


if __name__ == "__main__":
    main()
