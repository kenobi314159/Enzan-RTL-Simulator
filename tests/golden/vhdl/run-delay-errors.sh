#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Compare negative, zero and positive delays with GHDL, including coarse Enzan units.
set -euo pipefail
readonly enzan="$1" ghdl="$2" source="$3"
workdir="$(mktemp -d)"
trap 'rm -rf "$workdir"' EXIT
cd "$workdir"
"$ghdl" -a --std=08 "$source"
"$ghdl" -e --std=08 tb
for choice in 0 1; do
    for delay in -1 0 2000; do
        enzan_status=0
        ghdl_status=0
        "$enzan" --timescale ns --top tb "-Gchoice=$choice" "-Gdelay_ps=$delay" "$source" \
            >enzan.out 2>&1 || enzan_status=$?
        "$ghdl" -r --std=08 tb "-gchoice=$choice" "-gdelay_ps=$delay" >ghdl.out 2>&1 \
            || ghdl_status=$?
        if [[ $delay -lt 0 ]]; then
            [[ $enzan_status -ne 0 && $ghdl_status -ne 0 ]] || {
                printf 'negative delay accepted: choice %s\n' "$choice" >&2
                exit 1
            }
            grep -q 'negative delay' enzan.out
            ! grep -q 'after delay' enzan.out
            ! grep -q 'after delay' ghdl.out
        else
            [[ $enzan_status -eq 0 && $ghdl_status -eq 0 ]] || {
                cat enzan.out ghdl.out >&2
                exit 1
            }
            grep -q 'after delay' enzan.out
            grep -q 'after delay' ghdl.out
        fi
    done
done
