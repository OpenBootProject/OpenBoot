# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Bytes for the compiler's kernels: listing -> black box -> X.bin / X.hex / X.bytes.json, the 4-byte alignment of `end`, and the checks of the bytes.

Alignment rule (ISA reference 3.1: "every program ends with `end` on a 4-byte boundary, a 2-byte nop is inserted if needed"), measured here on the 223 hardware kernels of
win/gpu/agxkmd/core/agx_ktab_data.h with OUR decoder (tests/test_asm_align.py pins the numbers): all instruction lengths are even; in 223 of 223 kernels the `end` (id 706, 4 bytes) sits at an
offset that is a multiple of 4; in 158 of them one 2-byte `nop` (id 14404, bytes 06 00) sits directly in front of `end`, and in exactly those the code before the nop ends at an offset
== 2 (mod 4); in the other 65 the code before `end` ends at 0 (mod 4) and there is no nop; no kernel has a nop anywhere else.
  rule: insert ONE `op14404 #0x0` directly before the final `end` iff the end would otherwise start at an offset == 2 (mod 4).
The listing hand-over files stay as the compiler wrote them (no nop); the nop is added here, to the bytes, and recorded in X.bytes.json (`alignment`).
"""
import hashlib
import json
import os
import re
import time
from typing import Dict, List, Optional, Tuple

from . import blackbox as B

HANDOVER = os.environ.get('AGX3C_HANDOVER', './scratch/agxgen')
DIRS = ['k1', 'k2', 'k1-ra', 'k2-ra']
TODAY = '2026-11-21'
RULE = ('one 2-byte nop (op14404, bytes 06 00) directly in front of the final end (op706) iff the end would start at an offset == 2 (mod 4); '
        'evidence: 223 hardware kernels of agx_ktab_data.h decoded with enc/decode.py: end at 0 mod 4 in 223, nop before it in 158 = exactly the kernels whose code before it ends at 2 mod 4, none elsewhere')
NOP_LINE = 'op14404 #0x0'


def listings(root: str = HANDOVER) -> List[str]:
    """every X.agx3s of k1, k2 (incl. unproven/ and probes/), k1-ra, k2-ra, sorted"""
    out = []
    for d in DIRS:
        for dp, dn, fn in os.walk(os.path.join(root, d)):
            out += [os.path.join(dp, f) for f in fn if f.endswith('.agx3s')]
    return sorted(out)


def align(listing: str) -> Tuple[str, dict]:
    """-> (listing with the nop in front of the final end when the rule asks for it, info). Needs the black box (the offset of `end`)."""
    prog, labels = B.parse(listing)
    if not prog or prog[-1].op != 706:
        raise B.BlackBoxError('the listing does not end in `end` (op706)')
    a = B.assemble_ex(listing)
    end_off = a.offsets[-1]
    info = {'rule': RULE, 'end_offset_before': end_off, 'nop_inserted': end_off % 4 == 2}
    if end_off % 4 == 2:
        lines = listing.splitlines()
        idx = max(i for i, ln in enumerate(lines) if re.match(r'^op706\b', ln.split(';')[0].strip()))
        lines[idx:idx] = [NOP_LINE + '  ; alignment nop (tools/agx3c/asm): the end must start at a multiple of 4']
        listing = '\n'.join(lines) + '\n'
        a = B.assemble_ex(listing)
    info['end_offset'] = a.offsets[-1]
    if a.offsets[-1] % 4:
        raise B.BlackBoxError('end is not 4-byte aligned after the rule: %d' % a.offsets[-1])
    return listing, info


def bytes_record(path: str, root: str = HANDOVER) -> dict:
    """assemble one listing file -> dict with everything the files hold: data, hex, json (not written)"""
    text = open(path).read()
    al, info = align(text)
    a = B.assemble_ex(al)
    prog, _ = B.parse(al)
    orig_prog, _ = B.parse(text)
    ins = []
    j = 0
    for i, ln in enumerate(prog):
        inserted = ln.text.startswith(NOP_LINE) and not (j < len(orig_prog) and orig_prog[j].text == ln.text)
        ins.append({'index': i, 'offset': a.offsets[i], 'length': a.lengths[i], 'op': ln.op, 'text': ln.text, 'inserted': inserted,
                    'hex': a.data[a.offsets[i]:a.offsets[i] + a.lengths[i]].hex()})
        if not inserted:
            j += 1
    rel = os.path.relpath(path, root)
    js = {
        'source': B.SOURCE,
        'listing': rel,
        'listing_sha256': hashlib.sha256(text.encode()).hexdigest(),
        'listing_with_alignment_sha256': hashlib.sha256(al.encode()).hexdigest(),
        'tool': B.tool_stamp(),
        'bytes_length': len(a.data),
        'bytes_sha256': hashlib.sha256(a.data).hexdigest(),
        'alignment': info,
        'instructions': ins,
        'date': TODAY,
        'hardware': 'nothing here has run on hardware; the bytes are the black box assembler\'s output for the compiler\'s listing (plus the alignment nop above)',
        'verified': 'tools/agx3c/asm/verify.py: dis(asm(listing)) gives back the listing (ids and operands); what the interpreter check of the bytes shows is in tools/agx3c/docs/BYTES.md section 4',
    }
    return {'data': a.data, 'listing_aligned': al, 'json': js}


def write_files(path: str, root: str = HANDOVER) -> dict:
    """X.agx3s -> X.bin, X.hex, X.bytes.json next to it (never touches X.agx3s or X.json)"""
    rec = bytes_record(path, root)
    base = path[:-len('.agx3s')]
    open(base + '.bin', 'wb').write(rec['data'])
    open(base + '.hex', 'w').write(rec['data'].hex() + '\n')
    with open(base + '.bytes.json', 'w') as fh:
        json.dump(rec['json'], fh, indent=1)
        fh.write('\n')
    return rec
