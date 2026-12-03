#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Runs NVC's own regression tests under Enzan, from the NVC the VHDL frontend is built on, at
# the revision it is vendored at.
#
#   run-suite.sh <enzan> <work-directory> [mixed]
#
# Every test test/regress/testlist.txt lists is run by its options as NVC's run_regr.c reads them:
# the test's own file, its entity as the top, VHDL-1993 unless an option names another revision,
# its stop= time; it passes when Enzan's exit says what `fail` says it should, and, for a `gold`
# test, when each line of its gold file is found in what Enzan printed, in order. NVC writes a
# message's time and delta in front of it, `1ns+2: message`, sometimes after `Note:` or `Warning:`.
# Enzan does not, so the message is matched without them, keeping the severity where present.
# Four negative tests compare the diagnostic's value, subtype, bounds and source, or its delay,
# rather than NVC's wording and backtraces; diagnostic_match.py names exactly those tests.
# A test of something only NVC has, including its diagnostic backtraces and warnings about sources,
# VHPI, its shell, PSL, coverage, waveform dumps, Verilog or its relaxed rules, is in neither count;
# nor is one setting environment variables, which Enzan's command line does not give a design. A
# generic a test sets, `gN=1`, is set with -G.
#
# With `mixed`, only the tests of VHDL and Verilog together are run instead, each with the Verilog
# file beside its VHDL, by an Enzan built with both frontends. Their pass list is
# passing-mixed.txt, since the build the other tests run in lacks SystemVerilog.
#
# Prints PASS or FAIL for each test, then the counts, and writes the tests that passed to
# <work-directory>/passed.txt, for ratchet.sh to hold to the pass list.

set -uo pipefail

if [[ $# -lt 2 || $# -gt 3 || ($# -eq 3 && "$3" != mixed) ]]; then
    printf 'usage: %s <enzan> <work-directory> [mixed]\n' "$0" >&2
    exit 2
fi
readonly only="${3:-}"
if [[ "$only" == mixed ]] \
    && ! "$1" --version | grep -q '^Optional components:.*systemverilog.*vhdl'; then
    printf '%s: the mixed tests need an Enzan built with both frontends\n' "$0" >&2
    exit 2
fi

readonly here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
readonly enzan="$(realpath "$1")"
mkdir -p "$2"
readonly work="$(realpath "$2")"
readonly regress="$(realpath "$here/../../../third_party/nvc/test/regress")"

# One line per test: its name, the options Enzan takes for it, whether it is to fail, and whether
# it has a gold file.
tests="$work/tests.txt"
: >"$tests"
while read -r name options || [[ -n "$name" ]]; do
    [[ -z "$name" || "$name" == \#* ]] && continue
    # Native PSL needs no `psl` flag in NVC's test list, unlike PSL in comments.
    [[ "$name" =~ ^psl[0-9]+$ ]] && continue
    # These gold files test NVC's backtraces and warnings about undriven port sources.
    [[ "$name" =~ ^debug[1-4]$ || "$name" == issue597 ]] && continue
    arguments="--std 1993"
    fail=no
    gold=no
    applicable=yes
    mixed=no
    IFS=',' read -r -a flags <<<"$options"
    for flag in "${flags[@]}"; do
        case "$flag" in
        normal | slow | '!windows' | '!freebsd' | shuffle | per-file | no-collapse | O*) ;;
        gold) gold=yes ;;
        fail) fail=yes ;;
        mixed) mixed=yes ;;
        2000 | 2002 | 2008 | 2019) arguments="${arguments/1993/$flag}" ;;
        stop=*) arguments+=" --stop ${flag#stop=}" ;;
        g*=*) arguments+=" -G${flag#g}" ;;
        *) applicable=no ;;
        esac
    done
    [[ "$applicable" == yes && -f "$regress/$name.vhd" ]] || continue
    [[ "$mixed" == "$([[ "$only" == mixed ]] && echo yes || echo no)" ]] || continue
    sources="$name.vhd"
    if [[ "$mixed" == yes ]]; then
        for verilog in "$name.v" "$name.sv"; do
            [[ -f "$regress/$verilog" ]] && sources+=" $verilog"
        done
    fi
    printf '%s\t%s\t%s\t%s\t%s\n' "$name" "$arguments" "$fail" "$gold" "$sources" >>"$tests"
done <"$regress/testlist.txt"

# A stop time in Enzan's femtoseconds, which a VHDL run counts in.
femtoseconds() {
    local number="${1%%[a-z]*}" unit="${1##*[0-9]}"
    case "$unit" in
    fs) echo "$number" ;;
    ps) echo "$((number * 1000))" ;;
    ns) echo "$((number * 1000000))" ;;
    us) echo "$((number * 1000000000))" ;;
    ms) echo "$((number * 1000000000000))" ;;
    *) echo "" ;;
    esac
}
export -f femtoseconds

run_test() {
    local name options fail gold sources
    IFS=$'\t' read -r name options fail gold sources <<<"$1"
    local directory="$WORK/run/$name"
    rm -rf "$directory" && mkdir -p "$directory"
    local arguments=()
    read -r -a words <<<"$options"
    local index=0
    while [[ $index -lt ${#words[@]} ]]; do
        if [[ "${words[$index]}" == --stop ]]; then
            local limit
            limit="$(femtoseconds "${words[$((index + 1))]}")"
            [[ -n "$limit" ]] && arguments+=(--run "$limit")
            index=$((index + 2))
            continue
        fi
        arguments+=("${words[$index]}")
        index=$((index + 1))
    done
    local files=() source
    for source in $sources; do files+=("$REGRESS/$source"); done
    local log="$directory/output.txt"
    (cd "$directory" && timeout 60 "$ENZAN" "${arguments[@]}" --top "$name" "${files[@]}") \
        >"$log" 2>&1
    local status=$?
    local passed=yes
    if [[ "$fail" == yes ]]; then
        [[ $status -ne 0 && $status -ne 124 ]] || passed=no
    else
        [[ $status -eq 0 ]] || passed=no
    fi
    if [[ "$passed" == yes && "$gold" == yes ]]; then
        if [[ "$name" =~ ^(bounds7|bounds11|bounds16|wait26)$ ]]; then
            python3 "$NVC_DIAGNOSTIC_MATCH" "$name" "$REGRESS/gold/$name.txt" "$log" \
                || passed=no
        else
            # Each gold line, without NVC's time and delta, in Enzan's output, in order.
            local remaining message
            remaining="$(cat "$log")"
            while IFS= read -r message; do
                [[ -z "$message" ]] && continue
                local after="${remaining#*"$message"}"
                if [[ "$after" == "$remaining" ]]; then
                    passed=no
                    break
                fi
                remaining="$after"
            done < <(sed -E \
                -e 's/^Note: ([0-9]+[a-z]*\+[0-9]+: )/note: /' \
                -e 's/^Warning: ([0-9]+[a-z]*\+[0-9]+: )/warning: /' \
                -e 's/^[0-9]+[a-z]*\+[0-9]+: //' "$REGRESS/gold/$name.txt")
        fi
    fi
    printf '%s %s\n' "$([[ "$passed" == yes ]] && echo PASS || echo FAIL)" "$name"
}
export -f run_test

export ENZAN="$enzan" WORK="$work" REGRESS="$regress"
export NVC_DIAGNOSTIC_MATCH="$here/diagnostic_match.py"
tr '\n' '\0' <"$tests" | xargs -0 -P "$(nproc)" -I{} bash -c 'run_test "$1"' _ {} \
    | sort -k2 >"$work/results.txt"
cat "$work/results.txt"

grep '^PASS ' "$work/results.txt" | cut -d' ' -f2 >"$work/passed.txt"
passed="$(wc -l <"$work/passed.txt")"
total="$(wc -l <"$work/results.txt")"
printf '\nNVC regression%s: %d of %d tests pass (%d.%d%%)\n' \
    "$([[ "$only" == mixed ]] && echo ', VHDL with Verilog')" "$passed" "$total" \
    "$((passed * 100 / total))" "$((passed * 1000 / total % 10))"

"$here/../ratchet.sh" "$here/passing${only:+-$only}.txt" "$work/passed.txt"
