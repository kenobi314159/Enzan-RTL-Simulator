#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# The mixed-language conversion must reject the value at the boundary, before VHDL reads it.
set -euo pipefail

readonly enzan="$1" directory="$2"
output="$(mktemp)"
trap 'rm -f "$output"' EXIT
if "$enzan" --top tb "$directory/real_range.sv" "$directory/real_range.vhd" >"$output" 2>&1; then
    cat "$output" >&2
    printf 'Enzan accepted an out-of-range real at the language boundary\n' >&2
    exit 1
fi
if ! grep -q 'outside the VHDL range -2 to 2' "$output" || grep -q 'FAIL:' "$output"; then
    cat "$output" >&2
    exit 1
fi
