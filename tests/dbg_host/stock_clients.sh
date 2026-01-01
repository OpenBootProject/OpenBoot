#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The RSP stub on a pty, driven by stock clients (spec 8, R9, R10). The stdlib transcript always
# runs and gates. gdb-multiarch and lldb run when installed; otherwise one loud SKIP line each and
# build/stock_clients_skipped, which the Makefile turns into the end of its final line.
set -u
cd "$(dirname "$0")" || exit 1
mkdir -p build
rm -f build/stock_clients_skipped

build/rsp_pty > build/rsp_pty.out &
stub=$!
socat_pid=
trap 'kill "$stub" $socat_pid 2>/dev/null; wait 2>/dev/null' EXIT

fail() {
    echo "stock-clients: $*" >&2
    exit 1
}

# $1 output file, $2 text it must contain
has() {
    grep -qF -- "$2" "$1" || fail "no '$2' in $1"
}

skip() {
    echo "SKIP stock-clients: $1 not installed"
    touch build/stock_clients_skipped
}

pty=
for _ in $(seq 50); do
    pty=$(sed -n 's/^PTY //p' build/rsp_pty.out)
    [ -n "$pty" ] && break
    sleep 0.1
done
[ -n "$pty" ] || fail "rsp_pty printed no PTY line"

python3 -I rsp_transcript.py "$pty" || fail "transcript failed"

if command -v gdb-multiarch >/dev/null; then
    timeout 60 gdb-multiarch -nx -batch -ex 'set architecture aarch64' -ex "target remote $pty" \
        -ex 'x/2gx 0x10023500000' -ex 'x/4gx 0x10023500000' -ex 'info registers pc' \
        -ex 'monitor help' -ex 'monitor info' -ex detach > build/gdb.out 2>&1
    has build/gdb.out 0x4f424c4c31445547
    grep -Eq '^pc[[:space:]]+0x1000([[:space:]]|$)' build/gdb.out || fail "no pc 0x1000 line in build/gdb.out"
    has build/gdb.out 'uefi launch'
    has build/gdb.out 'main: MAINLOOP'
    echo "gdb: PASS"
else
    skip gdb-multiarch
fi

lldb=$(command -v lldb || command -v lldb-19)
if [ -z "$lldb" ]; then
    skip lldb
elif ! command -v socat >/dev/null; then
    skip socat
else
    socat TCP-LISTEN:4444,reuseaddr FILE:"$pty",raw,echo=0 2> build/socat.log &
    socat_pid=$!
    sleep 0.5
    timeout 60 "$lldb" -b -o 'gdb-remote 127.0.0.1:4444' -o 'memory read -s8 -fx -c1 0x10023500000' \
        -o 'register read pc sp' -o 'process plugin packet monitor info' -o 'memory read 0x8' > build/lldb.out 2>&1
    has build/lldb.out 0x4f424c4c31445547
    has build/lldb.out 'pc = 0x0000000000001000'
    has build/lldb.out 'main: MAINLOOP'
    has build/lldb.out 'error:'
    kill -0 "$stub" 2>/dev/null || fail "rsp_pty died under lldb"
    echo "lldb: PASS"
fi
