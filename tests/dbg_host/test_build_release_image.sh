#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# tools/build_release_image.sh with a stub make: it refuses without the build venv; otherwise it builds from a scratch copy of HEAD with the release profile flag of
# tools/install/build-install-object.sh release (OB_PROFILE=release), carries no gate id, and compiles no disk constants in (none exist).
set -u
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
s=$root/tools/build_release_image.sh
t=$(mktemp -d "${TMPDIR:-/tmp}/release-test.XXXXXX")
trap 'rm -rf "$t"' EXIT
fail() { echo "test_build_release_image: FAIL: $*" >&2; exit 1; }
mkdir -p "$t/bin" "$t/venv/bin" "$t/out"
printf '#!/bin/sh\nexit 0\n' > "$t/venv/bin/python3"; chmod +x "$t/venv/bin/python3"
cat > "$t/bin/make" <<'STUB'
#!/bin/bash
# stub: record the arguments and the header the build would see, then leave an image with the strings the script checks
dir=$2
echo "$*" > "$GT/make.args"
mkdir -p "$dir/build"
printf 'nvme: build WRITE-CAPABLE profile=release\0ob-release-marker: profile=release v1\0nvme: ns table:\0nvme: slot window=%%s\0' > "$dir/build/openboot.bin"
STUB
chmod +x "$t/bin/make"
export GT=$t PATH="$t/bin:$PATH"
run() { OB_BUILD_VENV=$t/venv "$@" bash "$s" "$t/out" 2>&1; }
printf '#!/bin/sh\nexit 1\n' > "$t/venv/bin/python3"
OB_BUILD_VENV=$t/venv bash "$s" "$t/out" 2>&1 | grep -q "cannot import cairosvg" || fail "a venv without the modules is not refused"
printf '#!/bin/sh\nexit 0\n' > "$t/venv/bin/python3"
res=$(OB_BUILD_VENV=$t/venv bash "$s" "$t/out" 2>&1) || fail "the build with an own header failed: $res"
grep -q "^release image: .*openboot-release-.*\.bin" <<<"$res" || fail "no image path printed"
args=$(cat "$t/make.args")
for f in "OB_PROFILE=release" "NVME_MED=1" "NVME_KC_BOOT_START=1"; do
    grep -q -- "$f" <<<"$args" || fail "make did not get $f"
done
for f in "NVME_WRITE_GATE" "NVME_NO_WRITE" "OB_GATE_IGNORE_PARENT_SLOT"; do
    grep -q -- "$f" <<<"$args" && fail "make got the retired $f"
done
# the profile of the install object build: the same variable in the same form
grep -q 'release) mflag="OB_PROFILE=release"' "$root/tools/install/build-install-object.sh" || fail "build-install-object.sh release flags changed: update the release script"
grep -q 'flags="NVME_MED=1 NVME_KC_BOOT_START=1 OB_PROFILE=release"' "$s" || fail "the release script does not pass OB_PROFILE=release"
# the release install object carries no hold: OB_HOLD=1 with OB_PROFILE=release is a Makefile error, so the install script derives OB_HOLD from the mode
grep -q 'release) mflag="OB_PROFILE=release"; hold=0' "$root/tools/install/build-install-object.sh" || fail "build-install-object.sh release does not set hold=0"
grep -q 'OB_HOLD=\$hold ' "$root/tools/install/build-install-object.sh" || fail "build-install-object.sh does not pass OB_HOLD from the mode"
grep -q 'OB_HOLD=1 OB_SETTINGS_WRITE' "$root/tools/install/build-install-object.sh" && fail "build-install-object.sh passes OB_HOLD=1 to every mode"
ls -d "$t/out"/.gate-src.* >/dev/null 2>&1 && fail "the scratch tree was not removed"
echo "test_build_release_image: PASS"
