#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The handoff/ABI number registry (uefi/OpenBootPkg/Include/ABI-NUMBERS.md) against the headers: no two record types, header flag bits,
# layout flag bits or HVC function ids share a value; every define is in the registry with the same value; no header define takes a value a RESERVED row
# assigns to another name; every `defined` row is defined; RESERVED rows need no define; no registry row reuses a value or a name. Usage: check_abi_numbers.sh [root]   (root defaults to the repository root)
set -u
root=${1:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}
reg=$root/uefi/OpenBootPkg/Include/ABI-NUMBERS.md
fail=0
bad() { echo "check_abi_numbers: $*" >&2; fail=1; }
[ -f "$reg" ] || { echo "check_abi_numbers: no $reg" >&2; exit 1; }

norm() { # value text -> decimal (BITn -> n, hex or decimal with U/ULL suffix)
    local v=${1%%[uUlL]*}
    case $1 in
        BIT*) echo "${1#BIT}" ;;
        '(1U << '*|'(1u << '*) local b=${1#*<< }; echo "${b%%)*}" ;;
        *) echo $((v)) ;;
    esac
}
defs=$(mktemp); rows=$(mktemp); trap 'rm -f "$defs" "$rows"' EXIT
src() { grep -HnE "$1" "$root/$2" 2>/dev/null; }
{
    grep -hE '^#define OPENBOOT_EXT_[A-Z0-9_]+ +[0-9]+U?\b' "$root/uefi/OpenBootPkg/Include/OpenBootHandoff.h" | awk '{print "ext", $2, $3}'
    grep -hE '^#define OPENBOOT_HANDOFF_HAS_[A-Z0-9_]+ +(BIT[0-9]+|\(1U << [0-9]+\))' "$root/uefi/OpenBootPkg/Include/OpenBootHandoff.h" | sed -E 's/\(1U << ([0-9]+)\)/BIT\1/' | awk '{print "hdr", $2, $3}'
    grep -hE '^#define EDK2_HANDOFF_LAYOUT_[A-Z0-9_]+ +(BIT[0-9]+|\(1U << [0-9]+\))' "$root/openboot/src/edk2_handoff.h" | sed -E 's/\(1U << ([0-9]+)\)/BIT\1/' | awk '{print "layout", $2, $3}'
    for f in openboot/src shared win uefi/OpenBootPkg; do
        grep -rhE '^#define +[A-Z0-9_]*HVC_FID[A-Z0-9_]* +0x[Cc]6[0-9A-Fa-f]+' "$root/$f" --include=*.h 2>/dev/null | awk '{print "hvc", $2, $3}'
    done
} | sort -u > "$defs"
[ "$(wc -l < "$defs")" -gt 20 ] || bad "found only $(wc -l < "$defs") defines: the header patterns no longer match"

grep -E '^\| (ext|hdr|layout|hvc) \| ' "$reg" | awk -F'|' '{gsub(/ /,"",$2);gsub(/ /,"",$3);gsub(/ /,"",$4);gsub(/ /,"",$5);print $2,$4,$3,$5}' > "$rows"

dups() { # lines "ns name value": report two names sharing a value in one namespace
    awk '{ k = $1 SUBSEP $3; if (k in seen && seen[k] != $2) printf "%s value %s: %s and %s\n", $1, $3, seen[k], $2; seen[k] = $2 }'
}
while read -r ns name val; do
    echo "$ns $name $(norm "$val")"
done < "$defs" > "$defs.n"
while read -r ns name val state; do
    echo "$ns $name $(norm "$val") $state"
done < "$rows" > "$rows.n"
trap 'rm -f "$defs" "$rows" "$defs.n" "$rows.n"' EXIT

d=$(dups < "$defs.n"); [ -z "$d" ] || while read -r l; do bad "headers: two defines share $l"; done <<<"$d"
d=$(awk '{print $1,$2,$3}' "$rows.n" | dups); [ -z "$d" ] || while read -r l; do bad "registry: two rows share $l"; done <<<"$d"
d=$(awk '{print $2}' "$rows.n" | sort | uniq -d); [ -z "$d" ] || bad "registry: duplicate names: $d"
# every define is in the registry, same value
while read -r ns name val; do
    r=$(awk -v n="$name" '$2 == n {print $1, $3}' "$rows.n")
    [ -n "$r" ] || { bad "$name ($ns $val) is not in the registry"; continue; }
    [ "$r" = "$ns $val" ] || bad "$name is $ns $val in the headers but '$r' in the registry"
done < "$defs.n"
# a define must not take a value that a RESERVED row assigns to a different name
while read -r ns name val; do
    r=$(awk -v n="$ns" -v v="$val" -v me="$name" '$1 == n && $3 == v && $4 == "RESERVED" && $2 != me {print $2}' "$rows.n")
    [ -z "$r" ] || bad "$name ($ns $val) takes a value RESERVED for $r"
done < "$defs.n"
# every defined row is defined; a RESERVED row may have no define, but if its own name is defined the row must say defined
while read -r ns name val state; do
    in=$(awk -v n="$name" '$2 == n' "$defs.n" | wc -l)
    case $state in defined|RESERVED) ;; *) bad "registry row $name has state '$state' (defined or reserved)" ;; esac
    [ "$state" != defined ] || [ "$in" -ne 0 ] || bad "registry row $name is marked defined but no header defines it"
    [ "$state" != RESERVED ] || [ "$in" -eq 0 ] || bad "registry row $name is marked RESERVED but a header defines it: mark it defined"
done < "$rows.n"
[ "$fail" -eq 0 ] && echo "check_abi_numbers: PASS ($(wc -l < "$defs.n") defines, $(wc -l < "$rows.n") registry rows)"
# Self-test (only for the real tree): a planted duplicate record type, layout bit and HVC id, and a define missing from the registry, must each fail.
if [ "$fail" -eq 0 ] && [ -z "${1:-}" ] && [ -z "${ABI_SELFTEST:-}" ]; then
    t=$(mktemp -d)
    mutant() { # what, sed expression, file
        rm -rf "$t/r"; mkdir -p "$t/r/uefi/OpenBootPkg/Include" "$t/r/openboot/src" "$t/r/win/input/obhid/kmdf"
        cp "$root/uefi/OpenBootPkg/Include/"{OpenBootHandoff.h,ABI-NUMBERS.md} "$t/r/uefi/OpenBootPkg/Include/"
        cp "$root/openboot/src/"{edk2_handoff.h,el2_guest_cfg.h} "$t/r/openboot/src/"
        true
        sed -i "$2" "$t/r/$3"
        if ABI_SELFTEST=1 bash "${BASH_SOURCE[0]}" "$t/r" >/dev/null 2>&1; then echo "check_abi_numbers: self-test: $1 passed the check" >&2; fail=1; fi
    }
    mutant "a duplicate record type" 's/^#define OPENBOOT_EXT_USBPT     15U/#define OPENBOOT_EXT_USBPT     14U/' uefi/OpenBootPkg/Include/OpenBootHandoff.h
    mutant "a duplicate layout bit" 's/^#define EDK2_HANDOFF_LAYOUT_USBPT  BIT5/#define EDK2_HANDOFF_LAYOUT_USBPT  BIT4/' openboot/src/edk2_handoff.h
    mutant "a duplicate HVC id" 's/^#define EL2_HVC_FID_FIQ_DONE 0xC6000001U/#define EL2_HVC_FID_FIQ_DONE 0xC6000000U/' openboot/src/el2_guest_cfg.h
    mutant "an unregistered record type" 's/^#define OPENBOOT_EXT_USBPT     15U/&\n#define OPENBOOT_EXT_NEW      40U/' uefi/OpenBootPkg/Include/OpenBootHandoff.h
    mutant "a define on a RESERVED value of another name" 's/^#define OPENBOOT_EXT_USBPT     15U/&\n#define OPENBOOT_EXT_NEW      16U/' uefi/OpenBootPkg/Include/OpenBootHandoff.h
    mutant "a duplicate (1U << n) layout bit" 's/^#define EDK2_HANDOFF_LAYOUT_PMU_RTC_UNIX  (1U << 8)/#define EDK2_HANDOFF_LAYOUT_PMU_RTC_UNIX  (1U << 5)/' openboot/src/edk2_handoff.h
    mutant "a value that differs from the registry" 's/^#define OPENBOOT_EXT_USBPT     15U/#define OPENBOOT_EXT_USBPT     41U/' uefi/OpenBootPkg/Include/OpenBootHandoff.h
    rm -rf "$t"
    [ "$fail" -eq 0 ] && echo "check_abi_numbers: self-test: 7 planted collisions rejected"
fi
exit "$fail"
