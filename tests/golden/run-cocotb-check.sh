#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Runs a cocotb golden test against Enzan, through cocotb's own makefiles with SIM=enzan.
#
#   run-cocotb-check.sh <enzan> <python-with-cocotb> <test-directory> [verilog|vhdl]
#
# The last is the toplevel's language, `verilog` unless given, which decides whether cocotb
# reaches the design through VPI or VHPI.
#
# Prints `PASS cocotb` when every test in it passed.

set -euo pipefail

readonly enzan="$(realpath "$1")"
readonly python="$2"
readonly source="$(realpath "$3")"
readonly language="${4:-verilog}"
readonly root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

COCOTB_PYTHON="$python" "$root/tools/cocotb/makefiles.sh" "$work/makefiles"
cp -r "$source" "$work/case"

# The Python cocotb belongs to first, so that `cocotb-config` is that one's. Absolute, as the test
# runs in another directory, but with links kept: a virtual environment's Python is one.
python_bin="$(cd "$(dirname "$(command -v "$python")")" && pwd)"
export PATH="$python_bin:$PATH"

cd "$work/case"
SIM=enzan TOPLEVEL_LANG="$language" make COCOTB_MAKEFILES_DIR="$work/makefiles" \
    ENZAN_BIN_DIR="$(dirname "$enzan")"

# With cocotb 1.9, make succeeds whether or not the tests passed.
if grep -q -e '<failure' -e '<error' results.xml; then
    echo "FAIL cocotb"
    exit 1
fi
echo "PASS cocotb"
