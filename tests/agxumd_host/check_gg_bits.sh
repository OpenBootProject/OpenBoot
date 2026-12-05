#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# win/gpu/agxumd/gg_bits.tsv is the single source of the AGX_GG_* / AGX3C_GG_* define blocks and of gg_bits.md: the committed files must equal what tools/agxpkg/gen_gg_bits.py writes.
set -u
cd "$(dirname "$0")/../.." || exit 2
python3 -I tools/agxpkg/gen_gg_bits.py --check || { echo "check_gg_bits: FAIL"; exit 1; }
cmp -s tools/agx3c/native/agx3c.h win/gpu/agxumd/third_party/agx3c/agx3c.h || { echo "check_gg_bits: FAIL the two agx3c.h copies differ"; exit 1; }
echo "PASS check_gg_bits"
