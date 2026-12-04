#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# bash tools/install/build-install-object.sh <write|nowrite> <out dir> [make vars...]: a clean build of one installable 1TR object of this checkout, packed with the
# FD of OB_FD (default: the FD of install-*-3fecd7c) and the evidence set of ./scratch/obans/install-*-3fecd7c/ written to <out dir>:
#   flags.txt build.log proofs.txt banner-strings.txt check_fail_test_token.txt nowrite-proof.txt (nowrite) openboot.bin openboot-raw.elf openboot-full.bin SHA256SUMS MD5SUMS
# Flags are 3fecd7c's plus the native-KIS object's (MON_DOCKCHANNEL=1 NATIVE_KIS=1 DBG_GADGET=0); extra make vars on the command line follow them.
# write: NVME_NO_WRITE=0 NVME_WRITE_GATE=$WRITE_GATE; nowrite: NVME_NO_WRITE=1. Never installs or runs anything.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
[ $# -ge 2 ] || { echo "usage: build-install-object.sh <write|nowrite> <out dir> [make vars...]" >&2; exit 64; }
mode=$1; out=$2; shift 2
WRITE_GATE=${WRITE_GATE:-m5pro-main-20261112}
export OB_FD=${OB_FD:-./scratch/obans/hv-TWIN-NOWRITE-standalone-fd4ad9e-20261112/OPENBOOT.fd}
case $mode in
    write) mflag="NVME_NO_WRITE=0 NVME_WRITE_GATE=$WRITE_GATE" ;;
    nowrite) mflag="NVME_NO_WRITE=1" ;;
    *) echo "build-install-object: mode is write or nowrite" >&2; exit 64 ;;
esac
tag=${TAG:-$(git -C "$root" rev-parse --short=7 HEAD)}  # TAG: the commit the object is named after, when HEAD is a later commit that touches nothing the image is built from
[ -z "$(git -C "$root" status --porcelain --untracked-files=no)" ] || { echo "build-install-object: tracked files are modified, commit first" >&2; exit 1; }
[ ! -e "$out" ] || [ -z "$(ls -A "$out")" ] || { echo "build-install-object: $out is not empty" >&2; exit 1; }
mkdir -p "$out"
flags="USE_CLANG=1 ARCH=aarch64-linux-gnu EL2_GUEST_CPUS=0 USBPT=1 DCP_ZC=1 NVME_MED=1 DCP_ZC_MODE120=1 OPENBOOT_VERSION_TAG=$tag OB_STANDALONE=1 OB_HOLD=1 OB_SETTINGS_WRITE=1 $mflag MON_DOCKCHANNEL=1 NATIVE_KIS=1 DBG_GADGET=0${*:+ $*}"
echo "$flags" > "$out/flags.txt"
cd "$root/openboot"
# shellcheck disable=SC2086
make $flags clean > /dev/null
# shellcheck disable=SC2086
make $flags all build/openboot-full.bin > "$out/build.log" 2>&1 || { tail -30 "$out/build.log" >&2; echo "build-install-object: make failed" >&2; exit 1; }
b=build
grep -E '^(check_[a-z0-9_]+|obpack|self-test|nowrite-proof): ' "$out/build.log" > "$out/proofs.txt"
needs="check_image_layout check_el2_xn_image obpack check_native_dark"
[[ " $* " == *" DBG_GADGET=1 "* ]] || needs="$needs check_no_gadget" # an OB_LINK=oblink image has the gadget on purpose
for need in $needs; do
    grep -q "^$need: PASS" "$out/proofs.txt" || { echo "build-install-object: no '$need: PASS' in the build" >&2; exit 1; }
done
cp $b/openboot.bin $b/openboot-raw.elf $b/openboot-full.bin "$out/"
# An image with CPUPERF_GUARD=1 (the integrated object) must also pass the CPU-control refusals and the trackpad-firmware / service-core checks.
if [[ " $* " == *" CPUPERF_GUARD=1 "* ]]; then
    for c in check_cpuperf_nowrite check_mtfw check_svc_park; do
        a=(); [ "$c" = check_mtfw ] && a=("$out/openboot-raw.elf")
        if bash "$root/tests/dbg_host/$c.sh" "${a[@]}" > "$out/$c.txt" 2>&1; then
            echo "$c: PASS $(tail -n 1 "$out/$c.txt" | sed -E "s/^$c: (PASS )?//")" >> "$out/proofs.txt"
        else
            tail -20 "$out/$c.txt" >&2; echo "build-install-object: $c failed" >&2; exit 1
        fi
    done
fi
python3 -I "$root/tools/obpack.py" verify --bin "$out/openboot.bin" --fd "$OB_FD" "$out/openboot-full.bin" > "$out/obpack-verify.txt"
# the slot is the only authority over the window: no disk GUID or window symbol in the ELF, the published object's slot region is zero (installer plan 2.5)
bash "$root/tests/dbg_host/check_nvme_slotgate.sh" --elf "$out/openboot-raw.elf" --object "$out/openboot-full.bin" > "$out/check_nvme_slotgate.txt" 2>&1 || { tail -20 "$out/check_nvme_slotgate.txt" >&2; echo "build-install-object: check_nvme_slotgate failed" >&2; exit 1; }
bash "$root/tests/dbg_host/check_fail_test_token.sh" "$out/openboot.bin" > /dev/null
echo "token count $(grep -ac 'OBFAILTEST:' "$out/openboot.bin" || true)" > "$out/check_fail_test_token.txt"
{
    for s in 'dbg: kis' 'frozen both ways' 'endpoint stall' 'reconnect requested: Type-C re-attach' 'native:' 'OBFAILTEST:' 'nvme: build NO_WRITE=' 'nvme: write path compiled out' "$tag" 'gts:' 'mtfw'; do
        echo "$(grep -aoF "$s" "$out/openboot.bin" | wc -l) $s"
    done
    grep -aoE 'nvme: build NO_WRITE=[01]( gate=[A-Za-z0-9-]+)?' "$out/openboot.bin" | sort -u
    grep -aoE 'cpuperf: build PSC_WRITE=[01]( gate=[A-Za-z0-9-]+)?' "$out/openboot.bin" | sort -u
} > "$out/banner-strings.txt"
if [ "$mode" = nowrite ]; then
    bash "$root/tools/nowrite_proof.sh" "$out/openboot-raw.elf" "$out/openboot.bin" 2>&1 | tee "$out/nowrite-proof.txt" >> "$out/proofs.txt"
    grep -q '^nowrite-proof: PASS' "$out/nowrite-proof.txt" || { echo "build-install-object: nowrite-proof failed" >&2; exit 1; }
fi
(cd "$out" && sha256sum openboot.bin openboot-raw.elf openboot-full.bin > SHA256SUMS && md5sum openboot.bin openboot-raw.elf openboot-full.bin > MD5SUMS)
echo "build-install-object: $mode $out sha256(full)=$(sha256sum "$out/openboot-full.bin" | cut -c1-64)"
