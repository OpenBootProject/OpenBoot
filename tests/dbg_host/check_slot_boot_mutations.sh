#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Mutation sanity for the guards of the install slot's boot life (installer .1/2.2): each rule is deleted from a private copy; the test that owns it must then FAIL.
#  C (openboot/src/obslot_boot.c, test_obslot_fwd.c): a sideloaded image takes only its parent's slot; a shadow slot never opens a dual window; dual needs old and new to
#  agree and neither refused; the slot is taken once; the VGID is compared with /chosen; a shadow slot is not forwarded.
#  Python (tools/slot/expect.py, tools/hw-run/hw-run, tests/hwrun_host/test_shadow_check.py): a failing verdict fails, the verdict must follow its own old and new, new must
#  equal the host model's, a bad line aborts the run, the end-of-run rule needs a shadow line when a slot was given.
# Final line: `check_slot_boot_mutations: PASS (<n> mutations all caught)` or FAIL.
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
cd "$here" || exit 2
root=$here/../..
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
cflags=(-DDBG_HOST -DOBLINK -std=gnu11 -O1 -w -I"$tmp/openboot/src" -I"$here/build" -I"$root/win/agxkmd/core" -I"$root/include" -I"$root/uefi/OpenBootPkg/Include" -I"$here")
csrcs=(apple_accept.c obslot_boot.c nvme_wlatch.c fdpkg.c lifeline_gpt.c nvme_derive.c obslot.c sha256.c nvme_med_guard.c nvme_gpt.c dbg/dbg_util.c)
fix=("$here/fake_mem.c" "$here/gpt_fixture.c")
n=0; bad=0

fresh_c() { rm -rf "$tmp/openboot"; mkdir -p "$tmp/openboot"; cp -r "$root/openboot/src" "$tmp/openboot/src"; cp "$root/openboot/config.h" "$tmp/openboot/" 2>/dev/null; }
fresh_py() { rm -rf "$tmp/py"; mkdir -p "$tmp/py/tools" "$tmp/py/tests"; cp -r "$root/tools/hw-run" "$root/tools/host" "$root/tools/slot" "$tmp/py/tools/"; cp -r "$root/tests/hwrun_host" "$tmp/py/tests/"; }
# edit FILE OLD NEW: OLD must be present exactly once
edit() {
    python3 - "$1" "$2" "$3" <<'PY' || return 1
import sys
p, old, new = sys.argv[1:4]
s = open(p).read()
if s.count(old) != 1:
    sys.exit("mutation anchor not found exactly once: " + old)
open(p, "w").write(s.replace(old, new))
PY
}
c_passes() {
    local srcs=() f
    for f in "${csrcs[@]}"; do srcs+=("$tmp/openboot/src/$f"); done
    clang "${cflags[@]}" -o "$tmp/t" "$here/test_obslot_fwd.c" "$here/dbg_test_main.c" "${srcs[@]}" "${fix[@]}" 2>"$tmp/err" || { cat "$tmp/err" >&2; return 2; }
    "$tmp/t" >/dev/null 2>&1
}
py_passes() { (cd "$tmp/py/tests/hwrun_host" && HWRUN_STATE_FILE="$tmp/state.json" python3 -m pytest -q -x test_shadow_check.py >/dev/null 2>&1); }
mut_c() { # NAME OLD NEW [FILE]
    n=$((n + 1)); fresh_c
    edit "$tmp/openboot/src/${4:-obslot_boot.c}" "$2" "$3" || { echo "check_slot_boot_mutations: FAIL cannot mutate '$1'" >&2; bad=$((bad + 1)); return; }
    c_passes; local rc=$?
    { [ $rc != 0 ] && [ $rc != 2 ]; } || { echo "check_slot_boot_mutations: '$1' not caught (rc $rc)" >&2; bad=$((bad + 1)); }
}
mut_py() { # NAME FILE(relative to the py tree) OLD NEW
    n=$((n + 1)); fresh_py
    edit "$tmp/py/$2" "$3" "$4" || { echo "check_slot_boot_mutations: FAIL cannot mutate '$1'" >&2; bad=$((bad + 1)); return; }
    py_passes && { echo "check_slot_boot_mutations: '$1' not caught" >&2; bad=$((bad + 1)); }
}

fresh_c; c_passes || { echo "check_slot_boot_mutations: FAIL the unmutated test_obslot_fwd fails" >&2; exit 1; }
fresh_py; py_passes || { echo "check_slot_boot_mutations: FAIL the unmutated test_shadow_check fails" >&2; exit 1; }

mut_c "sideloaded image takes only the parent's slot" 'if (!in->sideloaded) {' 'if (1) {'
mut_c "init once"                                      '    if (g.done)
        return;' '    if (0)
        return;'
mut_c "vgid compared with /chosen"                     'memcmp(v->vgid, g.vgid, 16) ? "DIFFERS" : "ok"' '"ok"'
mut_c "a shadow slot is not forwarded"                 'if (!obslot_boot_get() || cap < OBSLOT_REGION_SIZE)' 'if (cap < OBSLOT_REGION_SIZE)'
mut_c "dual: only an authoritative slot"               'if (s->src != OBSLOT_SRC_MEASURED && s->src != OBSLOT_SRC_PARENT) {' 'if (0) {'
mut_c "dual: neither side refused"                     'if (s->oldr.rc || s->newr.rc) {' 'if (s->newr.rc) {'
mut_c "dual: the windows must agree"                   'if (strcmp(s->verdict, "agree")) {' 'if (0) {'
mut_c "accept: the digest must match"                  '!apple_accept_ok(sha, slot->install_id, nv, nv_len)' '0'
mut_c "parent src is not trusted from the record"      'g.src = OBSLOT_SRC_PARENT; /* the record' 'g.src = (enum obslot_src)f.src; /* the record'

mut_py "failing verdicts fail"            tools/slot/expect.py 'if d["verdict"] in FAIL_VERDICTS:' 'if False:'
mut_py "verdict follows old and new"      tools/slot/expect.py 'if want != d["verdict"]:' 'if False:'
mut_py "new equals the host model"        tools/slot/expect.py 'd["new"] != expect_new' 'False'
mut_py "no shadow line with a slot fails" tools/slot/expect.py '(slot_given or require) and not n_lines' 'False'
mut_py "bad shadow line aborts the run"   tools/hw-run/hw-run '        if "shadow-bad" in s:
            raise Stop("EXPECT"' '        if False:
            raise Stop("EXPECT"'
mut_py "bad line is an event"             tools/hw-run/hw-run '        if not ok:
            self.add(t, "shadow-bad", src, why[:300])' '        if False:
            self.add(t, "shadow-bad", src, why[:300])'
mut_py "require-shadow needs an obslot line"  tools/slot/expect.py 'if require and not n_obslot:' 'if False:'
mut_py "require-shadow needs a shadow line"   tools/slot/expect.py '(slot_given or require) and not n_lines' 'slot_given and not n_lines'
mut_py "require-shadow is a read-only gate"   tools/hw-run/hw-run 'return "--require-shadow is a read-only gate' 'return None; "--require-shadow is a read-only gate'
mut_c "own slot never read past the header's size" 'return hdr_slot_size < OBSLOT_REGION_SIZE ? hdr_slot_size : OBSLOT_REGION_SIZE;' 'return OBSLOT_REGION_SIZE;' obslot_boot.h
mut_py "shadow-slot is a read-only gate"  tools/hw-run/hw-run 'return "--shadow-slot is a read-only gate' 'return None; "--shadow-slot is a read-only gate'

if [ "$bad" != 0 ]; then echo "check_slot_boot_mutations: FAIL ($bad uncaught of $n mutations)"; exit 1; fi
echo "check_slot_boot_mutations: PASS ($n mutations all caught)"
