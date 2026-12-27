#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Every host test of the obwlan driver (win/network/obwlan-n1). Usage: tests/obwlan_host/run.sh [random runs of the simulation, default 30].
# test_core, test_conn, test_ihv, test_sup and test_handshake.py cover the pure code in core/. test_sim runs the driver's own kmdf/obwlan.cpp on a simulated clock against a
# simulated firmware and Windows (test_sim.cpp, fakewdk.h). ihv_harness.c needs the Windows build machine (tools/win/test-obwlanihv.sh). None of it is a result on hardware.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
core=$here/../../win/network/obwlan-n1/core
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
san="-g -fsanitize=address,undefined -fno-sanitize=alignment -fno-sanitize-recover=undefined"
export ASAN_OPTIONS=detect_leaks=0
for t in core conn ihv sup; do
    # shellcheck disable=SC2086
    ${CC:-cc} -std=gnu11 -Wall -Wextra $san -o "$tmp/$t" "$here/test_$t.c"
    "$tmp/$t"
done
python3 -I "$here/test_handshake.py" "$tmp/conn"
# the names of the Windows headers the driver includes: empty, fakewdk.h has what it needs
mkdir -p "$tmp/inc/net"
for h in ntddk.h wdf.h initguid.h wdmguid.h ntstrsafe.h bcrypt.h netadaptercx.h net/virtualaddress.h wificx.h dot11wificxintf.h dot11wificxtypes.hpp TLVGeneratorParser.hpp; do
    : > "$tmp/inc/$h"
done
# -fpermissive, -w: the driver is written for MSVC, which checks it with /W4 /WX
# shellcheck disable=SC2086
${CXX:-g++} -std=gnu++17 -O1 -w -fpermissive -fshort-wchar -DOBWLAN_KERNEL $san -I "$tmp/inc" -I "$here" -I "$core" -o "$tmp/sim" "$here/test_sim.cpp"
"$tmp/sim" "${1:-30}"
