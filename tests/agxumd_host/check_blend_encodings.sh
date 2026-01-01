#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Every instruction of the eleven captured blending programs (macOS corpus r_bl_*: tools/agx3c/tests/data/blend_corpus.tsv = scene, id, bytes of the capture, the instruction as text)
# is parsed to the compiler's typed form and encoded by the compiler's own encoder: the bytes must equal the capture's byte for byte (lldcol 12999 / 13015, unpackflt 14433 / 14432,
# the 12-byte slot multiply 3184, op1028 with the negate modifier, fsel, fma with a uniform source, ...).  Per-family counts are printed.
# SKIP when the helper is not built: make -C tools/agx3c/native OUT=./scratch/agx-blend-build/native RA_GEN=<gen dir> test_text_bytes  (TEXT_BYTES=... overrides).
set -u
here=$(cd "$(dirname "$0")" && pwd)
ttb=${TEXT_BYTES:-./scratch/agx-blend-build/native/test_text_bytes}
tsv=$here/../../tools/agx3c/tests/data/blend_corpus.tsv
[ -x "$ttb" ] || { echo "SKIP check_blend_encodings: $ttb not built"; exit 0; }
out=$("$ttb" "$tsv") ; rc=$?
echo "$out" | tail -3
rows=$(wc -l < "$tsv")
echo "$out" | grep -q "^rows $rows  equal $rows  refused 0  different 0" || { echo "FAIL check_blend_encodings"; exit 1; }
for s in alpha premul add revsub min max mult const dual f16 mask off; do
  n=$(awk -F'\t' -v s="r_bl_$s" '$2==s' "$tsv" | wc -l); echo "  r_bl_$s: $n instructions"
done
echo "PASS check_blend_encodings ($rows instructions of 12 captured programs)"
