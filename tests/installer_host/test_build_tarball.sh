#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Release tarball (tools/obinstall/build.sh) against a synthetic .pkg and lock, plus install.sh with fake tools.
# With OB_PYTHON_CACHE=<dir holding the pinned python .pkg> the real lock is checked too.
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
B=$ROOT/tools/obinstall
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
fail=0
ok() { echo "ok $1"; }
bad() { echo "FAIL $1${2:+ ($2)}"; fail=1; }
chk() { if [ "$2" = 0 ]; then ok "$1"; else bad "$1" "${3:-}"; fi; }

python3 -I "$ROOT/tests/installer_host/mkfakepkg.py" "$T/fk" || { echo "FAIL fixture"; exit 1; }
LOCK=$T/fk/fake.lock
build() { "$B/build.sh" --version "$1" --out "$2" --python-cache "$T/fk" --lock "${3:-$LOCK}" >/dev/null 2>"$T/err"; }

# 1. two builds are byte-equal (also from a different working directory and umask)
build 1.0.0 "$T/a"; rc=$?; chk build-ok $rc "$(cat "$T/err")"
(cd / && umask 077 && build 1.0.0 "$T/b"); cmp -s "$T/a/obinstall-1.0.0.tar.gz" "$T/b/obinstall-1.0.0.tar.gz"
chk two-builds-byte-equal $?

# 2. archive shape: sorted, mtime 0, uid/gid 0, gzip -n header; contents equal CONTENTS; forbidden names; size rule
cat > "$T/inspect.py" <<'P'
import fnmatch, sys, tarfile
tgz, contents, lock = sys.argv[1:4]
with open(tgz, "rb") as f:
    h = f.read(10)
assert h[:2] == b"\x1f\x8b" and h[4:8] == b"\0\0\0\0", "gzip header carries a timestamp"
names, errs = [], []
with tarfile.open(tgz) as tf:
    ms = tf.getmembers()
for m in ms:
    names.append(m.name)
    if m.mtime != 0 or m.uid != 0 or m.gid != 0 or m.uname or m.gname:
        errs.append("metadata " + m.name)
if names != sorted(names, key=lambda n: n.encode()):
    errs.append("members not sorted")
files = [m.name for m in ms if not m.isdir()]
want_file, want_tree = set(), []
for line in open(contents):
    line = line.strip()
    if not line or line.startswith("#"):
        continue
    k, v = line.split(None, 1)
    (want_file.add(v) if k == "file" else want_tree.append(v))
for f in files:
    if f not in want_file and not any(f.startswith(t) for t in want_tree):
        errs.append("not in CONTENTS: " + f)
for f in want_file:
    if f not in files:
        errs.append("CONTENTS file missing: " + f)
for t in want_tree:
    if not any(f.startswith(t) for f in files):
        errs.append("CONTENTS tree empty: " + t)
bad = ["*.im4p", "*.img4", "*.key", "*.pem", "*.pfx", "ftab*", "*Multitouch*"]
for f in files:
    b = f.rsplit("/", 1)[-1]
    if any(fnmatch.fnmatch(b, p) for p in bad):
        errs.append("forbidden member " + f)
bigok = [l.split(None, 1)[1].strip() for l in open(lock) if l.startswith("bigok ")]
for m in ms:
    if m.isfile() and m.size > 1 << 20:
        if not (m.name.startswith("python/") and m.name[len("python/"):] in bigok):
            errs.append("large file " + m.name)
print("\n".join(errs))
sys.exit(1 if errs else 0)
P
out=$(python3 -I "$T/inspect.py" "$T/a/obinstall-1.0.0.tar.gz" "$B/CONTENTS" "$LOCK" 2>&1); chk archive-shape-and-contents $? "$out"

# 3. kept/dropped selection from the lock; relocation target; version file; icns
tar xzf "$T/a/obinstall-1.0.0.tar.gz" -C "$T" --one-top-level=x 2>/dev/null || { mkdir -p "$T/x" && tar xzf "$T/a/obinstall-1.0.0.tar.gz" -C "$T/x"; }
X=$T/x
[ -f "$X/python/lib/python3.12/os.py" ] && [ ! -e "$X/python/lib/python3.12/test" ] && [ ! -e "$X/python/include" ] \
    && ! find "$X" -name __pycache__ | grep -q . && [ -x "$X/python/bin/python3" ]
chk lock-keep-drop $?
[ "$(cat "$X/VERSION")" = 1.0.0 ] && [ "$(head -c4 "$X/logo.icns")" = icns ] && [ -f "$X/devices/t6050/j716s.toml" ]
chk version-icns-device $?
grep -q '@OB_MIN_MACOS@' "$X/install.sh"; [ $? -ne 0 ] && grep -q "ob_min='26.0'" "$X/install.sh"
chk min-macos-substituted $?
# the tarball layout runs: src/ with slot/ beside it (gptread imports gptmodel from there), --help, and a dry-run preview on the fake system
(cd "$X" && python3 -I -B src/main.py --help >"$T/help.out" 2>&1); rc=$?
grep -q -- '--adopt' "$T/help.out"; chk tarball-main-help $((rc + $?)) "$(tail -3 "$T/help.out")"
out=$(python3 -I -B "$ROOT/tests/installer_host/tarball_layout.py" "$X" 2>&1); chk tarball-bundled-layout-preview $? "$(echo "$out" | tail -5)"
# the modules run directly from the tarball layout under python -I (no script directory on the path): local_source needs urlcache from its own
# directory, and the trackpad extraction needs ui_mtp_mtfw.py at the tarball root (obfwextract/mtfw.py imports it from `..`)
(cd "$X" && python3 -I -B src/local_source.py --help >"$T/ls.out" 2>&1); rc=$?
chk tarball-local-source-direct-run $rc "$(tail -3 "$T/ls.out")"
[ -f "$X/ui_mtp_mtfw.py" ]; chk tarball-has-ui-mtp-mtfw $?
(cd "$X" && python3 -I -B -c 'import sys; sys.path.insert(0, "obfwextract"); import mtfw
try:
    mtfw.payload_to_blob(b"x")
except mtfw.MtfwError:
    pass' >"$T/mt.out" 2>&1); chk tarball-mtfw-extraction-imports $? "$(tail -3 "$T/mt.out")"
# a source file edit changes the tarball (the build reads the tree, not a cache)
build 1.0.1 "$T/c"; cmp -s "$T/a/obinstall-1.0.0.tar.gz" "$T/c/obinstall-1.0.1.tar.gz"; [ $? -ne 0 ]
chk version-changes-output $?

# 4. wrong pkg sha256 -> exit 2, no tarball
sed 's/^sha256 .*/sha256 0000000000000000000000000000000000000000000000000000000000000000/' "$LOCK" > "$T/bad.lock"
"$B/build.sh" --version 9 --out "$T/d" --python-cache "$T/fk" --lock "$T/bad.lock" >/dev/null 2>&1; rc=$?
[ "$rc" = 2 ] && [ ! -e "$T/d/obinstall-9.tar.gz" ]; chk wrong-sha-exit-2 $?

# 5. install.sh with fake tools
mkdir -p "$T/bin"
for t in uname sw_vers sysctl arch codesign; do :; done
cat > "$T/bin/uname" <<'X'
#!/bin/sh
echo "${FAKE_UNAME:-Darwin}"
X
cat > "$T/bin/sw_vers" <<'X'
#!/bin/sh
echo "${FAKE_SW:-26.5.1}"
X
cat > "$T/bin/sysctl" <<'X'
#!/bin/sh
echo "${FAKE_TRANSLATED:-0}"
X
cat > "$T/bin/arch" <<'X'
#!/bin/sh
echo "arch $*" >> "$OBLOG"
X
cat > "$T/bin/codesign" <<'X'
#!/bin/sh
echo "codesign" >> "$OBLOG"
X
cat > "$T/bin/caffeinate" <<'X'
#!/bin/sh
echo "caffeinate $*" >> "$OBLOG"
shift
exec "$@"
X
chmod +x "$T"/bin/*
export OBLOG=$T/log
run() { : > "$OBLOG"; PATH="$T/bin:$PATH" "$@" 2>"$T/err" </dev/null; }

run env FAKE_UNAME=Linux sh "$X/install.sh" --version-check; rc=$?
[ $rc -ne 0 ] && [ ! -s "$OBLOG" ] && grep -q "macOS only" "$T/err"; chk refuses-non-darwin $?

run env FAKE_SW=25.9 sh "$X/install.sh" --version-check; rc=$?
[ $rc -ne 0 ] && [ ! -s "$OBLOG" ] && grep -q "too old" "$T/err"; chk refuses-old-macos $?
for v in 26.0 26.5.1 27 100.0; do
    run env FAKE_SW=$v sh "$X/install.sh" --version-check; chk "accepts-macos-$v" $? "$(cat "$T/err")"
done
run env FAKE_SW=9.99.9 sh "$X/install.sh" --version-check; [ $? -ne 0 ]; chk refuses-macos-9.99.9 $?

run env FAKE_TRANSLATED=1 sh "$X/install.sh" --version-check
grep -q "^arch -arm64 /bin/sh .*install.sh --version-check" "$OBLOG" && ! grep -q caffeinate "$OBLOG"
chk reexec-arm64-when-translated $?

run sh "$X/install.sh" --version-check; rc=$?
grep -qx "caffeinate -dis python/bin/python3 -I -B src/main.py --version-check" "$OBLOG" && grep -q "^python3 -I -B src/main.py --version-check" "$OBLOG" && [ $rc = 0 ]
chk exec-caffeinate-python $? "$(cat "$OBLOG")"
grep -q '^codesign' "$OBLOG"; chk reseals-before-run $?

if command -v setsid >/dev/null 2>&1; then
    : > "$OBLOG"; PATH="$T/bin:$PATH" setsid -w sh "$X/install.sh" install >/dev/null 2>"$T/err" </dev/null; rc=$?
    [ $rc -ne 0 ] && ! grep -q caffeinate "$OBLOG" && grep -q "no terminal" "$T/err"
    chk needs-tty-without-version-check $?
fi
grep -q '</dev/tty' "$B/install.sh"; chk reads-dev-tty $?

# 6. a truncated install.sh runs nothing
n=$(wc -c < "$B/install.sh"); cut=0; leaked=0
tr_log=$T/trlog
while [ "$cut" -lt "$n" ]; do
    head -c "$cut" "$X/install.sh" > "$T/trunc.sh"
    : > "$OBLOG"
    (cd "$X" && PATH="$T/bin:$PATH" sh "$T/trunc.sh" --version-check >/dev/null 2>&1 </dev/null)
    if [ -s "$OBLOG" ]; then leaked=1; echo "  leaked at $cut bytes: $(cat "$OBLOG")"; break; fi
    cut=$((cut + 3))
done
chk truncated-install-runs-nothing $leaked
tail -n1 "$B/install.sh" | grep -q '^ob_main "\$@"$'; chk body-in-function-called-last $?

# 7. real lock (only when the pinned pkg is available locally)
if [ -n "${OB_PYTHON_CACHE:-}" ] && [ -f "$OB_PYTHON_CACHE/$(sed -n 's/^url //p' "$B/python.lock" | xargs basename)" ]; then
    "$B/build.sh" --version 1.0.0 --out "$T/r" --python-cache "$OB_PYTHON_CACHE" >/dev/null 2>"$T/err"; chk real-lock-build $? "$(cat "$T/err")"
    out=$(python3 -I "$T/inspect.py" "$T/r/obinstall-1.0.0.tar.gz" "$B/CONTENTS" "$B/python.lock" 2>&1); chk real-lock-shape $? "$out"
else
    echo "SKIP real-lock (set OB_PYTHON_CACHE)"
fi
exit $fail
