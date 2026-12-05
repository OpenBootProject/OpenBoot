#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# win/gpu/agxumd/agx_user_seen.h is generated from tools/agxgen/agx3_user.xml and the .rpl replay sets under ./scratch/agxgen (the sets are not in this repository).
# With both present the header must equal a fresh run of the generator; without them the check is SKIPPED, visibly.
set -u
here="$(cd "$(dirname "$0")" && pwd)"
xml="${AGX_USER_XML:-$here/../../tools/agxgen/agx3_user.xml}"
sets="${AGX_RPL_DIR:-./scratch/agxgen}"
if [ ! -r "$xml" ] || [ ! -d "$sets" ]; then
    echo "SKIP check_user_block_seen ($xml or $sets not readable: the generated header was not re-derived)"
    exit 0
fi
if python3 -I "$here/tools/gen_user_block_seen.py" --check "$xml" "$sets" "$here/../../win/gpu/agxumd/agx_user_seen.h"; then
    echo "PASS check_user_block_seen (agx_user_seen.h equals a fresh run of the generator on the captured sets)"
else
    echo "FAIL check_user_block_seen: agx_user_seen.h is stale; regenerate: python3 tests/agxumd_host/tools/gen_user_block_seen.py $xml $sets win/gpu/agxumd/agx_user_seen.h"
    exit 1
fi
