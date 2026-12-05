#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# tools/install/write-path-identity.sh on two small fixture object dirs (WPI_OBJDIR_OLD/NEW; no firmware is built):
#   identical dirs                               -> PASS, every write-class object counted (incl. dbg/dbg_pmp_m5b.o, dbg/dbg_pmp_m5c.o)
#   a changed byte in nvme.o                     -> FAIL nvme.o
#   lifeline_x.o only in the new dir             -> FAIL lifeline_x.o
#   nor_flash.o only in the old dir              -> FAIL nor_flash.o
#   a changed byte in dbg_pmp_m5b.o              -> FAIL dbg/dbg_pmp_m5b.o
#   a changed byte in dbg_pmp_m5c.o              -> FAIL dbg/dbg_pmp_m5c.o
#   dbg/dbg_core.o differs (not write class)     -> PASS, listed as "differing, not write class"
#   dbg_pmp_m5b.o moved to dbg/soc/t6050/, same bytes   -> PASS
#   the same with one changed byte                      -> FAIL dbg/soc/t6050/dbg_pmp_m5b.o
#   two write-class objects with one basename in a tree -> FAIL duplicate-basename
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
script=$here/../../tools/install/write-path-identity.sh
cc=${CC:-clang}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
fail() { echo "test_write_path_identity: FAIL $1"; exit 1; }

obj() { # obj <dir> <name> <return value>
    mkdir -p "$(dirname "$1/$2")"
    printf 'int f_%s(void) { return %s; }\n' "$(basename "$2" .o)" "$3" | "$cc" -c -x c -o "$1/$2" - || fail "fixture $2"
}
fixture() { # fixture <dir>: the baseline object set
    obj "$1" nvme.o 1
    obj "$1" lifeline.o 2
    obj "$1" nor_flash.o 3
    obj "$1" dbg/dbg_core.o 4
    obj "$1" dbg/dbg_pmp_m5b.o 5
    obj "$1" dbg/dbg_pmp_m5c.o 6
}
run() { # run <out name>: the script over $tmp/old and $tmp/new; sets rc, last
    WPI_OBJDIR_OLD=$tmp/old WPI_OBJDIR_NEW=$tmp/new bash "$script" - - - - "$tmp/$1" > "$tmp/$1.stdout" 2>&1
    rc=$?
    last=$(tail -n 1 "$tmp/$1.stdout")
}
fresh() { rm -rf "$tmp/old" "$tmp/new"; fixture "$tmp/old"; fixture "$tmp/new"; }

[ -f "$script" ] || fail "no $script"

fresh
run same
[ "$rc" = 0 ] || fail "identical dirs exit $rc"
[ "$last" = "write-path-identity: PASS 5 identical" ] || fail "identical dirs: last line '$last'"
cmp -s <(tail -n 1 "$tmp/same") <(echo "$last") || fail "the out file does not end with the printed verdict"

fresh
obj "$tmp/new" nvme.o 9
run changed
[ "$rc" = 1 ] || fail "changed nvme.o exit $rc"
[ "$last" = "write-path-identity: FAIL nvme.o" ] || fail "changed nvme.o: last line '$last'"

fresh
obj "$tmp/new" lifeline_x.o 5
run extra
[ "$rc" = 1 ] || fail "extra lifeline_x.o exit $rc"
[ "$last" = "write-path-identity: FAIL lifeline_x.o" ] || fail "extra lifeline_x.o: last line '$last'"

fresh
rm "$tmp/new/nor_flash.o"
run gone
[ "$rc" = 1 ] || fail "missing nor_flash.o exit $rc"
[ "$last" = "write-path-identity: FAIL nor_flash.o" ] || fail "missing nor_flash.o: last line '$last'"

fresh
obj "$tmp/new" dbg/dbg_pmp_m5b.o 9
run wpclass
[ "$rc" = 1 ] || fail "changed dbg_pmp_m5b.o exit $rc"
[ "$last" = "write-path-identity: FAIL dbg/dbg_pmp_m5b.o" ] || fail "changed dbg_pmp_m5b.o: last line '$last'"

fresh
obj "$tmp/new" dbg/dbg_pmp_m5c.o 10
run wpclassc
[ "$rc" = 1 ] || fail "changed dbg_pmp_m5c.o exit $rc"
[ "$last" = "write-path-identity: FAIL dbg/dbg_pmp_m5c.o" ] || fail "changed dbg_pmp_m5c.o: last line '$last'"

fresh
obj "$tmp/new" dbg/dbg_core.o 8
run nonwrite
[ "$rc" = 0 ] || fail "non-write difference exit $rc"
[ "$last" = "write-path-identity: PASS 5 identical" ] || fail "non-write difference: last line '$last'"
grep -q '^differing, not write class: dbg/dbg_core.o$' "$tmp/nonwrite" || fail "non-write difference is not listed"

fresh
mkdir -p "$tmp/new/dbg/soc/t6050"
mv "$tmp/new/dbg/dbg_pmp_m5b.o" "$tmp/new/dbg/soc/t6050/dbg_pmp_m5b.o"
run moved
[ "$rc" = 0 ] || fail "moved dbg_pmp_m5b.o exit $rc"
[ "$last" = "write-path-identity: PASS 5 identical" ] || fail "moved dbg_pmp_m5b.o: last line '$last'"

fresh
obj "$tmp/new" dbg/soc/t6050/dbg_pmp_m5b.o 9
rm "$tmp/new/dbg/dbg_pmp_m5b.o"
run movedchanged
[ "$rc" = 1 ] || fail "moved and changed dbg_pmp_m5b.o exit $rc"
[ "$last" = "write-path-identity: FAIL dbg/soc/t6050/dbg_pmp_m5b.o" ] || fail "moved and changed: last line '$last'"

fresh
obj "$tmp/new" dbg/soc/t6050/dbg_pmp_m5b.o 5
run dupname
[ "$rc" = 1 ] || fail "duplicate basename exit $rc"
case $last in "write-path-identity: FAIL duplicate-basename "*) ;; *) fail "duplicate basename: last line '$last'" ;; esac

echo "test_write_path_identity: PASS"
