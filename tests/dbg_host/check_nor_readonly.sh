#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The NOR path of "Boot macOS" (docs/boot-macos.md). Phase 1 is read only; phase 2 writes one thing, the
# one-shot alt-boot-volume, through one module. This keeps the line where it was drawn:
#  - nor_flash.c (the reader) names exactly two opcodes, the JEDEC ID read and the quad read, and nothing
#    that erases, programs or enables a write;
#  - nor_write.c (the one write module) names exactly four: write enable 0x06, read status 0x05, sector
#    erase 0x20, page program 0x02 (an explicit allow-list, nothing else, no bare byte command arrays);
#  - nothing else (the bootmac glue, the headers, the APFS reader, the NVRAM parser and bank builder) names a
#    write opcode or write primitive; the glue may only call the module's nor_write_span(), once, in its one commit
#    function (commit_run, called by nvram_commit alone), which refuses every variable ab_vars_ok() does not allow; the
#    glue names the variable alt-boot-volume once, the settings writer (ob_settings_write.c) names no Apple variable and
#    reaches the flash only through nvram_commit(); nor_xfer() is called by the two NOR files alone.
# test_nor.c proves the NOR side at run time against a fake controller; this keeps a later edit from adding
# a dead opcode that no test executes. Usage: check_nor_readonly.sh [srcdir]
set -u
here=$(cd "$(dirname "$0")" && pwd)
src=${1:-$here/../../openboot/src}
# shellcheck source=lib_obsrc.sh
. "$here/lib_obsrc.sh"
nor=$src/nor_flash.c
wr=$src/nor_write.c
glue=$src/bootmac.c
fail=0

for f in "$nor" "$wr" "$glue" "$src/nor_flash.h" "$src/nor_write.h" "$src/apfs_read.c" "$src/apfs_read.h" \
         "$src/ob_settings_write.c" "$src/ob_settings_write.h" "$src/nvram_build.c" "$src/nvram_build.h" "$src/nvram_parse.c" "$src/nvram_parse.h"; do
    [ -f "$f" ] || { echo "check_nor_readonly: $f is missing" >&2; exit 1; }
done

# a file's code: comments (block, line, trailing) taken out
code() { sed -E 's#/\*.*\*/##g; s#//.*$##' "$1" | grep -vE '^[[:space:]]*(/\*|\*|\*/)'; }
ops_of() { grep -oE '#define[[:space:]]+OP_[A-Z0-9_]+[[:space:]]+0x[0-9A-Fa-f]+' "$1" | awk '{print $2 "=" toupper($3)}' | sort | tr '\n' ' '; }

check_module() { # file, expected opcode list
    local f=$1 want=$2 got
    got=$(ops_of "$f")
    if [ "$got" != "$want" ]; then
        echo "check_nor_readonly: $(basename "$f") names opcodes '$got', the allow-list is '$want'" >&2
        fail=1
    fi
    # an opcode written as a bare byte in a command array would dodge the defines
    if grep -nE '\{[[:space:]]*0x[0-9A-Fa-f]{2}[[:space:]]*[,}]' "$f"; then
        echo "check_nor_readonly: $(basename "$f") has a bare byte command array" >&2
        fail=1
    fi
    # nothing but the host fake switch may be conditional
    if grep -nE '^[[:space:]]*#[[:space:]]*(if|ifdef|ifndef|elif)\b' "$f" | grep -v 'DBG_HOST'; then
        echo "check_nor_readonly: $(basename "$f") has a conditional other than DBG_HOST" >&2
        fail=1
    fi
}

check_module "$nor" "OP_JEDEC_ID=0X9F OP_QUAD_READ=0X6B "
check_module "$wr" "OP_PAGE_PROGRAM=0X02 OP_RDSR=0X05 OP_SECTOR_ERASE=0X20 OP_WREN=0X06 "

# the reader and everything around the write module: no write name outside a comment
for f in "$nor" "$glue" "$src/altboot_gate.c" "$src/altboot_gate.h" "$src/nor_flash.h" "$src/apfs_read.c" "$src/apfs_read.h" "$src/nvram_build.c" \
         "$src/nvram_build.h" "$src/nvram_parse.c" "$src/nvram_parse.h" "$src/ob_settings.c" "$src/ob_settings.h" "$src/ob_settings_adt.c" "$src/ob_settings_write.c" "$src/ob_settings_write.h"; do
    hits=$(code "$f" | grep -nE 'nvme_write|nvme_flush|write_enable|WREN|erase|program|OP_RDSR|nor_write_op_allowed')
    if [ -n "$hits" ]; then
        echo "$hits"
        echo "check_nor_readonly: $(basename "$f") names a write, erase or program primitive outside a comment" >&2
        fail=1
    fi
done

# every C file of openboot/src, of its first-level subdirectories and of their soc/<soc>/ directories
mapfile -t allc < <({ ob_files "$src" '*.c'; for d in "$src"/*/; do [ -d "$d" ] && ob_files "${d%/}" '*.c'; done; } | LC_ALL=C sort -u)
printf '%s\n' "${allc[@]}" | ob_unique_basenames || exit 1
ob_scan_count check_nor_readonly src-c "${#allc[@]}"

# who may use the write entry points
users=$(grep -lE '\bnor_xfer\(' "${allc[@]}" 2>/dev/null | xargs -n1 basename | sort | tr '\n' ' ')
if [ "$users" != "nor_flash.c nor_write.c " ]; then
    echo "check_nor_readonly: nor_xfer() is called from '$users', only nor_flash.c and nor_write.c may" >&2
    fail=1
fi
users=$(grep -lE '\bnor_write_span\(' "${allc[@]}" 2>/dev/null | xargs -n1 basename | sort | tr '\n' ' ')
if [ "$users" != "bootmac.c nor_write.c " ]; then
    echo "check_nor_readonly: nor_write_span() is named in '$users', only bootmac.c calls it" >&2
    fail=1
fi
# one call site in the whole source: the one in bootmac.c, inside commit_run (the body of nvram_commit)
calls=0
for f in "${allc[@]}"; do
    [ "$(basename "$f")" = nor_write.c ] && continue
    calls=$((calls + $(code "$f" | grep -cE '\bnor_write_span\(')))
done
if [ "$calls" -ne 1 ]; then
    echo "check_nor_readonly: nor_write_span() is called $calls times in openboot/src (outside nor_write.c), exactly one call is allowed" >&2
    fail=1
fi
in_commit=$(code "$glue" | awk '/^static int commit_run\(/{on=1} on&&/nor_write_span\(/{n++} on&&/^}/{on=0} END{print n+0}')
if [ "$in_commit" -ne 1 ]; then
    echo "check_nor_readonly: the nor_write_span() call of bootmac.c is not in commit_run(), the body of nvram_commit()" >&2
    fail=1
fi
if [ "$(code "$glue" | grep -cE '\bcommit_run\(')" -ne 2 ] || ! code "$glue" | grep -qE 'rc = commit_run\('; then
    echo "check_nor_readonly: commit_run() must be defined once and called once, by nvram_commit()" >&2
    fail=1
fi
inc=$(grep -lE '#include "nor_write.h"' "${allc[@]}" 2>/dev/null | xargs -n1 basename | sort | tr '\n' ' ')
if [ "$inc" != "bootmac.c nor_write.c " ]; then
    echo "check_nor_readonly: nor_write.h is included from '$inc'" >&2
    fail=1
fi
# the glue builds records in one place, nvram_commit, for the variables ab_vars_ok() allows; the one Apple variable it names is alt-boot-volume
if [ "$(code "$glue" | grep -cE '\bnvram_build_vars\(')" -ne 1 ] || code "$glue" | grep -qE '\bnvram_build_set\('; then
    echo "check_nor_readonly: bootmac.c must call nvram_build_vars() once (in commit_run) and nvram_build_set() never" >&2
    fail=1
fi
if ! code "$glue" | grep -qE 'ab_vars_ok\(q->vars, q->n, OB_SETTINGS_WRITE\)'; then
    echo "check_nor_readonly: commit_run() must start with ab_vars_ok(q->vars, q->n, OB_SETTINGS_WRITE)" >&2
    fail=1
fi
if [ "$(code "$glue" | grep -cE 'NVB_SYS_GUID')" -ne 1 ] || ! code "$glue" | grep -qE '\{NVB_SYS_GUID, "alt-boot-volume", macos_val\}'; then
    echo "check_nor_readonly: bootmac.c must make exactly one record, {NVB_SYS_GUID, \"alt-boot-volume\", macos_val} (altboot's variable)" >&2
    fail=1
fi
users=$(grep -lE '\bnvram_commit\(' "${allc[@]}" 2>/dev/null | xargs -n1 basename | sort | tr '\n' ' ')
if [ "$users" != "bootmac.c ob_settings_write.c " ]; then
    echo "check_nor_readonly: nvram_commit() is named in '$users', only bootmac.c and ob_settings_write.c may" >&2
    fail=1
fi
sw=$src/ob_settings_write.c
if [ "$(code "$sw" | grep -cE '\bnvram_commit\(')" -ne 1 ] || ! code "$sw" | grep -qE 'ab_vars_ours\(' ; then
    echo "check_nor_readonly: ob_settings_write.c must call nvram_commit() once, after ab_vars_ours()" >&2
    fail=1
fi
if code "$sw" | grep -nE '"(alt-)?boot-volume"|"boot-args"|"auto-boot"|NVB_SYS_GUID|nvram_build_|nor_(open|flash|read|write)'; then
    echo "check_nor_readonly: ob_settings_write.c names an Apple variable or reaches below nvram_commit()" >&2
    fail=1
fi
[ "$fail" -eq 0 ] && echo "check_nor_readonly: reader 0x9F 0x6B; write module 0x06 0x05 0x20 0x02; one call site in nvram_commit, ab_vars_ok gate, alt-boot-volume only in altboot"
exit $fail
