#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Compare where VHDL division by zero stops in Enzan and GHDL.
set -euo pipefail

readonly enzan="$1" ghdl="$2" source="$3"
workdir="$(mktemp -d)"
trap 'rm -rf "$workdir"' EXIT
cd "$workdir"
"$ghdl" -a --std=08 "$source"
"$ghdl" -e --std=08 tb
for choice in 0 1 2 3 4 5 6 7; do
    if "$enzan" --top tb "-Gchoice=$choice" "$source" >enzan.out 2>&1; then
        printf 'Enzan accepted zero divisor in case %s\n' "$choice" >&2
        exit 1
    fi
    if "$ghdl" -r --std=08 tb "-gchoice=$choice" >ghdl.out 2>&1; then
        printf 'GHDL accepted zero divisor in case %s\n' "$choice" >&2
        exit 1
    fi
    for output in enzan.out ghdl.out; do
        if ! grep -q 'before division' "$output" || grep -q 'after division' "$output"; then
            printf '%s stopped at the wrong point in case %s\n' "$output" "$choice" >&2
            cat "$output" >&2
            exit 1
        fi
    done
    if ! grep -q 'division by zero' enzan.out; then
        cat enzan.out >&2
        exit 1
    fi
done
