#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Compare specific NVC run-time diagnostic golds with Enzan's equivalent errors."""

import pathlib
import re
import sys

# These golds describe an error, then in some cases NVC-specific source excerpts and backtraces.
# Other golds continue to use the suite's ordered transcript matching without normalization.
BOUNDS_CASES = frozenset({"bounds7", "bounds11", "bounds16"})
DELAY_CASES = frozenset({"wait26"})


def match(case: str, gold: str, output: str) -> bool:
    if case in BOUNDS_CASES:
        expected = re.search(
            r"value (-?\d+) outside of (\w+) range (-?\d+) (to|downto) (-?\d+) "
            r"for (variable|signal) (\w+)",
            gold,
            re.IGNORECASE,
        )
        if expected is None:
            return False
        value, subtype, left, direction, right, category, target = expected.groups()
        diagnostic = re.compile(
            rf"(?:^|\n)[^\n]*[\\/]{re.escape(case)}\.vhd:(\d+):\d+: error: "
            rf"value {re.escape(value)} is outside the range {re.escape(left)} "
            rf"{direction} {re.escape(right)} of {re.escape(subtype)} \[ENZ5012\]",
            re.IGNORECASE,
        )
        actual = diagnostic.search(output)
        if actual is None:
            return False
        # When the gold gives the source line, it must be the same statement. The error's
        # source excerpt must also identify the assigned variable, signal, or declaration.
        expected_line = re.search(r"^\s*(\d+) \|", gold, re.MULTILINE)
        if expected_line and int(actual.group(1)) != int(expected_line.group(1)):
            return False
        excerpt = output[actual.end() :].splitlines()
        if len(excerpt) < 2:
            return False
        source = excerpt[1]
        if category.lower() == "signal":
            pattern = rf"\b{re.escape(target)}\s*<="
        else:
            pattern = rf"(?:\b{re.escape(target)}\s*:=|\bvariable\s+{re.escape(target)}\s*:)"
        return re.search(pattern, source, re.IGNORECASE) is not None

    if case in DELAY_CASES:
        expected = re.search(r"illegal negative delay (-?\d+)\s*(fs|ps|ns|us|ms|s)\b", gold)
        if expected is None:
            return False
        units = {"fs": 1, "ps": 10**3, "ns": 10**6, "us": 10**9, "ms": 10**12, "s": 10**15}
        delay = int(expected.group(1)) * units[expected.group(2)]
        actual = re.search(
            rf"(?:^|\n)[^\n]*[\\/]{re.escape(case)}\.vhd:\d+:\d+: error: "
            rf"negative delay (-?\d+) fs \[ENZ5012\]",
            output,
        )
        return actual is not None and int(actual.group(1)) == delay

    return False


def main() -> int:
    if len(sys.argv) != 4:
        return 2
    case, gold, output = sys.argv[1:]
    return 0 if match(case, pathlib.Path(gold).read_text(), pathlib.Path(output).read_text()) else 1


if __name__ == "__main__":
    sys.exit(main())
