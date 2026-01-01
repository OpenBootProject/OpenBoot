#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# tools/nvme_gpt_fixture.py must turn the gpt-hex lines of a console capture back into the exact struct gpt_raw, and must refuse a capture
# with a dropped or a duplicated line. The lines come from gpt_hex_line over the gfx_m5 fixture, the same path the firmware prints.
# Usage: check_nvme_gpt_fixture.sh
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$here/../..
tool=$root/tools/nvme_gpt_fixture.py
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
fail() { echo "check_nvme_gpt_fixture: FAIL $1"; exit 1; }

cat > "$tmp/emit.c" <<'EOC'
#include <stdio.h>
#include <string.h>
#include "nvme_gpt.h"
#include "gpt_fixture.h"

int main(int argc, char **argv)
{
    static struct gpt_raw r;
    static struct gpt_view v;
    char line[128], tag[16];
    FILE *ref = fopen(argv[1], "wb");

    gfx_m5(&r, &v, true);
    fwrite(&r, 1, sizeof(r), ref); /* bak_arr_lba, bak_hdr_lba, 11 blocks: the layout the tool writes */
    fclose(ref);
    for (unsigned i = 0; i < GPT_RAW_LBAS; i++) {
        snprintf(tag, sizeof(tag), "gpt-hex: %u", i);
        for (unsigned off = 0; off < 4096; off += 32) {
            gpt_hex_line(line, sizeof(line), tag, gpt_raw_lba(r.bak_arr_lba, r.bak_hdr_lba, i), off, r.blk[i] + off);
            puts(line);
        }
    }
    return 0;
}
EOC
src=$root/openboot/src
cc=${CC:-clang}
"$cc" -std=gnu11 -DDBG_HOST -I"$src" -I"$root/include" -I"$here" -o "$tmp/emit" "$tmp/emit.c" "$src/nvme_gpt.c" "$src/dbg/dbg_util.c" \
    "$here/fake_mem.c" "$here/gpt_fixture.c" 2>"$tmp/cc.log" || { cat "$tmp/cc.log"; fail "the emit helper does not build"; }
"$tmp/emit" "$tmp/ref.bin" > "$tmp/console.txt" || fail "the emit helper failed"
[ "$(grep -c '^gpt-hex: ' "$tmp/console.txt")" = 1408 ] || fail "the helper did not print 1408 lines"

{ echo "gpt: primary crc=ok"; cat "$tmp/console.txt"; echo "nvme: s1 state=up"; } > "$tmp/cap.txt"
python3 -I "$tool" "$tmp/cap.txt" "$tmp/out.bin" || fail "the tool refused a complete capture"
cmp -s "$tmp/out.bin" "$tmp/ref.bin" || fail "the bytes differ from struct gpt_raw"

sed '700d' "$tmp/console.txt" > "$tmp/drop.txt"
python3 -I "$tool" "$tmp/drop.txt" "$tmp/drop.bin" 2>/dev/null && fail "a dropped line was accepted"
[ ! -e "$tmp/drop.bin" ] || fail "a dropped line left an output file"
{ cat "$tmp/console.txt"; sed -n '5p' "$tmp/console.txt"; } > "$tmp/dup.txt"
python3 -I "$tool" "$tmp/dup.txt" "$tmp/dup.bin" 2>/dev/null && fail "a duplicated line was accepted"
echo "check_nvme_gpt_fixture: PASS"
