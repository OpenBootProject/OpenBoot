#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The guest FATAL dump of an SError (openboot/src/el2_guest.c) must not lose its record to an optional register read.
#  1. The LSU/FED error-status registers (P and E names) are read only inside the four rd_*_err_sts helpers, and those only through
#     dbg_sysreg_read_guarded (an UNDEF on a core without the register is skipped, not a nested EL2 exception).
#  2. dump_fatal (the main record) holds no register read of the syndrome; el2_fatal flushes the lifeline (dc_civac_range) after dump_fatal and
#     BEFORE it calls dump_serror_syndrome.
#  3. Self-test: a planted unguarded read, and a syndrome call placed before the flush, must each fail.
# Final line: `check_fatal_syndrome: PASS`, or a message and exit 1.
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
src=${1:-$here/../../openboot/src/el2_guest.c}

verdict() { # SRC -> 0 ok, else message on stdout
    local f=$1 n
    n=$(grep -c 'SYS_IMP_APL_\(E_\)\?\(LSU\|FED\)_ERR_STS' "$f")
    [ "$n" = 4 ] || { echo "expected 4 LSU/FED register names, found $n"; return 1; }
    awk '
        /^static u64 rd_(e_)?(lsu|fed)_err_sts\(void\)/ { inrd = 1 }
        inrd && /^}/ { inrd = 0 }
        /SYS_IMP_APL_(E_)?(LSU|FED)_ERR_STS/ && !inrd { print "LSU/FED register read outside a rd_*_err_sts helper: " $0; bad = 1 }
        END { exit bad }' "$f" || return 1
    for r in rd_lsu_err_sts rd_fed_err_sts rd_e_lsu_err_sts rd_e_fed_err_sts; do
        grep -q "dbg_sysreg_read_guarded($r," "$f" || { echo "$r is not read through dbg_sysreg_read_guarded"; return 1; }
        [ "$(grep -c "\b$r\b" "$f")" = 2 ] || { echo "$r is used outside dbg_sysreg_read_guarded"; return 1; }
    done
    awk '
        /^static void dump_fatal\(/ { indump = 1 }
        indump && /^}/ { indump = 0 }
        indump && /L2C_ERR|dump_serror_syndrome|_ERR_STS/ { print "dump_fatal reads or calls the syndrome: " $0; bad = 1 }
        /^static void __attribute__\(\(noreturn\)\) el2_fatal\(/ { inf = 1 }
        inf && /dump_fatal\(f\);/ { d = 1 }
        inf && d && /dc_civac_range/ { flushed = 1 }
        inf && /dump_serror_syndrome\(f\);/ { if (!flushed) { print "dump_serror_syndrome before the lifeline flush"; bad = 1 } called = 1 }
        inf && /^}/ { inf = 0 }
        END { if (!called) { print "el2_fatal does not call dump_serror_syndrome"; bad = 1 } exit bad }' "$f" || return 1
}

out=$(verdict "$src") || { echo "check_fatal_syndrome: FAIL: $out"; exit 1; }
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
sed 's/dbg_sysreg_read_guarded(rd_e_lsu_err_sts, &lsu)/(lsu = rd_e_lsu_err_sts(), 1)/' "$src" >"$tmp/unguarded.c"
if verdict "$tmp/unguarded.c" >/dev/null; then echo "check_fatal_syndrome: FAIL: a planted unguarded read passed"; exit 1; fi
awk '/^    dump_fatal\(f\);/ { print "    dump_serror_syndrome(f);" } { print }' "$src" | grep -v '^    /\* Only now' >"$tmp/early.c"
if verdict "$tmp/early.c" >/dev/null; then echo "check_fatal_syndrome: FAIL: a planted early syndrome call passed"; exit 1; fi
echo "check_fatal_syndrome: PASS"
