#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Regenerates the oracle cases and runs the three tests of the port; writes results/*_per_family.tsv. Needs the oracle (unicorn python), the corpus TSVs and a built Makefile.port.
#   tests/run_port_tests.sh [WORKDIR]       WORKDIR defaults to /tmp/agx3ref-tests
set -e
cd "$(dirname "$0")/.."
PY=${PY:-./scratch/agxmetal-g17x/emu/uv/bin/python}
W=${1:-/tmp/agx3ref-tests}
IMG=${IMG:--}            # - = embedded image, or a libLLVM.dylib path
mkdir -p $W
$PY tests/make_cases.py $W/A_capture.tsv --files capture.tsv --rows --procs 16
$PY tests/make_cases.py $W/A_ktab.tsv --files ktab.tsv --rows --procs 8
$PY tests/make_cases.py $W/C_comp.tsv --files compiler.tsv --text --rows --procs 12
$PY tests/make_cases.py $W/C_ktab.tsv --files ktab.tsv --text --rows --procs 8
$PY tests/make_cases.py $W/B_sweep.tsv --files sweep.tsv --text --rows --procs 16
for f in A_capture A_ktab C_comp C_ktab B_sweep; do build-port/test_ref $IMG $W/$f.tsv - $W/R_$f.tsv | sed "s/^/$f: /"; done
python3 tests/summarize.py results corpus=$W/R_A_capture.tsv,$W/R_A_ktab.tsv sweep=$W/R_B_sweep.tsv compiler=$W/R_C_comp.tsv,$W/R_C_ktab.tsv
