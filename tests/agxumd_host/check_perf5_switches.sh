#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# PERF.md section 8: the host groups that build passes run again with every round-5 UMD switch on (GenArena, GenFast 15, PoolMap 3, CodeSame, RenderDefer without RenderScope = no table,
# so the blob bytes stay comparable) and must give the same results; the repeat tests' pass bytes must equal the default run's.
set -e
cd "$(dirname "$0")"
ON="AGXUMD_GENARENA=1 AGXUMD_GENFAST=15 AGXUMD_POOLMAP=3 AGXUMD_CODESAME=1 AGXUMD_RENDERDEFER=1"
fail=0
for g in pipe gen1 m2 front scene d3d11 cdisp fmt rtsize; do
    a=$(build/test_$g 2>&1 | tail -1)
    b=$(env $ON build/test_$g 2>&1 | tail -1)
    if [ "$a" != "$b" ]; then echo "check_perf5_switches: test_$g differs with the switches on: '$a' vs '$b'"; fail=1; fi
done
h0=$(build/test_pipe 2>&1 | grep -o 'pass bytes [0-9a-f]*, one-draw [0-9a-f]*' || true)
h1=$(env $ON build/test_pipe 2>&1 | grep -o 'pass bytes [0-9a-f]*, one-draw [0-9a-f]*' || true)
if [ "$h0" != "$h1" ]; then echo "check_perf5_switches: pass bytes differ with the switches on"; fail=1; fi
[ $fail = 0 ] && echo "check_perf5_switches: OK (same results and pass bytes with the round-5 switches on)"
exit $fail
