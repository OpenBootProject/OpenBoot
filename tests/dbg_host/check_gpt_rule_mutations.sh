#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Mutation sanity for the rules that keep a derived window off the GPT structures and the slot's descriptors inside the slot. Each rule is deleted from a
# private copy of openboot/src; the unit test of that file (and for derive, the differential fuzz) must then FAIL. A rule whose deletion nothing notices has no test.
# Final line: `check_gpt_rule_mutations: PASS (<n> mutations all caught)` or FAIL.
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
cd "$here" || exit 2
root=$here/../..
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
cflags=(-DDBG_HOST -DOBLINK -std=gnu11 -O1 -w -I"$tmp/src" -I"$root/win/gpu/agxkmd/core" -I"$root/include" -I"$root/uefi/OpenBootPkg/Include" -I"$here" -I"$root/tests/fixtures")
derive_srcs=(nvme_derive.c obslot.c sha256.c nvme_med_guard.c nvme_gpt.c dbg/dbg_util.c)
derive_fix=("$here/fake_mem.c" "$here/gpt_fixture.c")
obslot_srcs=(obslot.c sha256.c)
n=0; bad=0

# mutate FILE OLD NEW: fresh copy of the sources with OLD replaced by NEW in FILE (OLD must be present exactly once)
mutate() {
    rm -rf "$tmp/src"; cp -r "$root/openboot/src" "$tmp/src"
    python3 - "$tmp/src/$1" "$2" "$3" <<'PY' || return 1
import sys
p, old, new = sys.argv[1:4]
s = open(p).read()
if s.count(old) != 1:
    sys.exit("mutation anchor not found exactly once: " + old)
open(p, "w").write(s.replace(old, new))
PY
}
# caught NAME TESTSRC SRCS...: the unit test built from the mutated copy must fail (compile errors count as not caught)
caught_unit() {
    local name=$1 t=$2; shift 2
    local srcs=() f
    for f in "$@"; do srcs+=("$tmp/src/$f"); done
    local fix=()
    [ "$t" = test_nvme_derive.c ] && fix=("${derive_fix[@]}")
    clang "${cflags[@]}" -o "$tmp/t" "$here/$t" "$here/dbg_test_main.c" "${srcs[@]}" "${fix[@]}" 2>"$tmp/err" || { echo "mutation '$name': does not build" >&2; cat "$tmp/err" >&2; return 2; }
    "$tmp/t" >/dev/null 2>&1 && return 1
    return 0
}
caught_fuzz() {
    clang "${cflags[@]}" -o "$tmp/drv" "$here/derive_drv.c" "$tmp/src/nvme_derive.c" "$tmp/src/obslot.c" "$tmp/src/sha256.c" "$tmp/src/nvme_gpt.c" "$tmp/src/dbg/dbg_util.c" \
        "$here/fake_mem.c" "$here/gpt_fixture.c" 2>"$tmp/err" || return 2
    python3 -I "$root/tools/slot/fuzz_derive.py" --cases 1500 --seed 11 --drv "$tmp/drv" >/dev/null 2>&1 && return 1
    return 0
}
run() { # NAME FILE OLD NEW KIND
    local name=$1 file=$2 old=$3 new=$4 kind=$5 rc
    n=$((n + 1))
    mutate "$file" "$old" "$new" || { echo "check_gpt_rule_mutations: FAIL cannot mutate $name" >&2; bad=$((bad + 1)); return; }
    if [ "$kind" = derive ]; then
        caught_unit "$name" test_nvme_derive.c "${derive_srcs[@]}"; rc=$?
        [ $rc = 0 ] || { echo "check_gpt_rule_mutations: '$name' not caught by test_nvme_derive (rc $rc)" >&2; bad=$((bad + 1)); }
        caught_fuzz; rc=$?
        [ $rc = 0 ] || { echo "check_gpt_rule_mutations: '$name' not caught by the fuzz (rc $rc)" >&2; bad=$((bad + 1)); }
    elif [ "$kind" = derive-unit ]; then
        caught_unit "$name" test_nvme_derive.c "${derive_srcs[@]}"; rc=$?
        [ $rc = 0 ] || { echo "check_gpt_rule_mutations: '$name' not caught by test_nvme_derive (rc $rc)" >&2; bad=$((bad + 1)); }
    else
        caught_unit "$name" test_obslot.c "${obslot_srcs[@]}"; rc=$?
        [ $rc = 0 ] || { echo "check_gpt_rule_mutations: '$name' not caught by test_obslot (rc $rc)" >&2; bad=$((bad + 1)); }
    fi
}

# the unmutated tree must pass what the mutations are measured against
rm -rf "$tmp/src"; cp -r "$root/openboot/src" "$tmp/src"
caught_unit baseline test_nvme_derive.c "${derive_srcs[@]}" && { echo "check_gpt_rule_mutations: FAIL the unmutated test_nvme_derive fails" >&2; exit 1; }
caught_unit baseline test_obslot.c "${obslot_srcs[@]}" && { echo "check_gpt_rule_mutations: FAIL the unmutated test_obslot fails" >&2; exit 1; }

run "first_usable < 6"        nvme_derive.c 'v->pri.first_usable < 2 + ARRAY_LBAS || '                  ''                derive
run "last_usable > nsze-6"    nvme_derive.c ' || v->pri.last_usable > g->nsze - 2 - ARRAY_LBAS'          ''                derive
run "bak.alt_lba == 1"        nvme_derive.c ' || v->bak.alt_lba != 1'                                    ''                derive
run "bak.entries_lba"         nvme_derive.c ' || v->bak.entries_lba != g->nsze - 1 - ARRAY_LBAS'         ''                derive
run "pri.entries_lba"         nvme_derive.c ' || v->pri.entries_lba != 2'                                ''                derive-unit
run "area inside usable"      nvme_derive.c ' || af < v->pri.first_usable || al > v->pri.last_usable'    ''                derive
run "tp_off >= fixed part"    obslot.c      ' || v->tp_off < OBSLOT_FIXED_SIZE'                          ''                obslot
run "tp ends before trailer"  obslot.c      ' || (u64)v->tp_off + v->tp_size > (u64)size - SHA256_LEN'   ''                obslot
run "window mode needs nsze"  obslot.c      'v->mode != OBSLOT_MODE_READONLY && !v->nsze'                '0'               obslot
run "window mode needs vgid"  obslot.c      '(all_zero(v->vgid, 16) || all_zero(v->disk_guid, 16))'      '0'               obslot

# R6 is gone (an ESP outside the area is an Apple-set entry): re-adding an esp-outside refusal must be caught by the tests that pin the new rule
run "R6 esp-outside re-added" nvme_derive.c '    /* R7 */
    if (log_e) {' '    for (u32 i = 0; i < GPT_MAX_ENTRIES; i++) {
        const struct gpt_entry *e = &v->e[i];
        if (gpt_entry_used(e) && e != log_e && !touches(e, af, al) && !memcmp(e->type, GPT_WIN_TYPE[0], 16))
            REFUSE("esp-outside");
    }
    /* R7 */
    if (log_e) {' derive

if [ "$bad" != 0 ]; then echo "check_gpt_rule_mutations: FAIL ($bad uncaught of $n mutations)"; exit 1; fi
echo "check_gpt_rule_mutations: PASS ($n mutations all caught)"
