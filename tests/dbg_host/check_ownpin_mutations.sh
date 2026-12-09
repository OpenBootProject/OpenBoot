#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Mutation sanity for the N1 pin of a sideloaded development image (OB_SIDELOAD_OWN_PIN, owner decision 2026-12-06): each rule is deleted from a private copy; the test
# that owns it must then FAIL.
#  C (openboot/src/obslot_boot.c, test_obslot_ownpin.c built with -DOB_SIDELOAD_OWN_PIN=1): the parent's pin stands; a bad own slot, one of another install or group, or
#  one without a pin changes nothing; a measured boot is not a sideload; only the three pin fields are copied; the merged view exists only when selected.
#  Python (tools/hw-run/hw-run, tests/hwrun_host/test_ownpin.py): a release write run takes --shadow-slot only with the switch; the switch needs a pinned v2 slot file and a
#  release window run; a shipping-style flag set is refused.
# Final line: `check_ownpin_mutations: PASS (<n> mutations all caught)` or FAIL.
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
cd "$here" || exit 2
root=$here/../..
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
cflags=(-DDBG_HOST -DOBLINK -DOB_SIDELOAD_OWN_PIN=1 -std=gnu11 -O1 -w -I"$tmp/openboot/src" -I"$here/build" -I"$root/win/gpu/agxkmd/core" -I"$root/include" -I"$root/uefi/OpenBootPkg/Include" -I"$here")
csrcs=(apple_accept.c obslot_boot.c nvme_wlatch.c fdpkg.c lifeline_gpt.c nvme_derive.c obslot.c sha256.c nvme_med_guard.c nvme_gpt.c dbg/dbg_util.c fwpin.c)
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
    clang "${cflags[@]}" -o "$tmp/t" "$here/test_obslot_ownpin.c" "$here/dbg_test_main.c" "${srcs[@]}" "${fix[@]}" 2>"$tmp/err" || { cat "$tmp/err" >&2; return 2; }
    "$tmp/t" >/dev/null 2>&1
}
py_passes() { (cd "$tmp/py/tests/hwrun_host" && HWRUN_STATE_FILE="$tmp/state.json" python3 -m pytest -q -x test_ownpin.py >/dev/null 2>&1); }
mut_c() { # NAME OLD NEW [FILE]
    n=$((n + 1)); fresh_c
    edit "$tmp/openboot/src/${4:-obslot_boot.c}" "$2" "$3" || { echo "check_ownpin_mutations: FAIL cannot mutate '$1'" >&2; bad=$((bad + 1)); return; }
    c_passes; local rc=$?
    { [ $rc != 0 ] && [ $rc != 2 ]; } || { echo "check_ownpin_mutations: '$1' not caught (rc $rc)" >&2; bad=$((bad + 1)); }
}
mut_py() { # NAME FILE(relative to the py tree) OLD NEW
    n=$((n + 1)); fresh_py
    edit "$tmp/py/$2" "$3" "$4" || { echo "check_ownpin_mutations: FAIL cannot mutate '$1'" >&2; bad=$((bad + 1)); return; }
    py_passes && { echo "check_ownpin_mutations: '$1' not caught" >&2; bad=$((bad + 1)); }
}

fresh_c; c_passes || { echo "check_ownpin_mutations: FAIL the unmutated test_obslot_ownpin fails" >&2; exit 1; }
fresh_py; py_passes || { echo "check_ownpin_mutations: FAIL the unmutated test_ownpin.py fails" >&2; exit 1; }

mut_c "a measured boot is not a sideload"       'if (src == OBSLOT_SRC_MEASURED)
        return OBSLOT_OWNPIN_NOT_SIDELOADED;' 'if (0)
        return OBSLOT_OWNPIN_NOT_SIDELOADED;'
mut_c "only a parent slot takes a pin"          'if (src != OBSLOT_SRC_PARENT || !auth)' 'if (!auth)'
mut_c "the parent's pin stands"                 'if (auth->version >= 2 && auth->n1_size)' 'if (0)'
mut_c "a bad own slot changes nothing"          'if (own_rc != OBSLOT_OK)' 'if (0)'
mut_c "an empty own slot changes nothing"       'if (own_rc == OBSLOT_EMPTY || !own)' 'if (!own)'
mut_c "a v1 own slot pins nothing"              'own->version < 2 || ' ''
mut_c "an own slot without esp pins nothing"    ' || zero16(own->esp_guid)' ''
mut_c "an own slot without n1_size pins nothing" ' || !own->n1_size' ''
mut_c "an own slot without a sha pins nothing"  ' || (zero16(own->n1_sha256) && zero16(own->n1_sha256 + 16))' ''
mut_c "the same install"                        'if (memcmp(own->install_id, auth->install_id, 16))' 'if (0)'
mut_c "the same volume group"                   'if (memcmp(own->vgid, auth->vgid, 16))' 'if (0)'
mut_c "only the pin fields are copied"          '    *out = *auth; /*' '    *out = *own; /*'
mut_c "the pin readers see version 2"           '    out->version = 2;
' ''
mut_c "the merged view only when selected"      'return g.done && g.ownpin == OBSLOT_OWNPIN_USED ? &g.n1view : obslot_boot_get();' 'return &g.n1view;'
mut_c "used is not the zero state"              'OBSLOT_OWNPIN_OTHER_VGID, OBSLOT_OWNPIN_USED };' 'OBSLOT_OWNPIN_OTHER_VGID, OBSLOT_OWNPIN_USED = 0 };' obslot_boot.h
mut_c "the own parse verdict is kept"           'g.shadow_rc = rc;' 'g.shadow_rc = OBSLOT_OK;'

mut_py "a release write run needs the switch for --shadow-slot" tools/hw-run/hw-run 'if cls == "release" and write_owner_reason is not None and not own_pin:' 'if False:'
mut_py "the switch needs a release window run"  tools/hw-run/hw-run 'return "OB_SIDELOAD_OWN_PIN=1 is a release window run' 'return None; "OB_SIDELOAD_OWN_PIN=1 is a release window run'
mut_py "the switch needs a slot file"           tools/hw-run/hw-run 'return "OB_SIDELOAD_OWN_PIN=1 needs --shadow-slot' 'return None; "OB_SIDELOAD_OWN_PIN=1 needs --shadow-slot'
mut_py "the slot file must pin an N1 file"      tools/hw-run/hw-run 'return "OB_SIDELOAD_OWN_PIN=1: the --shadow-slot file pins no N1 file' 'return None; "OB_SIDELOAD_OWN_PIN=1: the --shadow-slot file pins no N1 file'
mut_py "the switch needs the lab hold"          tools/hw-run/hw-run 'return "OB_SIDELOAD_OWN_PIN=1 is a lab object: --flags needs OB_LAB_HOLD=1' 'return None; "OB_SIDELOAD_OWN_PIN=1 is a lab object: --flags needs OB_LAB_HOLD=1'
mut_py "the switch needs the hold"              tools/hw-run/hw-run 'return "OB_SIDELOAD_OWN_PIN=1 is a lab object: --flags needs the hold' 'return None; "OB_SIDELOAD_OWN_PIN=1 is a lab object: --flags needs the hold'
mut_py "an unused own pin is named"             tools/hw-run/hw-run 'if not line.startswith("obslot: n1 pin src=own-slot"):' 'if False:'
mut_py "an EL2 refusal under the switch is named" tools/hw-run/hw-run 'if fw_gate.get("wlan_refused"):' 'if False:'
mut_py "the own pin run's window is the parent's" tools/hw-run/hw-run 'if getattr(a, "shadow_slot", None) and OWN_PIN_FLAG not in caller:' 'if getattr(a, "shadow_slot", None):'

if [ "$bad" != 0 ]; then echo "check_ownpin_mutations: FAIL ($bad uncaught of $n mutations)"; exit 1; fi
echo "check_ownpin_mutations: PASS ($n mutations all caught)"
