#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
S=$ROOT/tools/install/h3-flip.sh
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
fail=0
chk() { if [ "$2" != "$3" ]; then echo "FAIL $1: got $3 want $2"; fail=1; else echo "ok $1"; fi; }
mkraw() { head -c 50331648 /dev/zero > "$1"; printf "\317\372\355\376" | dd of="$1" conv=notrunc 2>/dev/null; printf "OBFDPKG1" | dd of="$1" bs=1 seek=${2:-41910272} conv=notrunc 2>/dev/null; }
mkraw "$T/obj"
o=$(md5sum "$T/obj" | cut -d' ' -f1)
sh "$S" flip "$T/obj" "$T/bak" > "$T/out" 2>&1; chk flip 0 $?
cmp -l "$T/obj" "$T/bak" > "$T/cmp"
chk one-byte 1 "$(wc -l < "$T/cmp" | tr -d ' ')"
chk offset "41918465 377 0" "$(tr -s ' ' < "$T/cmp" | sed 's/^ //')"
grep -q "$o" "$T/out"; chk prints-md5 0 $?
sh "$S" flip "$T/obj" "$T/bak" >/dev/null 2>&1; chk refuse-backup-exists 1 $?
sh "$S" restore "$T/obj" "$T/bak" >/dev/null 2>&1; chk restore 0 $?
chk restore-md5 "$o" "$(md5sum "$T/obj" | cut -d' ' -f1)"
# wrapped object: 75-byte Image4-like prefix, payload, 3004-byte manifest trailer (3002 to 3004 seen on macOS 27.3; the tool must not depend on it)
mkraw "$T/raw"; { head -c 71 /dev/zero; printf "\317\372\355\376"; tail -c +5 "$T/raw"; head -c 3004 /dev/zero; } > "$T/wrap"
sh "$S" flip "$T/wrap" "$T/wb" > "$T/wo" 2>&1; chk wrapped-flip 0 $?
cmp -l "$T/wrap" "$T/wb" > "$T/wc"
chk wrapped-offset "$((71 + 41918464 + 1)) 377 0" "$(tr -s ' ' < "$T/wc" | sed 's/^ //')"
sh "$S" restore "$T/wrap" "$T/wb" >/dev/null 2>&1; chk wrapped-restore 0 $?
head -c 1000 /dev/zero > "$T/small"
sh "$S" flip "$T/small" "$T/b2" > "$T/o2" 2>&1; chk refuse-size 1 $?
grep -q ' 1000' "$T/o2"; chk prints-size 0 $?
mkraw "$T/nz"; printf "\377" | dd of="$T/nz" bs=1 seek=41918464 conv=notrunc 2>/dev/null
sh "$S" flip "$T/nz" "$T/b3" >/dev/null 2>&1; chk refuse-nonzero 1 $?
[ ! -e "$T/b3" ]; chk no-backup-on-refuse 0 $?
# layout 3: the package header is at 0x27b8000
mkraw "$T/l3" 41222144
sh "$S" flip "$T/l3" "$T/l3b" >/dev/null 2>&1; chk l3-flip 0 $?
cmp -l "$T/l3" "$T/l3b" > "$T/l3c"
chk l3-offset "41230337 377 0" "$(tr -s ' ' < "$T/l3c" | sed 's/^ //')"
sh "$S" restore "$T/l3" "$T/l3b" >/dev/null 2>&1; chk l3-restore 0 $?
# no package header at either offset
mkraw "$T/none" 12345678
sh "$S" flip "$T/none" "$T/nb" >/dev/null 2>&1; chk refuse-no-magic 1 $?
[ $fail = 0 ] && echo "test_h3_flip: PASS" || echo "test_h3_flip: FAIL"
exit $fail
