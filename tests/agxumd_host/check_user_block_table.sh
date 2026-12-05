#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# win/gpu/agxumd/agx_user_block.h is generated from tools/agxgen/agx3_user.xml of this repository.
# With the xml present the header must equal a fresh run of the generator; without it the check is SKIPPED, visibly.
set -u
here="$(cd "$(dirname "$0")" && pwd)"
xml="${AGX_USER_XML:-$here/../../tools/agxgen/agx3_user.xml}"
if [ ! -r "$xml" ]; then
    echo "SKIP check_user_block_table ($xml not readable: the generated header was not re-derived)"
    exit 0
fi
if python3 -I "$here/tools/gen_user_block_table.py" --check "$xml" "$here/../../win/gpu/agxumd/agx_user_block.h"; then
    echo "PASS check_user_block_table (agx_user_block.h equals a fresh run of the generator on agx3_user.xml)"
else
    echo "FAIL check_user_block_table: agx_user_block.h is stale; regenerate: python3 tests/agxumd_host/tools/gen_user_block_table.py $xml win/gpu/agxumd/agx_user_block.h"
    exit 1
fi
