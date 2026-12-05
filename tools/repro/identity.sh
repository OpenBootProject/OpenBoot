#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# identity.sh: proves that a repository change (a file move, a refactor) leaves the build outputs byte-identical.
# It reuses the fixed environment of tools/release/repro.sh (TZ=UTC, LC_ALL=C, fixed SOURCE_DATE_EPOCH) and builds each
# profile from a `git archive` of one ref at a fixed per-machine path, so path-dependent toolchains compare like with like.
# Hashes are toolchain-local: only "two refs, one machine" is meaningful; toolchain.txt sits next to every hash set.
#
# usage:
#   identity.sh build <ref> <outdir> [--profiles LIST]     LIST default G1,G2,G3,G3p (comma separated); G4r,G4n,G5 on request
#   identity.sh compare <refdir> <newdir> [--guards-ref <dir>]
#   identity.sh coverage <baseref> <ref> <outdir>
#   identity.sh drivers <ref> <outdir> <drv>...            drv: obans obhid obusbc obbt obwlan (needs OB_DRV_VM)
#   identity.sh drivers-compare <refdir> <newdir>
#   identity.sh drivers-touched <baseref> <ref>            drivers whose input set intersects the diff
# profiles:
#   G1   default dev image                  G2  published release (ci-build.sh: openboot.bin + installer tarball)
#   G3   integrated dev image + KC          G3p G3 + PMP_M5C=1
#   G4r / G4n   install objects (release / nowrite); need OB_FD (the firmware volume to pack)
#   G5   firmware volume (uefi/build.sh in the fixed clone $W/fdtree, certificates from $W/certs; needs EDK2_REFERENCE)
#   G6   driver packages: `drivers` (not part of `build`), compared on normalised PE images (tools/repro/pe_norm.py)
# environment:
#   OB_IDENTITY_DIR  work directory (default $HOME/.cache/openboot-identity)
#   OB_SECUREBOOT_CERT_DIR  G2 only; must be set for ci-build.sh, the openboot build does not read it
#   OB_FD            G4r/G4n: firmware volume path
#   EDK2_REFERENCE   G5: a local checkout of the pinned uefi/edk2 submodule (object store reference, avoids a network clone)
#   OB_DRV_VM        drivers: the ssh name of the Windows build VM (given to each driver script through its own variable)
# build writes in <outdir>: REF toolchain.txt golden.txt objects-<P>.txt <P>/ (outputs, objs.tar) and for G1 and G3p
# guards-<P>.txt + guards-<P>/ (the verdict of every tests/dbg_host/check_*.sh run in the identity tree).
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd "$here/../.." && pwd)
export TZ=UTC LC_ALL=C SOURCE_DATE_EPOCH=1700000000 OPENBOOT_VERSION_TAG=layoutcheck
W=${OB_IDENTITY_DIR:-$HOME/.cache/openboot-identity}

usage() { sed -n '/^# usage:/,/^# guards/p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//' >&2; exit 64; }
die() { echo "identity: $*" >&2; exit 1; }
nproc_() { nproc 2>/dev/null || echo 2; }

fresh_tree() { # <sha>
    rm -rf "$W/tree"
    mkdir -p "$W/tree"
    git -C "$repo" archive "$1" | tar -x -C "$W/tree"
}

record() { # <profile> <outdir> <file...>: copy the files, append sha256 + md5 lines
    local p=$1 out=$2 f
    shift 2
    mkdir -p "$out/$p"
    for f in "$@"; do
        cp "$f" "$out/$p/"
        echo "$p $(basename "$f") $(sha256sum "$f" | cut -d' ' -f1) $(md5sum "$f" | cut -d' ' -f1)" >> "$out/golden.txt"
    done
}

record_objects() { # <profile> <outdir>
    local p=$1 out=$2
    ( cd "$W/tree/openboot" && find build -name '*.o' | sort ) > "$out/objects-$p.txt"
    mkdir -p "$out/$p"
    ( cd "$W/tree/openboot" && tar --sort=name --mtime=@0 --owner=0 --group=0 --numeric-owner -cf "$out/$p/objs.tar" -T "$out/objects-$p.txt" )
}

run_guards() { # <profile> <outdir>
    local p=$1 out=$2 dir="$2/guards-$1" s rc o
    local tests="$W/tree/tests/dbg_host"
    rm -rf "$dir"
    mkdir -p "$dir"
    : > "$out/guards-$p.raw"
    for s in $(cd "$tests" && ls check_*.sh | grep -vx 'check_inline.sh'); do
        rc=0
        ( cd "$tests" && timeout 900 bash "./$s" ) > "$dir/$s.out" 2>&1 || rc=$?
        sed -i -e "s#$W/tree#<tree>#g" -e 's#/tmp/[A-Za-z0-9._/-]*#<tmp>#g' "$dir/$s.out"
        o=$(grep -v '^$' "$dir/$s.out" | tail -n 1 || true)
        printf '%s rc=%s | %s | %s\n' "$s" "$rc" "$o" "$(grep '^scan-count ' "$dir/$s.out" | paste -sd';' || true)" >> "$out/guards-$p.raw"
    done
    LC_ALL=C sort "$out/guards-$p.raw" > "$out/guards-$p.txt"
    rm -f "$out/guards-$p.raw"
}

flagvar() { # <file> <NAME>: the value of a NAME="..." line, read from the tree's own script
    sed -n "s/^$2=\"\\(.*\\)\"\$/\\1/p" "$1" | head -n 1
}

build_g3() { # <profile> <outdir> <extra flags>
    local p=$1 out=$2 extra=$3 base gpu F
    local script="$W/tree/tools/kdbridge/build-dev-images.sh"
    base=$(flagvar "$script" BASE)
    gpu=$(flagvar "$script" GPU_ON)
    [ -n "$base" ] && [ -n "$gpu" ] || die "BASE/GPU_ON not found in the tree's build-dev-images.sh"
    F="$base $gpu MTFW_NONE=1${extra:+ $extra}"
    local log="$out/$p/build.log"
    mkdir -p "$out/$p"
    (
        cd "$W/tree/openboot"
        # shellcheck disable=SC2086
        make clean $F > /dev/null
        # shellcheck disable=SC2086
        make -j"$(nproc_)" $F OPENBOOT_VERSION_TAG=layoutcheck build/openboot.bin build/openboot-raw.elf
        FLAGS="$F OPENBOOT_VERSION_TAG=layoutcheck" bash tools/tso-kc/link-kc.sh
    ) > "$log" 2>&1 || { tail -30 "$log" >&2; die "$p build failed"; }
    tail -n 1 "$log" | grep -q '^link-kc: PASS' || { tail -5 "$log" >&2; die "$p: link-kc did not end with PASS"; }
    local b="$W/tree/openboot/build"
    record "$p" "$out" "$b/openboot.bin" "$b/openboot-raw.elf" "$b/tso-kc/openboot-nobx-kc.macho"
    record_objects "$p" "$out"
    rm -f "$log"
}

build_profile() { # <sha> <profile> <outdir>
    local sha=$1 p=$2 out=$3
    echo "identity: building $p" >&2
    case $p in
    G1)
        fresh_tree "$sha"
        ( cd "$W/tree" && make -C openboot -j"$(nproc_)" USE_CLANG=1 MTFW_NONE=1 build/openboot.bin ) > "$W/g1.log" 2>&1 \
            || { tail -30 "$W/g1.log" >&2; die "G1 build failed"; }
        record G1 "$out" "$W/tree/openboot/build/openboot.bin"
        record_objects G1 "$out"
        run_guards G1 "$out"
        ;;
    G2)
        fresh_tree "$sha"
        rm -rf "$W/g2out"
        local cert=${OB_SECUREBOOT_CERT_DIR:-$W/certs-unused}
        mkdir -p "$cert"
        ( cd "$W/tree" && OB_SECUREBOOT_CERT_DIR=$cert tools/release/ci-build.sh "$W/g2out" 0.0.0-layout ) > "$W/g2.log" 2>&1 \
            || { tail -30 "$W/g2.log" >&2; die "G2 build failed"; }
        record G2 "$out" "$W/g2out/openboot.bin" "$W/g2out/obinstall-0.0.0-layout.tar.gz"
        record_objects G2 "$out"
        ;;
    G3)
        fresh_tree "$sha"
        build_g3 G3 "$out" ""
        ;;
    G3p)
        fresh_tree "$sha"
        build_g3 G3p "$out" "PMP_M5C=1"
        run_guards G3p "$out"
        ;;
    G4r | G4n)
        # build-install-object.sh needs a git checkout (it reads HEAD and the tracked-file state), so a fixed detached worktree is used
        # instead of the archive tree.
        : "${OB_FD:?G4 needs OB_FD (the firmware volume to pack)}"
        local mode=release extra=
        # the nowrite (gate) profile has no release-forced trackpad stub; the public tree has no firmware plist, so it is built without the trackpad
        [ "$p" = G4n ] && { mode=nowrite; extra=MTFW_NONE=1; }
        git -C "$repo" worktree remove --force "$W/wt" 2> /dev/null || true
        rm -rf "$W/wt" "$W/g4out"
        git -C "$repo" worktree add -q --detach "$W/wt" "$sha"
        # The listing of banner strings in the script ends in a grep that finds nothing in an image without the thermal guard and so ends the script
        # silently under `set -e`; the listing is evidence, not a check, so the profile makes that one grep non-fatal (the same edit at every ref).
        sed -i "s#^\\( *grep -aoE 'cpuperf: build PSC_WRITE.*| sort -u\\)\$#\\1 || true#" "$W/wt/tools/install/build-install-object.sh"
        grep -q "sort -u || true\$" "$W/wt/tools/install/build-install-object.sh" || die "$p: banner listing line not found in build-install-object.sh"
        git -C "$W/wt" update-index --assume-unchanged tools/install/build-install-object.sh
        # DBG_GADGET=1: the script's own default (DBG_GADGET=0, the native-only object) no longer links since the KIS removal; the gadget is in every image.
        ( cd "$W/wt" && TAG=layoutcheck OB_FD=$OB_FD bash tools/install/build-install-object.sh "$mode" "$W/g4out" DBG_GADGET=1 $extra ) > "$W/g4.log" 2>&1 \
            || { tail -30 "$W/g4.log" >&2; git -C "$repo" worktree remove --force "$W/wt" || true; die "$p build failed"; }
        record "$p" "$out" "$W/g4out/openboot.bin" "$W/g4out/openboot-full.bin"
        ( cd "$W/wt/openboot" && find build -name '*.o' | sort ) > "$out/objects-$p.txt"
        ( cd "$W/wt/openboot" && tar --sort=name --mtime=@0 --owner=0 --group=0 --numeric-owner -cf "$out/$p/objs.tar" -T "$out/objects-$p.txt" )
        git -C "$repo" worktree remove --force "$W/wt" || true
        ;;
    G5)
        : "${EDK2_REFERENCE:?G5 needs EDK2_REFERENCE (a local checkout of the pinned uefi/edk2)}"
        local fd="$W/fdtree" n
        [ -d "$fd/.git" ] || git clone -q "$repo" "$fd"
        git -C "$fd" fetch -q "$repo" "$sha"
        git -C "$fd" checkout -q --detach -f "$sha"
        git -C "$fd" submodule update -q --init --reference "$EDK2_REFERENCE" uefi/edk2
        if [ ! -f "$W/certs/pk.cer" ]; then
            bash "$repo/uefi/OpenBootPkg/Tools/make_dev_secure_boot_certs.sh" "$W/certs" > /dev/null
        fi
        rm -rf "$fd/Build"
        ( cd "$fd" && OB_SECUREBOOT_CERT_DIR=$W/certs ./uefi/build.sh ) > "$W/g5.log" 2>&1 \
            || { tail -30 "$W/g5.log" >&2; die "G5 build failed"; }
        n=$(find "$fd/Build" -name 'OPENBOOT.fd' | wc -l)
        [ "$n" -eq 1 ] || die "G5: expected exactly one OPENBOOT.fd, found $n"
        record G5 "$out" "$(find "$fd/Build" -name 'OPENBOOT.fd')"
        ;;
    *)
        die "unknown profile $p"
        ;;
    esac
}

cmd_build() {
    [ $# -ge 2 ] || usage
    local ref=$1 out=$2 profiles=G1,G2,G3,G3p sha p
    shift 2
    while [ $# -gt 0 ]; do
        case $1 in
        --profiles) profiles=${2:?}; shift 2 ;;
        *) usage ;;
        esac
    done
    sha=$(git -C "$repo" rev-parse --verify "$ref^{commit}") || die "unknown ref $ref"
    mkdir -p "$W" "$out"
    if [ -n "$(ls -A "$out")" ]; then # an existing outdir is appended to, for the same ref only
        [ "$(cat "$out/REF" 2> /dev/null)" = "$sha" ] || die "$out is not empty and holds another ref"
    fi
    echo "$sha" > "$out/REF"
    [ -f "$out/toolchain.txt" ] || {
        for c in "clang --version" "ld.lld --version" "llvm-objcopy --version" "make --version" "python3 --version" "rustc --version" "cargo --version" "uname -m" "which python3"; do
            echo "== $c"
            # shellcheck disable=SC2086
            $c 2>&1 | head -n 3 || true
        done
        echo "== python packages that shape generated assets"
        python3 -I -c 'import importlib.metadata as m
for n in ("cairosvg", "cairocffi", "pillow", "fonttools"):
    try:
        print(n, m.version(n))
    except Exception:
        print(n, "absent")' 2>&1 || true
    } > "$out/toolchain.txt"
    touch "$out/golden.txt"
    for p in ${profiles//,/ }; do # a rebuilt profile replaces its lines
        sed -i "/^$p /d" "$out/golden.txt"
    done
    for p in ${profiles//,/ }; do
        build_profile "$sha" "$p" "$out"
    done
    echo "identity: build done: $(wc -l < "$out/golden.txt") artefacts in $out" >&2
}

obj_diff() { # <profile> <refdir> <newdir>
    local p=$1 a="$2/$1/objs.tar" b="$3/$1/objs.tar" t i=0 shown=0
    [ -f "$a" ] && [ -f "$b" ] || { echo "  (no objs.tar on both sides for $p)"; return 0; }
    t=$(mktemp -d)
    mkdir -p "$t/a" "$t/b" "$t/ao" "$t/bo"
    tar -x -C "$t/a" -f "$a"
    tar -x -C "$t/b" -f "$b"
    ( cd "$t/a" && find . -name '*.o' | sort ) > "$t/al"
    ( cd "$t/b" && find . -name '*.o' | sort ) > "$t/bl"
    local f g
    while read -r f; do
        g=$f
        if [ ! -f "$t/b/$f" ]; then
            g=$(grep "/$(basename "$f")\$" "$t/bl" || true)
            [ "$(echo "$g" | grep -c .)" -le 1 ] || { echo "  duplicate basename $(basename "$f"): refusing to pair"; continue; }
            [ -n "$g" ] || { echo "  only in ref: $f"; continue; }
            [ "$(grep -c "/$(basename "$f")\$" "$t/al")" -eq 1 ] || { echo "  duplicate basename $(basename "$f"): refusing to pair"; continue; }
        fi
        i=$((i + 1))
        llvm-objcopy -g "$t/a/$f" "$t/ao/$i.o"
        llvm-objcopy -g "$t/b/$g" "$t/bo/$i.o"
        if ! cmp -s "$t/ao/$i.o" "$t/bo/$i.o"; then
            echo "  object differs: $f${g:+ ($g)}"
            if [ "$shown" -lt 3 ]; then
                shown=$((shown + 1))
                diff <(llvm-objdump -d -r -s -t "$t/a/$f") <(llvm-objdump -d -r -s -t "$t/b/$g") | head -40 || true
            fi
        fi
    done < "$t/al"
    while read -r g; do
        [ -f "$t/a/$g" ] || [ -n "$(grep "/$(basename "$g")\$" "$t/al" || true)" ] || echo "  only in new: $g"
    done < "$t/bl"
    rm -rf "$t"
}

cmd_compare() {
    [ $# -ge 2 ] || usage
    local refdir=$1 newdir=$2 gref=$1 fail=0 p f sha msha got
    shift 2
    while [ $# -gt 0 ]; do
        case $1 in
        --guards-ref) gref=${2:?}; shift 2 ;;
        *) usage ;;
        esac
    done
    local -A failed=()
    while read -r p f sha msha; do
        got=$(awk -v p="$p" -v f="$f" '$1 == p && $2 == f { print $3 }' "$newdir/golden.txt")
        if [ -z "$got" ]; then
            echo "NOT BUILT $p $f"
            fail=1
        elif [ "$got" = "$sha" ]; then
            echo "PASS $p $f"
        else
            echo "FAIL $p $f"
            fail=1
            failed[$p]=1
        fi
    done < "$refdir/golden.txt"
    for p in "${!failed[@]}"; do
        echo "object comparison for $p:"
        obj_diff "$p" "$refdir" "$newdir"
    done
    local g gp
    for g in "$gref"/guards-*.txt; do
        [ -f "$g" ] || continue
        gp=$(basename "$g")
        [ -f "$newdir/$gp" ] || { echo "NOT BUILT $gp"; continue; }
        python3 -I - "$g" "$newdir/$gp" "$gp" << 'PY' || fail=1
import re, sys
def load(path):
    d = {}
    for line in open(path):
        line = line.rstrip("\n")
        parts = line.split(" | ")
        head = parts[0].split(" rc=")
        scans = {}
        if len(parts) > 2 and parts[2]:
            for item in parts[2].split(";"):
                m = re.match(r"scan-count (\S+) (\S+) (\d+)$", item)
                if m:
                    scans[(m.group(1), m.group(2))] = int(m.group(3))
        d[head[0]] = (head[1], parts[1] if len(parts) > 1 else "", scans)
    return d
ref, new, name = load(sys.argv[1]), load(sys.argv[2]), sys.argv[3]
bad = 0
for k, (rc, last, scans) in sorted(ref.items()):
    if k not in new:
        print("FAIL %s %s missing" % (name, k)); bad = 1; continue
    nrc, nlast, nscans = new[k]
    why = []
    if rc != nrc: why.append("rc %s -> %s" % (rc, nrc))
    if last != nlast: why.append("last line differs: %r -> %r" % (last, nlast))
    for key, v in scans.items():
        if key in nscans and nscans[key] < v: why.append("scan-count %s %s %d -> %d" % (key[0], key[1], v, nscans[key]))
    if why:
        print("FAIL %s %s: %s" % (name, k, "; ".join(why))); bad = 1
if not bad:
    print("PASS %s (%d guards)" % (name, len(ref)))
sys.exit(bad)
PY
    done
    [ "$fail" -eq 0 ] || exit 1
}

cmd_coverage() {
    [ $# -eq 3 ] || usage
    local base=$1 ref=$2 out=$3 f o profs fail=0 l
    while read -r f; do
        [ -n "$f" ] || continue
        o="build/${f#openboot/src/}"
        o="${o%.c}.o"
        profs=""
        for l in "$out"/objects-*.txt; do
            [ -f "$l" ] || continue
            if grep -qxF "$o" "$l"; then
                l=${l##*/objects-}
                profs="$profs ${l%.txt}"
            fi
        done
        if [ -n "$profs" ]; then
            echo "covered $f (${profs# })"
        else
            echo "NOT COVERED $f ()"
            fail=1
        fi
    done < <(git -C "$repo" diff --name-only -M --diff-filter=AMR "$base" "$ref" -- 'openboot/src/*.c' 'openboot/src/**/*.c' | sort -u)
    [ "$fail" -eq 0 ] || exit 1
}

# ---- drivers (G6) ----
# Input sets: the files each build script copies to the build VM (ERE over repository paths). Kept here as data, one line per driver.
drv_inputs() { # <drv>
    local common='(build\.cmd|vmbuild\.cmd|mktestcert\.ps1|sign\.ps1)'
    case $1 in
    obans) echo "^win/storage/obans/(build\.cmd|vmbuild\.cmd|pack-native\.cmd|mktestcert\.ps1|sign\.ps1|inf-mode\.ps1|obans\.inf)\$|^win/storage/obans/(core|storport|tools)/|^include/|^openboot/src/[^/]*\.h\$|^openboot/src/dbg/[^/]*\.h\$|^openboot/src/(nvme_bench_core|nvme_tcb)\.c\$|^tools/win/build-obans\.sh\$|^tools/obans_package_mode\.sh\$" ;;
    obhid) echo "^win/input/obhid/(kmdf|core)/|^win/input/obhid/obhid\.inf\$|^tools/win/vm/obhid-[^/]*\$|^tools/win/build-obhid-vm\.sh\$" ;;
    obusbc) echo "^win/usb/obusbc/($common|obusbc\.inf)\$|^win/usb/obusbc/(core|kmdf)/|^tools/win/build-obusbc\.sh\$" ;;
    obbt) echo "^win/network/obbt-n1/($common|obbt\.inf|obbtscoif\.h)\$|^win/network/obbt-n1/(core|kmdf)/|^tools/win/build-obbt\.sh\$" ;;
    obwlan) echo "^win/network/obwlan-n1/($common|obwlan\.inf)\$|^win/network/obwlan-n1/(core|kmdf|ihv)/|^tools/win/build-obwlan\.sh\$" ;;
    agxkmd) echo "^win/gpu/agxkmd/(build\.cmd|vmbuild\.cmd|mktestcert\.ps1|sign\.ps1|agxkmd\.inf)\$|^win/gpu/agxkmd/(core|wddm|msvc|dod|sys)/|^win/gpu/agxumd/(agx_submit_abi\.c|agx_submit_abi\.h|agx_user_block\.h|agx_user_seen\.h)\$|^tools/win/build-agxkmd\.sh\$" ;;
    agxumd) echo "^win/gpu/agxumd/build-night\.cmd\$|^win/gpu/agxumd/[^/]*\.[ch]\$|^win/gpu/agxumd/gen/[^/]*\.h\$|^win/gpu/agxkmd/core/|^win/gpu/agxumd/build-vm\.sh\$" ;;
    kdcom-samsung) echo "^win/debug/kdcom-samsung/" ;;
    *) die "no input set for $1" ;;
    esac
}

drv_dir() { # <drv>: the repository directory of a driver package
    case $1 in
    obans) echo win/storage/obans ;;
    obhid) echo win/input/obhid ;;
    obusbc) echo win/usb/obusbc ;;
    obbt) echo win/network/obbt-n1 ;;
    obwlan) echo win/network/obwlan-n1 ;;
    agxkmd) echo win/gpu/agxkmd ;;
    agxumd) echo win/gpu/agxumd ;;
    kdcom-samsung) echo win/debug/kdcom-samsung ;;
    *) die "no directory for $1" ;;
    esac
}

drv_required() { # <drv>: the repository files the build script copies (without them the build cannot start)
    case $1 in
    obans) echo "win/storage/obans/build.cmd win/storage/obans/vmbuild.cmd win/storage/obans/pack-native.cmd win/storage/obans/mktestcert.ps1 win/storage/obans/sign.ps1 win/storage/obans/inf-mode.ps1 win/storage/obans/obans.inf" ;;
    obhid) echo "tools/win/vm/obhid-build.cmd tools/win/vm/obhid-pkg.cmd tools/win/vm/obhid-sign.ps1 win/input/obhid/obhid.inf" ;;
    obusbc | obbt | obwlan) local dd; dd=$(drv_dir "$1"); echo "$dd/build.cmd $dd/vmbuild.cmd $dd/mktestcert.ps1 $dd/sign.ps1 $dd/$1.inf" ;;
    esac
}

cmd_drivers_touched() {
    [ $# -eq 2 ] || usage
    local d changed re
    changed=$(git -C "$repo" diff --name-only "$1" "$2")
    for d in obans obhid obusbc obbt obwlan agxkmd agxumd kdcom-samsung; do
        re=$(drv_inputs "$d")
        if printf '%s\n' "$changed" | grep -Eq "$re"; then echo "$d"; fi
    done
}

drv_record() { # <label> <srcdir> <outdir> <file...>: list files of a driver output directory in <outdir>/drivers.txt
    local label=$1 src=$2 out=$3 f t raw norm
    shift 3
    mkdir -p "$out/$label"
    for f in "$@"; do
        [ -f "$src/$f" ] || continue
        cp "$src/$f" "$out/$label/$f"
        raw=$(md5sum "$src/$f" | cut -d' ' -f1)
        case $f in
        *.sys | *.dll | *.exe)
            norm=$(python3 -I "$repo/tools/repro/pe_norm.py" "$src/$f" /dev/stdout | md5sum | cut -d' ' -f1)
            echo "$label $f raw=$raw norm=$norm" >> "$out/drivers.txt" ;;
        *.inf)
            norm=$(python3 -I "$repo/tools/repro/pe_norm.py" --inf "$src/$f" /dev/stdout | md5sum | cut -d' ' -f1)
            echo "$label $f raw=$raw norm=$norm" >> "$out/drivers.txt" ;;
        *.cat | *.pdb | *.cer | *.map)
            echo "$label $f raw=$raw derived" >> "$out/drivers.txt" ;;
        esac
    done
}

cmd_drivers() {
    [ $# -ge 3 ] || usage
    local ref=$1 out=$2 sha d t miss f
    shift 2
    : "${OB_DRV_VM:?drivers needs OB_DRV_VM (the ssh name of the Windows build VM)}"
    sha=$(git -C "$repo" rev-parse --verify "$ref^{commit}") || die "unknown ref $ref"
    mkdir -p "$W" "$out"
    local dt="$W/drvtree"
    [ -d "$dt/.git" ] || git clone -q "$repo" "$dt"
    git -C "$dt" fetch -q "$repo" "$sha"
    git -C "$dt" checkout -q --detach -f "$sha"
    git -C "$dt" clean -q -fdx -- win tools
    touch "$out/drivers.txt"
    for d in "$@"; do
        sed -i "/^$d\(-[A-Za-z]*\)\? /d" "$out/drivers.txt"
        case $d in
        agxkmd | agxumd | kdcom-samsung)
            echo "agx drivers: input-level proof only ($d is not built by this script)" >&2
            continue ;;
        obans | obhid | obusbc | obbt | obwlan) ;;
        *) die "unknown driver $d" ;;
        esac
        miss=
        for f in $(drv_required "$d"); do [ -e "$dt/$f" ] || miss="$miss $f"; done
        if [ -n "$miss" ]; then
            echo "$d - not buildable here: build inputs missing from the tree:$miss" | tee -a "$out/drivers.txt" >&2
            continue
        fi
        echo "identity: building driver $d" >&2
        local log="$W/drv-$d.log"
        case $d in
        obans)
            rm -rf "$out/obans-build" "$out/obans-RELEASE-build"
            ( cd "$dt" && OBANS_VM=$OB_DRV_VM OBANS_OUT=$out/obans-build bash tools/win/build-obans.sh ) > "$log" 2>&1 \
                || { tail -20 "$log" >&2; echo "obans - not buildable here: build failed (see $log)" >> "$out/drivers.txt"; continue; }
            drv_record obans "$out/obans-build" "$out" obans.sys obans.inf obans.cat obans-test.cer obans.pdb rdbench.exe rdbench.pdb
            ( cd "$dt" && OBANS_VM=$OB_DRV_VM OBANS_OUT=$out/obans-RELEASE-build bash tools/win/build-obans.sh --release ) > "$log" 2>&1 \
                || { tail -20 "$log" >&2; echo "obans-RELEASE - not buildable here: build failed (see $log)" >> "$out/drivers.txt"; continue; }
            drv_record obans-RELEASE "$out/obans-RELEASE-build" "$out" obans.sys obans.inf obans.cat obans-test.cer obans.pdb rdbench.exe rdbench.pdb
            rm -rf "$out/obans-build" "$out/obans-RELEASE-build" ;;
        obhid)
            rm -rf "$out/obhid-build"
            ( cd "$dt" && OBHID_VM_HOST=$OB_DRV_VM bash tools/win/build-obhid-vm.sh release "$out/obhid-build" ) > "$log" 2>&1 \
                || { tail -20 "$log" >&2; echo "obhid - not buildable here: build failed (see $log)" >> "$out/drivers.txt"; continue; }
            drv_record obhid "$out/obhid-build" "$out" obhid.sys obhid.inf obhid.cat obhid-test.cer obhid.pdb obhid.map
            rm -rf "$out/obhid-build" ;;
        obusbc | obbt | obwlan)
            local var=${d^^}_VM
            rm -rf "$dt/$(drv_dir "$d")/out"
            ( cd "$dt" && env "$var=$OB_DRV_VM" bash "tools/win/build-$d.sh" ) > "$log" 2>&1 \
                || { tail -20 "$log" >&2; echo "$d - not buildable here: build failed (see $log)" >> "$out/drivers.txt"; continue; }
            local files="$d.sys $d.inf $d.cat $d-test.cer"
            [ "$d" != obwlan ] || files="$files obwlanihv.dll"
            # shellcheck disable=SC2086
            drv_record "$d" "$dt/$(drv_dir "$d")/out" "$out" $files ;;
        esac
    done
    echo "identity: drivers done: $(grep -c . "$out/drivers.txt") lines in $out/drivers.txt" >&2
}

cmd_drivers_compare() {
    [ $# -eq 2 ] || usage
    local a=$1 b=$2 fail=0 label f rest rawn normn nb dir
    while read -r label f rest; do
        [ -n "$label" ] || continue
        if [ "$f" = "-" ]; then
            echo "SKIP $label ($rest)"
            continue
        fi
        case $rest in *derived) echo "info $label $f (derived)"; continue ;; esac
        normn=${rest##*norm=}
        nb=$(awk -v l="$label" -v f="$f" '$1 == l && $2 == f { sub(/.*norm=/, "", $0); print $0 }' "$b/drivers.txt")
        if [ -z "$nb" ]; then
            echo "NOT BUILT $label $f"
            fail=1
        elif [ "$nb" = "$normn" ]; then
            echo "PASS $label $f"
        else
            echo "FAIL $label $f"
            fail=1
            case $f in
            *.inf) dir=inf ;;
            *) dir=pe ;;
            esac
            local t
            t=$(mktemp -d)
            if [ "$dir" = pe ]; then
                python3 -I "$repo/tools/repro/pe_norm.py" "$a/$label/$f" "$t/a"
                python3 -I "$repo/tools/repro/pe_norm.py" "$b/$label/$f" "$t/b"
            else
                python3 -I "$repo/tools/repro/pe_norm.py" --inf "$a/$label/$f" "$t/a"
                python3 -I "$repo/tools/repro/pe_norm.py" --inf "$b/$label/$f" "$t/b"
            fi
            cmp -l "$t/a" "$t/b" | head || true
            rm -rf "$t"
        fi
    done < "$a/drivers.txt"
    [ "$fail" -eq 0 ] || exit 1
}

[ $# -ge 1 ] || usage
sub=$1
shift
case $sub in
build) cmd_build "$@" ;;
compare) cmd_compare "$@" ;;
coverage) cmd_coverage "$@" ;;
drivers) cmd_drivers "$@" ;;
drivers-compare) cmd_drivers_compare "$@" ;;
drivers-touched) cmd_drivers_touched "$@" ;;
-h | --help | help) usage ;;
*) usage ;;
esac
