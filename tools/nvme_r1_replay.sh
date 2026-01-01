#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The R1 replay in one command: the report and the extracted GPT writes of one rehearsal run, then the replay of those writes on the S1 GPT through the
# refuse policy (window guard) and the validate policy (med_gpt), the window check of the resulting disk, and the comparison with the report's verdict.
# Usage: nvme_r1_replay.sh <s1-gpt-hex.txt> <r1-ring.txt> <out dir> [--window <first-hex>,<last-hex>]
# Last line: "r1-replay: PASS" (exit 0) or "r1-replay: FAIL ...". The out dir keeps r1-report.md, r1_gpt_writes.bin and r1_order.txt.
set -euo pipefail
[ $# -ge 3 ] || { sed -n '4p' "$0" | cut -c3- >&2; exit 2; }
root=$(cd "$(dirname "$0")/.." && pwd)
s1=$1 log=$2 out=$3
shift 3
mkdir -p "$out"
python3 -I "$root/tools/nvme_reh_report.py" --s1 "$s1" --log "$log" -o "$out/r1-report.md" --extract-gpt "$out"
make -s -C "$root/tests/dbg_host" build/nvme_r1_replay
"$root/tests/dbg_host/build/nvme_r1_replay" "$s1" "$out" "$out/r1-report.md" "$@"
