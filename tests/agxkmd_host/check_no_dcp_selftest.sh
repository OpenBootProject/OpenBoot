#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Self-test of check_no_dcp.sh: the guard must fail when grep cannot run, when a non-core agx_fb.h spells a display base, and pass on clean trees.
set -u
here=$(cd "$(dirname "$0")" && pwd)
t=$(mktemp -d)
trap 'chmod -R u+rwx "$t" 2>/dev/null; rm -rf "$t"' EXIT
fail=0
expect() { # name want_rc root
    CHECK_NO_DCP_ROOT="$3" bash "$here/check_no_dcp.sh" >/dev/null 2>&1
    rc=$?
    if [ "$rc" -ne "$2" ]; then echo "selftest FAIL $1: rc=$rc want $2"; fail=1; fi
}
mkdir -p "$t/clean/core" "$t/ok_core/core" "$t/dod" "$t/unread"
echo 'int x;' > "$t/clean/core/a.c"
echo '#define B 0x48ae00000ull' > "$t/ok_core/core/agx_fb.h"
echo '#define B 0x48ae00000ull' > "$t/dod/agx_fb.h"
echo 'dart_x' > "$t/unread/f.c"; chmod 000 "$t/unread/f.c"
expect clean 0 "$t/clean"
expect core_header_exempt 0 "$t/ok_core"
expect other_agx_fb_h_flagged 1 "$t/dod"
expect missing_root 1 "$t/nonexistent"
if [ "$(id -u)" -ne 0 ]; then expect unreadable_file 1 "$t/unread"; fi
[ $fail -eq 0 ] && echo "check_no_dcp selftest: ok"
exit $fail
