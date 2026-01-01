#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Set or clear the header flags (u32 @0x18) of AGXEXP02 / AGXEXP03 .exp files, writing copies into --out.
Bit 0 = AGX_EXP2_H_PIXELS ("pixels only", openboot/src/agx_rplfile.h): `agxfw render 12` then decides PASS / FAIL by the pixel verdict
(<name>.rgba under <name>.mask) and prints the byte compare as information. The header is outside the file crc, so nothing else changes.
usage: exp_flags.py --out DIR [--pixels | --clear] FILE.exp ..."""
import argparse, os, struct, sys

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', required=True)
    g = ap.add_mutually_exclusive_group()
    g.add_argument('--pixels', action='store_true', default=True)
    g.add_argument('--clear', action='store_true')
    ap.add_argument('files', nargs='+')
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    for f in a.files:
        b = bytearray(open(f, 'rb').read())
        if b[:6] != b'AGXEXP' or b[7:8] not in (b'2', b'3'):
            sys.exit('%s: not an AGXEXP02/03 file' % f)
        fl = struct.unpack_from('<I', b, 0x18)[0]
        fl = 0 if a.clear else fl | 1
        struct.pack_into('<I', b, 0x18, fl)
        open(os.path.join(a.out, os.path.basename(f)), 'wb').write(b)
        print('%s: flags 0x%x' % (f, fl))

if __name__ == '__main__':
    main()
