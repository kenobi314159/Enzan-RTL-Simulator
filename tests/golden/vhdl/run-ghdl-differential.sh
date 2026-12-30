#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Runs one VHDL design under Enzan and under GHDL and compares what each reported and what every
# signal did (compare-ghdl.py says how).
#
# Usage: run-ghdl-differential.sh <enzan> <ghdl> <compare-ghdl.py> <source.vhd> <top>
#                                 [<NAME=VALUE>...]
#
# Each NAME=VALUE sets a generic of the top, with -G for Enzan and -g for GHDL. GHDL_FLAGS in the
# environment holds more options for GHDL, separated by spaces: -frelaxed for a design it refuses
# without.

set -euo pipefail

if [[ $# -lt 5 ]]; then
    printf 'usage: %s <enzan> <ghdl> <compare-ghdl.py> <source.vhd> <top> [<NAME=VALUE>...]\n' \
        "$0" >&2
    exit 2
fi

readonly enzan="$1"
readonly ghdl="$2"
readonly compare="$3"
readonly source_file="$4"
readonly top="$5"
shift 5
read -ra ghdl_flags <<<"--std=08 ${GHDL_FLAGS:-}"
enzan_generics=()
ghdl_generics=()
for generic in "$@"; do
    enzan_generics+=("-G$generic")
    ghdl_generics+=("-g$generic")
done

workdir="$(mktemp -d)"
trap 'rm -rf "$workdir"' EXIT

# Either simulator's run ending in a failure is part of what is compared, not a reason to stop.
# Each runs in the scratch directory, where a file the design writes lands.
(
    cd "$workdir"
    "$enzan" --top "$top" ${enzan_generics[@]+"${enzan_generics[@]}"} --vcd "$workdir/enzan.vcd" \
        "$source_file" >"$workdir/enzan.out" 2>"$workdir/enzan.err"
) || true

(
    cd "$workdir"
    "$ghdl" -a "${ghdl_flags[@]}" "$source_file" && "$ghdl" -e "${ghdl_flags[@]}" "$top"
) >"$workdir/ghdl-build.txt" 2>&1 || {
    printf 'GHDL could not analyse or elaborate the design:\n' >&2
    cat "$workdir/ghdl-build.txt" >&2
    exit 1
}
(
    cd "$workdir"
    "$ghdl" -r "${ghdl_flags[@]}" "$top" ${ghdl_generics[@]+"${ghdl_generics[@]}"} --vcd=ghdl.vcd
) >"$workdir/ghdl.out" 2>&1 || true

"$compare" --enzan-vcd "$workdir/enzan.vcd" --ghdl-vcd "$workdir/ghdl.vcd" \
    --enzan-transcript "$workdir/enzan.err" --ghdl-transcript "$workdir/ghdl.out" \
    --enzan-output "$workdir/enzan.out" || {
    printf '\nEnzan said:\n' >&2
    cat "$workdir/enzan.out" "$workdir/enzan.err" >&2
    printf '\nGHDL said:\n' >&2
    cat "$workdir/ghdl.out" >&2
    exit 1
}
