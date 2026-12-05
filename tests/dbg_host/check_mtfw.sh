#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The trackpad firmware blob comes from the build or the build fails: the generator and make refuse a missing plist,
# the generated source carries the length, the hashes and the padded array, and the image holds the blob. The gate-grepped lines and the load step are checked in the source.
# Usage: check_mtfw.sh [elf]
set -u
here=$(cd "$(dirname "$0")" && pwd)
root=$here/../..
elf=${1:-$root/openboot/build/openboot-raw.elf}
plist=${MTFW_PLIST:-$(make -s --no-print-directory -C "$root/openboot" mtfw-plist 2>/dev/null)}
sha=3b9af5710bd0fa4b1af3c21886ea01dc55c199ab6147fbc47d6a2de41ba353d7
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
fail=0
skipped=0

# Scratch copy of the openboot/ Makefile: the cases that make files in build/ never touch the real tree.
mkdir -p "$tmp/openboot/build"
cp "$root/openboot/Makefile" "$tmp/openboot/Makefile"
ln -s "$root/openboot/src" "$tmp/openboot/src"
ln -s "$root/openboot/sysinc" "$tmp/openboot/sysinc"
ln -s "$root/tools" "$tmp/tools"
sc() { env -u MTFW_NONE -u MTFW_PLIST make -C "$tmp/openboot" USE_CLANG=1 "$@" 2>&1; }

# 1. The generator refuses a missing plist and leaves no output.
touch "$tmp/a.c"
err=$(python3 -I "$root/tools/ui/gen_mtfw_blob.py" /nonexistent/x.plist "$tmp/a.c" 2>&1 >/dev/null)
rc=$?
if [ "$rc" -ne 2 ] || ! grep -qF 'gen_mtfw_blob: no firmware plist at /nonexistent/x.plist' <<<"$err" || [ -e "$tmp/a.c" ]; then
    echo "check_mtfw: the generator must exit 2 with its message and remove the output for a missing plist (rc=$rc: $err)" >&2
    fail=1
fi

# 2. make refuses a missing plist, also when a stale generated source is present.
touch "$tmp/openboot/build/ui_mtfw_blob.c"
out=$(sc MTFW_PLIST=/nonexistent/x.plist build/ui_mtfw_blob.o)
rc=$?
if [ "$rc" -eq 0 ] || ! grep -qF 'mtfw: no trackpad firmware plist at /nonexistent/x.plist' <<<"$out"; then
    echo "check_mtfw: make must fail with the mtfw message for a missing plist (rc=$rc)" >&2
    fail=1
fi

# 2b. The blob/opt-out choice and the plist are link inputs: a change of either rewrites build/mtfw_sel, and both ELF rules depend on it.
sel() { cat "$tmp/openboot/build/mtfw_sel"; }
sc MTFW_PLIST=/p1 build/mtfw_sel >/dev/null
[ "$(sel)" = "blob /p1" ] || { echo "check_mtfw: stamp for the blob build is '$(sel)'" >&2; fail=1; }
out=$(sc MTFW_NONE=1 MTFW_PLIST=/p1 build/mtfw_sel)
{ [ "$(sel)" = none ] && grep -qF 'MTFW  build/mtfw_sel' <<<"$out" && grep -qF 'NO trackpad firmware' <<<"$out"; } ||
    { echo "check_mtfw: MTFW_NONE=1 must rewrite the stamp and warn at build time" >&2; fail=1; }
out=$(sc MTFW_PLIST=/p1 build/mtfw_sel)
{ [ "$(sel)" = "blob /p1" ] && grep -qF 'MTFW  build/mtfw_sel' <<<"$out"; } ||
    { echo "check_mtfw: leaving MTFW_NONE must rewrite the stamp (the default build would keep the stub)" >&2; fail=1; }
sc MTFW_PLIST=/p2 build/mtfw_sel >/dev/null
[ "$(sel)" = "blob /p2" ] || { echo "check_mtfw: a changed MTFW_PLIST must rewrite the stamp" >&2; fail=1; }
out=$(sc MTFW_PLIST=/p2 build/mtfw_sel)
if grep -qF 'MTFW  build/mtfw_sel' <<<"$out"; then
    echo "check_mtfw: an unchanged choice must not rewrite the stamp" >&2
    fail=1
fi
# 2c. The release profile carries no trackpad firmware (installer plan 5.1): MTFW_NONE=1 is forced and no warning is printed, a plist or MTFW_NONE=0 is refused, the stub object is linked
# (release_no_embedded_symbol), and the gate build keeps the embedded blob (gate_build_keeps_embedded).
out=$(sc OB_PROFILE=release build/mtfw_sel)
{ [ "$(sel)" = none ] && ! grep -qF 'NO trackpad firmware' <<<"$out"; } || { echo "check_mtfw: OB_PROFILE=release must force the none stamp without the opt-out warning" >&2; fail=1; }
objs=$(sc -pn OB_PROFILE=release build/mtfw_sel | grep -E '^MTFW_OBJECT')
grep -qF 'ui_mtfw_stub.o' <<<"$objs" && ! grep -qF 'ui_mtfw_blob.o' <<<"$objs" || { echo "check_mtfw: the release profile must link the stub, not the blob ($objs)" >&2; fail=1; }
out=$(sc OB_PROFILE=release MTFW_PLIST=/p1 build/mtfw_sel)
{ [ $? -ne 0 ] && grep -qF 'MTFW_PLIST is refused' <<<"$out"; } || { echo "check_mtfw: OB_PROFILE=release must refuse MTFW_PLIST" >&2; fail=1; }
out=$(sc OB_PROFILE=release MTFW_NONE=0 build/mtfw_sel)
grep -qF 'MTFW_NONE=1 is forced' <<<"$out" || { echo "check_mtfw: OB_PROFILE=release must refuse MTFW_NONE=0" >&2; fail=1; }
out=$(MTFW_PLIST=/p1 env -u MTFW_NONE make -C "$tmp/openboot" USE_CLANG=1 OB_PROFILE=release build/mtfw_sel 2>&1)
grep -qF 'MTFW_PLIST is refused' <<<"$out" || { echo "check_mtfw: OB_PROFILE=release must refuse MTFW_PLIST from the environment" >&2; fail=1; }
sc MTFW_PLIST=/p1 build/mtfw_sel >/dev/null
[ "$(sel)" = "blob /p1" ] || { echo "check_mtfw: the gate build must keep the embedded blob" >&2; fail=1; }
db=$(sc -pn MTFW_PLIST=/p2 build/openboot-raw.elf build/openboot.elf)
for e in build/openboot-raw.elf build/openboot.elf; do
    grep -E "^$e:" <<<"$db" | grep -qF build/mtfw_sel || { echo "check_mtfw: $e does not depend on build/mtfw_sel" >&2; fail=1; }
done

# 3. The generated source for the real plist.
if [ -e "$plist" ]; then
    if ! python3 -I "$root/tools/ui/gen_mtfw_blob.py" "$plist" "$tmp/b.c" >"$tmp/b.out"; then
        echo "check_mtfw: the generator failed on $plist" >&2
        fail=1
    else
        for s in 'ui_mtfw_blob_len = 81388;' 'ui_mtfw_blob_crc32 = 0x6282d8d8;' \
                 "ui_mtfw_blob_sha256[65] = \"$sha\";" 'ui_mtfw_blob[81392]'; do
            grep -qF "$s" "$tmp/b.c" || { echo "check_mtfw: generated source lacks: $s" >&2; fail=1; }
        done
        python3 -I - "$tmp/b.c" "$sha" <<'PY' || { echo "check_mtfw: the array bytes do not match the hash or the padding" >&2; fail=1; }
import hashlib, re, sys
src = open(sys.argv[1]).read()
b = bytes(int(x, 16) for x in re.findall(r"0x([0-9a-f]{2}),", src.split("ui_mtfw_blob[", 1)[1]))
sys.exit(0 if len(b) == 81392 and hashlib.sha256(b[:81388]).hexdigest() == sys.argv[2] and b[81388:] == bytes(4) else 1)
PY
    fi
else
    echo "SKIP mtfw: no plist"
    skipped=$((skipped + 1))
fi

# 4. The image holds the blob.
size=-
if [ -e "$elf" ]; then
    size=$(llvm-nm -S --defined-only "$elf" | awk '$4 == "ui_mtfw_blob" { print $2 }')
    if grep -qaF 'ob-release-marker: profile=release v1' "$elf"; then
        # a release image: the stub only, and no trace of the embedded firmware's sha256 line
        # (the linker may drop the unreferenced 8-byte stub altogether: no symbol is as good as the stub)
        [ "$size" = 0000000000000008 ] || [ -z "$size" ] || { echo "check_mtfw: a release image holds an embedded trackpad blob (ui_mtfw_blob size '$size')" >&2; fail=1; }
    elif [ "$size" = 0000000000000008 ] && { [ ! -e "$plist" ] || [ "${MTFW_NONE:-}" = 1 ]; }; then
        echo "SKIP mtfw: the image was built without a trackpad blob (MTFW_NONE=1 or no firmware plist here)"
        skipped=$((skipped + 1))
    elif [ "$size" = 0000000000000008 ]; then
        echo "check_mtfw: the image has NO trackpad blob (MTFW_NONE build)" >&2
        fail=1
    elif [ "$size" != 0000000000013df0 ]; then
        echo "check_mtfw: ui_mtfw_blob in the image has size '$size', want 0000000000013df0" >&2
        fail=1
    fi
else
    echo "SKIP mtfw: no firmware build"
    skipped=$((skipped + 1))
fi

# 5. The lines a hardware gate greps for are still printed, each by exactly one format string.
gate_line() { # file string [source directory]: 1 unless the file holds the string exactly once
    [ "$(grep -cF -- "$2" "${3:-$root/openboot/src}/$1" 2>/dev/null)" = 1 ] || { echo "check_mtfw: gate line missing: $2" >&2; return 1; }
}
gate_line ui_mtp_probe.c '"mtfw: blob %u bytes crc32 %08x sha256 %s ok\n"' || fail=1
gate_line ui_mtp_probe.c '"mtfw: load ok src=%s (%u touch reports, %u ms after upload)\n"' || fail=1
gate_line ui_mtp_probe.c '"mtfw: load FAILED (%s)\n"' || fail=1
gate_line ui_mtp_probe.c '"mtfw: slot blob rejected %s\n"' || fail=1
gate_line ui_mtp_probe.c '"mtfw: blob %u bytes crc32 %08x src=slot ok\n"' || fail=1
# The embedded blob stays the fallback (owner rule: the built-in trackpad firmware must load): it is still handed to the selection, and with no valid slot blob the unchanged
# embedded verdict and its line run. The linked symbol is checked in step 4.
gate_line ui_mtp_probe.c 'mtfw_select(&g_mtfw, mtfw_slot_view(), ui_mtfw_blob, ui_mtfw_blob_len, ui_mtfw_blob_crc32);' || fail=1
gate_line ui_mtp_probe.c 'mtfw_verdict(ui_mtfw_blob, ui_mtfw_blob_len, ui_mtfw_blob_crc32)' || fail=1
gate_line input_core.c '"input: settled in %u ms: mtp %s, keyboard %s, trackpad load %s\n"' || fail=1
gate_line input_core.c '"input: mtp serviced by cpu %d (poll %u us), status at 0x%lx (monitor input)\n"' || fail=1
# The release branch of the selection offers no embedded blob and names its none line; the gate branch above is what the lines before check (release_slot_only_line).
gate_line ui_mtp_probe.c 'mtfw_select(&g_mtfw, mtfw_slot_view(), NULL, 0, 0);' || fail=1
gate_line ui_mtp_probe.c '"mtfw: blob none (no slot blob)\n"' || fail=1
# the release selection call lies inside an #ifdef OB_RELEASE_PROFILE ... #else block that never names the embedded blob
rel_branch=$(awk '/^#ifdef OB_RELEASE_PROFILE/ { on = 1; next } on && /^#else/ { on = 0; next } on && /^#endif/ { on = 0; next } on { print }' "$root/openboot/src/ui_mtp_probe.c")
if ! grep -qF 'mtfw_select(&g_mtfw, mtfw_slot_view(), NULL, 0, 0);' <<<"$rel_branch" || grep -qE 'ui_mtfw_blob|mtfw_verdict' <<<"$rel_branch"; then
    echo "check_mtfw: the release branches of ui_mtp_probe.c are missing or name the embedded blob" >&2
    fail=1
fi
# Self-test (owner binding 1): a source tree whose ui_mtp_probe.c lost the "mtfw: load ok" line must fail the gate line check.
mkdir -p "$tmp/gate"
grep -vF '"mtfw: load ok src=' "$root/openboot/src/ui_mtp_probe.c" >"$tmp/gate/ui_mtp_probe.c"
gate_line ui_mtp_probe.c '"mtfw: load ok src=%s (%u touch reports, %u ms after upload)\n"' "$tmp/gate" 2>/dev/null &&
    { echo "check_mtfw: self-test: a source without the mtfw: load ok line passed" >&2; fail=1; }
# ... and one that no longer offers the embedded blob to the selection must fail too (the fallback would be gone)
sed 's/mtfw_select(&g_mtfw, mtfw_slot_view(), ui_mtfw_blob,/mtfw_select(\&g_mtfw, mtfw_slot_view(), NULL,/' "$root/openboot/src/ui_mtp_probe.c" >"$tmp/gate/ui_mtp_probe.c"
gate_line ui_mtp_probe.c 'mtfw_select(&g_mtfw, mtfw_slot_view(), ui_mtfw_blob, ui_mtfw_blob_len, ui_mtfw_blob_crc32);' "$tmp/gate" 2>/dev/null &&
    { echo "check_mtfw: self-test: a source that drops the embedded fallback passed" >&2; fail=1; }

# 6. The load step: the trackpad tick uploads the firmware and finishes with the load verdict, the mailbox tick runs it, a driver failure ends it.
body() { # file start-pattern: from the first line containing the pattern to the next line that is exactly "}"
    awk -v pat="$2" 'index($0, pat) { on = 1 } on { print } on && $0 == "}" { exit }' "$1"
}
check_load_src() { # file [input_core.c]
    local f=$1 core=${2:-$root/openboot/src/input_core.c} tp commit tick drv cut settle what want n
    tp=$(awk 'index($0, "UI_STATIC void tp_tick(u32 now_ms)") && !/;/ { on = 1 } on { print } on && $0 == "}" { exit }' "$f")
    commit=$(awk 'index($0, "UI_STATIC bool tp_commit(u32 now_ms)") && !/;/ { on = 1 } on { print } on && $0 == "}" { exit }' "$f")
    tick=$(body "$f" 'UI_BX void ui_mtp_tick')
    drv=$(body "$f" 'UI_STATIC void drv_fail')
    cut=$(body "$f" 'UI_BX void ui_mtp_launch_cut')
    settle=$(body "$core" 'u32 input_settle(u32 limit_ms, void (*service)(void))')
    for what in 'g_in.mtfw != MTFW_OK:1' 'mtp_pool_take(:1' 'd[i] = mtfw_word(&g_mtfw, i);:1' 'clean(g_pp + off:1' 'g_tp = TP_AFE;:2' \
                'tp_commit(now_ms):1' 'tp_finish(INPUT_LOAD_OK):1' 'mtfw_watch(:1'; do
        want=${what##*:}
        what=${what%:*}
        n=$(grep -cF -- "$what" <<<"$tp")
        [ "$n" -eq "$want" ] || { echo "check_mtfw: load step changed: $what (in tp_tick $n times, want $want)" >&2; return 1; }
    done
    # the commit sends the five bodies of mtfw_commit_bodies through the one tp_send call (openboot/src/mtfw_load.c, host-tested)
    for what in 'mtfw_commit_bodies(:1' 'tp_send(:1'; do
        want=${what##*:}
        what=${what%:*}
        n=$(grep -cF -- "$what" <<<"$commit")
        [ "$n" -eq "$want" ] || { echo "check_mtfw: load step changed: $what (in tp_commit $n times, want $want)" >&2; return 1; }
    done
    grep -qF 'tp_tick(now_ms);' <<<"$tick" || { echo "check_mtfw: load step changed: ui_mtp_tick does not call tp_tick" >&2; return 1; }
    grep -qF 'tp_finish(INPUT_LOAD_DRIVER_FAILED)' <<<"$drv" || { echo "check_mtfw: load step changed: drv_fail does not finish the load" >&2; return 1; }
    grep -qF 'tp_finish(INPUT_LOAD_NOT_AT_LAUNCH)' <<<"$cut" || { echo "check_mtfw: load step changed: ui_mtp_launch_cut does not finish the load" >&2; return 1; }
    grep -qF 'ui_mtp_launch_cut();' <<<"$settle" || { echo "check_mtfw: load step changed: input_settle does not call ui_mtp_launch_cut" >&2; return 1; }
}
src=$root/openboot/src/ui_mtp_probe.c
check_load_src "$src" || fail=1
# Self-test: each deleted line must fail the check.
mutant() { # what was deleted from $tmp/m.c, optional input_core.c copy
    check_load_src "$tmp/m.c" "${2:-}" 2>/dev/null && { echo "check_mtfw: self-test: a source without $1 passed the load step check" >&2; fail=1; }
}
for pat in 'tp_commit(now_ms)' 'd[i] = mtfw_word(&g_mtfw, i);' 'tp_finish(INPUT_LOAD_NOT_AT_LAUNCH)' 'mtfw_commit_bodies(' 'mtfw_watch(' \
           'tp_finish(INPUT_LOAD_OK)'; do
    awk -v pat="$pat" 'index($0, pat) { next } { print }' "$src" >"$tmp/m.c"
    mutant "$pat"
done
awk '/g_tp = TP_AFE;/ && !done { done = 1; next } { print }' "$src" >"$tmp/m.c"
mutant 'one g_tp = TP_AFE;'
awk '/UI_BX void ui_mtp_tick/ { on = 1 } on && index($0, "tp_tick(now_ms);") { on = 0; next } { print }' "$src" >"$tmp/m.c"
mutant 'tp_tick(now_ms); in ui_mtp_tick'
grep -v 'ui_mtp_launch_cut();' "$root/openboot/src/input_core.c" >"$tmp/core.c"
check_load_src "$src" "$tmp/core.c" 2>/dev/null && { echo "check_mtfw: self-test: input_settle without ui_mtp_launch_cut(); passed the load step check" >&2; fail=1; }

# 7. The blob generator's own tests.
if python3 -c 'import pytest' 2>/dev/null; then
    python3 -m pytest -q "$root/tests/ui_host/test_mtfw_blob.py" >"$tmp/pytest.out" 2>&1 || { cat "$tmp/pytest.out" >&2; echo "check_mtfw: test_mtfw_blob.py failed" >&2; fail=1; }
else
    echo "SKIP mtfw: no pytest"
    skipped=$((skipped + 1))
fi

if [ "$fail" -eq 0 ] && [ "$skipped" -ne 0 ]; then
    echo "check_mtfw: $skipped case(s) skipped, the rest pass"
elif [ "$fail" -eq 0 ]; then
    echo "check_mtfw: generator and make refuse a missing plist; blob 81388 bytes crc32 6282d8d8; image symbol 81392 bytes; gate lines and the load step present"
fi
exit "$fail"
