#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen s1 spike, rung 1: the gen_t0 pair with the fragment shader given as a listing.

    s1_t0_const_ctl   fragment code = the captured fs_min record of r2_t0, rebuilt from its black-box `dis` listing re-assembled by the black box (bytes == capture, checked)
    s1_t0_const_own   fragment code = a HAND-WRITTEN listing (NOT compiler output): the captured fs_min program with the two packflt immediate pairs changed to the colour
                      (0.0, 0.75, 1.0, 1.0); assembled by the black box; same length as the captured program
    everything else   (vertex shader, ESL programs, pass programs, constants, records, stream) from the generator exactly as for gen_t0 (donor r2_t0)

    python3 -m tools.agxgen.s1_t0 --scratch ./scratch/agxgen-scratch-s1/spike --out ./scratch/agxgen/s1

Writes per set .rpl .crc .exp .txt .json .rgba .mask, the m5e pixel-verdict variants (<name>.exp flagged, under pixel/), the listings and records, handover.md and sets-rows.txt.
"""
import argparse
import hashlib
import json
import os
import shutil
import sys

try:
    from . import blobstore, build as B, m5e, pack, s1, scenecache, scenedesc
except ImportError:
    import blobstore, build as B, m5e, pack, s1, scenecache, scenedesc

sys.path.insert(0, os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..')))
from tools.agx3c.asm import blackbox as BB          # noqa: E402  (the black box: run only)

HERE = os.path.dirname(os.path.abspath(__file__))
BASE_DESC = os.path.join(HERE, 'scenes', 'r2_t0.json')
BASE_SCENE = 'r2_t0'
CTL, OWN = 's1_t0_const_ctl', 's1_t0_const_own'
IDS = {CTL: 354, OWN: 355}                           # proposed: after 353 (all/rows-320-353.tsv); the hardware run assigns the rows
CTL_RGBA = (1.0, 0.5, 0.25, 1.0)                     # fs_min of obcap_render2.h:54
OWN_RGBA = (0.0, 0.75, 1.0, 1.0)

# packflt (op10256) immediate codes of a constant, ONLY the codes with a captured instance whose source value is known (s1-design.md table F1):
#   0x00 = 0.0 (r2_f_front fs_front b), 0x10 = 0.25 (r2_t0 fs_min b; r2_t_fs2 r), 0x20 = 0.5 (r2_t0 g), 0x28 = 0.75 (r_ms4_sample fs_sample sample 1 g / sample 3 r),
#   0x30 = 1.0 (r2_t0 r, a)
PACK_CODE = {0.0: 0x00, 0.25: 0x10, 0.5: 0x20, 0.75: 0x28, 1.0: 0x30}

OWN_LISTING = """; s1_t0_const_own: fragment main program.  HAND-WRITTEN for the s1 spike, NOT compiler output.
; = the captured fs_min program of r2_t0 (black-box dis) with the packflt immediates changed to colour (0.0, 0.75, 1.0, 1.0) -> rgba8 (00 bf ff ff).
; codes: 0x00 = 0.0, 0x28 = 0.75, 0x30 = 1.0 (each seen in a capture with a known source value; s1-design.md F1). Destination flags (#0x40 / #0x0) as captured.
op10256 R0L, #0x40, #0x4, #0x0, #0x28
op10256 R0H, #0x0, #0x4, #0x30, #0x30
op14764 #0x0, #0x1, #0x200
op14764 #0x0, #0x2, #0xc
op13971 R0, #0x10, #0xf0, #0x0, #0x1, #0x0, #0x0, #0x0
op14763 #0x0, #0x20c
op706 #0x0
"""


def strip(text):
    return [l.split(';')[0].strip() for l in text.splitlines() if l.split(';')[0].strip()]


def dis_lines(b):
    out = BB._run(['dis', b.hex()])
    lines = []
    for l in out.splitlines():
        l = l.strip()
        if not l:
            continue
        off, rest = l.split(None, 1)
        if rest.startswith('<'):
            raise ValueError('black box cannot decode at %s: %s' % (off, rest))
        lines.append(rest.split(';')[0].strip())
        if rest.startswith('op706'):
            break
    return lines


def fs_source(name, rgba, what):
    return 'fragment float4 %s() { return float4(%s); }   // s1: %s' % (name, ', '.join('%gf' % x for x in rgba), what)


def run(scratch, out):
    os.makedirs(scratch, exist_ok=True)
    base = blobstore.Store().load()
    log = []
    # 1. the captured fragment record and its black-box round trip
    cap_name = base.scenes[BASE_SCENE]['items'][base.scenes[BASE_SCENE]['pipelines'][0]['fs_code']]['name']
    cap_rec = base.payload(cap_name)
    pre_b, main_b = s1.split_record(cap_rec)
    pre_l, main_l = dis_lines(pre_b), dis_lines(main_b)
    ctl_pre_text = '; preamble block of %s (r2_t0 fs_min), black-box dis of the captured bytes\n%s\n' % (cap_name, '\n'.join(pre_l))
    ctl_text = '; s1_t0_const_ctl: fragment main program = black-box dis of the captured record %s (r2_t0, fs_min) at +0x80\n%s\n' % (cap_name, '\n'.join(main_l))
    ctl_pre, ctl_main = BB.tool_asm(ctl_pre_text), BB.tool_asm(ctl_text)
    ctl_rec = s1.code_record(ctl_main, ctl_pre)
    assert ctl_rec == cap_rec, 'black-box round trip of the captured fragment record differs'
    log.append('round trip: captured record %s (%d bytes) -> dis (%d + %d instructions) -> asm -> record: byte-identical' % (cap_name, len(cap_rec), len(pre_l), len(main_l)))
    # 2. the hand-written listing
    own_main = BB.tool_asm(OWN_LISTING)
    back = dis_lines(own_main + b'\0\0\0\0')
    assert back == strip(OWN_LISTING), ('black-box dis of the own bytes is not the listing', back)
    assert len(own_main) == len(ctl_main)
    diff_insn = [(i, a, b) for i, (a, b) in enumerate(zip(strip(ctl_text), strip(OWN_LISTING))) if a != b]
    own_rec = s1.code_record(own_main, ctl_pre)
    log.append('own listing: %d instructions, %d bytes, black-box dis == listing; differs from the control in %d instructions: %s' % (len(back), len(own_main), len(diff_insn), '; '.join('%d: %s -> %s' % x for x in diff_insn)))
    for nm, t in (('s1_t0.fs_pre.s', ctl_pre_text), (CTL + '.fs.s', ctl_text), (OWN + '.fs.s', OWN_LISTING)):
        open(os.path.join(scratch, nm), 'w').write(t)
    for nm, b in ((CTL + '.fs.rec.bin', ctl_rec), (OWN + '.fs.rec.bin', own_rec)):
        open(os.path.join(scratch, nm), 'wb').write(b)
    # 3. descriptions, refrast functions, overlay store
    st = s1.OverlayStore(base)
    descs = {}
    for name, rgba, rec, what in ((CTL, CTL_RGBA, ctl_rec, 'control, code = captured fs_min record (r2_t0) via black-box round trip'),
                                  (OWN, OWN_RGBA, own_rec, 'own colour, code = hand-written listing %s.fs.s assembled by the black box' % OWN)):
        fs = 'fs_' + name
        src = fs_source(fs, rgba, what)
        d = s1.description_from(BASE_DESC, name, fs, src, 's1 rung 1 (%s)' % what)
        s1.register_fragment(fs, src, rgba)
        a = s1.substitute_fragment(st, BASE_SCENE, name, d, rec, provenance=what)
        descs[name] = d
        log.append('%s: code item %s (%s), fragment ESL %s (%s), ldshdr class byte %#x' % (name, a['code'][1], 'same as capture' if a['same_code'] else 'new', a['esl'][1],
                                                                                       'same as capture' if a['same_esl'] else 'new, re-targeted', a['class_byte']))
    props, carried = s1.aliased_props(st)
    for g, k, nk in carried:
        log.append('carried program property %s: key %s also for %s (value of the captured fs_min ESL block)' % (g, k, nk))
    # 4. the reference set gen_t0 and the two sets
    b0 = B.build(scenedesc.load(BASE_DESC), base)
    pk0 = pack.make_container(b0, 'gen_t0')
    res = {}
    for name in (CTL, OWN):
        notes = ['agxgen batch s1 rung 1 (spike): gen_t0 with the FRAGMENT shader code given instead of copied. ' +
                 ('CONTROL: fragment code = the captured record of r2_t0 (fs_min, colour 1.0 0.5 0.25 1.0), rebuilt from its black-box dis listing by the black-box assembler: byte-identical to the capture.'
                  if name == CTL else
                  'OWN: fragment code = HAND-WRITTEN listing %s.fs.s (not compiler output), colour 0.0 0.75 1.0 1.0 -> rgba8 00 bf ff ff, assembled by the black box; same length as the captured program.' % OWN),
                 'from the capture (via the blob store, donor r2_t0): vertex shader vs_min (record, constants record, ESL), fragment ESL block (re-targeted by its ldshdr site; size class byte by rule = %#x, same as captured), '
                 'pass programs, program heap, constant tables, VA-0 table; program properties uma3d / pipeline_class_838 carried from the fs_min ESL block' % s1.class_byte(len(own_rec)),
                 'expected image: reference rasteriser (refrast), framebuffer codec fbc.py; VERDICT: the pixel verdict (.rgba / .mask; m5e-style flagged .exp under pixel/); a byte verdict may differ at edge subtiles']
        post = None
        if name == CTL:                                  # same code as gen_t0: the .exp is the capture's after-pass dump (hardware-compressed records), = gen_t0.exp of batch m2
            post = pack.post_image(os.path.join(scenecache.ROOTS['3'], BASE_SCENE), b0)
            notes[-1] = notes[-1].replace('expected image: reference rasteriser (refrast), framebuffer codec fbc.py', '.exp: after-pass dump of the capture r2_t0 (byte verdict possible, = gen_t0.exp); .rgba / .mask: reference rasteriser')
        r = s1.make_set(st, props, descs[name], scratch, notes, base=(b0, pk0), post=post)
        res[name] = r
    # 5. comparisons
    cmp = {}
    g0 = pk0.container.to_bytes()
    for name in (CTL, OWN):
        blob = open(os.path.join(scratch, name + '.rpl'), 'rb').read()
        cmp[name] = diff_bytes(g0, blob)
    own_vs_ctl = diff_bytes(open(os.path.join(scratch, CTL + '.rpl'), 'rb').read(), open(os.path.join(scratch, OWN + '.rpl'), 'rb').read())
    log.append('rpl vs gen_t0: %s' % {k: summary(v) for k, v in cmp.items()})
    log.append('rpl own vs ctl: %s' % summary(own_vs_ctl))
    for ext in ('.exp', '.crc'):
        a_, b_ = open(os.path.join(scratch, CTL + ext), 'rb').read(), open('./scratch/agxgen/m2/gen_t0' + ext, 'rb').read()
        log.append('%s%s == ./scratch/agxgen/m2/gen_t0%s: %s' % (CTL, ext, ext, a_ == b_))
    # 6. pixel-verdict variants (m5e) and self verdicts
    pixdir = os.path.join(scratch, 'pixel')
    os.makedirs(pixdir, exist_ok=True)
    verdicts = {}
    for name in (CTL, OWN):
        eb, rg, mk, info = m5e.variant(scratch, name)
        for ext, data in (('.exp', eb), ('.rgba', rg), ('.mask', mk)):
            open(os.path.join(pixdir, name + ext), 'wb').write(data)
        verdicts[name] = m5e.pixel_verdict(eb, rg, mk)
        assert verdicts[name]['status'] == 'PASS', verdicts[name]
    # cross check: the control's reference must FAIL against the own image and vice versa (a stale shader cannot pass)
    xc = {}
    for a, b in ((CTL, OWN), (OWN, CTL)):
        ea = open(os.path.join(pixdir, a + '.exp'), 'rb').read()
        rb_ = open(os.path.join(pixdir, b + '.rgba'), 'rb').read()
        mb = open(os.path.join(pixdir, b + '.mask'), 'rb').read()
        v = m5e.pixel_verdict(ea, rb_, mb)
        xc['%s image vs %s reference' % (a, b)] = (v['status'], v['exact'])
        assert v['status'] == 'FAIL'
    log.append('pixel verdict (m5e.pixel_verdict on our own images): %s; cross: %s' % ({k: (v['status'], v['exact'], v['edge']) for k, v in verdicts.items()}, xc))
    counts = {}
    for name in (CTL, OWN):
        img = res[name].imgs['color0']
        m = img.mask_bytes()
        px = res[name].rgba
        c = {}
        for i in range(len(m)):
            k = (px[4 * i:4 * i + 4].hex(), m[i])
            c[k] = c.get(k, 0) + 1
        counts[name] = c
    log.append('pixels (rgba hex, class) -> count: %s' % {k: {'%s/%d' % kk: vv for kk, vv in sorted(v.items())} for k, v in counts.items()})
    open(os.path.join(scratch, 's1_t0.log'), 'w').write('\n'.join(log) + '\n')
    if out:
        publish(scratch, out, log, cmp, own_vs_ctl, verdicts, counts)
    return log


def diff_bytes(a, b):
    if len(a) != len(b):
        return dict(same_length=False, la=len(a), lb=len(b))
    offs = [i for i in range(len(a)) if a[i] != b[i]]
    runs = []
    for o in offs:
        if runs and o == runs[-1][1] + 1:
            runs[-1][1] = o
        else:
            runs.append([o, o])
    return dict(same_length=True, n=len(offs), runs=[(hex(x), hex(y)) for x, y in runs])


def summary(d):
    if not d.get('same_length'):
        return 'length %d vs %d' % (d['la'], d['lb'])
    return '%d bytes differ in %d runs %s' % (d['n'], len(d['runs']), d['runs'][:12])


def publish(scratch, out, log, cmp, own_vs_ctl, verdicts, counts):
    os.makedirs(os.path.join(out, 'pixel'), exist_ok=True)
    files = []
    for name in (CTL, OWN):
        for ext in ('.rpl', '.crc', '.exp', '.txt', '.json', '.rgba', '.mask', '.fs.s', '.fs.rec.bin'):
            shutil.copy(os.path.join(scratch, name + ext), os.path.join(out, name + ext))
            files.append(name + ext)
        for ext in ('.exp', '.rgba', '.mask'):
            shutil.copy(os.path.join(scratch, 'pixel', name + ext), os.path.join(out, 'pixel', name + ext))
    for nm in ('s1_t0.fs_pre.s', 's1_t0.log'):
        shutil.copy(os.path.join(scratch, nm), os.path.join(out, nm))
    with open(os.path.join(out, 'sets-rows.txt'), 'w') as f:
        for name in (CTL, OWN):
            f.write('%d\t%s\tS1("%s")\ts1\n' % (IDS[name], name, name))
    sha = {n: hashlib.sha256(open(os.path.join(out, n + '.rpl'), 'rb').read()).hexdigest()[:16] for n in (CTL, OWN)}
    with open(os.path.join(out, 'handover.md'), 'w') as f:
        f.write(handover_text(log, cmp, own_vs_ctl, verdicts, counts, sha))


def handover_text(log, cmp, own_vs_ctl, verdicts, counts, sha):
    def px(name):
        c = counts[name]
        tot = {}
        for (h, cls), n in c.items():
            tot.setdefault(h, [0, 0])[0 if cls == 0 else 1] += n
        return ', '.join('%s: %d exact + %d edge' % (h, v[0], v[1]) for h, v in sorted(tot.items(), key=lambda kv: -sum(kv[1])))
    L = ['# agxgen s1: render sets with the fragment shader given as a listing (batch s1, rung 1 = spike)', '',
         'Design, inventory and plan: s1-design.md.  Generator: tools/agxgen/s1.py, s1_t0.py (`python3 -m tools.agxgen.s1_t0`).', '',
         '## What this pair is (read before running)', '',
         '| set | proposed id | fragment code | colour | rpl sha256[:16] |', '|---|---|---|---|---|',
         '| `%s` | %d | captured fs_min record of r2_t0, rebuilt through the black box (dis -> asm) = byte-identical to the capture | 1.0 0.5 0.25 1.0 (ff 80 40 ff) | %s |' % (CTL, IDS[CTL], sha[CTL]),
         '| `%s` | %d | **HAND-WRITTEN listing** `%s.fs.s` (NOT compiler output) assembled by the black box: the captured program with two immediate pairs changed | 0.0 0.75 1.0 1.0 (00 bf ff ff) | %s |' % (OWN, IDS[OWN], OWN, sha[OWN]), '',
         'Everything else in both sets (vertex shader vs_min, ESL programs, pass programs, constants, heap records, stream, user block) is what the generator builds for gen_t0 (donor r2_t0, blob store). '
         'The fragment ESL block of `_own` is the captured one re-targeted to the new code record by its ldshdr relocation site; its size-class byte is set by the census rule (0x40, unchanged). '
         'User-block program properties keyed by the fragment ESL item (uma3d pool words, pipeline class word +0x838) are CARRIED from the captured fs_min program.', '',
         'Control check: `%s.rpl` against gen_t0 (m2): %s.  `%s.rpl` against `%s.rpl`: %s (the two changed packflt instructions inside the fragment code record, nothing else).' % (CTL, summary(cmp[CTL]), OWN, CTL, summary(own_vs_ctl)), '',
         '## Run', '',
         '1. Append the two rows of `sets-rows.txt` (ids 354 / 355 proposed: after 353 of all/rows-320-353.tsv; renumber freely, the files carry no id).',
         '2. Copy `<name>.rpl .crc .txt` and the PIXEL files `pixel/<name>.exp .rgba .mask` to /agxreplay/ (the flagged .exp: header flag @0x18 = 1, colour target first; identical in content to `<name>.exp` otherwise). '
         'The unflagged `<name>.exp` is the byte-verdict variant: for `%s` it is the capture\'s after-pass dump (= gen_t0.exp, byte verdict valid); for `%s` the refrast image encoded by fbc.py, which may differ at edge subtiles (GPU writes compressed records where fbc.py writes solid / raw ones).' % (CTL, OWN),
         '3. Run the pair back to back in one boot, control first, per set: `%s` (the hardware run\'s sequence, RESULTS s1).' % s1.run_sequence(), '',
         '## Expected', '',
         '* `%s`: PASS, pixels %s (64x64; background 11 22 33 44 = the clear colour).' % (CTL, px(CTL)),
         '* `%s`: PASS, pixels %s.' % (OWN, px(OWN)),
         '* A stale fragment shader (the control code running in the own set) FAILS the own reference on every triangle pixel (checked offline: the control image against the own reference gives FAIL, and vice versa).',
         '* Offline self-verdicts (m5e.pixel_verdict on our own images): %s.' % {k: v['status'] for k, v in verdicts.items()}, '',
         '## Reading a result', '',
         '* ctl PASS, own PASS: the generator can place a fragment program it did not copy (same length), the ESL ldshdr re-targeting and the carried properties are sufficient for this program; packflt immediate codes 0x00 / 0x28 are confirmed as 0.0 / 0.75.',
         '* ctl PASS, own FAIL with the control colour on the triangle: the new code record was not used (stale code / cache / wrong record placement).',
         '* ctl PASS, own FAIL with another colour: the packflt immediate meaning (s1-design.md F1, E21) is wrong.',
         '* ctl FAIL: the s1 path broke something gen_t0 does not have (compare the .rpl with gen_t0: they must be identical apart from the bytes listed above).', '',
         '## Provenance (generator log)', ''] + ['    ' + l for l in log] + ['']
    return '\n'.join(L)


def main(argv=None):
    ap = argparse.ArgumentParser(prog='s1_t0')
    ap.add_argument('--scratch', required=True)
    ap.add_argument('--out', default=None)
    a = ap.parse_args(sys.argv[1:] if argv is None else argv)
    for l in run(a.scratch, a.out):
        print(l)
    return 0


if __name__ == '__main__':
    sys.exit(main())
