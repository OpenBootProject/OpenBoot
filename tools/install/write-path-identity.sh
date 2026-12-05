#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# bash tools/install/write-path-identity.sh <old tree> <old flags file> <new tree> <new flags file> <out file>
# Proves that two 1TR objects have the same write path: each tree's HEAD is `git archive`d into a scratch dir and built with `make -C openboot $flags all`
# (the flags file is one line of make variables, e.g. ./scratch/obans/install-write-d9591d3/flags.txt), then every write-class object (nvme*, el2_nvme*, lifeline*, nvram*,
# ob_settings*, nor_*, openboot_gpt*, openboot_exfat*, ui_view_settings) of the two builds is compared after `llvm-objcopy -g` with `llvm-objdump -d -r -s -t`. A write-class
# object that differs, or exists on one side only, fails the check; a difference in any other object is listed ("differing, not write class") and does not.
# <out file> gets the record in the format of ./scratch/obans/install-write-d9591d3/write-path-identity.txt: the diff of the write-class sources, the build line, the object counts and
# lists; its last line is the verdict, also printed:  `write-path-identity: PASS <n> identical`  or  `write-path-identity: FAIL <objects>`. Exit 0 PASS, 1 FAIL, 64 usage.
# Build logs go next to the record (<out file>.old-build.log, .new-build.log). Never installs or runs anything.
# Test override (tests/dbg_host/test_write_path_identity.sh): WPI_OBJDIR_OLD and WPI_OBJDIR_NEW name two directories of objects; nothing is archived or built, the first four
# arguments are ignored (pass -).
# Environment: WPI_JOBS (make -j, default nproc), WPI_KEEP=1 keeps the scratch dir, LLVM_OBJCOPY / LLVM_OBJDUMP name the tools.
set -uo pipefail
[ $# -eq 5 ] || { echo "usage: write-path-identity.sh <old tree> <old flags file> <new tree> <new flags file> <out file>" >&2; exit 64; }
old_tree=$1 old_flags=$2 new_tree=$3 new_flags=$4 out=$5
objcopy=${LLVM_OBJCOPY:-llvm-objcopy}
objdump=${LLVM_OBJDUMP:-llvm-objdump}
wclass='^(nvme|el2_nvme|lifeline|nvram|ob_settings|nor_|openboot_gpt|openboot_exfat|ui_view_settings|dbg_pmp_m5b|dbg_pmp_m5c)'
scratch=$(mktemp -d)
[ -n "${WPI_KEEP:-}" ] || trap 'rm -rf "$scratch"' EXIT
rec="$scratch/record"
: > "$rec"
say() { printf '%s\n' "$*" >> "$rec"; }
finish() { # finish <exit code> <verdict text>
    say "write-path-identity: $2"
    mkdir -p "$(dirname "$out")" && cp "$rec" "$out"
    echo "write-path-identity: $2"
    exit "$1"
}

build() { # build <side> <tree> <flags file>: archive HEAD, make all; leaves $scratch/<side>/openboot/build
    local side=$1 tree=$2 ff=$3 flags log="$out.$1-build.log"
    flags=$(tr '\n' ' ' < "$ff") || return 1
    mkdir -p "$scratch/$side" "$(dirname "$out")"
    git -C "$tree" archive HEAD | tar -x -C "$scratch/$side" || return 1
    # shellcheck disable=SC2086
    make -C "$scratch/$side/openboot" -j"${WPI_JOBS:-$(nproc)}" $flags all > "$log" 2>&1 || { tail -n 20 "$log" >&2; return 1; }
}
norm() { # norm <object> <out file>: the object without debug info, disassembled with relocations, contents and symbols
    local t="$scratch/_t.o"
    "$objcopy" -g "$1" "$t" 2> /dev/null && "$objdump" -d -r -s -t "$t" 2> /dev/null | sed '1,/^$/d' > "$2" && [ -s "$2" ]
}
sum() { # sum <object>: md5 of the normalised object, empty when it cannot be read
    norm "$1" "$scratch/_n" && md5sum < "$scratch/_n" | cut -c1-32
}

if [ -n "${WPI_OBJDIR_OLD:-}" ] && [ -n "${WPI_OBJDIR_NEW:-}" ]; then
    odir_old=$WPI_OBJDIR_OLD odir_new=$WPI_OBJDIR_NEW
    say "Write-path identity of object dirs $odir_old and $odir_new (no trees, no builds)."
    say "1. source diff: not available for object dirs."
else
    odir_old=$scratch/old/openboot/build odir_new=$scratch/new/openboot/build
    old_sha=$(git -C "$old_tree" rev-parse HEAD 2> /dev/null) || { echo "write-path-identity: $old_tree is not a git tree" >&2; exit 64; }
    new_sha=$(git -C "$new_tree" rev-parse HEAD 2> /dev/null) || { echo "write-path-identity: $new_tree is not a git tree" >&2; exit 64; }
    say "Write-path identity, $old_sha ($old_tree) write build vs $new_sha ($new_tree) write build."
    say "old flags: $(tr '\n' ' ' < "$old_flags")"
    say "new flags: $(tr '\n' ' ' < "$new_flags")"
    say "Only the committed HEAD of each tree is built (git archive); changes in a working tree are not part of the proof."
    build old "$old_tree" "$old_flags" || { say "build of the old tree failed (log: $out.old-build.log)"; finish 1 "FAIL build-old"; }
    build new "$new_tree" "$new_flags" || { say "build of the new tree failed (log: $out.new-build.log)"; finish 1 "FAIL build-new"; }
    # the write-class sources below openboot/src, recursively (dbg_pmp_m5b.c lives in src/dbg, SoC code may live in src/soc/<soc>)
    srcs=$( (for t in old new; do (cd "$scratch/$t/openboot/src" 2> /dev/null && find . -type f | sed 's,^\./,,'); done) |
            while read -r f; do [[ ${f##*/} =~ $wclass ]] && echo "$f"; done | sort -u)
    sdiff=""
    for f in $srcs; do
        sdiff+=$(diff -u --label "old/openboot/src/$f" --label "new/openboot/src/$f" "$scratch/old/openboot/src/$f" "$scratch/new/openboot/src/$f" 2>&1)$'\n'
    done
    sdiff=$(sed '/^$/d' <<< "$sdiff")
    if [ -z "$sdiff" ]; then
        say "1. diff over openboot/src of the write-class sources (nvme*, el2_nvme*, lifeline*, nvram*, ob_settings*, nor_*, openboot_gpt*, openboot_exfat*, ui_view_settings*, dbg/dbg_pmp_m5b*, dbg/dbg_pmp_m5c*): empty (0 bytes)."
    else
        say "1. diff over openboot/src of the write-class sources (nvme*, el2_nvme*, lifeline*, nvram*, ob_settings*, nor_*, openboot_gpt*, openboot_exfat*, ui_view_settings*, dbg/dbg_pmp_m5b*, dbg/dbg_pmp_m5c*):"
        say "$sdiff"
    fi
    say "2. Both trees built from \`git archive HEAD\` with their own flags file (make -C openboot \$flags all); logs $out.old-build.log and $out.new-build.log."
fi

list() { (cd "$1" && find . -name '*.o' | sed 's,^\./,,' | sort); }
list "$odir_old" > "$scratch/old.all"
list "$odir_new" > "$scratch/new.all"
# write-class objects are matched by unique basename (a moved object keeps its name), all others by build-relative path
declare -A wold wnew
dups=""
split() { # split <side> <map name>: non-write-class paths to <side>.list, write-class paths into the map; duplicate basenames are collected
    local side=$1 f b
    local -n map=$2
    : > "$scratch/$side.list"
    while read -r f; do
        b=${f##*/}
        if [[ $b =~ $wclass ]]; then
            if [ -n "${map[$b]:-}" ]; then dups+="$f "; else map[$b]=$f; fi
        else
            echo "$f" >> "$scratch/$side.list"
        fi
    done < "$scratch/$side.all"
}
split old wold
split new wnew
[ -z "$dups" ] || finish 1 "FAIL duplicate-basename $(sed 's/ $//' <<< "$dups")"
same=() differ=() only_new=() only_old=()
while read -r f; do
    a=$(sum "$odir_old/$f") b=$(sum "$odir_new/$f")
    if [ -n "$a" ] && [ "$a" = "$b" ]; then same+=("$f"); else differ+=("$f"); fi
done < <(comm -12 "$scratch/old.list" "$scratch/new.list")
while read -r f; do only_new+=("$f"); done < <(comm -13 "$scratch/old.list" "$scratch/new.list")
while read -r f; do only_old+=("$f"); done < <(comm -23 "$scratch/old.list" "$scratch/new.list")
for b in $(printf '%s\n' "${!wold[@]}" "${!wnew[@]}" | sort -u); do
    po=${wold[$b]:-} pn=${wnew[$b]:-}
    if [ -z "$po" ]; then only_new+=("$pn")
    elif [ -z "$pn" ]; then only_old+=("$po")
    else
        a=$(sum "$odir_old/$po") c=$(sum "$odir_new/$pn")
        if [ -n "$a" ] && [ "$a" = "$c" ]; then same+=("$pn"); else differ+=("$pn"); fi
    fi
done

wc_of() { for f in "$@"; do b=${f##*/}; [[ $b =~ $wclass ]] && echo "$f"; done; }
w_same=$(wc_of "${same[@]}")
w_differ=$(wc_of "${differ[@]}")
w_new=$(wc_of "${only_new[@]}")
w_old=$(wc_of "${only_old[@]}")
n_same=$(grep -c . <<< "$w_same")
lst() { if [ -n "$1" ]; then tr '\n' ' ' <<< "$1"; else echo none; fi; }

say "3. Every .o of both builds, llvm-objcopy -g, then llvm-objdump -d -r -s -t compared: ${#same[@]} identical, ${#differ[@]} differ, ${#only_new[@]} only in new, ${#only_old[@]} only in old."
say "   write class identical ($n_same): $(tr '\n' ' ' <<< "$w_same")"
say "   write class differing: $(lst "$w_differ")"
say "   write class only in new: $(lst "$w_new")"
say "   write class only in old: $(lst "$w_old")"
for f in "${differ[@]}"; do [[ ${f##*/} =~ $wclass ]] || say "differing, not write class: $f"; done
for f in "${only_new[@]}"; do [[ ${f##*/} =~ $wclass ]] || say "only in new, not write class: $f"; done
for f in "${only_old[@]}"; do [[ ${f##*/} =~ $wclass ]] || say "only in old, not write class: $f"; done

bad=$(printf '%s\n%s\n%s\n' "$w_differ" "$w_new" "$w_old" | sed '/^$/d' | sort -u | tr '\n' ' ' | sed 's/ $//')
[ -z "$bad" ] || finish 1 "FAIL $bad"
[ "$n_same" -gt 0 ] || finish 1 "FAIL no write-class object in either build"
finish 0 "PASS $n_same identical"
