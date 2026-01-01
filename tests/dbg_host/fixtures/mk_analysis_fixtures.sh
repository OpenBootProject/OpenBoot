#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Rebuild the analysis fixtures.
#   usage: mk_analysis_fixtures.sh variants                  synthetic variants from t6050_adt_analysis.bin
#          mk_analysis_fixtures.sh base FULL_ADT.bin         the sanitised base from the private full dump,
#                                                            then verify, check (the dump itself is never committed)
set -eu
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../.." && pwd)
san="python3 -I $root/tools/adtsan/adtsan.py"
mkv="python3 -I $root/tools/adtsan/mkvariant.py"
base=$here/t6050_adt_analysis.bin
case ${1:-} in
base)
    full=${2:?private full ADT dump}
    $san sanitize "$full" "$base" --manifest "$here/t6050_adt_analysis.manifest.txt"
    $san verify "$full" "$base" --benign "$here/t6050_adt_analysis.benign.txt"
    $san check "$base"
    ;;
variants)
    $mkv set-ids 0x6050 0x0d "$base" "$here/adt_unknown_board.bin"
    $mkv set-ids 0x8103 0x0c "$base" "$here/adt_unknown_chip.bin"
    $mkv remove /arm-io/aic "$base" "$here/adt_no_aic.bin"
    $mkv set-compatible /arm-io/aic "aic,9" "$base" "$here/adt_aic_version.bin"
    $mkv set-compatible /arm-io/i2c0 "frobnicate,v1" "$base" "$here/adt_extra_block.bin"
    $mkv drop-prop /arm-io/aic reg "$base" "$here/adt_no_reg.bin"
    ;;
*)
    echo "usage: $0 variants | base FULL_ADT.bin" >&2
    exit 2
    ;;
esac
