#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Build, catalog and test-sign the obhid package on the Windows build VM (ssh build-vm, EWDK, work dir C:\build\obhid) and
# copy it back. Usage: build-obhid-vm.sh debug|release [outdir]   (default outdir: out/obhid-vm/<mode>, git-ignored)
# Output: obhid.sys obhid.inf obhid.cat obhid-test.cer (+ obhid.map, obhid.pdb, verify.log with the real infverif, Inf2Cat
# and signtool lines). The certificate is the one of tools/win/build-obhid.sh (OBHID_SIGN_DIR); it goes to the VM as a PFX file in
# C:\build\obhid\cert, never into a certificate store. The test root is untrusted on purpose: signtool verify says so.
# OBHID_VM_HOST=<ssh host> overrides "build-vm". With --linux-sys the sys of tools/win/build-obhid.sh (needs osslsigncode,
# OBHID_TOOLS) is catalogued and re-signed on the VM instead of the VM-built one.
set -euo pipefail

mode=${1:?usage: build-obhid-vm.sh debug|release [outdir] [--linux-sys]}
shift
case $mode in debug|release) ;; *) echo "build-obhid-vm: mode is debug or release" >&2; exit 1 ;; esac
top=$(cd "$(dirname "$0")/../.." && pwd)
out=$top/out/obhid-vm/$mode
linux_sys=0
for a in "$@"; do
    case $a in --linux-sys) linux_sys=1 ;; *) out=$a ;; esac
done
host=${OBHID_VM_HOST:-build-vm}
sign_dir=${OBHID_SIGN_DIR:-$HOME/.cache/openboot-obhid-sign}
vm='C:\build\obhid'
vmu=C:/build/obhid

# Same certificate as the Linux route, backdated so a VM clock behind the host's does not reject it.
# -not_before needs OpenSSL 3.4 or newer; an old or non-backdated certificate is replaced, never kept silently.
if [ ! -f "$sign_dir/obhid-test.key" ] || [ ! -f "$sign_dir/obhid-test.pem" ] ||
    ! openssl x509 -in "$sign_dir/obhid-test.pem" -noout -checkend 0 >/dev/null ||
    [ "$(openssl x509 -in "$sign_dir/obhid-test.pem" -noout -startdate | cut -d= -f2 | xargs -I{} date -u -d '{}' +%Y%m%d)" -gt 20260101 ]; then
    mkdir -p "$sign_dir"
    openssl req -x509 -newkey rsa:2048 -nodes -sha256 -not_before 20260101000000Z -days 4000 -subj "/CN=obhid-test" \
        -addext "keyUsage=digitalSignature" -addext "extendedKeyUsage=codeSigning" \
        -keyout "$sign_dir/obhid-test.key" -out "$sign_dir/obhid-test.pem" ||
        { echo "$(basename "$0"): openssl req -not_before failed (needs OpenSSL 3.4 or newer, have $(openssl version))" >&2; exit 1; }
fi
tmp=$(mktemp -d)
trap 'rm -rf "${tmp:?}"' EXIT
# 3DES/SHA1 PFX: Windows reads it everywhere
openssl pkcs12 -export -inkey "$sign_dir/obhid-test.key" -in "$sign_dir/obhid-test.pem" -out "$tmp/obhid-test.pfx" \
    -passout pass:obhid-test -certpbe PBE-SHA1-3DES -keypbe PBE-SHA1-3DES -macalg sha1
openssl x509 -in "$sign_dir/obhid-test.pem" -outform der -out "$tmp/obhid-test.cer"

ssh "$host" "mkdir $vm\\cert $vm\\in\\$mode 2>nul & rd /s /q $vm\\src 2>nul & mkdir $vm\\src" >/dev/null 2>&1 || true
scp -q -r "$top/win/input/obhid/kmdf" "$top/win/input/obhid/core" "$top/win/input/obhid/obhid.inf" "$host:$vmu/src/"
scp -q -r "$top/shared/obhid" "$host:$vmu/src/shared"
scp -q "$top"/tools/win/vm/obhid-build.cmd "$top"/tools/win/vm/obhid-pkg.cmd "$top"/tools/win/vm/obhid-sign.ps1 "$host:$vmu/"
scp -q "$tmp/obhid-test.pfx" "$tmp/obhid-test.cer" "$host:$vmu/cert/"

ssh "$host" "$vm\\obhid-build.cmd $mode" 2>&1 | grep '^obhid-build: ' | tee "$tmp/build.out" || true
grep -q "^obhid-build: $mode ok " "$tmp/build.out" || { echo "build-obhid-vm: VM build failed (logs in $vm\\out\\$mode)" >&2; exit 1; }
pkg_args=$mode
if [ $linux_sys = 1 ]; then
    bash "$top/tools/win/build-obhid.sh" "$mode" "$tmp/linux" >/dev/null 2>&1 || [ $? = 2 ]
    scp -q "$tmp/linux/obhid.sys" "$host:$vmu/in/$mode/obhid.sys"
    pkg_args="$mode linux"
fi
ssh "$host" "$vm\\obhid-pkg.cmd $pkg_args" 2>&1 | grep '^obhid-pkg:'

mkdir -p "$out"
for f in obhid.sys obhid.inf obhid.cat obhid-test.cer verify.log; do scp -q "$host:$vmu/pkg/$mode/$f" "$out/$f"; done
scp -q "$host:$vmu/out/$mode/obhid.map" "$host:$vmu/out/$mode/obhid.pdb" "$out/" 2>/dev/null || true

# Required results: INF valid, catalog made, both files signed; and the test-input code in debug only.
# infverif: /u (universal rules) is the gate; /w (Windows driver rules) must fail exactly ERROR(2084), see the script.
bash "$top/tools/win/check-infverif-log.sh" "$out/verify.log" || exit 1
[ "$(grep -c 'signer=CN=obhid-test' "$out/verify.log")" = 2 ] || { echo "build-obhid-vm: sys and cat are not both signed" >&2; exit 1; }
inj=$(grep -c -i -E 'obhid_inject|obhid_probe|obhid_core_route_inj|OBHID_TEST' "$out/obhid.map" || true)
if [ "$mode" = release ]; then
    [ "$inj" = 0 ] && ! strings -a "$out/obhid.sys" | grep -q -i -E 'obhid_inj|OBHID_TEST' ||
        { echo "build-obhid-vm: release image carries test-input code" >&2; exit 1; }
else
    [ "$inj" != 0 ] || { echo "build-obhid-vm: debug image lacks the test-input code" >&2; exit 1; }
fi
grep -E '^(INF is|ERROR|WARNING|# infverif|Catalog generation|# exit|sign |SignTool Error|Number of (files|errors))' "$out/verify.log" || true
(cd "$out" && sha256sum obhid.sys obhid.inf obhid.cat obhid-test.cer)
echo "build-obhid-vm: $mode package in $out"
