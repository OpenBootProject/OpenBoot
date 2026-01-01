#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The proxy's three "run code at a host-supplied address" requests (P_CALL, P_SMP_CALL, P_SMP_CALL_SYNC) take the address through
# proxy_exec_target (mmu_exec_call_ok, mmu_exec_prepare, mmu_exec_addr), so code runs only from the image and the exec pool (EL2_DRAM_XN),
# never from a raw cast of the request. Usage: check_proxy_exec.sh [proxy.c]
set -u
here=$(cd "$(dirname "$0")" && pwd)
f=${1:-$here/../../openboot/src/proxy.c}
rc=0

check() { # $1 = file
    local fn body
    fn=$(perl -0777 -ne 'print $1 if /static generic_func \*proxy_exec_target\(u64 addr\)\s*\{(.*?)\n\}/s' "$1")
    for need in mmu_exec_call_ok mmu_exec_prepare mmu_exec_addr; do
        grep -q "$need" <<<"$fn" || { echo "check_proxy_exec: proxy_exec_target does not call $need" >&2; return 1; }
    done
    # the case bodies from "case P_CALL" / "case P_SMP_CALL" up to the next "break;" after their use
    body=$(perl -0777 -ne 'while (/case P_(?:CALL|SMP_CALL|SMP_CALL_SYNC)\b.*?break;/sg) { print "$&\n" }' "$1")
    [ -n "$body" ] || { echo "check_proxy_exec: no P_CALL / P_SMP_CALL case found" >&2; return 1; }
    [ "$(grep -c 'proxy_exec_target(request->args\[[01]\])' <<<"$body")" -eq 2 ] || { echo "check_proxy_exec: P_CALL and P_SMP_CALL must each use proxy_exec_target" >&2; return 1; }
    if grep -Eq 'generic_func \*\)request->args|\(void \*\)request->args\[1\]|smp_call4\(request->args\[0\], *\(' <<<"$body"; then
        echo "check_proxy_exec: a case jumps to a raw request address" >&2
        return 1
    fi
    return 0
}

check "$f" || rc=1

# self-test: a raw cast planted in P_CALL, and a P_SMP_CALL that skips the helper, are both rejected
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
sed 's/generic_func \*f = proxy_exec_target(request->args\[0\]);/generic_func *f = (generic_func *)request->args[0];/' "$f" > "$tmp/a.c"
check "$tmp/a.c" 2>/dev/null && { echo "check_proxy_exec: self-test: raw P_CALL cast not rejected" >&2; rc=1; }
sed 's/proxy_exec_target(request->args\[1\])/(generic_func *)request->args[1]/' "$f" > "$tmp/b.c"
check "$tmp/b.c" 2>/dev/null && { echo "check_proxy_exec: self-test: raw P_SMP_CALL cast not rejected" >&2; rc=1; }
[ "$rc" -eq 0 ] && echo "check_proxy_exec: PASS"
exit $rc
