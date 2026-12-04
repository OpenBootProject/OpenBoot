#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# tools/build_dual_gate_image.sh with a stub make: it refuses without OB_WINDOW_CFG, with the placeholder header and without the build venv; with a real-looking header it
# builds from a scratch copy where only nvme_window_cfg.h is replaced, passes the write identity flags of tools/install/build-install-object.sh write (NVME_NO_WRITE=0
# NVME_WRITE_GATE=<id>) plus the gate switches, and never touches the tracked header.
set -u
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
s=$root/tools/build_dual_gate_image.sh
t=$(mktemp -d "${TMPDIR:-/tmp}/gate-test.XXXXXX")
trap 'rm -rf "$t"' EXIT
fail() { echo "test_build_dual_gate_image: FAIL: $*" >&2; exit 1; }
mkdir -p "$t/bin" "$t/venv/bin" "$t/out"
printf '#!/bin/sh\nexit 0\n' > "$t/venv/bin/python3"; chmod +x "$t/venv/bin/python3"
cat > "$t/bin/make" <<'STUB'
#!/bin/bash
# stub: record the arguments and the header the build would see, then leave an image with the strings the script checks
dir=$2
echo "$*" > "$GT/make.args"
cp "$dir/src/nvme_window_cfg.h" "$GT/seen.h"
mkdir -p "$dir/build"
printf 'nvme: build NO_WRITE=0 gate=x\0nvme: nn=%%u (controller NN=\0obslot: parent slot IGNORED (gate build)\0nvme: dual old=%%s\0' > "$dir/build/openboot.bin"
STUB
chmod +x "$t/bin/make"
export GT=$t PATH="$t/bin:$PATH"
own=$t/own.h; sed 's/bdc37d87-80b2-4e7a-a799-54e9b399789a/11111111-2222-3333-4444-555555555555/; s/0x87, 0x7d, 0xc3, 0xbd/0x11, 0x11, 0x11, 0x11/' "$root/openboot/src/nvme_window_cfg.h" > "$own"
cmp -s "$own" "$root/openboot/src/nvme_window_cfg.h" && fail "the test header equals the placeholder"
run() { OB_BUILD_VENV=$t/venv "$@" bash "$s" "$t/out" 2>&1; }
env -u OB_WINDOW_CFG OB_BUILD_VENV=$t/venv bash "$s" "$t/out" 2>&1 | grep -q "OB_WINDOW_CFG=.*is required" || fail "no OB_WINDOW_CFG is not refused"
OB_WINDOW_CFG=$root/openboot/src/nvme_window_cfg.h OB_BUILD_VENV=$t/venv bash "$s" "$t/out" 2>&1 | grep -q "public placeholder" || fail "the placeholder header is not refused"
echo "x" > "$t/bad.h"; OB_WINDOW_CFG=$t/bad.h OB_BUILD_VENV=$t/venv bash "$s" "$t/out" 2>&1 | grep -q "NVME_WINDOW_CFG_SET" || fail "a header without the config marker is not refused"
printf '#!/bin/sh\nexit 1\n' > "$t/venv/bin/python3"
OB_WINDOW_CFG=$own OB_BUILD_VENV=$t/venv bash "$s" "$t/out" 2>&1 | grep -q "cannot import cairosvg" || fail "a venv without the modules is not refused"
printf '#!/bin/sh\nexit 0\n' > "$t/venv/bin/python3"
before=$(md5sum < "$root/openboot/src/nvme_window_cfg.h")
res=$(OB_WINDOW_CFG=$own OB_BUILD_VENV=$t/venv bash "$s" "$t/out" 2>&1) || fail "the build with an own header failed: $res"
grep -q "^dual gate image: .*openboot-dual-gate-.*\.bin" <<<"$res" || fail "no image path printed"
cmp -s "$own" "$t/seen.h" || fail "the build did not see the supplied header"
[ "$before" = "$(md5sum < "$root/openboot/src/nvme_window_cfg.h")" ] || fail "the tracked header changed"
args=$(cat "$t/make.args")
for f in "NVME_NO_WRITE=0" "NVME_WRITE_GATE=dualgate-" "NVME_WLATCH=1" "OB_DUAL_ENFORCE=1" "OB_GATE_IGNORE_PARENT_SLOT=1" "NVME_MED=1"; do
    grep -q -- "$f" <<<"$args" || fail "make did not get $f"
done
# the write identity of the install object build: the same two variables in the same form
grep -q 'write) mflag="NVME_NO_WRITE=0 NVME_WRITE_GATE=\$WRITE_GATE"' "$root/tools/install/build-install-object.sh" || fail "build-install-object.sh write flags changed: update the gate script"
grep -q 'NVME_NO_WRITE=0 NVME_WRITE_GATE=\$gate ' "$s" || fail "the gate script does not pass NVME_NO_WRITE=0 NVME_WRITE_GATE=<id>"
ls -d "$t/out"/.gate-src.* >/dev/null 2>&1 && fail "the scratch tree was not removed"
echo "test_build_dual_gate_image: PASS"
