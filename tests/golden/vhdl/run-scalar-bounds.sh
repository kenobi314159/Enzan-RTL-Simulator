#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Check both ends of scalar constraints and the places values enter them.
set -euo pipefail
readonly enzan="$1" ghdl="$2" source="$3"
workdir="$(mktemp -d)"
trap 'rm -rf "$workdir"' EXIT
cd "$workdir"
"$ghdl" -a --std=08 "$source"
"$ghdl" -e --std=08 tb
for choice in 0 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19; do
    enzan_status=0
    ghdl_status=0
    "$enzan" --top tb "-Gchoice=$choice" "$source" >enzan.out 2>&1 || enzan_status=$?
    "$ghdl" -r --std=08 tb "-gchoice=$choice" >ghdl.out 2>&1 || ghdl_status=$?
    if [[ $choice -lt 12 || $choice -eq 15 || $choice -eq 18 || $choice -eq 19 ]]; then
        [[ $enzan_status -ne 0 && $ghdl_status -ne 0 ]] || {
            printf 'out-of-range value accepted: case %s\n' "$choice" >&2
            cat enzan.out ghdl.out >&2
            exit 1
        }
        grep -q 'outside the range' enzan.out
        ! grep -q 'after bounds check' enzan.out
        ! grep -q 'after bounds check' ghdl.out
    else
        [[ $enzan_status -eq 0 && $ghdl_status -eq 0 ]] || {
            cat enzan.out ghdl.out >&2
            exit 1
        }
        grep -q 'after bounds check' enzan.out
        grep -q 'after bounds check' ghdl.out
    fi
done
