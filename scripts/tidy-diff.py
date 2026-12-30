#!/usr/bin/env python3
"""
Run clang-tidy over the lines that a diff touches.

Diagnostics are restricted to the added and modified lines, so pre-existing
findings elsewhere in a touched file are not reported. Changed headers are
covered indirectly, by also analysing translation units that include them by
name; a header reached only through another header is therefore missed, and the
full sweep remains the backstop for that.
"""

import argparse
import json
import re
import subprocess
import sys
from pathlib import Path

TU_SUFFIXES = {".cpp"}
HEADER_SUFFIXES = {".h", ".hpp"}
# Analysed directories, matching the full sweep's filters.
TU_DIRS = ("source/", "tools/", "bindings/")

HUNK = re.compile(r"^@@ -\S+ \+(\d+)(?:,(\d+))? @@")


def changed_lines(base):
    """
    Map each file in the diff against base to the line ranges it adds.
    """
    diff = subprocess.run(
        ["git", "diff", "-U0", "--no-color", f"{base}...HEAD"],
        check=True,
        capture_output=True,
        text=True,
    ).stdout

    ranges = {}
    path = None
    previous = ""
    for line in diff.splitlines():
        if line.startswith("+++ ") and previous.startswith("--- "):
            target = line[4:].strip()
            path = None if target == "/dev/null" else target.removeprefix("b/")
        elif path:
            match = HUNK.match(line)
            if match:
                start = int(match.group(1))
                count = int(match.group(2) or 1)
                if count:
                    ranges.setdefault(path, []).append([start, start + count - 1])
        previous = line
    return ranges


def database_units(build):
    """
    Collect the translation units present in a compilation database.
    """
    database = Path(build) / "compile_commands.json"
    entries = json.loads(database.read_text())
    return {str(Path(e["directory"], e["file"]).resolve()) for e in entries}


def including_units(header):
    """
    Find translation units with a direct include of the given header.
    """
    dirs = [d for d in TU_DIRS if Path(d).is_dir()]
    if not dirs:
        return []
    found = subprocess.run(
        ["grep", "-rlE", rf'#include\s*[<"][^>"]*{re.escape(header.name)}[>"]', *dirs],
        capture_output=True,
        text=True,
    ).stdout
    return [p for p in found.splitlines() if Path(p).suffix in TU_SUFFIXES]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--base", required=True, help="revision to diff against")
    parser.add_argument(
        "--build", required=True, help="build directory holding compile_commands.json"
    )
    parser.add_argument("--checks", help="override the check list")
    parser.add_argument("--warnings-as-errors", help="fail on matching checks")
    parser.add_argument("--clang-tidy", default="clang-tidy")
    args = parser.parse_args()

    ranges = {
        path: lines
        for path, lines in changed_lines(args.base).items()
        if Path(path).suffix in TU_SUFFIXES | HEADER_SUFFIXES
    }

    units = set()
    for path in ranges:
        if Path(path).suffix in HEADER_SUFFIXES:
            units.update(including_units(Path(path)))
        elif path.startswith(TU_DIRS):
            units.add(path)

    # Anything the build does not compile has no compile command to analyse it
    # with, so drop it rather than letting clang-tidy fail on the lookup.
    compiled = database_units(args.build)
    units = {u for u in units if str(Path(u).resolve()) in compiled}

    if not units:
        print("No translation units affected by the diff; nothing to analyse.")
        return 0

    # Restrict output to changed lines, and let header diagnostics through so
    # that a changed header is reported via the units that include it.
    line_filter = [{"name": name, "lines": lines} for name, lines in ranges.items()]

    command = [
        args.clang_tidy,
        "-p",
        args.build,
        "--quiet",
        f"--line-filter={json.dumps(line_filter)}",
        "--header-filter=.*",
    ]
    # nanobind defines a bare-token macro on the bindings' command line, which
    # bugprone-macro-parentheses reports at no source line, so the line filter
    # cannot drop it. The full sweep still runs the check.
    checks = [args.checks] if args.checks else []
    checks.append("-bugprone-macro-parentheses")
    command.append(f"--checks={','.join(checks)}")
    if args.warnings_as_errors:
        command.append(f"--warnings-as-errors={args.warnings_as_errors}")
    command += sorted(units)

    print(
        f"Analysing {len(units)} translation unit(s) "
        f"for changes in {len(ranges)} file(s)",
        flush=True,
    )
    return subprocess.run(command).returncode


if __name__ == "__main__":
    sys.exit(main())
