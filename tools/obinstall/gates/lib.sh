# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Shared helpers of the installer hardware-gate scripts (sourced). POSIX sh. These scripts are written and host-tested with
# fakes; they are run on hardware only under the gate's own approval (docs-src/testing/installer-gates.md).
GATE_FAILS=0
gate_say() { echo "[gate] $*"; }
gate_pass() { echo "PASS $1${2:+ ($2)}" >> "$GATE_OUT/report.txt"; gate_say "PASS $1${2:+ ($2)}"; }
gate_fail() { echo "FAIL $1${2:+ ($2)}" >> "$GATE_OUT/report.txt"; gate_say "FAIL $1${2:+ ($2)}"; GATE_FAILS=$((GATE_FAILS + 1)); }
gate_usage() { echo "usage: $1" >&2; exit 64; }

# gate_need_ack <id>: gates that change the disk run only with the owner's approval line exported by the person who runs them
gate_need_ack() {
    [ "${OB_GATE_ACK:-}" = "$1" ] || { echo "REFUSED: gate $1 changes the machine; export OB_GATE_ACK=$1 only after the approval is in the journal" >&2; exit 2; }
}

# gate_out <dir>: a new, empty output directory (never an existing one: a report must not mix two runs)
gate_out() {
    GATE_OUT=$1
    [ -n "$GATE_OUT" ] || gate_usage "--out DIR is required"
    if [ -e "$GATE_OUT" ] && [ -n "$(ls -A "$GATE_OUT" 2>/dev/null)" ]; then echo "REFUSED: $GATE_OUT exists and is not empty" >&2; exit 2; fi
    mkdir -p "$GATE_OUT" || exit 2
    : > "$GATE_OUT/report.txt"
}

# gate_snap <tag>: the two read-only snapshots compared before and after a read-only gate
gate_snap() {
    diskutil list -plist > "$GATE_OUT/$1.diskutil.plist" 2>&1
    gate_nvram_snap "$GATE_OUT/$1.nvram.txt"
}

# gate_nvram_snap <file>: `nvram -p` plus every known ob-* variable read by its full GUID:name. macOS 27.3 never lists a non-Apple-GUID
# variable in `nvram -p`, so without the by-name reads a change of an ob-* variable would not show. The names and the GUID come from
# src/nvvars.txt, the file nvkey.py reads too.
gate_nvram_snap() {
    _nv=$here/../src/nvvars.txt
    {
        nvram -p
        _g=$(sed -n 's/^guid[[:space:]]\{1,\}//p' "$_nv")
        [ -n "$_g" ] || echo "NO-GUID-IN-NVVARS"
        for _n in $(grep '^ob-' "$_nv"); do echo "== $_n"; nvram "$_g:$_n"; done
    } > "$1" 2>&1
}

gate_finish() { # gate id
    if [ $GATE_FAILS = 0 ]; then echo "GATE $1: PASS" | tee -a "$GATE_OUT/report.txt"; exit 0; fi
    echo "GATE $1: FAIL ($GATE_FAILS)" | tee -a "$GATE_OUT/report.txt"
    exit 1
}

# gate_md5 <file>: md5 of a file (macOS `md5 -q`; the host fallback is md5sum). 1TR has md5 only, so md5 is the format of record.
# gate_same <a> <b>: both files exist and have the same md5 (no cmp: the 1TR shell has none, and md5 is the format of record)
gate_same() { [ -f "$1" ] && [ -f "$2" ] && [ -n "$(gate_md5 "$1")" ] && [ "$(gate_md5 "$1")" = "$(gate_md5 "$2")" ]; }
gate_md5() { md5 -q "$1" 2>/dev/null || md5sum "$1" | cut -d' ' -f1; }

# gate_gpt_dump <disk> <prefix>: read-only raw dump of the GPT blocks to <prefix>.info.plist, <prefix>.head and <prefix>.tail
# (head = PMBR, header and entry array; tail = backup array and header; block counts come from the disk's own geometry).
gate_gpt_dump() {
    diskutil info -plist "$1" > "$2.info.plist" 2>/dev/null || return 1
    _geo=$(python3 -I "$here/../src/c9gate.py" geom "$2.info.plist") || return 1
    set -- "$1" "$2" $_geo
    dd if="/dev/r$1" bs="$3" count="$5" of="$2.head" 2>/dev/null || return 1
    dd if="/dev/r$1" bs="$3" skip=$(($4 - $6)) count="$6" of="$2.tail" 2>/dev/null || return 1
}
