#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Measure offscreen GUI startup, recursive wave insertion and a run on cells.sv."""

import argparse
import csv
import datetime
import pathlib
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
CASES = (("startup", 4096), ("waves", 256), ("run", 2048))
REPEATS = 3
TIMEOUT_SECONDS = 120


def revision():
    try:
        name = subprocess.check_output(
            ["git", "-C", str(HERE), "rev-parse", "--short", "HEAD"], text=True
        ).strip()
        dirty = subprocess.check_output(
            ["git", "-C", str(HERE), "status", "--porcelain"], text=True
        )
        return name + ("-dirty" if dirty else "")
    except (OSError, subprocess.CalledProcessError):
        return "unknown"


def references(path):
    with path.open(newline="") as file:
        rows = list(csv.DictReader(file, delimiter="\t"))
    expected = {name for name, _ in CASES}
    if len(rows) != len(expected) or {row["case"] for row in rows} != expected:
        raise ValueError("reference must contain exactly one row for each GUI case")
    result = {}
    for row in rows:
        values = tuple(int(row[key]) for key in ("max_ms", "max_mb", "scopes", "signals"))
        if min(values[:3]) <= 0 or values[3] < 0:
            raise ValueError("invalid reference values")
        result[row["case"]] = values
    return result


def measure(binary, name, width):
    samples = []
    memories = []
    shape = None
    for _ in range(REPEATS):
        completed = subprocess.run(
            [str(binary), str(HERE / "scale/cells.sv"), str(width), name],
            capture_output=True,
            text=True,
            timeout=TIMEOUT_SECONDS,
            check=True,
        )
        results = [line.split("\t") for line in completed.stdout.splitlines()
                   if line.startswith("result\t")]
        if len(results) != 1 or len(results[0]) != 6:
            raise ValueError("missing or malformed GUI benchmark result")
        startup, waves, memory, scopes, signals = map(int, results[0][1:])
        if startup <= 0 or waves < 0 or memory <= 0 or scopes <= 0 or signals < 0:
            raise ValueError("invalid GUI benchmark result")
        if shape is not None and shape != (scopes, signals):
            raise ValueError("the number of scopes or signal rows changed between runs")
        shape = (scopes, signals)
        samples.append(startup if name == "startup" else waves)
        memories.append(memory)
    return min(samples), min(memories), *shape


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", type=pathlib.Path, help="check against this reference TSV")
    parser.add_argument("binary", type=pathlib.Path, help="enzan-bench-gui executable")
    parser.add_argument("results", nargs="?", type=pathlib.Path,
                        default=HERE / "gui-results.tsv")
    args = parser.parse_args()
    binary = args.binary.resolve()
    try:
        reference = references(args.check) if args.check else None
        values = [(name, width, *measure(binary, name, width)) for name, width in CASES]
        failed = False
        print(f"{'case':<10} {'width':>7} {'best ms':>10} {'peak MiB':>10} {'scopes':>10} {'signals':>10}")
        for name, width, elapsed, memory, scopes, signals in values:
            print(f"{name:<10} {width:>7} {elapsed:>10} {memory:>10} "
                  f"{scopes:>10} {signals:>10}")
            if reference is not None:
                maximum, most_memory, expected_scopes, expected_signals = reference[name]
                if (scopes, signals) != (expected_scopes, expected_signals):
                    print(f"FAILED {name}: expected {expected_scopes} scopes and "
                          f"{expected_signals} signal rows", file=sys.stderr)
                    failed = True
                if elapsed > maximum:
                    print(f"FAILED {name}: {elapsed} ms exceeds {maximum} ms", file=sys.stderr)
                    failed = True
                if memory > most_memory:
                    print(f"FAILED {name}: {memory} MiB exceeds {most_memory} MiB",
                          file=sys.stderr)
                    failed = True
        new_file = not args.results.exists()
        with args.results.open("a", newline="") as file:
            writer = csv.writer(file, delimiter="\t", lineterminator="\n")
            if new_file:
                writer.writerow(("timestamp", "revision", "case", "width", "ms", "mb", "scopes",
                                 "signals"))
            timestamp = datetime.datetime.now().astimezone().isoformat(timespec="seconds")
            commit = revision()
            for row in values:
                writer.writerow((timestamp, commit, *row))
        print(f"Appended to {args.results}")
        return 1 if failed else 0
    except (OSError, ValueError, KeyError, subprocess.SubprocessError) as error:
        print(f"GUI benchmark failed: {error}", file=sys.stderr)
        if isinstance(error, subprocess.CalledProcessError):
            print(error.stdout, error.stderr, file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
