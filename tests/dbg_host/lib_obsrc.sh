#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Helpers for the guards that scan the firmware sources and objects. Source this file; it has no side effects.
#
# The firmware keeps SoC code in a soc/<soc>/ directory below the level it belongs to (openboot/src/soc/<soc>/,
# openboot/src/dbg/soc/<soc>/, and the matching build/soc/<soc>/ and build/dbg/soc/<soc>/). A guard that scans a
# fixed depth would not see a file placed there, so every scanned level L is L plus L/soc/*/ and nothing else:
# the scope is not widened into other directories.

# ob_files DIR GLOB...: the existing files matching each GLOB in DIR/ and in DIR/soc/*/, in glob order.
ob_files() {
    local d=$1 g f s
    shift
    for g in "$@"; do
        for f in "$d"/$g; do
            [ -f "$f" ] && printf '%s\n' "$f"
        done
        for s in "$d"/soc/*/; do
            [ -d "$s" ] || continue
            for f in "${s%/}"/$g; do
                [ -f "$f" ] && printf '%s\n' "$f"
            done
        done
    done
    return 0
}

# ob_objs BUILDDIR: the objects of BUILDDIR/ and of BUILDDIR/soc/*/.
ob_objs() { ob_files "$1" '*.o'; }

# ob_unique_basenames: reads paths on stdin; exits 1 and names every basename that occurs twice (guards that map files by basename need it).
ob_unique_basenames() {
    local dup
    dup=$(awk '{ n = $0; sub(/.*\//, "", n); c[n]++ } END { for (k in c) if (c[k] > 1) print k }' | LC_ALL=C sort)
    [ -z "$dup" ] && return 0
    printf 'lib_obsrc: duplicate basename in the scanned set: %s\n' "$(tr '\n' ' ' <<<"$dup")" >&2
    return 1
}

# ob_find_base NAME: reads paths on stdin; prints the one whose basename is NAME. Exit 1 if there is none, 2 if there are several.
ob_find_base() {
    local hit
    hit=$(awk -v n="$1" '{ b = $0; sub(/.*\//, "", b); if (b == n) print }')
    [ -n "$hit" ] || return 1
    [ "$(wc -l <<<"$hit")" -eq 1 ] || { printf 'lib_obsrc: more than one %s in the scanned set\n' "$1" >&2; return 2; }
    printf '%s\n' "$hit"
}

# ob_must_exist GUARD NAME...: reads paths on stdin; fails naming each NAME that is not the basename of one of them.
ob_must_exist() {
    local guard=$1 n bad=0 paths
    shift
    paths=$(awk '{ b = $0; sub(/.*\//, "", b); print b }')
    for n in "$@"; do
        grep -qxF -- "$n" <<<"$paths" || { printf '%s: %s is missing from the scanned set\n' "$guard" "$n" >&2; bad=1; }
    done
    return $bad
}

# ob_scan_count GUARD KIND N: reports how many files (or objects) a guard scanned. The prefix is not the "check_<name>: " of a proof line.
ob_scan_count() { printf 'scan-count %s %s %s\n' "$1" "$2" "$3"; }
