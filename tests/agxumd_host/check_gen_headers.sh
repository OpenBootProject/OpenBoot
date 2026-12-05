#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# win/gpu/agxumd/gen/ holds generated code: the genpack headers (agx3_pack.h, agx3_user_pack.h, agx3_desc_pack.h, agx3_packrt.h) and agx3_rules_gen.h.
# Each must equal a fresh run of its generator from tools/agxgen of THIS repo (AGXGEN_DIR overrides); without it the check is SKIPPED, visibly.
set -u
here="$(cd "$(dirname "$0")" && pwd)"
root="${AGXGEN_DIR:-$here/../..}"   # the repo copy tools/agxgen is the source of truth (the external agxgen worktree lags it)
gen="$here/../../win/gpu/agxumd/gen"
if [ ! -r "$root/tools/agxgen/genpack.py" ] || [ ! -r "$root/tools/agxgen/rules.py" ]; then
    echo "SKIP check_gen_headers ($root/tools/agxgen not readable: the generated headers were not re-derived)"
    exit 0
fi
fail=0
if ! python3 -B "$here/tools/sync_pack_headers.py" --agxgen "$root" --check "$gen"; then
    echo "FAIL check_gen_headers: pack headers stale; regenerate: python3 tests/agxumd_host/tools/sync_pack_headers.py win/gpu/agxumd/gen"; fail=1
fi
if ! python3 -B "$here/tools/gen_rules_header.py" --agxgen "$root" --check "$gen/agx3_rules_gen.h"; then
    echo "FAIL check_gen_headers: agx3_rules_gen.h stale; regenerate: python3 tests/agxumd_host/tools/gen_rules_header.py win/gpu/agxumd/gen/agx3_rules_gen.h"; fail=1
fi
[ $fail = 0 ] && echo "PASS check_gen_headers (win/gpu/agxumd/gen equals a fresh run of genpack and gen_rules_header)"
exit $fail
