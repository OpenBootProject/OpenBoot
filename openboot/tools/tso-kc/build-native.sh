#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# build-native.sh: build.sh for the NATIVE ANS production KC (ANS_NATIVE=1, no mediator): gate m5pro-ansnative-20261118, WLAN_BOOT/WLAN_FN1 in the flag set,
# OB_FD=fd-native-prod, version tag = the building commit, no reference-object comparisons. Derived from build.sh of prod-final-20261117d.
# Build the production no-boot-exec OpenBoot KC (openboot-nobx-kc.macho) and
# the matching installable raw objects (openboot.bin / openboot-full.bin /
# openboot-raw.elf), a development stream configuration. Host-only: no kmutil,
# no hardware, no ssh, no install.
#
# Provenance (KC-REVIEW-2, unchanged):
#  * Hard gate: the tree must be clean (git describe must not end in
#    -dirty), so build_tag.h/version_tag embed exactly the commit being
#    built. Recorded and verified in the final objects/image/KC.
#  * build/librust.a is REBUILT from rust/ sources every run with the
#    documented toolchain (~/.rustup/toolchains/
#    stable-x86_64-unknown-linux-gnu/bin on PATH) via the Makefile's own
#    rule (V=1 shows the cargo log). If cargo/rustc are missing the build
#    STOPS — no archive restore, no backup fallback.
#
# Configuration (production, install-write-5e91c0f flags.txt + MEMDVFS=1; TSO_GUEST=0 by default):
#  * Exact 5e91c0f production contents: OB_STANDALONE=1 OB_HOLD=1
#    OB_SETTINGS_WRITE=1 NVME_NO_WRITE=0 NVME_WRITE_GATE=m5pro-ansnative-20261118,
#    EL2_GUEST_CPUS=0, full INTEG_FLAGS, INPUT_SVC=tick TICK_CONSOLE=1 (no
#    TICK_STATUS: the Makefile refuses it with NVME_NO_WRITE=0), TSO_GUEST=1,
#    plus the install base flags (USBPT/DCP_ZC/NVME_MED/DCP_ZC_MODE120,
#    OPENBOOT_VERSION_TAG=$VERSION_TAG). USE_CLANG=1 is the host toolchain switch.
#  * OB_FD=./scratch/obans/fd-allcores-478eacac/OPENBOOT.fd for both the embedded
#    and the obpack path (openboot-full.bin is packed with --fd and verified
#    against it). kcbz=0: no __TEXT_BOOT_EXEC, raw _start entry in
#    __TEXT_EXEC; _rodata_end covers .init/.text (direct-EL2 XN).
#
# Safety/gates:
#  * make clean + full rebuild every run (KC_REPRO_DIR: later runs must
#    reproduce the same KC sha256).
#  * Raw images via the gated Makefile path (image layout / EL2 XN /
#    no-gadget / native-dark on the raw link + obpack verify/installed
#    layout), plus the write-install check set of
#    tools/install/build-install-object.sh: check_cpuperf_nowrite,
#    check_mtfw, check_svc_park, check_fail_test_token, check_nvme_med_flags.
#  * The KC ELF/objects pass EL2 XN / no-gadget / native-dark directly and
#    carry the write-gate banners (image-layout is chainload-specific, not
#    applicable to the KC layout).
#  * Windows-internal-capable proof: the image and the KC carry the
#    "Windows (internal)" menu entry exactly once (native write window);
#    the rejected test KC (tools/tso-kc test flags) lacked it.
set -euo pipefail

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
OB=$(CDPATH= cd -- "$HERE/../.." && pwd)
OUT=${OUT:-./tso-kc/prod-native}
KC_LD=$HERE/openboot-nobx-kc.ld
KC_BUILD=$OB/build/tso-kc
VA_BASE=0xFFFFFE0007004000
RUSTUP_BIN=~/.rustup/toolchains/stable-x86_64-unknown-linux-gnu/bin
OB_FD=${OB_FD:-./scratch/obans/fd-native-prod-a48568f8/OPENBOOT.fd}
export OB_FD

# Production configuration. One word per flag, grouped: base / write gate /
# INTEG_FLAGS / all-cores tick / TSO. Exactly install-write-5e91c0f
# flags.txt plus TSO_GUEST=1.
# TSO_GUEST (default 0 since prod-memdvfs1; TSO_GUEST=1 in the environment builds the TSO guest): with it the guest
# loses about a quarter of its STREAM bandwidth (hardware runs fix-tso1-*/fix-tso0-*, 2026-11-16: 86 vs 115 GB/s
# single-thread, 178-189 vs 244 GB/s all-thread).
# MEMDVFS (default 1; MEMDVFS=0 in the environment builds without it): the PMC voter enables and the load-following
# CLPC floor of src/memdvfs.h, which take the memory bandwidth from iBoot's 41 GB/s to the macOS level.
VERSION_TAG=${VERSION_TAG_OVERRIDE:-$(git -C "$OB" rev-parse --short=7 HEAD)} # VERSION_TAG_OVERRIDE: the embedded tag, e.g. oblink-<hash>
FLAGS="USE_CLANG=1 ARCH=aarch64-linux-gnu EL2_GUEST_CPUS=0 \
USBPT=1 DCP_ZC=1 NVME_MED=0 ANS_NATIVE=1 DCP_ZC_MODE120=1 \
OPENBOOT_VERSION_TAG=$VERSION_TAG OB_STANDALONE=1 OB_HOLD=1 OB_SETTINGS_WRITE=1 \
NVME_NO_WRITE=0 NVME_WRITE_GATE=m5pro-ansnative-20261118 \
MON_DOCKCHANNEL=1 NATIVE_KIS=1 DBG_GADGET=0 \
HWPROBE=1 SMC_INIT_PROBE=1 SMC_KEY_PROBE=1 SMC_PROBE_UI=1 \
CPUPERF_GUARD=1 CPUPERF_TSENS=1 CPUPERF_GTS_AUTO=1 CPUPERF_RAISE=1 \
CPUPERF_PSC_GATE=m5pro-integrated-20261114 CPUPERF_CPPC=1 CPUPERF_FANS=1 \
INPUT_SVC=tick TICK_CONSOLE=1 \
TSO_GUEST=${TSO_GUEST:-0} NVME_KC_BOOT_START=1 MEMDVFS=${MEMDVFS:-1} \
OB_SECUREBOOT_DEFAULT=${OB_SECUREBOOT_DEFAULT:-1} \
WLAN_BOOT=1 WLAN_FN1=1"
# OB_SECUREBOOT_DEFAULT (default 1; 0 in the environment builds without it): the internal-Windows boot asks the firmware for Secure Boot ON with no
# command-line token (src/boot_policy.c boot_secureboot_wanted); the boot command line's ob.secureboot=off|0 turns it off for one boot.
# KC_EXTRA_FLAGS: further MAKEVAR=value words appended to the production set (e.g. OB_PROF=1 for the EL2 profiler); recorded in flags.txt.
# shellcheck disable=SC2086
for w in ${KC_EXTRA_FLAGS:-}; do
    case "$w" in
        [A-Z]*=*) ;;
        *) echo "FAIL: KC_EXTRA_FLAGS word '$w' is not MAKEVAR=value"; exit 1 ;;
    esac
done
FLAGS="$FLAGS${KC_EXTRA_FLAGS:+ $KC_EXTRA_FLAGS}"
# KC_FLAG_OVERRIDES: MAKEVAR=value words that REPLACE the same variable of the production set (or are appended when it is new), so flags.txt lists each variable once.
# shellcheck disable=SC2086
for w in ${KC_FLAG_OVERRIDES:-}; do
    case "$w" in
        [A-Z]*=*) ;;
        *) echo "FAIL: KC_FLAG_OVERRIDES word '$w' is not MAKEVAR=value"; exit 1 ;;
    esac
    k=${w%%=*}
    case " $FLAGS " in
        *" $k="*) FLAGS=$(printf '%s' "$FLAGS" | sed -E "s/(^| )$k=[^ ]*/\\1$w/") ;;
        *) FLAGS="$FLAGS $w" ;;
    esac
done

mkdir -p "$KC_BUILD" "$OUT"
LOG=$OUT/build-log.txt
: > "$LOG"
exec > >(tee -a "$LOG") 2>&1

step() { printf '\n==> %s\n' "$*"; }

cd "$OB"

step "1/12 provenance gate: clean tree, record the exact commit"
GIT_DESCRIBE=$(git describe --tags --always --dirty)
GIT_HEAD=$(git rev-parse HEAD)
case "$GIT_DESCRIBE" in
    *-dirty) echo "FAIL: dirty tree ($GIT_DESCRIBE); commit before building"; exit 1 ;;
esac
# The embedded identifier is OPENBOOT_VERSION_TAG (5e91c0f, the exact
# production contents), exactly as install-write-5e91c0f's object embeds it;
# the building commit is recorded here and in the log for traceability.
echo "git HEAD:      $GIT_HEAD"
echo "git describe:  $GIT_DESCRIBE  (the building commit; the images embed VERSION_TAG=$VERSION_TAG)"

step "2/12 toolchain gate: cargo/rustc from the documented rustup toolchain"
PATH="$RUSTUP_BIN:$PATH"
export PATH
command -v cargo >/dev/null || { echo "FAIL: cargo not found under $RUSTUP_BIN"; exit 1; }
command -v rustc >/dev/null || { echo "FAIL: rustc not found under $RUSTUP_BIN"; exit 1; }
cargo --version
rustc --version

step "3/12 make clean (full rebuild, no stale objects)"
make $FLAGS clean > /dev/null

step "4/12 rebuild build/librust.a from rust/ sources (visible cargo log)"
mkdir -p "$KC_BUILD"   # build/ was cleaned in step 3
# The Makefile's own rule (single source of truth for flags/features),
# V=1 so the cargo log is on record. No restore/backup: sources -> archive.
# shellcheck disable=SC2086
make $FLAGS V=1 build/librust.a 2>&1 | tee "$KC_BUILD/librust-build.log"
RUST_SHA=$(sha256sum build/librust.a | cut -d' ' -f1)
echo "librust.a rebuilt from sources: sha256 $RUST_SHA"
grep -q . "$KC_BUILD/librust-build.log" || { echo "FAIL: empty librust build log"; exit 1; }

step "5/12 raw production images through the gated Makefile path (OB_FD=$OB_FD)"
# all: openboot.macho + openboot.bin (image layout / EL2 XN / no-gadget /
# native-dark gate the raw link); openboot-full.bin: obpack pack+verify with
# --fd and the installed-layout check. All run by the Makefile on every link.
# shellcheck disable=SC2086
make $FLAGS -j"$(nproc)" all build/openboot-full.bin
sha256sum build/openboot.macho build/openboot.bin build/openboot-full.bin build/openboot-raw.elf
echo "build_tag.h: $(cat build/build_tag.h)"
echo "build/input_svc_mode: $(cat build/input_svc_mode); build/tick_flags: $(cat build/tick_flags)"
# Capture the production config files now: the write-install check set of
# step 12 rebuilds build/dbg_cfg.h with default flags (and re-links two
# cpuperf objects), so the published copies must be taken before it runs.
cp build/dbg_cfg.h "$OUT/dbg_cfg.h"
case " $FLAGS " in
    *" OB_SECUREBOOT_DEFAULT=1 "*) grep -q 'OB_SECUREBOOT_DEFAULT 1' "$OUT/dbg_cfg.h" || { echo "FAIL: OB_SECUREBOOT_DEFAULT=1 requested but not in dbg_cfg.h"; exit 1; }
        echo "Secure Boot default: ON for the internal Windows (dbg_cfg.h OB_SECUREBOOT_DEFAULT 1)" ;;
esac
cp build/build_tag.h "$OUT/build_tag.h"
cp build/input_svc_mode "$OUT/input_svc_mode"
cp build/tick_flags "$OUT/tick_flags"

step "6/12 extract build vars from the Makefile (no Makefile edits)"
eval "$(make -s --no-print-directory $FLAGS \
        -f Makefile -f tools/tso-kc/print_objs.mk print-tools | grep -E '^[A-Z]+=')"
OBJS=$(make -s --no-print-directory $FLAGS \
        -f Makefile -f tools/tso-kc/print_objs.mk print-objs)
echo "CC=$CC"; echo "LD=$LD"; echo "OBJCOPY=$OBJCOPY"; echo "LDFLAGS=$LDFLAGS"
echo "flags: $FLAGS"
echo "OB_FD: $OB_FD  fd sha256: $(sha256sum "$OB_FD" | cut -d' ' -f1)"

step "7-10/12 the KC link and its gates (tools/tso-kc/link-kc.sh: prelink plist, link, EL2 XN / no-gadget / native-dark, flat binary, pre-applied rela, validate_kc)"
FLAGS="$FLAGS" bash "$HERE/link-kc.sh" | tee "$KC_BUILD/link-kc.log"
grep -q '^link-kc: PASS' "$KC_BUILD/link-kc.log" || { echo "FAIL: link-kc"; exit 1; }
# Write-gate banners in the KC image (the KC is a write build: NO_WRITE=0 with
# the maintainer gate; the PSC refusal set is re-verified on the sources in step 12).
KC_TMP_ELF="$KC_BUILD/openboot-nobx-kc.elf"
banner_n=$(grep -aoF 'nvme: build NO_WRITE=0 gate=m5pro-ansnative-20261118' "$KC_TMP_ELF" | wc -l)
[ "$banner_n" = 1 ] || { echo "FAIL: KC nvme write banner count $banner_n"; exit 1; }
banner_p=$(grep -aoF 'cpuperf: build PSC_WRITE=1 gate=m5pro-integrated-20261114' "$KC_TMP_ELF" | wc -l)
[ "$banner_p" = 1 ] || { echo "FAIL: KC cpuperf banner count $banner_p"; exit 1; }
echo "KC write banners: nvme NO_WRITE=0 gate + cpuperf PSC_WRITE=1 gate, once each"

step "10b/12 the FD package into the KC's payload slot (tools/obpack.py pack-kc + verify-kc, OB_FD): the daily KC boots UEFI from it"
python3 -I ../tools/obpack.py pack-kc --kc "$KC_BUILD/openboot-nobx-kc.macho" --fd "$OB_FD" --payload-tag openboot-kc \
    --fd-tag "$(sha256sum "$OB_FD" | cut -c1-16)" -o "$KC_BUILD/openboot-nobx-kc-fd.macho"
python3 -I ../tools/obpack.py verify-kc --kc "$KC_BUILD/openboot-nobx-kc.macho" --fd "$OB_FD" "$KC_BUILD/openboot-nobx-kc-fd.macho" | tee "$KC_BUILD/obpack-kc.txt"
grep -q '^obpack: PASS kc ' "$KC_BUILD/obpack-kc.txt" || { echo "FAIL: obpack verify-kc"; exit 1; }
python3 "$HERE/validate_kc.py" "$KC_BUILD/openboot-nobx-kc-fd.macho"

step "11/12 publish + reproducibility gate"
cp "$KC_BUILD/openboot-nobx-kc-fd.macho" "$OUT/openboot-nobx-kc.macho"
cp "$KC_BUILD/openboot-nobx-kc.macho" "$OUT/openboot-nobx-kc-nofd.macho"
cp build/openboot.bin "$OUT/openboot.bin"
cp build/openboot-full.bin "$OUT/openboot-full.bin"
cp build/openboot-raw.elf "$OUT/openboot-raw.elf"
KC_SHA=$(sha256sum "$OUT/openboot-nobx-kc.macho" | cut -d' ' -f1)
echo "KC sha256: $KC_SHA"
echo "provenance: production version string '$VERSION_TAG' in the final KC:"
KC_STRINGS=$(strings "$OUT/openboot-nobx-kc.macho")
grep -m1 "$VERSION_TAG" <<<"$KC_STRINGS" \
    || { echo "FAIL: version string not found in the KC image"; exit 1; }
n=$(grep -ac "$VERSION_TAG" "$OUT/openboot-nobx-kc.macho")
[ "$n" = 1 ] || { echo "FAIL: version string x$n in the KC, expect 1"; exit 1; }
echo "provenance: version string in the raw image:"
RAW_STRINGS=$(strings build/openboot.bin)
grep -m1 "$VERSION_TAG" <<<"$RAW_STRINGS" \
    || { echo "FAIL: version string not found in the raw image"; exit 1; }
n=$(grep -ac "$VERSION_TAG" build/openboot.bin)
[ "$n" = 1 ] || { echo "FAIL: version string x$n in the raw image, expect 1"; exit 1; }
echo "building commit $GIT_DESCRIBE recorded in $OUT/build-log.txt (not embedded: production convention, install-write-5e91c0f identical)"
if [ -n "${KC_REPRO_DIR:-}" ]; then
    mkdir -p "$KC_REPRO_DIR"
    if [ -f "$KC_REPRO_DIR/kc.sha256" ]; then
        OLD=$(cat "$KC_REPRO_DIR/kc.sha256")
        [ "$OLD" = "$KC_SHA" ] || { echo "FAIL: KC not reproducible: $OLD != $KC_SHA"; exit 1; }
        echo "reproducibility: matches previous run ($OLD)"
    else
        echo "$KC_SHA" > "$KC_REPRO_DIR/kc.sha256"
        echo "reproducibility: baseline stored ($KC_SHA)"
    fi
fi

echo "--- production configuration proof in final objects (captured before step 12)"
echo "--- dbg_cfg.h (the whole switch set; build_cfg.h holds only CFG=RELEASE, unset)"
cat "$OUT/dbg_cfg.h"
echo "input_svc_mode: $(cat "$OUT/input_svc_mode"); tick_flags: $(cat "$OUT/tick_flags"); build_tag.h: $(cat "$OUT/build_tag.h")"
echo "EL2_GUEST_CPUS / INPUT_SVC_TICK / TSO_GUEST as compiled: $(echo | $CC $CFLAGS -E -dM -x c - 2>/dev/null | grep -E 'EL2_GUEST_CPUS|INPUT_SVC_TICK|TSO_GUEST' | tr '\n' ' ')"
echo "tick objects in OBJS: $(echo "$OBJS" | tr ' ' '\n' | grep -c 'input_svc_tick\.o\|tso_h2a\.o') (expect 2)"
echo "--- Windows-internal-capable proof (the rejected test KC lacked the internal entry:"
echo "---    BOOT_HAVE_WINDOW needs the native window ops + NVME_WINDOW_CFG_SET, i.e. exactly this write build)"
# 1. the mediated write-gate banner: only a NVME_NO_WRITE=0 + gate build compiles the
#    window cfg; the rejected test KC shows 'nvme: build NO_WRITE=1' instead.
# 2. the compiled window ESP GUID bytes (the internal entry's partition).
python3 - "$OUT/openboot.bin" "$OUT/openboot-nobx-kc.macho" <<'PYEOF'
import sys
import os, uuid; esp_guid = uuid.UUID(os.environ['OB_ESP_GUID']).bytes_le   # the ESP partition GUID of the target machine (text form)
banner = b'nvme: build NO_WRITE=0 gate=m5pro-ansnative-20261118'
for path in sys.argv[1:]:
    d = open(path, 'rb').read()
    nb, ng = d.count(banner), d.count(esp_guid)
    assert nb == 1, f"{path}: write-gate banner x{nb}, expect 1"
    assert ng >= 1, f"{path}: window ESP GUID absent"
    print(f"{path}: write-gate banner x{nb}, window ESP GUID x{ng}")
PYEOF
UP=$(llvm-nm "$KC_BUILD/openboot-nobx-kc.elf" | awk '$3=="uefi_prepare"{print $1}')
[ -n "$UP" ] || { echo "FAIL: uefi_prepare not found"; exit 1; }
echo "uefi_prepare at 0x$UP; constant-1 vCPU limit check:"
# llvm-19 objdump aborts on this ELF family's .rela.dyn (ld ALIGN(0x4000)
# padding leaves sh_size % sh_entsize = 8; the raw openboot-raw.elf shows
# the identical 0xd8e8-size quirk — a tool parser defect, kmutil/iBoot never
# see the ELF). Disassemble a byte-identical-minus-rela copy; any objdump
# failure still fails the build.
DIS_ELF=$KC_BUILD/openboot-nobx-kc-norela.elf
DIS=$KC_BUILD/uefi_prepare.dis
llvm-objcopy --remove-section=.rela.dyn "$KC_BUILD/openboot-nobx-kc.elf" "$DIS_ELF"
if ! llvm-objdump -d "$DIS_ELF" \
        --start-address=0x$UP --stop-address=$((0x$UP + 0x900)) > "$DIS" 2>"$DIS.err"; then
    echo "FAIL: llvm-objdump failed: $(cat "$DIS.err")"; exit 1
fi
[ -s "$DIS" ] || { echo "FAIL: llvm-objdump produced no output"; exit 1; }
if grep -iE "mov\s+w[0-9]+, #0x1$|mov\s+w[0-9]+, #1$" "$DIS"; then
    echo "FAIL: constant-1 vCPU limit found in uefi_prepare"; exit 1
fi
echo "no constant-1 vCPU limit in uefi_prepare (count from cpu mask)"
{
    for s in 'dbg: kis' 'frozen both ways' 'endpoint stall' 'reconnect requested: Type-C re-attach' 'native:' 'OBFAILTEST:' 'nvme: build NO_WRITE=' 'nvme: write path compiled out' "$VERSION_TAG" 'gts:' 'mtfw'; do
        echo "$(grep -aoF "$s" "$OUT/openboot.bin" | wc -l) $s"
    done
    grep -aoE 'nvme: build NO_WRITE=[01]( gate=[A-Za-z0-9-]+)?' "$OUT/openboot.bin" | sort -u
    grep -aoE 'cpuperf: build PSC_WRITE=[01]( gate=[A-Za-z0-9-]+)?' "$OUT/openboot.bin" | sort -u
} > "$OUT/banner-strings.txt"
echo "$FLAGS" > "$OUT/flags.txt"
(cd "$OUT" && sha256sum openboot-nobx-kc.macho openboot-nobx-kc-nofd.macho openboot.bin openboot-full.bin openboot-raw.elf > SHA256SUMS)

step "12/12 write-install check set (tools/install/build-install-object.sh)"
# Runs LAST: check_cpuperf_nowrite deletes and re-links build/cpuperf_psc*.o
# and regenerates build/dbg_cfg.h with default flags. Everything published
# above is already copied out; these checks only read sources, the raw ELF
# and the published raw image.
for c in check_cpuperf_nowrite check_mtfw check_svc_park check_nvme_med_flags; do
    a=(); [ "$c" = check_mtfw ] && a=(build/openboot-raw.elf)
    bash ../tests/dbg_host/$c.sh "${a[@]}" > "$KC_BUILD/$c.txt" 2>&1 || \
        { tail -20 "$KC_BUILD/$c.txt" >&2; echo "FAIL: $c"; exit 1; }
    echo "$c: $(tail -n 1 "$KC_BUILD/$c.txt")"
done
bash ../tests/dbg_host/check_fail_test_token.sh "$OUT/openboot.bin"
# The explicit obpack proof on the published files and the exact FD (the
# Makefile verified the same pair on the link; this names what ships).
python3 -I ../tools/obpack.py verify --bin "$OUT/openboot.bin" --fd "$OB_FD" "$OUT/openboot-full.bin"
cp "$KC_BUILD"/check_cpuperf_nowrite.txt "$KC_BUILD"/check_mtfw.txt "$KC_BUILD"/check_svc_park.txt "$KC_BUILD"/check_nvme_med_flags.txt "$OUT/"
echo "published: $OUT/{openboot-nobx-kc.macho,openboot.bin,openboot-full.bin,openboot-raw.elf,SHA256SUMS,flags.txt,banner-strings.txt,build-log.txt}"
echo
echo "DONE: $OUT/openboot-nobx-kc.macho (sha256 $KC_SHA, version $VERSION_TAG, built at commit $GIT_DESCRIBE)"
