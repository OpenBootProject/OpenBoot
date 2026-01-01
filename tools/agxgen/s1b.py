#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen s1 batch builder: the ladder rungs as PAIRS of render sets, control (captured fragment code) and own (fragment code from the compiler / hand-written / capture-derived).

    python3 -m tools.agxgen.s1 build --code-dir ./scratch/agx3c-build/s1 --out ./scratch/agxgen/s1 [--scratch DIR]

For every rung `<name>_ctl` and `<name>_own`: the same scene (vertex shader, ESL programs, pass programs, constants, stream, user block: the generator's output for the real scene),
only the fragment code record differs.  ctl = the captured record of the scene's donor, rebuilt through the black box (dis -> asm, byte-identical, checked) and put through the SAME
path as own (the s1 overlay store); its .rpl equals the plain build of the scene (checked).  own = a program product of the compiler (`<code-dir>/<prog>.fs.rec.bin`, a COMPLETE
code record) when it exists, else a HAND-WRITTEN listing derived from the captured one by a stated rule (rungs 2 and 5), else the rung is not built.

Expected pictures: refrast evaluating, per fragment, the SAME GLSL source text that the compiler compiles (glslmini.py); the interpreter of the compiler is not the oracle.
Checks per set (as the other batches): dangling pointers against the plain build, shifted-address round trip, overlap / reach (pack), the pixel verdicts of m5e (flagged .exp, colour
target first) on our own images, and the cross verdicts (ctl image against the own reference and back must FAIL: a stale shader cannot pass).  The spike pair (ids 354 / 355) is not
rewritten: its files are checked against what this path produces, only `origin.tsv` carries the (possibly updated) provenance label.
"""
import argparse
import copy
import hashlib
import json
import os
import re
import shutil
import sys

try:
    from . import blobstore, build as B, glslmini, m5e, pack, s1, s1_t0, scenecache, scenedesc
    from .m4 import run as M4RUN
    from .refrast import render, shaders as RS
except ImportError:
    import blobstore, build as B, glslmini, m5e, pack, s1, s1_t0, scenecache, scenedesc
    from m4 import run as M4RUN
    from refrast import render, shaders as RS

sys.path.insert(0, os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..')))
from tools.agx3c.asm import blackbox as BB          # noqa: E402  (the black box: run only)

HERE = os.path.dirname(os.path.abspath(__file__))
FIRST_ID = 356                                       # the spike pair keeps 354 / 355
SPIKE = (s1_t0.CTL, s1_t0.OWN)

GLSL_HEAD = '#version 450\nlayout(location=0) in vec4 col;\nlayout(location=0) out vec4 c;\n'
GLSL_PASS = GLSL_HEAD + 'void main() { c = col; }\n'
GLSL_FSMIN = '#version 450\nlayout(location = 0) out vec4 c;\nvoid main() { c = vec4(1.0, 0.5, 0.25, 1.0); }\n'
GLSL_CONST_OTHER = '#version 450\nlayout(location = 0) out vec4 c;\nvoid main() { c = vec4(0.75, 0.25, 0.0, 0.5); }\n'


class Rung(object):
    """one rung of the ladder: a real scene (its fragment shader is the control), the own program"""
    def __init__(self, key, label, scene, own_prog, own_glsl, msl_expr, hand=None, note='', last=False, ctl_glsl=GLSL_PASS, blocked=None, ctl_msl='in.col', consts=False):
        self.ctl_msl, self.consts = ctl_msl, consts
        self.key, self.label, self.scene, self.own_prog, self.own_glsl, self.msl_expr = key, label, scene, own_prog, own_glsl, msl_expr
        self.hand, self.note, self.last, self.ctl_glsl, self.blocked = hand, note, last, ctl_glsl, blocked
        self.ctl, self.own = 's1_%s_ctl' % key, 's1_%s_own' % key


def swz_glsl(sw):
    return GLSL_HEAD + 'void main() { c = col.%s; }\n' % sw


def hand_swizzle(perm):
    """transform of the captured fs_vary listing: output channel j reads interpolation slot perm[j] + 1 (the `op2559` coefficient and the `op3248` perspective multiply of channel j
    carry the slot number as their last operand).  HAND-WRITTEN rule, not compiler output; H: that slots 1..4 are col.x..w is read off the captured listing and the CF table"""
    def tr(lines):
        out = []
        for l in lines:
            m = re.match(r'(op2559|op3248)\b(.*), #(0x[0-9a-f]+)$', l)
            if m:
                slot = int(m.group(3), 16)
                if not 1 <= slot <= 4:
                    raise ValueError('slot %d in %r' % (slot, l))
                l = '%s%s, #%#x' % (m.group(1), m.group(2), perm[slot - 1] + 1)
            out.append(l)
        return out
    return tr


# the ladder (s1-design.md section 3 / 5).  Rung 1 is the spike pair; rungs 3a / 3b / 4 / 5b and the own-vertex rung are blocked or not offered (see BLOCKED_RUNGS)
RUNGS = [
    Rung('r1b_const', '1b constant colour (0.75, 0.25, 0.0, 0.5), compiler product', 'r2_t0', 'const_other', GLSL_CONST_OTHER, 'float4(0.75f, 0.25f, 0.0f, 0.5f)', ctl_glsl=GLSL_FSMIN, ctl_msl='float4(1.0f, 0.5f, 0.25f, 1.0f)', consts=True,
         note='second constant-colour pair (the spike pair is rung 1): own = a compiler product with other proven packflt codes and alpha 0.5; control = the captured fs_min of r2_t0'),
    Rung('r2_vary', '2 varying (swizzled col.bgra)', 'r_vary', 'vary_swizzle', swz_glsl('bgra'), 'in.col.bgra', hand=hand_swizzle((2, 1, 0, 3)),
         note='own = col.bgra: red and blue swapped, so a stale fs_vary program fails on every coloured pixel'),
    Rung('r2b_scale', '2b varying scaled (col.rgb * 0.5, alpha kept)', 'r_vary', 'vary_half', GLSL_HEAD + 'void main() { c = vec4(col.rgb * 0.5, col.a); }\n', 'in.col',
         note='compiler product only (no hand-written fallback): the constant 0.5 is loaded with ldimm (compute precedent only, E21.2)'),
    Rung('r5_depth', '5 depth test with the varying fragment shader (swizzled col.bgra)', 'r_dep_d32', 'vary_swizzle', swz_glsl('bgra'), 'in.col.bgra', hand=hand_swizzle((2, 1, 0, 3)),
         note='r_dep_d32 pattern (depth32f, less, two triangles); own = col.bgra: red and blue swapped (the two triangles are red and green: the red one turns blue)'),
    Rung('r7_tenops', '7 ten float operations on the varying', 'r_vary', 'float10',
         GLSL_HEAD + 'void main() { c = col; }\n', 'in.col',
         note='about ten float operations (add mul mix fma min max abs): the record is LARGER than the captured one, so the USC chain is re-placed by the M3f allocator (stage S1b2)'),
    Rung('r6a_branch', '6a branch (unproven in render, E21.6)', 'r_vary', 'branch', GLSL_HEAD + 'void main() { c = col; }\n', 'in.col', last=True,
         note='unproven in render (E21.6): no captured fragment program branches; the pair with a control is the test itself'),
    Rung('r6b_loop', '6b loop (unproven in render, E21.6)', 'r_vary', 'loop', GLSL_HEAD + 'void main() { c = col; }\n', 'in.col', last=True,
         note='unproven in render (E21.6): a constant-trip loop in a fragment program'),
]

# rungs that are NOT offered, each with the questions that block them (s1.refuse raises the same text)
BLOCKED_RUNGS = [
    ('3a driver-loaded constants (r2_f_layered pattern)', 'r2_f_layered is a layered-rendering scene: refrast refuses it (Unsupported layered_rendering), so there is no independent expected picture; the compiler product `layer_uniform` (U0..U2 reads) exists but also needs the ETAB constants record with the extra word at +0x40 (Q24.6)'),
    ('3b fragment uniform buffer', s1.BLOCKED['fragment uniform buffer']),
    ('4 texture', s1.BLOCKED['texture']),
    ('5b depth output', s1.BLOCKED['depth output']),
    ('discard / sample mask', s1.BLOCKED['discard']),
    ('own vertex program', s1.BLOCKED['vertex code']),
]


# ---------------------------------------------------------------- compiler products
def find_products(code_dir):
    """{program name: dict(rec=path, json=path or None, fs_s=path or None, twin=path or None)} for every `<prog>.fs.rec.bin` of the compiler's delivery directory"""
    out = {}
    if not code_dir or not os.path.isdir(code_dir):
        return out
    for fn in sorted(os.listdir(code_dir)):
        if fn.endswith('.fs.rec.bin'):
            p = fn[:-len('.fs.rec.bin')]
            g = lambda ext: (os.path.join(code_dir, p + ext) if os.path.exists(os.path.join(code_dir, p + ext)) else None)
            out[p] = dict(prog=p, rec=os.path.join(code_dir, fn), json=g('.fs.json'), fs_s=g('.fs.s'), twin=g('.fs.own.rec.bin'))
    return out


def load_product(pr):
    rec = open(pr['rec'], 'rb').read()
    meta = json.load(open(pr['json'])) if pr['json'] else {}
    listing = open(pr['fs_s']).read() if pr['fs_s'] else None
    return rec, meta, listing


def check_interface(meta, expected_names):
    """best effort (the delivery format of the json is the compiler's): when it lists the varyings read, they must be the base scene's (F4); None = nothing to check"""
    for key in ('varyings_read', 'varyings', 'inputs'):
        v = meta.get(key)
        if isinstance(v, list):
            names = set()
            for x in v:
                if isinstance(x, dict):                  # {'location': 0, 'component': 0, 'slot': 1}: location 0 is `col`
                    names.add(x['name'] if 'name' in x else ('col' if x.get('location') == 0 else 'loc%s' % x.get('location')))
                else:
                    names.add(x.split(':')[0] if isinstance(x, str) else str(x))
            if names != set(expected_names):
                raise s1.Blocked('interface mismatch (F4): the product reads %s, the base scene provides %s: the vertex program is linked to the fragment interface' % (sorted(names), sorted(expected_names)))
            return True
    return None


# ---------------------------------------------------------------- the evaluator as refrast function
def msl_source(fs_name, msl_expr, what, glsl):
    return 'fragment float4 %s(VOut in [[stage_in]]) { return %s; }   // s1: %s; glsl sha1 %s' % (fs_name, msl_expr, what, hashlib.sha1(glsl.encode()).hexdigest()[:12])


def register_glsl(fs_name, source, glsl):
    """refrast: the fragment function (name, hash of `source`) evaluates `glsl` per fragment on the interpolated varying `col`"""
    prog = glslmini.Program(glsl)
    if set(prog.inputs) - {'col'} or set(prog.outputs) != {'c'}:
        raise s1.Blocked('glsl interface %s -> %s: only `col` in and `c` out are supported' % (sorted(prog.inputs), sorted(prog.outputs)))
    h = RS.src_hash(source)
    uses_col = 'col' in prog.inputs
    if fs_name in RS.REGISTRY and h in RS.REGISTRY[fs_name]:
        del RS.REGISTRY[fs_name][h]

    @RS.fragment(fs_name, h)
    def _fs(c, v):
        return RS.FOut({0: RS._fp(*prog.run({'col': v['col']} if uses_col else {})['c'])})
    return h


# ---------------------------------------------------------------- one set
class SetInfo(object):
    pass


def listing_lines(rec):
    pre, main = s1.split_record(rec)
    return s1_t0.dis_lines(pre), s1_t0.dis_lines(main)


def donor_record(store, donor):
    sc = store.scenes[donor]
    code_l = sc['pipelines'][0]['fs_code']
    return sc['items'][code_l]['name'], store.payload(sc['items'][code_l]['name'])


def origin_rows(store, name, scene, own_rec_origin, glsl_sha):
    """[(object, local, store item, origin kind, detail)] for the code / ESL / constant records of the set's manifest"""
    rows = []
    m = store.scenes[scene]
    added = store.added[scene]
    for local, d in sorted(m['items'].items()):
        it = d['name']
        if it.split('/')[0] not in ('code', 'esl', 'const'):
            continue
        meta = store.items[it]
        if it == added['code'][1]:
            kind, det = own_rec_origin
        elif it == added['esl'][1] and added['esl'][1] != added['esl'][0]:
            kind, det = 'derived', 'fragment ESL block of %s re-targeted by its ldshdr site, size class byte %#x by the census rule' % (added['base'], added['class_byte'])
        else:
            o = meta.get('origin') or {}
            kind, det = 'capture', 'blob store item, first seen in scene %s (%s)' % (o.get('scene', '?'), d.get('tag', ''))
        rows.append((d.get('tag') or local, local, it, kind, det))
    return rows


def pixel_stats(imgs, other_rgba=None, other_mask=None, rgba=None):
    """class counts of the mask and the number of pixels where this picture differs from the other one under the verdict's tolerance (class 0: any byte, class 2: beyond 2 codes)"""
    m = imgs['color0'].mask_bytes()
    cnt = [0, 0, 0, 0]
    for x in m:
        cnt[x & 3] += 1
    out = dict(classes=cnt, total=len(m))
    if other_rgba is not None:
        disc, disc_edge = 0, 0
        for i in range(len(m)):
            a, b = rgba[4 * i:4 * i + 4], other_rgba[4 * i:4 * i + 4]
            c = m[i] & 3
            if c == 0 and a != b:
                disc += 1
            elif c == 2 and any(abs(x - y) > 2 for x, y in zip(a, b)):
                disc += 1
            elif c == 1 and a != b:
                disc_edge += 1
        out['discriminating'] = disc
        out['differ_edge_only'] = disc_edge
    return out


def distinct_exact(imgs, rgba):
    m = imgs['color0'].mask_bytes()
    return len({rgba[4 * i:4 * i + 4] for i in range(len(m)) if m[i] & 3 == 0})


def diff_bytes(a, b):
    if len(a) != len(b):
        return dict(same_length=False, la=len(a), lb=len(b))
    return dict(same_length=True, n=sum(1 for x, y in zip(a, b) if x != y))


def run(code_dir, out, scratch, only=None):
    os.makedirs(scratch, exist_ok=True)
    base = blobstore.Store().load()
    log = []
    products = find_products(code_dir)
    log.append('compiler products in %s: %s' % (code_dir, ', '.join(sorted(products)) or 'none'))
    store = s1.OverlayStore(base)
    plan = []                                           # one entry per set
    # ---- 1. per rung: records, descriptions, overlay scenes
    by_hash = {}
    for p, pr in products.items():
        by_hash.setdefault(hashlib.sha256(open(pr['rec'], 'rb').read()).hexdigest(), []).append(p)
    rungs = [r for r in RUNGS if not only or r.key in only]
    rungs = [r for r in rungs if not r.last] + [r for r in rungs if r.last]
    skipped = []
    for r in rungs:
        path = os.path.join(blobstore.SCENES_DIR, r.scene + '.json')
        b0 = B.build(scenedesc.load(path), base)
        pk0 = pack.make_container(b0, r.scene)
        donor = b0.donor
        cap_name, cap_rec = donor_record(base, donor)
        pre_b, main_b = s1.split_record(cap_rec)
        pre_l, main_l = listing_lines(cap_rec)
        ctl_main = BB.tool_asm('\n'.join(main_l) + '\n')
        ctl_pre = BB.tool_asm('\n'.join(pre_l) + '\n')
        assert s1.code_record(ctl_main, ctl_pre) == cap_rec, 'black-box round trip of %s differs' % cap_name
        log.append('%s: donor %s, captured fragment record %s (%#x bytes) -> dis (%d + %d instructions) -> asm -> record: byte-identical' % (r.key, donor, cap_name, len(cap_rec), len(pre_l), len(main_l)))
        # own program
        own = None
        pr = products.get(r.own_prog)
        if pr is not None:
            rec, meta, lst = load_product(pr)
            s1.split_record(rec)                       # layout P: header, preamble, main ending with end
            if lst is None:
                try:
                    lst = '; %s.fs.rec.bin of the compiler: no listing delivered, black-box dis of its main program\n%s\n' % (r.own_prog, '\n'.join(listing_lines(rec)[1]))
                except ValueError as ex:
                    lst = '; %s.fs.rec.bin of the compiler: no listing delivered; the black box cannot decode it (%s)\n' % (r.own_prog, ex)
            try:
                check_interface(meta, [] if r.consts else ['col'])
                src_path = meta.get('source')
                if src_path and os.path.exists(src_path):
                    text = open(src_path).read()
                    if meta.get('source_sha256') and hashlib.sha256(text.encode()).hexdigest() != meta['source_sha256']:
                        raise s1.Blocked('source %s does not match the sha256 in %s.fs.json: the product was built from another text' % (src_path, r.own_prog))
                    r.own_glsl = text
                    glsl_src = 'compiler source %s (sha256 %s)' % (src_path, hashlib.sha256(text.encode()).hexdigest()[:16])
                elif r.hand is None and not r.consts:
                    raise s1.Blocked('product %s has no readable source text (json source %r): the expected picture must come from the compiler\'s own source, not from a text of ours' % (r.own_prog, src_path))
            except s1.Blocked as e:
                log.append('%s: REFUSED product %s: %s' % (r.key, r.own_prog, e))
                skipped.append((r, str(e)))
                continue
            own = dict(rec=rec, origin=('compiler', '%s.fs.rec.bin of %s (sha256 %s; listing %s; json keys %s)' % (r.own_prog, code_dir, hashlib.sha256(rec).hexdigest()[:16], os.path.basename(pr['fs_s']) if pr['fs_s'] else 'none', sorted(meta)[:8])),
                       listing=lst, label='compiler product %s' % r.own_prog)
        elif r.hand is not None:
            lines = r.hand(main_l)
            text = '; %s: fragment main program.  HAND-WRITTEN (not compiler output): the captured %s program (black-box dis) with the rule of s1b.hand_swizzle applied\n%s\n' % (r.own, cap_name, '\n'.join(lines))
            main = BB.tool_asm(text)
            back = s1_t0.dis_lines(main + b'\0\0\0\0')
            assert back == lines, ('black-box dis of the own bytes is not the listing', back)
            assert len(main) == len(ctl_main)
            rec = s1.code_record(main, ctl_pre)
            own = dict(rec=rec, origin=('hand-written', 'listing %s.fs.s (rule s1b.hand_swizzle on the black-box dis of %s), assembled by the black box' % (r.own, cap_name)), listing=text, label='hand-written listing')
            if rec in [open(x['rec'], 'rb').read() for x in products.values()]:
                own['origin'] = ('compiler', 'byte-identical to compiler product %s' % by_hash[hashlib.sha256(rec).hexdigest()][0])
        else:
            msg = 'no compiler product %s.fs.rec.bin in %s and no hand-written fallback for this rung' % (r.own_prog, code_dir)
            log.append('%s: NOT BUILT: %s' % (r.key, msg))
            skipped.append((r, msg))
            continue
        cap_org = 'record %s of scene %s, rebuilt through the black box (byte-identical)' % (cap_name, donor)
        if hashlib.sha256(cap_rec).hexdigest() in by_hash:
            cap_org += '; the compiler product %s re-emits it byte-identically' % ', '.join(by_hash[hashlib.sha256(cap_rec).hexdigest()])
        for kind, rec, origin, listing, glsl in (('ctl', cap_rec, ('capture', cap_org), '; %s: captured record %s (scene %s), black-box dis\n%s\n' % (r.ctl, cap_name, donor, '\n'.join(main_l)), r.ctl_glsl),
                                                 ('own', own['rec'], own['origin'], own['listing'], r.own_glsl)):
            name = r.ctl if kind == 'ctl' else r.own
            fs = 'fs_' + name
            src = msl_source(fs, r.ctl_msl if kind == 'ctl' else r.msl_expr, 'control, captured code' if kind == 'ctl' else own['label'], glsl)
            register_glsl(fs, src, glsl)
            d = s1.description_from(path, name, fs, src, 's1 rung %s (%s)' % (r.key, kind))
            a = s1.substitute_fragment(store, donor, name, d, rec, provenance='%s %s' % (origin[0], origin[1]))
            e = SetInfo()
            e.name, e.rung, e.kind, e.desc, e.rec, e.origin, e.listing, e.glsl, e.base_path, e.b0, e.pk0, e.donor, e.added = name, r, kind, d, rec, origin, listing, glsl, path, b0, pk0, donor, a
            e.src = src
            plan.append(e)
            log.append('%s: record %#x bytes (%s), ldshdr class byte %#x, code item %s, ESL %s%s' % (name, len(rec), origin[0], a['class_byte'], 'same as capture' if a['same_code'] else 'new', 'same as capture' if a['same_esl'] else 'new',
                                                                                                    '; chain: moved %s, tail trimmed %#x' % ({hex(k): hex(v) for k, v in a['chain']['moved'].items()}, a['chain']['trimmed_tail']) if a['chain'] else ''))
    props, carried = s1.aliased_props(store)
    for g, k, nk in carried:
        log.append('carried program property %s: key %s also under %s' % (g, k, nk))
    # ---- 2. build and check every set
    pixdir = os.path.join(scratch, 'pixel')
    os.makedirs(pixdir, exist_ok=True)
    results = {}
    for e in plan:
        notes = ['agxgen batch s1 (rung %s, %s): the real scene %s with the FRAGMENT code record given instead of copied.' % (e.rung.key, 'CONTROL' if e.kind == 'ctl' else 'OWN', e.rung.scene),
                 'fragment code: %s: %s.  GLSL source of the program: %s' % (e.origin[0], e.origin[1], e.glsl.split('\n', 3)[-1].replace('\n', ' ')),
                 'every other item (vertex shader, ESL programs, pass programs, constants, records, stream, user block) is what the generator builds for the scene (context donor %s); fragment ESL block: the captured one re-targeted by its ldshdr site, class byte %#x by the census rule; program properties carried' % (e.donor, e.added['class_byte']),
                 'expected image: reference rasteriser evaluating the program source per fragment (glslmini); VERDICT: the pixel verdict (.rgba / .mask; flagged .exp under pixel/); the unflagged .exp is the refrast image through fbc.py and may differ at edge subtiles']
        for row in origin_rows(store, e.name, e.name, e.origin, ''):
            notes.append('origin %s | %s | %s | %s' % (row[0], row[2], row[3], row[4]))
        notes.append('fragment program source (%s.frag) sha1 %s; record sha256 %s' % (e.name, hashlib.sha1(e.glsl.encode()).hexdigest()[:16], hashlib.sha256(e.rec).hexdigest()[:16]))
        e.res = s1.make_set(store, props, e.desc, scratch, notes, base=(e.b0, e.pk0))
        e.origin_rows = origin_rows(store, e.name, e.name, e.origin, '')
        with open(os.path.join(scratch, e.name + '.fs.s'), 'w') as f:
            f.write(e.listing)
        with open(os.path.join(scratch, e.name + '.fs.rec.bin'), 'wb') as f:
            f.write(e.rec)
        with open(os.path.join(scratch, e.name + '.frag'), 'w') as f:
            f.write(e.glsl)
        e.rpl = open(os.path.join(scratch, e.name + '.rpl'), 'rb').read()
        eb, rg, mk, info = m5e.variant(scratch, e.name)
        for ext, data in (('.exp', eb), ('.rgba', rg), ('.mask', mk)):
            with open(os.path.join(pixdir, e.name + ext), 'wb') as f:
                f.write(data)
        e.verdict = m5e.pixel_verdict(eb, rg, mk)
        assert e.verdict['status'] == 'PASS', (e.name, e.verdict)
        e.pix = (eb, rg, mk)
        results[e.name] = e
    # ---- 3. pairs: control equals the plain build, cross verdicts, stats
    pairs = []
    for r in rungs:
        c, o = results.get(r.ctl), results.get(r.own)
        if c is None or o is None:
            continue
        plain = c.pk0.container.to_bytes()
        c.ctl_equals_plain = (c.rpl == plain)
        assert c.ctl_equals_plain, '%s: control .rpl differs from the plain build of %s (%s)' % (c.name, r.scene, s1.__name__)
        xc = {}
        for a, b in ((c, o), (o, c)):
            v = m5e.pixel_verdict(a.pix[0], b.pix[1], b.pix[2])
            xc['%s image vs %s reference' % (a.name, b.name)] = (v['status'], v['exact'], v['approx'])
            assert v['status'] == 'FAIL', (a.name, b.name, v)
        cr, orr = c.res.rgba, o.res.rgba
        pc = pixel_stats(c.res.imgs, orr, None, cr)
        po = pixel_stats(o.res.imgs, cr, None, orr)
        o.stats, c.stats = po, pc
        o.distinct, c.distinct = distinct_exact(o.res.imgs, orr), distinct_exact(c.res.imgs, cr)
        o.vs_ctl = diff_bytes(c.rpl, o.rpl)
        o.vs_ctl_runs = runs_of(c.rpl, o.rpl)
        o.cross = xc
        pairs.append((c, o))
        log.append('%s vs %s: rpl %s; pixels own %s, discriminating exact/approx %d of %d; cross %s' % (c.name, o.name, ('%d bytes differ' % o.vs_ctl['n']) if o.vs_ctl['same_length'] else 'length %d vs %d' % (o.vs_ctl['la'], o.vs_ctl['lb']),
                                                                                                          po['classes'], po['discriminating'], po['total'], xc))
    # ---- 4. spike pair: files kept, origin relabelled
    spike = spike_info(code_dir, products, scratch)
    log += spike['log']
    open(os.path.join(scratch, 's1b.log'), 'w').write('\n'.join(log) + '\n')
    if out:
        publish(out, scratch, pairs, skipped, spike, log, products, code_dir)
    return dict(log=log, pairs=pairs, skipped=skipped, spike=spike, results=results)


def file_stats(d, name):
    """class counts and picture of a set from its .rgba / .mask files"""
    rg = open(os.path.join(d, name + '.rgba'), 'rb').read()[0x20:]
    mk = open(os.path.join(d, name + '.mask'), 'rb').read()[0x14:]
    cnt = [0, 0, 0, 0]
    for x in mk:
        cnt[x & 3] += 1
    return dict(rgba=rg, mask=mk, classes=cnt, total=len(mk))


def runs_of(a, b):
    offs = [i for i in range(min(len(a), len(b))) if a[i] != b[i]]
    runs = []
    for o in offs:
        if runs and o == runs[-1][1] + 1:
            runs[-1][1] = o
        else:
            runs.append([o, o])
    return [(hex(x), hex(y)) for x, y in runs]


def spike_info(code_dir, products, scratch):
    """the pinned spike pair: its files on disk are not rewritten.  Checked against what the generator produces now (s1_t0.run into the scratch directory); the own record is compared to
    every compiler product (byte-identical -> origin relabelled in origin.tsv)"""
    d = os.path.join(scratch, 'spike')
    lg = s1_t0.run(d, None)
    res = dict(log=['spike pair (s1_t0.run into %s): %s' % (d, l) for l in lg[:1]], rows={})
    own_rec = open(os.path.join(d, s1_t0.OWN + '.fs.rec.bin'), 'rb').read()
    ctl_rec = open(os.path.join(d, s1_t0.CTL + '.fs.rec.bin'), 'rb').read()
    same = [p for p, pr in products.items() if open(pr['rec'], 'rb').read() == own_rec]
    res['own_equal_products'] = same
    res['own_origin'] = ('compiler', 'byte-identical to compiler product %s' % same[0]) if same else ('hand-written', 'listing s1_t0_const_own.fs.s (hand-written, black-box assembled)')
    res['ctl_origin'] = ('capture', 'record code/691bc61bec028d0a of r2_t0 (fs_min), rebuilt through the black box, byte-identical')
    res['dir'] = d
    res['rec'] = (ctl_rec, own_rec)
    res['stats'] = {n: file_stats(d, n) for n in SPIKE}
    res['log'].append('spike own record %s any compiler product (%s)' % ('equals' if same else 'is not equal to', ', '.join(same) or 'none'))
    return res


# ---------------------------------------------------------------- publish
def assign_ids(pairs):
    ids, n = {}, FIRST_ID
    for c, o in pairs:
        ids[c.name], ids[o.name] = n, n + 1
        n += 2
    return ids


def publish(out, scratch, pairs, skipped, spike, log, products, code_dir):
    os.makedirs(os.path.join(out, 'pixel'), exist_ok=True)
    ids = assign_ids(pairs)
    spike_ids = dict(s1_t0.IDS)
    # files of the new sets
    for c, o in pairs:
        for e in (c, o):
            for ext in ('.rpl', '.crc', '.exp', '.txt', '.json', '.rgba', '.mask', '.fs.s', '.fs.rec.bin', '.frag'):
                shutil.copy(os.path.join(scratch, e.name + ext), os.path.join(out, e.name + ext))
            for ext in ('.exp', '.rgba', '.mask'):
                shutil.copy(os.path.join(scratch, 'pixel', e.name + ext), os.path.join(out, 'pixel', e.name + ext))
    shutil.copy(os.path.join(scratch, 's1b.log'), os.path.join(out, 's1b.log'))
    with open(os.path.join(out, 'sets-rows.txt'), 'w') as f:
        for n in SPIKE:
            f.write('%d\t%s\tS1("%s")\ts1\n' % (spike_ids[n], n, n))
        for c, o in pairs:
            for e in (c, o):
                f.write('%d\t%s\tS1("%s")\ts1\n' % (ids[e.name], e.name, e.name))
    with open(os.path.join(out, 'handover-sequence.md'), 'w') as f:
        f.write(s1.sequence_markdown(s1.read_rows(os.path.join(out, 'sets-rows.txt')), 'agxgen s1 batch'))
    with open(os.path.join(out, 'origin.tsv'), 'w') as f:
        f.write('set\tobject\tlocal\tstore_item\torigin\tdetail\n')
        for n, org in ((SPIKE[0], spike['ctl_origin']), (SPIKE[1], spike['own_origin'])):
            f.write('%s\tfragment code record\tpipeline.code\t-\t%s\t%s\n' % (n, org[0], org[1]))
            f.write('%s\tall other items\t-\t-\tcapture\tvertex code, ESL blocks, pass programs, constants as the generator builds gen_t0 (donor r2_t0); fragment ESL re-targeted\n' % n)
        for c, o in pairs:
            for e in (c, o):
                for row in e.origin_rows:
                    f.write('%s\t%s\n' % (e.name, '\t'.join(row)))
    with open(os.path.join(out, 'handover.md'), 'w') as f:
        f.write(handover_text(pairs, skipped, spike, ids, log, products, code_dir))


def px_text(st):
    c = st['classes']
    return '%d exact + %d edge + %d approx (+%d undefined) of %d' % (c[0], c[1], c[2], c[3], st['total'])


def vs_cell(c, o):
    """bytes of the .rpl differing from the control: a number, or for a record of another size the growth of the container and the differing bytes of the record itself"""
    if o.vs_ctl['same_length']:
        return o.vs_ctl['n']
    nb = sum(1 for x, y in zip(c.rec, o.rec) if x != y) + abs(len(c.rec) - len(o.rec))
    return 'container %+d bytes (record %#x -> %#x, %d record bytes differ, later records moved)' % (o.vs_ctl['lb'] - o.vs_ctl['la'], len(c.rec), len(o.rec), nb)


def table_rows(pairs, ids, spike):
    rows = []
    for c, o in pairs:
        for e in (c, o):
            st = e.stats
            other = (o if e is c else c)
            rows.append((e.name, ids[e.name], e.rung.key, e.origin[0], len(e.rec), 0 if e is c else vs_cell(c, o), st['classes'][0], st['classes'][1], st['classes'][2], st['discriminating'], 'pixels by .rgba+.mask (flagged .exp under pixel/)'))
    return rows


def handover_text(pairs, skipped, spike, ids, log, products, code_dir):
    sha = {}
    for c, o in pairs:
        for e in (c, o):
            sha[e.name] = hashlib.sha256(e.rpl).hexdigest()[:16]
    order = [(r.key, r.label) for r in RUNGS if not r.last] + [(r.key, r.label) for r in RUNGS if r.last]
    L = ['# agxgen s1 batch: render sets whose fragment shader comes from our compiler (control / own pairs)', '',
         'Design, inventory and plan: s1-design.md.  Generator: tools/agxgen/s1.py, s1b.py, s1_t0.py, glslmini.py;',
         'regenerate with `python3 -m tools.agxgen.s1 build --code-dir %s --out ./scratch/agxgen/s1` (this file, sets-rows.txt, origin.tsv and the new sets are rewritten; the spike pair is not).' % code_dir, '',
         '## Sets, in run order (ids PROPOSED, consecutive from 354; the hardware run assigns the rows)', '',
         '| set | id | rung | fragment code origin | record bytes | rpl bytes differing from the control | exact / edge / approx pixels | exact-class pixels a stale shader gets wrong | verdict style |', '|---|---|---|---|---|---|---|---|---|']
    sc_, so_ = spike['stats'][SPIKE[0]], spike['stats'][SPIKE[1]]
    sdisc = sum(1 for i in range(so_['total']) if so_['mask'][i] & 3 == 0 and so_['rgba'][4 * i:4 * i + 4] != sc_['rgba'][4 * i:4 * i + 4])
    L.append('| `%s` | 354 | 1 | %s (r2_t0 fs_min, black-box round trip) | 192 | - | %d / %d / %d | - | pixels (.rgba + .mask, flagged .exp under pixel/); byte verdict also valid (= gen_t0) |' % ((SPIKE[0], spike['ctl_origin'][0]) + tuple(sc_['classes'][:3])))
    L.append('| `%s` | 355 | 1 | %s | 192 | 3 | %d / %d / %d | %d | pixels |' % ((SPIKE[1], spike['own_origin'][0]) + tuple(so_['classes'][:3]) + (sdisc,)))
    for row in table_rows(pairs, ids, spike):
        L.append('| `%s` | %d | %s | %s | %#x | %s | %d / %d / %d | %s | %s |' % (row[0], row[1], row[2], row[3], row[4], row[5] if row[0].endswith('_own') else '-', row[6], row[7], row[8], row[9] if row[0].endswith('_own') else '-', row[10]))
    L += ['', 'Origins: `capture` = bytes of a captured item through the black box (byte-identical), `hand-written` = a listing written by us (rule stated in the set\'s `.fs.s`), `compiler` = product of tools/agx3c '
          '(`<prog>.fs.rec.bin`, GLSL source in `<set>.frag`, hash in the set .txt), `derived` = captured block re-targeted. Per-object origins of every set: `origin.tsv`.', '']
    if skipped:
        L += ['### Not built in this run', ''] + ['* `%s` (%s): %s' % (r.key, r.label, why) for r, why in skipped] + ['']
    L += ['### Not offered at all (blocked; the generator raises `s1.Blocked` with the same text)', ''] + ['* %s: %s' % x for x in BLOCKED_RUNGS] + ['']
    L += ['## 1 constant colour (the spike pair, files not rewritten): `%s` / `%s`' % SPIKE, '',
          '* own = %s; constant colour (0.0, 0.75, 1.0, 1.0): every exact-class pixel of the triangle differs from the control (%d), no ramp: the exact class is one colour (constant colours are never approx class)' % (spike['own_origin'][1], sdisc),
          '* rpl own vs control: 3 bytes differ (the two packflt immediates); details in the spike handover text of the earlier run (s1_t0.log)', '']
    for c, o in pairs:
        r = o.rung
        L += ['## %s: `%s` / `%s`' % (r.label, c.name, o.name), '',
              '* %s' % r.note,
              '* control: captured fragment code of scene %s (donor %s), `%s.rpl` is byte-identical to the plain generator build of %s (checked).' % (r.scene, o.donor, c.name, r.scene),
              '* own: %s; GLSL source `%s.frag`:' % (o.origin[1], o.name), '', '```glsl'] + o.glsl.rstrip('\n').split('\n') + ['```', '',
              '* .rpl own vs control: %s (runs %s)' % ('%d bytes differ' % o.vs_ctl['n'] if o.vs_ctl['same_length'] else 'length %d vs %d' % (o.vs_ctl['la'], o.vs_ctl['lb']), o.vs_ctl_runs[:16]),
              '* record: control %#x bytes, own %#x bytes, ldshdr class byte %#x -> %#x%s' % (len(c.rec), len(o.rec), c.added['class_byte'], o.added['class_byte'],
                                                                                              ('; chain re-placed by the M3f allocator, moved records (old -> new USC offset) %s, unreached tail record trimmed by %#x' % ({hex(k): hex(v) for k, v in o.added['chain']['moved'].items()}, o.added['chain']['trimmed_tail'])) if o.added['chain'] else ''),
              '* pixels (64x64 class counts): control %s; own %s; distinct exact-class colours: control %d, own %d' % (px_text(c.stats), px_text(o.stats), c.distinct, o.distinct),
              '* meaningful verdict? exact-class pixels where the own picture differs from the control picture (what a stale shader gets wrong): **%d** (+%d edge-class pixels, not required); %s' % (
                  o.stats['discriminating'], o.stats['differ_edge_only'], 'high enough (hundreds of required pixels)' if o.stats['discriminating'] >= 300 else 'LOW: read a PASS with care'),
              '* tolerance: exact class must be equal in all 4 bytes; approx class (interpolated colour near a code boundary) within 2 codes; edge class counted, never required (m5e.compare_mask)',
              ('* precision caveat: this program does float arithmetic beyond a pure copy (mul / add / mix / fma / compare); refrast and glslmini round to float32 after every operation and fuse fma, the hardware may order or fuse differently by an ulp; the exact class is nevertheless required to be equal in all 4 bytes (no pixel is approx class here). A single-code mismatch on a few ramp pixels would be this, not a wrong program: read the first-mismatch pixel and compare with the hex of the picture before calling it a failure.' if o.rung.key in ('r2b_scale', 'r7_tenops', 'r6a_branch', 'r6b_loop') else '* precision: the colour is a copy / swizzle / constant of interpolated or constant values: no arithmetic beyond the packflt conversion'),
              '* offline self-verdicts: control %s, own %s; cross verdicts (a stale shader cannot pass): %s' % (c.verdict['status'], o.verdict['status'], '; '.join('%s: %s (exact differ %d)' % (k, v[0], v[1][1]) for k, v in o.cross.items())), '']
    L += ['## Run', '',
          '1. Append the rows of `sets-rows.txt` (renumber freely, the files carry no id).',
          '2. Copy `<name>.rpl .crc .txt` and `pixel/<name>.exp .rgba .mask` to /agxreplay/ (the flagged .exp: header flag @0x18 = 1, colour target first).',
          '3. Per set: `%s`; per pair, control first, in one boot.  Order: %s.  Per-id lines: handover-sequence.md.' % (s1.run_sequence(), ', '.join(k for k, _ in order)),
          '4. Rungs 6a / 6b are LAST on purpose: "unproven in render (E21.6)": a hang or a wrong picture there says nothing about the rungs before them.', '',
          '## Reading a result', '',
          '* ctl PASS, own PASS: the compiler-made fragment code runs and computes the source function on hardware; for the swizzle rungs also that the interpolation slot fields of op2559 / op3248 select varying components.',
          '* ctl PASS, own FAIL with the control picture on the triangle: the own record was not used (stale code, wrong placement).',
          '* ctl PASS, own FAIL with another picture: the program ran and computes something else (name the pixels: `render 12` first-mismatch pixel, compare with the hex of the own and control pictures).',
          '* ctl FAIL: the s1 path itself broke something (the control .rpl equals the generator build of the plain scene).', '',
          '## Provenance (generator log)', ''] + ['    ' + l for l in log] + ['']
    return '\n'.join(L)


def main(argv=None):
    ap = argparse.ArgumentParser(prog='s1 build')
    ap.add_argument('--code-dir', default='./scratch/agx3c-build/s1')
    ap.add_argument('--out', default=None)
    ap.add_argument('--scratch', default='./scratch/agxgen-scratch-s1/b')
    ap.add_argument('--only', default=None, help='comma list of rung keys')
    a = ap.parse_args(argv)
    res = run(a.code_dir, a.out, a.scratch, set(a.only.split(',')) if a.only else None)
    for l in res['log']:
        print(l)
    return 0


if __name__ == '__main__':
    sys.exit(main())
