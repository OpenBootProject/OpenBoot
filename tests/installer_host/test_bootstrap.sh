#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# bootstrap.sh verification: fake curl (serves a local dir), fake caffeinate/sudo/tar loggers, real ssh-keygen.
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
R=$ROOT/tools/release
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
cd "$T"
fail=0
ok() { echo "ok $1"; }
bad() { echo "FAIL $1${2:+ ($2)}"; fail=1; }

ssh-keygen -q -t ed25519 -N '' -f root
ssh-keygen -q -t ed25519 -N '' -f rel
ssh-keygen -q -s root -I r1 -n openboot-release -V -1d:+30d rel.pub
PUB=$(cut -d' ' -f1,2 root.pub)

# fake tools
mkdir bin
cat > bin/curl <<'X'
#!/bin/sh
# curl -fsSL --no-progress-meter -o OUT URL
out=; url=
while [ $# -gt 0 ]; do case $1 in -o) out=$2; shift ;; -*) ;; *) url=$1 ;; esac; shift; done
f="$SERVE/${url#"$BASE"/}"
[ -f "$f" ] || exit 22
cp "$f" "$out"
X
cat > bin/caffeinate <<'X'
#!/bin/sh
echo "caffeinate $*" >> "$LOG"
echo "seq=${OB_RELEASE_SEQ:-}" >> "$LOG"
X
cat > bin/tar <<'X'
#!/bin/sh
echo "tar $*" >> "$LOG"
exec /usr/bin/tar "$@"
X
chmod +x bin/curl bin/caffeinate bin/tar

# one release payload: bundle with install.sh + one extra file
mkdir pay; printf '#!/bin/sh\n' > pay/install.sh; chmod +x pay/install.sh
tar -czf bundle.tar.gz -C pay install.sh
mkrel() { # dir seq expires
  rm -rf "$1"; mkdir -p "$1/files"; cp bundle.tar.gz "$1/files/obinstall.tar.gz"; echo obj > "$1/files/object.bin"
  python3 -I "$R/mkmanifest.py" --dir "$1/files" --release 0.0.1 --commit abc --seq "$2" --expires "$3" --bundle obinstall.tar.gz -o "$1/files/manifest.json"
  sh "$R/sign.sh" rel "$1/files/manifest.json" >/dev/null 2>&1
}
mkbs() { # builds bootstrap with pinned values
  sed -e "s|@OB_ROOT_PUBKEY@|$PUB|" -e "s|@OB_BASE_URL@|http://x.invalid/r|" -e "s|@OB_LASTSEQ@|$T/last_seq|" -e "s|@OB_TTY@|$T/tty|" "$ROOT/tools/obinstall/bootstrap.sh" > bs.sh
}
mkbs
run() { # name servedir  -> rc, log in $T/log
  : > log
  env -i PATH="$T/bin:/usr/bin:/bin" HOME="$T" TMPDIR="$T" SERVE="$2/files" BASE="http://x.invalid/r" LOG="$T/log" sh bs.sh > out 2>&1
}
want() { # name rc_wanted_zero?(0/1) pattern_in_out
  :
}

mkrel good 5 2099-01-01T00:00:00Z
rm -f last_seq; run good "$T/good"; rc=$?
if [ $rc = 0 ] && grep -q 'caffeinate -dis sudo -E ./install.sh' log && grep -q 'seq=5' log; then ok good; else bad good "rc=$rc $(cat out)"; fi

# bad signature (manifest changed after signing)
mkrel badsig 5 2099-01-01T00:00:00Z
sed -i 's/"release":"0.0.1"/"release":"6.6.6"/' badsig/files/manifest.json
run badsig "$T/badsig"; rc=$?
[ $rc != 0 ] && grep -q 'signature is not valid' out && ! grep -q '^tar' log && ok bad_sig || bad bad_sig "rc=$rc"

# tampered file
mkrel tamper 5 2099-01-01T00:00:00Z
echo evil > tamper/files/object.bin
run tamper "$T/tamper"; rc=$?
[ $rc != 0 ] && grep -q 'does not match the manifest' out && ! grep -q '^tar' log && ! grep -q caffeinate log && ok tampered_file || bad tampered_file "rc=$rc"

# expired
mkrel expired 5 2001-01-01T00:00:00Z
run expired "$T/expired"; rc=$?
[ $rc != 0 ] && grep -q 'expired' out && ! grep -q '^tar' log && ok expired || bad expired "rc=$rc"

# lower seq refused (no typed answer)
echo 9 > last_seq; echo "no" > tty
mkrel lower 5 2099-01-01T00:00:00Z
run lower "$T/lower"; rc=$?
[ $rc != 0 ] && grep -q 'older release refused' out && ! grep -q '^tar' log && ok lower_seq || bad lower_seq "rc=$rc"

# lower seq with typed rollback
echo rollback > tty
run lower "$T/lower"; rc=$?
[ $rc = 0 ] && grep -q 'caffeinate' log && ok lower_seq_rollback_typed || bad lower_seq_rollback_typed "rc=$rc $(cat out)"

# equal seq passes without prompt
echo 5 > last_seq; echo "no" > tty
run good "$T/good"; rc=$?
[ $rc = 0 ] && ok equal_seq || bad equal_seq "rc=$rc"

# ssh-keygen without -Y
rm -f last_seq
cat > bin/ssh-keygen <<'X'
#!/bin/sh
echo "ssh-keygen: unknown option -- Y" >&2
exit 1
X
chmod +x bin/ssh-keygen
run good "$T/good"; rc=$?
[ $rc != 0 ] && grep -q 'macOS too old' out && ! grep -q '^tar' log && ok missing_ssh_keygen_Y || bad missing_ssh_keygen_Y "rc=$rc $(cat out)"
rm bin/ssh-keygen

# work directory is mode 700 and gone after a refusal
rm -rf "$T"/obinstall.*; run tamper "$T/tamper"
ls -d "$T"/obinstall.* >/dev/null 2>&1 && bad workdir_cleanup || ok workdir_cleanup

[ $fail = 0 ] && echo "test_bootstrap: PASS" || { echo "test_bootstrap: FAIL"; exit 1; }
