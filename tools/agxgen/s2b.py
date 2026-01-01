#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen s2 batch builder (brief B of the s2 design): control / own render-set pairs whose own program is a product of tools/agx3c: fragment record, VERTEX record or both.

    python3 -m tools.agxgen.s2 build --code-dir ./scratch/agx3c-build/s2 --out ./scratch/agxgen/s2 [--scratch DIR] [--only key,key]

Generalises s1b.  Per rung `<name>_ctl` / `<name>_own` (several-target rungs also `_t1.._t3`): the same scene, only the code records differ.  ctl = the captured fragment and vertex
records of the scene (put through the same overlay path as own, so the .rpl equals the plain generator build, checked); own = the product records: `<prog>.fs.rec.bin` replaces the
fragment record (S1b2 chain allocator for another size), `<prog>.vs.rec.bin` replaces the VERTEX record (same allocator; the vertex ESL ldshdr is re-targeted, its size class byte follows
the rule; the product's output count must equal the base scene's and its varyings must match what the fragment side reads: `check_linkage`).

Byte sources (decision D2 of the lead, D3 = NO): an own program may contain captured instructions copied verbatim as fixed blocks.  Every own record is analysed HERE, independently of the
compiler's json: each instruction of its `dis` listing is assembled again by the black box; an instruction whose bytes the black box does not reproduce must be found verbatim in a captured
code record (item + offset recorded) or the set is refused; the template blocks (header, preamble, padding) are compared with the captured record.  The breakdown goes to the set's .txt,
provenance.tsv and handover.md.

Expected pictures: refrast, evaluating per fragment the SAME GLSL source text that the compiler compiled (glslmini: float32 per operation; compare margin, several outputs, texture through
refrast's sampler, discard) and, for own vertex programs, per vertex the SAME vertex source (positions and varyings that refrast then interpolates and rasterises).  Float compares inside the
decision margin 2^-12 (relative to max(1, |a|, |b|)) mark the pixel EDGE (not required).  Several targets: the monitor judges ONE colour target per set, picked BY NAME (`color0` first,
agx_exp2_pick_colour): the sets `_t1.._t3` carry the same container with the .exp where target k is named `color0` and listed first (and the former color0 takes the name of k): files only.
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import struct
import sys

try:
    from . import blobstore, build as B, container as C, fbc, glslmini, m5e, pack, s1, s1b, s2, scenecache, scenedesc
    from .m4 import run as M4RUN
    from .refrast import shaders as RS
except ImportError:
    import blobstore, build as B, container as C, fbc, glslmini, m5e, pack, s1, s1b, s2, scenecache, scenedesc
    from m4 import run as M4RUN
    from refrast import shaders as RS

sys.path.insert(0, os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..')))
from tools.agx3c.asm import blackbox as BB          # noqa: E402  (the black box: run only)

HERE = os.path.dirname(os.path.abspath(__file__))
FIRST_ID = 370                                       # 370..399 are free (hardware run); every rung owns a fixed block of ids so that a rerun never renumbers
SRC_BB, SRC_CAP, SRC_TPL = 'black box', 'capture (verbatim instruction)', 'template'
TOKEN_NOTE = 'the black box loses the token field of U-destination instructions (E21.1)'


# ---------------------------------------------------------------- rungs
class Rung(object):
    """one rung: base scene, control sources, which products supply the own program.  `kind` selects the glslmini features and the verdict handling"""
    def __init__(self, key, label, scene, kind, slot, ids, frag_hint=(), vert_hint=(), ctl_glsl=None, ctl_msl='', msl_frag='', note='', last=False, targets=1, features=(), loc_map=None,
                 vert_attr=None, vert_out=None, vert_uniforms=None, ctl_vertex='main', buffer_tail=None, reads_only=None, prefix='s2', edit=None):
        self.key, self.label, self.scene, self.kind, self.slot, self.ids = key, label, scene, kind, slot, ids
        self.frag_hint, self.vert_hint, self.ctl_glsl, self.ctl_msl, self.msl_frag, self.note, self.last = tuple(frag_hint), tuple(vert_hint), ctl_glsl, ctl_msl, msl_frag, note, last
        self.targets, self.features, self.loc_map = targets, tuple(features), loc_map or {}
        self.vert_attr, self.vert_out, self.vert_uniforms, self.ctl_vertex = vert_attr or {}, vert_out or {}, vert_uniforms or {}, ctl_vertex
        self.buffer_tail = buffer_tail                 # extra floats appended to the scene's vertex buffer (the matrix of the matrix rung): list of floats
        self.reads_only = reads_only
        self.prefix = prefix                           # set name prefix (s3 batch: 's3')
        self.edit = edit                               # s3: callable(description dict) -> description dict, applied to the description a set is BUILT from (the overlay scene keeps the unedited, donor-shaped description: its buffers decide the donor's inline-data size, rule const_inline)

    def names(self):
        """[(set name, target index)] in id order: ctl then own, several targets: one set per target (the first is the plain name)"""
        out = []
        for side in ('ctl', 'own'):
            for k in range(self.targets):
                out.append(('%s_%s_%s' % (self.prefix, self.key, side) + ('' if k == 0 else '_t%d' % k), side, k))
        return out


GLSL_HEAD = '#version 450\nlayout(location=0) in vec4 col;\nlayout(location=0) out vec4 c;\n'
GLSL_PASS = GLSL_HEAD + 'void main() { c = col; }\n'
GLSL_MRT_CTL = ('#version 450\nlayout(location = 0) in vec4 col;\nlayout(location = 1) in vec2 uv;\nlayout(location = 0) out vec4 c0;\nlayout(location = 1) out vec4 c1;\n'
                'layout(location = 2) out vec4 c2;\nlayout(location = 3) out vec4 c3;\n'
                'void main() { c0 = col; c1 = col.gbra; c2 = vec4(uv, 0.25, 1.0); c3 = vec4(0.1, 0.2, 0.3, 0.4); }\n')
GLSL_TEX_CTL = ('#version 450\nlayout(location = 1) in vec2 uv;\nlayout(binding = 0) uniform sampler2D t;\nlayout(location = 0) out vec4 c;\n'
                'void main() { c = texture(t, uv); }\n')
GLSL_DISCARD_CTL = ('#version 450\nlayout(location = 0) in vec4 col;\nlayout(location = 0) out vec4 c;\n'
                    'void main() { if (((uint(gl_FragCoord.x) ^ uint(gl_FragCoord.y)) & 4u) != 0u) discard; c = col; }\n')

GLSL_CONST = '#version 450\nlayout(location = 0) out vec4 c;\nvoid main() { c = vec4(1.0, 0.5, 0.25, 1.0); }\n'
MAT2_TAIL = [0.9, 0.2, -0.2, 0.9, 0.05, -0.1, 0.0, 0.0]      # vertex buffer elements 9 and 10: (m00, m10, m01, m11), (tx, ty, 0, 0); r_vary / r_tri positions stay inside the viewport

RUNGS = [
    Rung('r5_mrt', '5 four render targets (rgba8)', 'r_mrt4', 'mrt', 1, tuple(range(370, 378)), frag_hint=('mrt4_own',), targets=4, ctl_glsl=GLSL_MRT_CTL, ctl_msl='FM(...)',
         note='the captured four-target epilogue as template; each target judged by its own set (_t1.._t3: .exp with target k named color0)'),
    Rung('r3_fcmp_gt', '3 float compare `>` select (col.r > col.g)', 'r_vary', 'fcmp', 0, (378, 379), frag_hint=('fcmp_gt_select',), ctl_glsl=GLSL_PASS, ctl_msl='in.col',
         note='`mix(x, y, a > b)`: op10605 fsel cc 7 in its 10-byte select form with arms other than the compared registers: NO hardware precedent (s1 set 365 ran only the 6-byte min / max form; no min / max-form product exists, E24.1); run after the four-target pair. Pixels whose compared inputs differ by less than 2^-12 are edge class, ties are never required (E23.4: strictness of cc 7 unknown)'),
    Rung('r3_fcmp_lt', '3 float compare `<` select (col.r < col.g)', 'r_vary', 'fcmp', 0, (380, 381), frag_hint=('fcmp_lt_select',), ctl_glsl=GLSL_PASS, ctl_msl='in.col',
         note='`mix(x, y, a < b)`: op10605 cc 3, same 10-byte select form without hardware precedent (E24.1), same margin rule; run after the `>` pair'),
    Rung('r3_fcmp_branch', '3c float compare feeding a branch (unproven combination, E21.6 / E23.4)', 'r_vary', 'fcmp', 9, (382, 383), frag_hint=('fcmp_branch',), ctl_glsl=GLSL_PASS, ctl_msl='in.col',
         note='UNPROVEN as a combination: the compare is the op10605 select with register constants 1 and 0, its result tested by an integer flag compare (control flow in a fragment program has one hardware data point, s1 rung 6a); last of the float-compare sets'),
    Rung('r1c_vswap', '1c vertex: swapped varyings (col.bgra)', 'r_vary', 'vs', 4, (384, 385), vert_hint=('vs_col_swap',), ctl_glsl=GLSL_PASS, ctl_msl='in.col',
         note='own vertex program stores col.bgra as the colour varying; the captured fragment shader (fs_vary) passes it on: red and blue swapped'),
    Rung('r1a_vscale', '1a vertex: position.xy scaled by position.z', 'r_tri', 'vs', 2, (386, 387), vert_hint=('vs_tri_scale',), ctl_glsl=GLSL_CONST, ctl_msl='float4(1, .5, .25, 1)',
         note='own vertex program = the design\'s spike from the compiler (r_tri base, position only, 4 outputs); fragment code captured (fs_const): the triangle shrinks to half size'),
    Rung('r2_tex_rgba8', '2 texture rgba8_unorm (nearest) with own post-sample code (bgra, rgb * 0.5)', 'r_tex_nearest', 'tex', 5, (388, 389), frag_hint=('tex_bgra_half',), ctl_glsl=GLSL_TEX_CTL, features=('texture',),
         note='staging and smp are the captured template (verbatim), the code after the sample is ours; refrast samples the same texture (nearest: exact)'),
    Rung('r2_tex_bc1', '2 texture BC1 (mirror + nearest) with own post-sample code (bgra, rgb * 0.5)', 'r_tex_bc1', 'tex', 6, (390, 391), frag_hint=('tex_bgra_half',), ctl_glsl=GLSL_TEX_CTL, features=('texture',),
         note='the same program on the BC1 scene: format and sampler state live in the descriptors; refrast decodes BC1 (APPROX class)'),
    Rung('r2_tex_mix', '2b texture rgba8_unorm with own post-sample mix (texel * 0.25 + constant)', 'r_tex_nearest', 'tex', 10, (392, 393), frag_hint=('tex_mix',), ctl_glsl=GLSL_TEX_CTL, features=('texture',),
         note='second texture program: arithmetic on the sampled colour with constants loaded by ldimm (compute precedent only, E21.2)'),
    Rung('r4_discard', '4 discard with the bit test & 8u (control & 4u)', 'r_discard', 'discard', 7, (394, 395), frag_hint=('discard_bit3',), ctl_glsl=GLSL_DISCARD_CTL, features=('discard',),
         note='the coverage block is the capture\'s; the compiler changes the shift immediate of op17195 (hypothesis of the design: what the block computes is not modelled, E23.6)'),
    Rung('r6_both', '6 both ours: vertex (xy scaled by z) + fragment (vary_swizzle col.bgra)', 'r_vary', 'both', 8, (396, 397), frag_hint=('pair_fs',), vert_hint=('pair_vs',), ctl_glsl=GLSL_PASS, ctl_msl='in.col',
         note='both main programs ours: vertex vs_col_scale (8-output base, record larger than the captured one) + the fragment program vary_swizzle (hardware pass in s1, set 359)'),
    Rung('r1b_vmat2', '1b vertex: 2x2 matrix + translation read from the vertex buffer tail', 'r_vary', 'vs', 3, (398, 399), vert_hint=('vs_col_mat2',), ctl_glsl=GLSL_PASS, ctl_msl='in.col',
         buffer_tail=MAT2_TAIL, note='own vertex program on the 8-output r_vary base: element 9 = (m00, m10, m01, m11) and element 10 = (tx, ty, 0, 0) of the vertex buffer (a storage-buffer read through U0/8; NOT a uniform-buffer binding, Q27.1); '
                                      'the vertex record is larger than the captured one (chain allocator); registers above the captured range (Q24.4)'),
]
BLOCKED_NOTE = {}


# ---------------------------------------------------------------- products (delivery of brief A)
def find_products(code_dir):
    """{name: {'fs': {...}, 'vs': {...}}} for every `<name>.fs.rec.bin` / `<name>.vs.rec.bin` of the delivery directory (+ json / listing / source when present)"""
    out = {}
    if not code_dir or not os.path.isdir(code_dir):
        return out
    for fn in sorted(os.listdir(code_dir)):
        m = re.match(r'^(.+)\.(fs|vs)\.rec\.bin$', fn)
        if not m:
            continue
        name, st = m.groups()
        g = lambda ext: (os.path.join(code_dir, '%s.%s%s' % (name, st, ext)) if os.path.exists(os.path.join(code_dir, '%s.%s%s' % (name, st, ext))) else None)
        out.setdefault(name, {})[st] = dict(name=name, stage=st, rec=os.path.join(code_dir, fn), json=g('.json'), listing=g('.s'), twin=g('.own.rec.bin'))
    return out


def pick_product(products, hints, stage, taken=()):
    """first product (by name) whose name contains a hint and that has the stage"""
    for name in sorted(products):
        if stage in products[name] and name not in taken and any(h in name for h in hints):
            return products[name][stage]
    return None


def load_product(pr):
    rec = open(pr['rec'], 'rb').read()
    meta = json.load(open(pr['json'])) if pr['json'] else {}
    listing = open(pr['listing']).read() if pr['listing'] else None
    return rec, meta, listing


def source_text(meta, what):
    """the GLSL text the compiler compiled: path and sha256 come from the product's json and must agree"""
    path = meta.get('source')
    if not path or not os.path.exists(path):
        raise s1.Blocked('%s: the product json names no readable source text (%r): the expected picture must come from the compiler\'s own source' % (what, path))
    text = open(path).read()
    if meta.get('source_sha256') and hashlib.sha256(text.encode()).hexdigest() != meta['source_sha256']:
        raise s1.Blocked('%s: source %s does not match the sha256 in its json: the product was built from another text' % (what, path))
    return text, path


# ---------------------------------------------------------------- independent analysis of a record's bytes (D2: every verbatim instruction needs its capture origin)
class Corpus(object):
    """the captured code records of the blob store, searchable by instruction bytes"""
    def __init__(self, store):
        self.rec = {}
        for name, it in store.items.items():
            if name.startswith('code/'):
                try:
                    self.rec[name] = store.payload(name)
                except Exception:
                    pass

    def find(self, data, prefer=()):
        """[(item, offset)] of the occurrences of `data` in captured code records, preferred items first; offsets are within the record"""
        hits = []
        for name, p in self.rec.items():
            o = p.find(data)
            while o >= 0:
                if o >= s1.PRE_OFF:
                    hits.append((name, o))
                o = p.find(data, o + 1)
        hits.sort(key=lambda h: (h[0] not in prefer, h[0], h[1]))
        return hits


def _rows_of_program(data, corpus, prefer, part):
    """rows [(index, offset, text, source, detail, bytes)] of one program (preamble or main) ending with `end`.  `dis` stops at an instruction it cannot decode (smp 15677, E21.5): that block
    is resynchronised (the shortest length after which the rest decodes completely up to `end`) and must be found verbatim in a captured record, else UNEXPLAINED"""
    rows, pos, idx = [], 0, 0
    while pos < len(data):
        ds = BB.tool_dis(data[pos:] + b'\0' * 4)
        bad, done = None, False
        for i, l in enumerate(ds):
            if l.op is None:
                bad = pos + l.offset
                break
            end = pos + ds[i + 1].offset if i + 1 < len(ds) else len(data)
            if l.op == 706:                                     # the first `end`: what follows is padding
                end = len(data)
                done = True
            b = data[pos + l.offset:end]
            try:
                bb = BB.tool_asm(l.text + '\n')
            except BB.BlackBoxError:
                bb = None
            if bb == b:
                rows.append((idx, pos + l.offset, l.text, SRC_BB, part, b))
            else:
                hits = corpus.find(b, prefer)
                if hits:
                    rows.append((idx, pos + l.offset, l.text, SRC_CAP, '%s %s+%#x%s' % (part, hits[0][0], hits[0][1], (' (+%d more)' % (len(hits) - 1)) if len(hits) > 1 else ''), b))
                else:
                    rows.append((idx, pos + l.offset, l.text, 'UNEXPLAINED', '%s: black box gives %s, no captured record holds these bytes' % (part, bb.hex() if bb else 'refusal'), b))
            idx += 1
            if done:
                return rows
        if bad is None:
            break
        n_found = None
        for n in (22,) + tuple(range(2, 66, 2)):                 # 22 bytes = op15677 smp (gpudb op 15677: shortest decoded 22 B, every captured form starts 0f..); then any shorter block
            rest = data[bad + n:]
            if not rest:
                break
            try:
                rds = BB.tool_dis(rest + b'\0' * 4)
            except BB.BlackBoxError:
                continue
            ops = []
            for l in rds:
                if l.op is None:
                    ops = None
                    break
                ops.append(l.op)
                if l.op == 706:
                    break
            if ops and ops[-1] == 706:
                n_found = n
                break
        if n_found is None:
            tail = data[bad:]
            hits = corpus.find(tail, prefer)
            rows.append((idx, bad, '<%d bytes dis cannot decode>' % len(tail), SRC_CAP if hits else 'UNEXPLAINED', ('%s %s+%#x' % (part, hits[0][0], hits[0][1])) if hits else '%s: undecodable tail with no captured copy' % part, tail))
            return rows
        blk = data[bad:bad + n_found]
        hits = corpus.find(blk, prefer)
        rows.append((idx, bad, '<%d bytes dis cannot decode (smp or a form not in the table)>' % n_found, SRC_CAP if hits else 'UNEXPLAINED',
                     ('%s %s+%#x%s' % (part, hits[0][0], hits[0][1], (' (+%d more)' % (len(hits) - 1)) if len(hits) > 1 else '')) if hits else '%s: block with no captured copy' % part, blk))
        idx += 1
        pos = bad + n_found
    return rows


def analyse_record(rec, corpus, base_rec=None, prefer=()):
    """[(index, offset, text, source, detail, bytes)] over the preamble and main program of a code record + a dict of template findings.  source: black box / capture (verbatim
    instruction) / UNEXPLAINED"""
    pre, main = s1.split_record(rec)
    rows = []
    for part, data in (('pre', pre), ('main', main)):
        try:
            rows += _rows_of_program(data, corpus, prefer, part)
        except BB.BlackBoxError as e:
            rows.append((0, 0, '<dis refused: %s>' % e, 'UNEXPLAINED', part, data))
    tpl = {}
    tpl['header_zero_and_size_ok'] = struct.unpack_from('<H', rec, 0)[0] == len(rec) and not any(rec[2:s1.PRE_OFF])
    if base_rec is not None:
        tpl['preamble_equals_captured'] = rec[s1.PRE_OFF:s1.MAIN_OFF] == base_rec[s1.PRE_OFF:s1.MAIN_OFF]
    return rows, tpl


def max_register(rows):
    """highest general register number (R<n>, R<n>_R<m>, R<n>L / H) named in the instruction texts of an analysed record, -1 when none"""
    top = -1
    for r in rows:
        for m in re.finditer(r'\bR(\d+)', r[2]):
            top = max(top, int(m.group(1)))
    return top


def op606_modifiers(rows):
    """the distinct modifier operands of the `op606` register copies of an analysed record (captured form: #0x20)"""
    out = set()
    for r in rows:
        if r[2].startswith('op606 '):
            out.add(r[2].split(',')[-1].strip() if r[2].count(',') < 4 else r[2])
    return sorted(out)


def source_counts(rows):
    n = {SRC_BB: 0, SRC_CAP: 0, 'UNEXPLAINED': 0}
    for r in rows:
        n[r[3]] = n.get(r[3], 0) + 1
    return n


def vertex_info(rec):
    """(number of uvst before the first end, number of instructions) of a vertex record by black-box dis of its main program"""
    pre, main = s1.split_record(rec)
    n, k = 0, 0
    for l in BB.tool_dis(main + b'\0' * 4):
        if l.op is None:
            break
        k += 1
        if l.op == 17766:
            n += 1
        if l.op == 706:
            break
    return n, k


def fragment_reads(meta):
    """{(location, component)} the fragment product reads, or None when its json lists none"""
    v = meta.get('varyings')
    if not isinstance(v, list):
        return None
    return {(x.get('location'), x.get('component')) for x in v if isinstance(x, dict)}


def vertex_writes(meta):
    """{(location, component)} the vertex product writes as varyings (json layout.varyings: [{location, components}]), or None"""
    v = (meta.get('layout') or {}).get('varyings')
    if isinstance(v, list):
        return {(x.get('location'), c) for x in v for c in x.get('components', [])}
    return None


def check_linkage(base_vrec, own_vrec, vmeta=None, fmeta=None, base_reads=None):
    """the vertex program of an own pair and the fragment side must agree (design 5: F4): same number of uvst outputs as the captured vertex program (outputs_word and the varying
    counts of the VA-0 record are keyed by it, Q24.1), the json's own output count agrees with the record's uvst count, and every varying the fragment product reads is written by the
    vertex product (when both jsons list their layouts).  Returns a list of facts; raises s1.Blocked on a mismatch"""
    facts = []
    n_base, _ = vertex_info(base_vrec)
    n_own, _ = vertex_info(own_vrec)
    if n_own != n_base:
        raise s1.Blocked('vertex linkage mismatch: the own vertex program stores %d outputs (uvst), the base scene\'s captured one %d: outputs_word %#x vs %#x and the varying counts follow it, the slot map is not '
                         'known for another count (Q24.1)' % (n_own, n_base, s1.outputs_word(n_own), s1.outputs_word(n_base)))
    facts.append('uvst count %d == captured %d (outputs_word %#x unchanged)' % (n_own, n_base, s1.outputs_word(n_base)))
    if vmeta:
        if isinstance(vmeta.get('outputs_word'), int) and vmeta['outputs_word'] != s1.outputs_word(n_own):
            raise s1.Blocked('vertex product json says outputs_word %#x, the rule gives %#x for %d outputs' % (vmeta['outputs_word'], s1.outputs_word(n_own), n_own))
        for key in ('outputs', 'uvst', 'n_outputs'):
            if isinstance(vmeta.get(key), int) and vmeta[key] != n_own:
                raise s1.Blocked('vertex product json says %s = %d, its record stores %d outputs' % (key, vmeta[key], n_own))
    if vmeta and fmeta and isinstance(vmeta.get('vertex_outputs'), list) and isinstance(fmeta.get('varyings'), list):
        for x in fmeta['varyings']:
            if 'slot' not in x:
                continue
            ys = [y for y in vmeta['vertex_outputs'] if y.get('kind') == 'varying' and y.get('location') == x.get('location') and y.get('component') == x.get('component')]
            if len(ys) != 1:
                raise s1.Blocked('vertex / fragment linkage mismatch: the fragment reads varying (location %s, component %s) that the vertex product does not export as a varying' % (x.get('location'), x.get('component')))
            if ys[0].get('index') != x['slot'] + 3:
                raise s1.Blocked('vertex / fragment linkage mismatch: the fragment reads varying (%s, %s) from slot %d, the vertex product stores it as output %s (contract: output = slot + 3, position first)' % (x.get('location'), x.get('component'), x['slot'], ys[0].get('index')))
        facts.append('fragment varying slots 1..n are the vertex outputs 4..n+3 (checked per component in both jsons)')
    rd = fragment_reads(fmeta or {}) if fmeta is not None else None
    wr = vertex_writes(vmeta or {}) if vmeta is not None else None
    if rd is not None and wr is not None:
        missing = sorted(rd - wr)
        if missing:
            raise s1.Blocked('vertex / fragment linkage mismatch: the fragment product reads varyings %s that the vertex product does not write (writes %s)' % (missing, sorted(wr)))
        facts.append('fragment reads %s all written by the vertex product' % sorted(rd))
    elif base_reads is not None and rd is not None:
        if rd - set(base_reads):
            raise s1.Blocked('fragment product reads %s, the base scene provides %s' % (sorted(rd), sorted(base_reads)))
        facts.append('fragment reads %s within the base scene\'s %s' % (sorted(rd), sorted(base_reads)))
    else:
        facts.append('layouts not both listed in the jsons: the count check only' + ('; the vertex product writes varyings %s' % sorted(wr) if wr is not None else ''))
    return facts


# ---------------------------------------------------------------- refrast evaluators
def msl(kind, name, what, glsl):
    """the shader source text of the description (refrast's registry key and what the generator's rules read: rules.py greps the fragment source for `discard_fragment`)"""
    marker = ' if (c) discard_fragment();' if 'discard' in glsl.split('main')[-1] else ''
    return '%s %s: s2 %s; glsl sha1 %s%s' % (kind, name, what, hashlib.sha1(glsl.encode()).hexdigest()[:12], marker)


GAPS = {}            # fs name -> {(x, y): smallest relative compare gap of the first evaluation of that pixel}; filled while refrast renders, read by `gap_stats`


def register_fragment_glsl(fs_name, source, glsl, features=(), loc_map=None):
    """refrast: the fragment function (name, hash of `source`) evaluates `glsl` per fragment; inputs by name (loc_map: GLSL input name -> varying name), outputs by location"""
    prog = glslmini.Program(glsl, features=tuple(features))
    loc_map = loc_map or {}
    outs = dict(prog.output_locations) if prog.output_locations else {n: 0 for n in prog.outputs}
    if len(prog.outputs) > 1 and set(prog.outputs) - set(outs):
        raise s1.Blocked('glsl: several outputs need layout(location = k) on each')
    if sorted(outs.values()) != sorted(set(outs.values())):
        raise s1.Blocked('glsl: two outputs share a location')
    h = RS.src_hash(source)
    if fs_name in RS.REGISTRY and h in RS.REGISTRY[fs_name]:
        del RS.REGISTRY[fs_name][h]
    uses = {n: loc_map.get(n, n if n in ('col', 'uv') else {4: 'col', 2: 'uv'}.get(prog.inputs[n], n)) for n in prog.inputs}      # by name; an unknown name by size (vec4 col, vec2 uv)

    @RS.fragment(fs_name, h)
    def _fs(c, v):
        ins = {n: v[vn] for n, vn in uses.items()}
        ins['gl_FragCoord'] = (c.pos[0], c.pos[1], c.pos[2], c.pos[3])
        res = prog.run(ins, sample=(lambda co: c.sample(0, 0, co)) if prog.samplers else None)
        if prog.min_gap != float('inf'):
            g = GAPS.setdefault(fs_name, {})
            key = (int(c.pos[0]), int(c.pos[1]))
            if g.get(key, float('inf')) > prog.min_gap:
                g[key] = prog.min_gap
        if prog.near_compare():
            c.edge = True
        if prog.discarded:
            return RS.FOut(discard=True)
        return RS.FOut({loc: RS._fp(*(res[n] if isinstance(res[n], tuple) else (res[n],))) for n, loc in outs.items()})
    return h


def register_vertex_glsl(vs_name, source, glsl, attr_map=None, out_map=None, uniform_from_buf=None):
    """refrast: the vertex function evaluates `glsl` per vertex.  Inputs by name from the Vtx record (pos, col, uv; attr_map renames: GLSL input -> attribute), gl_VertexIndex /
    gl_InstanceIndex; outputs gl_Position and the other `out`s: a vec4 is the varying `col`, a vec2 the varying `uv` (out_map overrides by name); a storage buffer
    (`readonly buffer { vec4 data[]; } vb;`) reads 16 * index bytes of buffer 0 (the vertex buffer: element 9 = byte 0x90 is its tail)"""
    prog = glslmini.Program(glsl, features=('vertex',))
    attr_map, out_map = attr_map or {}, out_map or {}
    h = RS.src_hash(source)
    if vs_name in RS.REGISTRY and h in RS.REGISTRY[vs_name]:
        del RS.REGISTRY[vs_name][h]
    for n in prog.inputs:
        if attr_map.get(n, n) not in ('pos', 'col', 'uv'):
            raise s1.Blocked('vertex glsl input %s is no attribute of the Vtx record (pos, col, uv)' % n)
    omap = {}
    for n, sz in prog.outputs.items():
        if n != 'gl_Position':
            omap[n] = out_map.get(n) or {4: 'col', 2: 'uv'}.get(sz)
            if omap[n] is None:
                raise s1.Blocked('vertex glsl output %s: only vec4 (col) and vec2 (uv) varyings exist in the base scenes' % n)

    @RS.vertex(vs_name, h)
    def _vs(c, vid, iid, binst):
        f = RS._vtx(c, vid)
        attrs = {'pos': f[0:4], 'col': f[4:8], 'uv': f[8:10]}
        ins = {n: attrs[attr_map.get(n, n)] for n in prog.inputs}
        ins['gl_VertexIndex'], ins['gl_InstanceIndex'] = vid, iid
        bufs = {}
        for inst, (fld, comps) in prog.buffers.items():
            b, o = c.buf(0)
            bufs[inst] = (lambda i, b=b, o=o, comps=comps: struct.unpack_from('<%df' % comps, b, o + 16 * i))
        res = prog.run(ins, buffers=bufs)
        v = {omap[n]: tuple(res[n]) if isinstance(res[n], tuple) else (res[n],) for n in omap}
        return RS.VOut(tuple(res['gl_Position']), v)
    return h


# ---------------------------------------------------------------- scenes
def description_for(base_path, name, fs_name, fs_src, vs_name, vs_src, why, tail=None, rename=True):
    if rename:
        d = s1.description_from(base_path, name, fs_name, fs_src, why)
    else:
        d = json.load(open(base_path))
    if vs_name:
        sh = d['shaders']
        old = d['pipelines'][0]['vs']
        sh2 = dict(sh[old])
        sh2['entry'], sh2['source'] = vs_name, vs_src
        del sh[old]
        sh[vs_name] = sh2
        d['pipelines'][0]['vs'] = vs_name
    if tail:
        buf = d['resources']['buffers'][0]
        floats = buf['contents'][0]['f32']
        if len(buf['contents']) != 1 or len(floats) * 4 != buf['size']:
            raise s1.Blocked('vertex buffer layout of %s is not one f32 block of its size' % base_path)
        buf['contents'][0]['f32'] = list(floats) + [float(x) for x in tail]
        buf['size'] = len(buf['contents'][0]['f32']) * 4
    return d


def make_scene(store, base_scene, name, desc, frag_rec, vert_rec, allow=(), provenance='', force_rechain=False):
    """overlay scene `name`: fragment record then vertex record substituted into `base_scene` (None = keep the captured one).  Returns an info dict with both substitutions"""
    cur = base_scene
    info = dict(frag=None, vert=None)
    if frag_rec is not None:
        inter = name if vert_rec is None else name + '__frag'
        info['frag'] = s1.substitute_fragment(store, cur, inter, desc, frag_rec, provenance=provenance, allow=allow)
        cur = inter
    if vert_rec is not None:
        info['vert'] = s2.substitute_vertex(store, cur, name, desc, vert_rec, provenance=provenance, force_rechain=force_rechain)
        if info['frag'] is not None:                       # the scene carries both substitutions: `added[name]` keeps the vertex one, the fragment's is in info
            store.added[name]['frag_info'] = info['frag']
    if frag_rec is None and vert_rec is None:
        raise ValueError('nothing to substitute')
    info['scene'] = name
    return info


# ---------------------------------------------------------------- several-target expectation
def mrt_expected(built, pk, imgs):
    """AGXEXP02 with one descriptor per colour target (color0..colorN-1, each at its own pool VA, post bytes = codec encoding of refrast's image of that target); the generator's own .exp of
    a several-target scene carries colour target 0 only"""
    am = pk.addr_map
    rt = built.rt
    f = built.plan.fmt
    mtl = scenedesc.FORMATS[rt['format']]
    n = built.plan.ncolor if hasattr(built.plan, 'ncolor') else len([k for k in imgs if k.startswith('color')])
    tg = []
    for k in range(n):
        role = 'RT_COLOR%d' % k
        enc = fbc.encode(imgs['color%d' % k].to_bytes(), rt['width'], rt['height'], mtl)
        if len(enc) != rt['data'] + rt['tag']:
            raise ValueError('codec plane of target %d: %d bytes, layout %d' % (k, len(enc), rt['data'] + rt['tag']))
        post = enc + bytes(rt['alloc'] - len(enc))
        gpu = am[role]
        if not any(sg.gpu <= gpu < sg.gpu + sg.size for sg in pk.container.segments):
            raise ValueError('target %d VA %#x is in no replay segment' % (k, gpu))
        tg.append(C.Target(gpu, post, rt['width'], rt['height'], mtl, 1, [(rt['data'], rt['tag'], f.tag_fill)], 0, 'color%d' % k))
    return C.Expected(tg)


# ---------------------------------------------------------------- set objects
class SetInfo(object):
    pass


def read_expected(path):
    return C.Expected.read(path, strict=True)


def exp_swapped(exp_path, k, out_path):
    """write the .exp with target k named color0 and target 0 named color<k> (k = 0: copy)"""
    e = read_expected(exp_path)
    if k:
        a, b = e.targets[0], e.targets[k]
        a.name, b.name = b.name, a.name
        e = C.Expected(e.targets, e.version)
    open(out_path, 'wb').write(e.to_bytes())
    return out_path


# ---------------------------------------------------------------- one rung
def captured_records(base, donor):
    """(fragment item name, fragment record, vertex item name, vertex record) of pipeline 0 of the donor scene"""
    sc = base.scenes[donor]
    p = sc['pipelines'][0]
    fn, vn = sc['items'][p['fs_code']]['name'], sc['items'][p['vs_code']]['name']
    return fn, base.payload(fn), vn, base.payload(vn)


def stage_check(meta, stage, what):
    want = {'fs': 'fragment', 'vs': 'vertex'}[stage]
    if meta.get('stage') and meta['stage'] != want:
        raise s1.Blocked('%s: the json says stage %r, expected %r' % (what, meta['stage'], want))


def prepare(base, store, corpus, r, products, code_dir, log, skipped):
    """both sides of one rung -> [SetInfo] (ctl, own) with description, records, origin, analysis; raises s1.Blocked for a refused rung"""
    path = os.path.join(blobstore.SCENES_DIR, r.scene + '.json')
    if r.buffer_tail or r.edit:                        # scene data of the rung (the matrix, s3 geometry): the plain build the control must equal carries the same data
        d0 = description_for(path, r.scene, None, None, None, None, 'plain', tail=r.buffer_tail, rename=False)
        if r.edit:
            d0 = r.edit(d0)
        b0 = B.build(scenedesc.from_dict(d0), base)
    else:
        b0 = B.build(scenedesc.load(path), base)
    pk0 = pack.make_container(b0, r.scene)
    donor = b0.donor
    fname, frec, vname, vrec = captured_records(base, donor)
    fp = pick_product(products, r.frag_hint, 'fs') if r.frag_hint else None
    vp = pick_product(products, r.vert_hint, 'vs') if r.vert_hint else None
    if r.frag_hint and fp is None and not r.vert_hint:
        raise s1.Blocked('no fragment product matching %s in %s' % (list(r.frag_hint), code_dir))
    if r.vert_hint and vp is None:
        raise s1.Blocked('no vertex product matching %s in %s' % (list(r.vert_hint), code_dir))
    if r.frag_hint and fp is None:
        raise s1.Blocked('no fragment product matching %s in %s' % (list(r.frag_hint), code_dir))
    own = dict(frag=None, vert=None)
    facts = []
    fmeta = vmeta = None
    own_frec = own_vrec = None
    if fp is not None:
        own_frec, fmeta, flst = load_product(fp)
        s1.split_record(own_frec)
        stage_check(fmeta, 'fs', fp['name'])
        ftext, fsrc = source_text(fmeta, fp['name'] + '.fs')
        own['frag'] = dict(prod=fp, rec=own_frec, meta=fmeta, listing=flst, glsl=ftext, src=fsrc)
    if vp is not None:
        own_vrec, vmeta, vlst = load_product(vp)
        s1.split_record(own_vrec)
        stage_check(vmeta, 'vs', vp['name'])
        vtext, vsrc = source_text(vmeta, vp['name'] + '.vs')
        own['vert'] = dict(prod=vp, rec=own_vrec, meta=vmeta, listing=vlst, glsl=vtext, src=vsrc)
        facts += check_linkage(vrec, own_vrec, vmeta, fmeta)
    elif fp is not None and fmeta is not None:
        rd = fragment_reads(fmeta)
        n_prov = vertex_info(vrec)[0] - 4                      # the captured vertex program stores position (4) + the varyings the fragment shader reads
        if rd is not None and len(rd) > n_prov:
            raise s1.Blocked('fragment product reads %d varying components, the captured vertex program of %s provides %d (uvst %d - 4 position)' % (len(rd), r.scene, n_prov, n_prov + 4))
        facts.append('fragment reads %s: within the %d varying components the captured vertex program stores' % (sorted(rd) if rd is not None else 'not listed', n_prov))
    # independent analysis of the own records (D2)
    analysis = {}
    for st, rec, base_rec, prefer in (('frag', own_frec, frec, (fname,)), ('vert', own_vrec, vrec, (vname,))):
        if rec is None:
            continue
        rows, tpl = analyse_record(rec, corpus, base_rec, prefer)
        bad = [x for x in rows if x[3] == 'UNEXPLAINED']
        if bad:
            raise s1.Blocked('%s record: %d instruction(s) with an unexplained byte source (neither black box nor a captured copy): %s' % (st, len(bad), '; '.join('%s [%s] %s' % (x[2], x[5].hex(), x[4]) for x in bad[:4])))
        analysis[st] = (rows, tpl)
    sides = []
    for kind in ('ctl', 'own'):
        name = '%s_%s_%s' % (r.prefix, r.key, kind)
        e = SetInfo()
        e.name, e.rung, e.kind, e.base_path, e.b0, e.pk0, e.donor = name, r, kind, path, b0, pk0, donor
        e.glsl_frag = r.ctl_glsl if kind == 'ctl' else own['frag']['glsl'] if own['frag'] else r.ctl_glsl
        e.frag_rec = frec if (kind == 'ctl' or own['frag'] is None) else own['frag']['rec']
        e.vert_rec = vrec if (kind == 'ctl' or own['vert'] is None) else own['vert']['rec']
        e.own = own if kind == 'own' else None
        e.analysis = analysis if kind == 'own' else {}
        e.facts = facts if kind == 'own' else []
        e.fname, e.vname, e.cap_frec, e.cap_vrec = fname, vname, frec, vrec
        e.rename_vertex = bool(r.vert_hint)
        sides.append(e)
    return sides


def register_and_scene(store, e, r):
    """the description of the set, the refrast evaluators, the overlay scene"""
    fs_name = 'fs_' + e.name
    fs_src = msl('fragment', fs_name, 'control (captured code)' if e.kind == 'ctl' else 'own program', e.glsl_frag)
    register_fragment_glsl(fs_name, fs_src, e.glsl_frag, r.features, r.loc_map)
    vs_name = vs_src = None
    if e.rename_vertex:
        vs_name = 'vs_' + e.name
        if e.kind == 'ctl' or not (e.own and e.own['vert']):
            vs_src = msl('vertex', vs_name, 'control (captured code)', 'vs_main pass-through')
            ent = RS.REGISTRY['vs_main'][next(iter(RS.REGISTRY['vs_main']))]          # the captured scenes' vs_main (pass-through of the Vtx record)
            h = RS.src_hash(vs_src)
            if not (vs_name in RS.REGISTRY and h in RS.REGISTRY[vs_name]):
                RS.vertex(vs_name, h)(ent.fn)
            e.vglsl = None
        else:
            e.vglsl = e.own['vert']['glsl']
            vs_src = msl('vertex', vs_name, 'own program', e.vglsl)
            register_vertex_glsl(vs_name, vs_src, e.vglsl, r.vert_attr, r.vert_out, r.vert_uniforms)
    e.fs_src, e.vs_src = fs_src, vs_src
    why = '%s rung %s (%s)' % (r.prefix, r.key, e.kind)
    e.desc = description_for(e.base_path, e.name, fs_name, fs_src, vs_name, vs_src, why, tail=r.buffer_tail)
    allow = ('texture', 'discard')
    # the overlay scene is the manifest of the donor with the new records; its description is the DONOR's own (its buffers decide the donor's inline-data size and with it the offset of the scene block, rule
    # const_inline); an edited rung (s3: new geometry) is built from the edited description of the rung's base scene, whose plain build may have another donor (s3_two_tris: r_cull)
    odesc = description_for(os.path.join(blobstore.SCENES_DIR, e.donor + '.json'), e.name, fs_name, fs_src, vs_name, vs_src, why, tail=r.buffer_tail) if r.edit else e.desc
    e.info = make_scene(store, e.donor, e.name, odesc, e.frag_rec, e.vert_rec, allow=allow, provenance='%s %s' % (e.kind, e.name))
    if r.edit:
        e.desc = r.edit(e.desc)
    return e


def origin_rows(store, e):
    """[(object, local, store item, origin kind, detail)] for the code / ESL / constant items of the set's manifest"""
    rows = []
    m = store.scenes[e.name]
    info = e.info
    code_new, esl_new = {}, {}
    for st in ('frag', 'vert'):
        a = info.get(st)
        if a and not a['same_code'] and e.kind == 'own':
            code_new[a['code'][1]] = st
        if a and not a['same_esl']:
            esl_new[a['esl'][1]] = (st, a)
    for local, d in sorted(m['items'].items()):
        it = d['name']
        if it.split('/')[0] not in ('code', 'esl', 'const'):
            continue
        meta = store.items[it]
        if it in code_new:
            st = code_new[it]
            pr = e.own[st]['prod']
            kind, det = 'compiler', '%s.%s.rec.bin of the delivery directory (instruction origins: provenance.tsv)' % (pr['name'], 'fs' if st == 'frag' else 'vs')
        elif it in esl_new:
            st, a = esl_new[it]
            kind, det = 'derived', '%s ESL block of %s re-targeted by its ldshdr site, class byte %#x by the census rule' % ('fragment' if st == 'frag' else 'vertex', a['base'], a['class_byte'])
        else:
            o = meta.get('origin') or {}
            kind, det = 'capture', 'blob store item, first seen in scene %s (%s)' % (o.get('scene', '?'), d.get('tag', ''))
        rows.append((d.get('tag') or local, local, it, kind, det))
    return rows


# ---------------------------------------------------------------- batch
MIN_REQUIRED = 300           # exact-class pixels in which the own picture must differ from the control picture (a stale shader must fail on at least this many)


def write_set_files(e, scratch, notes, props, store):
    """build one set (all standard checks of s1.make_set: dangling pointers against the plain base build, shifted round trip, overlap / reach in pack), the listing / record files"""
    GAPS.pop('fs_' + e.name, None)
    e.res = s1.make_set(store, props, e.desc, scratch, notes, base=(e.b0, e.pk0))
    e.gaps = gap_stats('fs_' + e.name, e.res.imgs)
    e.rpl = open(os.path.join(scratch, e.name + '.rpl'), 'rb').read()
    open(os.path.join(scratch, e.name + '.frag'), 'w').write(e.glsl_frag)
    open(os.path.join(scratch, e.name + '.fs.rec.bin'), 'wb').write(e.frag_rec)
    pre, main = s1.split_record(e.frag_rec)
    lst = (e.own['frag']['listing'] if e.own and e.own['frag'] and e.own['frag']['listing'] else None)
    open(os.path.join(scratch, e.name + '.fs.s'), 'w').write(lst or '; %s: fragment record %s, black-box dis of the main program (listing not delivered)\n%s\n' % (e.name, e.fname if e.kind == 'ctl' or not e.own['frag'] else 'of the product', '\n'.join(s2b_dis(main))))
    if e.rename_vertex:
        open(os.path.join(scratch, e.name + '.vs.rec.bin'), 'wb').write(e.vert_rec)
        pre_v, main_v = s1.split_record(e.vert_rec)
        vl = e.own['vert']['listing'] if e.own and e.own['vert'] and e.own['vert']['listing'] else None
        open(os.path.join(scratch, e.name + '.vs.s'), 'w').write(vl or '; %s: vertex record, black-box dis of the main program\n%s\n' % (e.name, '\n'.join(s2b_dis(main_v))))
        if e.vglsl:
            open(os.path.join(scratch, e.name + '.vert'), 'w').write(e.vglsl)


def gap_stats(fs_name, imgs, margin=glslmini.MARGIN):
    """float-compare statistics of a rendered set: pixels with a compare, the smallest gap among the REQUIRED (exact-class) pixels, pixels inside the margin, pixels inside 8 x the margin"""
    g = GAPS.get(fs_name) or {}
    if not g:
        return None
    img = imgs['color0']
    m = img.mask_bytes()
    w = img.width
    req = [v for (x, y), v in g.items() if m[y * w + x] & 3 == 0]
    return dict(compared=len(g), required=len(req), min_gap_required=min(req) if req else None, inside_margin=sum(1 for v in g.values() if v < margin),
                inside_8x=sum(1 for v in req if v < 8 * margin), margin=margin)


def s2b_dis(main):
    try:
        return [l.text for l in BB.tool_dis(main + b'\0' * 4) if l.op is not None]
    except BB.BlackBoxError as ex:
        return ['; dis refused: %s' % ex]


def pixel_files(scratch, pixdir, name):
    """the monitor-convention variant of a set (88fd6dda: colour target picked by name): flagged .exp with `color0` first, .rgba, .mask; written under pixel/"""
    eb, rg, mk, info = m5e.variant(scratch, name, convention=m5e.CONV_NEW)
    for ext, data in (('.exp', eb), ('.rgba', rg), ('.mask', mk)):
        with open(os.path.join(pixdir, name + ext), 'wb') as f:
            f.write(data)
    return eb, rg, mk, info


def make_target_sets(e, k, scratch):
    """for target k of a several-target set: copy the set's files under the name `<name>_tk`, with the .exp that names target k `color0`, and the .rgba / .mask of target k.  Returns the new name"""
    base = e.name
    nm = '%s_t%d' % (base, k)
    for ext in ('.rpl', '.crc', '.json', '.fs.s', '.fs.rec.bin', '.frag'):
        if os.path.exists(os.path.join(scratch, base + ext)):
            shutil.copy(os.path.join(scratch, base + ext), os.path.join(scratch, nm + ext))
    txt = open(os.path.join(scratch, base + '.txt')).read()
    open(os.path.join(scratch, nm + '.txt'), 'w').write('set %s = %s with the .exp that judges colour target %d (names of target 0 and %d swapped, target %d first); container identical\n' % (nm, base, k, k, k) + txt)
    exp_swapped(os.path.join(scratch, base + '.exp'), k, os.path.join(scratch, nm + '.exp'))
    rt = e.res.built.rt
    w, h = rt['width'], rt['height']
    img = e.res.imgs['color%d' % k]
    M4RUN.rgba_file(os.path.join(scratch, nm + '.rgba'), M4RUN.rgba_view(rt['format'], img.to_bytes(), w, h), w, h)
    img.to_mask_file(os.path.join(scratch, nm + '.mask'))
    return nm


def run(code_dir, out, scratch, only=None, rungs=None):
    os.makedirs(scratch, exist_ok=True)
    base = blobstore.Store().load()
    corpus = Corpus(base)
    log = []
    products = find_products(code_dir)
    log.append('compiler products in %s: %s' % (code_dir, ', '.join('%s(%s)' % (n, '+'.join(sorted(v))) for n, v in sorted(products.items())) or 'none'))
    store = s1.OverlayStore(base)
    for name, st in sorted(products.items()):                    # S2a-style fact: the compiler's re-emission of a captured program (`*_ctl` products) against the captured records
        for stage, pr in sorted(st.items()):
            if name.endswith('_ctl'):
                rec = open(pr['rec'], 'rb').read()
                same = [n for n, p in corpus.rec.items() if p == rec]
                log.append('compiler re-emission %s.%s: %s' % (name, stage, ('byte-identical to captured record %s' % same[0]) if same else 'NOT equal to any captured record'))
    rungs = list(RUNGS if rungs is None else rungs)
    rungs = [r for r in rungs if not only or r.key in only]
    rungs = [r for r in rungs if not r.last] + [r for r in rungs if r.last]
    plan, skipped = [], []
    for r in rungs:
        try:
            sides = prepare(base, store, corpus, r, products, code_dir, log, skipped)
            for e in sides:
                register_and_scene(store, e, r)
            plan += sides
        except ValueError as ex:                    # s1.Blocked is a ValueError
            log.append('%s: NOT BUILT: %s' % (r.key, ex))
            skipped.append((r, str(ex)))
            continue
        for e in sides:
            log.append('%s: frag record %#x bytes%s, vert record %#x bytes%s' % (e.name, len(e.frag_rec), '' if e.frag_rec == e.cap_frec else ' (own)', len(e.vert_rec), '' if e.vert_rec == e.cap_vrec else ' (own)'))
    props, carried = s1.aliased_props(store)
    cc = {}
    for g, k, nk in carried:
        cc[g] = cc.get(g, 0) + 1
    log.append('carried program properties (copied from the replaced programs\' keys): %s' % cc)
    pixdir = os.path.join(scratch, 'pixel')
    os.makedirs(pixdir, exist_ok=True)
    results = {}
    for e in plan:
        r = e.rung
        notes = ['agxgen batch s2 (rung %s, %s): the real scene %s with the %s code record(s) given instead of copied.' % (r.key, 'CONTROL' if e.kind == 'ctl' else 'OWN', r.scene, 'FRAGMENT / VERTEX' if r.vert_hint and r.frag_hint else ('VERTEX' if r.vert_hint else 'FRAGMENT')),
                 'fragment GLSL source: %s' % e.glsl_frag.split('\n', 1)[-1].replace('\n', ' '),
                 'every other item (ESL programs, pass programs, constants, records, stream, user block) is what the generator builds for the scene (context donor %s); ESL blocks re-targeted by their ldshdr sites, size class bytes by the census rule; program properties carried' % e.donor,
                 'expected image: reference rasteriser evaluating the program source(s) per vertex / fragment; VERDICT: the pixel verdict of the monitor convention 88fd6dda (colour target picked by name; flagged .exp, .rgba, .mask under pixel/)']
        if e.own:
            for st in ('frag', 'vert'):
                if st in e.analysis:
                    n = source_counts(e.analysis[st][0])
                    notes.append('%s record byte sources (independent analysis): %d black box, %d verbatim capture (D2), template blocks as the captured record' % (st, n[SRC_BB], n[SRC_CAP]))
        write_set_files(e, scratch, notes, props, store)
        if r.targets > 1:                                            # one descriptor per colour target (the generator's .exp carries target 0 only)
            exp = mrt_expected(e.res.built, e.res.pk, e.res.imgs)
            open(os.path.join(scratch, e.name + '.exp'), 'wb').write(exp.to_bytes())
            tp = os.path.join(scratch, e.name + '.txt')
            lines = open(tp).read().split('\n')
            lines = ['compared: ' + ', '.join('%s %dx%d rgba8 at %x' % (t.name, t.w, t.h, t.gpu) for t in exp.targets) + ' (s2b: one descriptor per colour target)' if l.startswith('compared:') else l for l in lines]
            open(tp, 'w').write('\n'.join(lines))
        e.origin_rows = origin_rows(store, e)
        e.targets = {}
        for k in range(r.targets):
            nm = e.name if k == 0 else make_target_sets(e, k, scratch)
            eb, rg, mk, info = pixel_files(scratch, pixdir, nm)
            v = m5e.pixel_verdict(eb, rg, mk, convention=m5e.CONV_NEW)
            assert v['status'] == 'PASS', (nm, v)
            e.targets[k] = dict(name=nm, exp=eb, rgba=rg, mask=mk, verdict=v, img=e.res.imgs['color%d' % k])
        results[e.name] = e
    # pairs: control equals the plain build, cross verdicts both ways per target, discriminating pixels, stats
    pairs = []
    for r in rungs:
        c, o = results.get('%s_%s_ctl' % (r.prefix, r.key)), results.get('%s_%s_own' % (r.prefix, r.key))
        if c is None or o is None:
            continue
        plain = c.pk0.container.to_bytes()
        if c.rpl != plain:
            raise ValueError('%s: control .rpl differs from the plain build of %s (lengths %d / %d, first differing offsets %s, donor %s)' % (
                c.name, r.scene, len(c.rpl), len(plain), [hex(i) for i in range(min(len(c.rpl), len(plain))) if c.rpl[i] != plain[i]][:12], c.donor))
        o.stats, o.cross, o.distinct = {}, {}, {}
        for k in range(r.targets):
            ct, ot = c.targets[k], o.targets[k]
            for a, b in ((ct, ot), (ot, ct)):
                v = m5e.pixel_verdict(a['exp'], b['rgba'], b['mask'], convention=m5e.CONV_NEW)
                if v['status'] != 'FAIL':
                    raise ValueError('%s: image %s against reference %s did not FAIL (%s): a stale program would pass' % (r.key, a['name'], b['name'], v['status']))
                o.cross['%s image vs %s reference' % (a['name'], b['name'])] = (v['status'], v['exact'])
            rgc = c.res.rgba if k == 0 else open(os.path.join(scratch, ct['name'] + '.rgba'), 'rb').read()[0x20:]
            rgo = o.res.rgba if k == 0 else open(os.path.join(scratch, ot['name'] + '.rgba'), 'rb').read()[0x20:]
            po = s1b.pixel_stats({'color0': ot['img']}, rgc, None, rgo)
            pc = s1b.pixel_stats({'color0': ct['img']}, rgo, None, rgc)
            if po['discriminating'] < MIN_REQUIRED:
                raise ValueError('%s target %d: only %d exact-class pixels separate own from control (minimum %d)' % (r.key, k, po['discriminating'], MIN_REQUIRED))
            ot['stats'], ct['stats'] = po, pc
            ot['distinct'] = s1b.distinct_exact({'color0': ot['img']}, rgo)
            ct['distinct'] = s1b.distinct_exact({'color0': ct['img']}, rgc)
        o.vs_ctl = s1b.diff_bytes(c.rpl, o.rpl)
        o.vs_ctl_runs = s1b.runs_of(c.rpl, o.rpl)
        pairs.append((c, o))
        log.append('%s vs %s: rpl %s; targets %s' % (c.name, o.name, ('%d bytes differ' % o.vs_ctl['n']) if o.vs_ctl['same_length'] else 'length %d vs %d' % (o.vs_ctl['la'], o.vs_ctl['lb']),
                                                     {k: (o.targets[k]['stats']['classes'], o.targets[k]['stats']['discriminating']) for k in o.targets}))
    open(os.path.join(scratch, 's2b.log'), 'w').write('\n'.join(log) + '\n')
    res = dict(log=log, pairs=pairs, skipped=skipped, results=results, products=products, store=store)
    if out:
        publish(out, scratch, res, code_dir)
    return res


# ---------------------------------------------------------------- publish
FILE_EXTS = ('.rpl', '.crc', '.exp', '.txt', '.json', '.rgba', '.mask', '.fs.s', '.fs.rec.bin', '.frag', '.vs.s', '.vs.rec.bin', '.vert')


def set_ids(rungs_built):
    """{set name: id}: every rung owns the ids of its block (Rung.ids, in r.names() order) whether or not it was built, so that a rerun never renumbers"""
    ids = {}
    for r in rungs_built:
        for (nm, side, k), i in zip(r.names(), r.ids):
            ids[nm] = i
    return ids


def publish(out, scratch, res, code_dir):
    os.makedirs(os.path.join(out, 'pixel'), exist_ok=True)
    pairs = res['pairs']
    ids = set_ids([c.rung for c, o in pairs])
    names = []                                                      # every written set name in run order
    for c, o in pairs:
        for e in (c, o):
            for k in sorted(e.targets):
                nm = e.targets[k]['name']
                names.append(nm)
                for ext in FILE_EXTS:
                    src = os.path.join(scratch, nm + ext)
                    if os.path.exists(src):
                        shutil.copy(src, os.path.join(out, nm + ext))
                for ext in ('.exp', '.rgba', '.mask'):
                    shutil.copy(os.path.join(scratch, 'pixel', nm + ext), os.path.join(out, 'pixel', nm + ext))
    shutil.copy(os.path.join(scratch, 's2b.log'), os.path.join(out, 's2b.log'))
    with open(os.path.join(out, 'sets-rows.txt'), 'w') as f:
        for nm in names:
            f.write('%d\t%s\tS1("%s")\ts2\n' % (ids[nm], nm, nm))
    with open(os.path.join(out, 'handover-sequence.md'), 'w') as f:
        f.write(s1.sequence_markdown(s1.read_rows(os.path.join(out, 'sets-rows.txt')), 'agxgen s2 batch', pairs=False))
    with open(os.path.join(out, 'origin.tsv'), 'w') as f:
        f.write('set\tobject\tlocal\tstore_item\torigin\tdetail\n')
        for c, o in pairs:
            for e in (c, o):
                for k in sorted(e.targets):
                    for row in e.origin_rows:
                        f.write('%s\t%s\n' % (e.targets[k]['name'], '\t'.join(row)))
    with open(os.path.join(out, 'provenance.tsv'), 'w') as f:
        f.write('set\tstage\tindex\toffset\tinstruction\tsource\tdetail\tbytes\n')
        for c, o in pairs:
            for e in (c, o):
                for k in sorted(e.targets):
                    nm = e.targets[k]['name']
                    for st, rec, item in (('frag', e.frag_rec, e.fname), ('vert', e.vert_rec, e.vname)):
                        if e.kind == 'ctl' or not e.own or not e.own[st]:
                            f.write('%s\t%s\t-\t-\t(whole record)\tcapture\trecord %s of scene %s, unchanged\t-\n' % (nm, st, item, e.donor))
                            continue
                        for (i, off, text, src, det, b) in e.analysis[st][0]:
                            f.write('%s\t%s\t%d\t%#x\t%s\t%s\t%s\t%s\n' % (nm, st, i, off, text, src, det, b.hex()))
                        for what, ok in sorted(e.analysis[st][1].items()):
                            f.write('%s\t%s\t-\t-\t(%s)\t%s\t%s\t-\n' % (nm, st, what, SRC_TPL, ok))
    with open(os.path.join(out, 'handover.md'), 'w') as f:
        f.write(handover_text(res, ids, code_dir))
    return names


def px_text(st):
    c = st['classes']
    return '%d exact + %d edge + %d approx (+%d undefined) of %d' % (c[0], c[1], c[2], c[3], st['total'])


FAIL_MEANING = {
    'fcmp': 'own FAIL with the control picture: the new record was not used; own FAIL with the swapped / inverted picture: cc 3 / 7 mean the other direction (E23.4: strictness and operand order of op10605 unproven for select values); a few mismatches only on the diagonal band where col.r ~ col.g: the margin is too small',
    'mrt': 'own FAIL on target 0 only: the compiler code or its epilogue; FAIL on a target k >= 1 with a correct target 0: that target\'s store (offset 4 k, E23.5) or the extra .exp descriptor path; ctl_tK FAIL: the judging route for target k itself (names swapped, descriptor of the extra target) is wrong, not the compiler',
    'vs': 'own FAIL with the control picture: the new vertex record was not used (stale code, wrong ESL target / class byte); FAIL with another picture: the vertex program computes something else (position / varying), or the output block copies read other registers (U-destination token / wait words E23.2)',
    'tex': 'own FAIL with the plain texture picture: the new fragment record was not used; FAIL with the unswizzled picture: the post-sample code ran on other registers; a one-code difference on filtered pixels is the sampler, not the program',
    'discard': 'own FAIL with the control picture: the new record was not used; FAIL with another pixel pattern: the coverage word of the condition (E23.6: cmsk reads U0)',
    'both': 'ctl PASS and own FAIL: first test the two halves alone (the single-stage rungs): a failure of only the pair says the two new records disagree on the interface',
}


_CORPUS = []


def corpus_for_report():
    if not _CORPUS:
        _CORPUS.append(Corpus(blobstore.Store().load()))
    return _CORPUS[0]


def handover_text(res, ids, code_dir):
    pairs, skipped, log = res['pairs'], res['skipped'], res['log']
    L = ['# agxgen s2 batch: render sets whose fragment and / or VERTEX shader comes from our compiler (control / own pairs)', '',
         'RUN ORDER is the order of the table (lowest risk first, ids consecutive from 370): four targets; float compares `>`, `<` and the compare feeding a branch (ALL use the 10-byte op10605 select form with NO hardware precedent: s1 set 365 ran only the 6-byte min / max form,',
         'and no min / max-form product exists, so no float-compare set is "proven form"); vertex: swapped varyings, scaled position; texture; discard; both ours; the matrix pair LAST (record size change 0x140 -> 0x1c0, registers up to R18).', '',
         'Design: the s2 design; report s2b-report.md.  Generator: tools/agxgen/s2b.py (+ s1.py, s2.py, glslmini.py).',
         'Regenerate with `python3 -m tools.agxgen.s2 build --code-dir %s --out ./scratch/agxgen/s2` (this file, sets-rows.txt, origin.tsv, provenance.tsv and the sets are rewritten).' % code_dir, '',
         'Byte sources (lead decisions D2 = yes, D3 = no): black box = bytes of the assembler for the instruction text; verbatim capture = all bytes of one captured instruction copied unchanged as a fixed block',
         '(each row of provenance.tsv names the capture item and offset, found by the generator itself, not taken from the compiler json); template = header / preamble / padding of the captured record.', '',
         '## Sets in run order (ids PROPOSED, fixed blocks from %d; the hardware run assigns the rows)' % FIRST_ID, '',
         '| set | id | rung | code origin and byte sources | rpl bytes differing from control | exact / edge / approx pixels (judged target) | required pixels a stale program gets wrong | verdict style |', '|---|---|---|---|---|---|---|---|']
    for c, o in pairs:
        for e in (c, o):
            for k in sorted(e.targets):
                t = e.targets[k]
                st = t['stats']
                org = []
                if e.kind == 'ctl' or not e.own:
                    org.append('capture: captured fragment and vertex records unchanged')
                else:
                    for s_, label in (('frag', 'fragment'), ('vert', 'vertex')):
                        if e.own[s_]:
                            n = source_counts(e.analysis[s_][0])
                            org.append('%s = compiler product %s: %d black box / %d verbatim capture / template' % (label, e.own[s_]['prod']['name'], n[SRC_BB], n[SRC_CAP]))
                        else:
                            org.append('%s = capture' % label)
                if e.kind == 'ctl':
                    cell = '-'
                elif o.vs_ctl['same_length']:
                    cell = str(o.vs_ctl['n'])
                else:
                    cell = 'container %+d bytes (records re-placed by the chain allocator)' % (o.vs_ctl['lb'] - o.vs_ctl['la'])
                L.append('| `%s` | %d | %s | %s | %s | %s | %s | pixel verdict, target %d (flagged .exp under pixel/) |' % (t['name'], ids[t['name']], e.rung.key, '; '.join(org), cell, px_text(st), '-' if e.kind == 'ctl' else st['discriminating'], k))
    L.append('')
    if skipped:
        L += ['### Not built in this run', ''] + ['* `%s` (%s): %s' % (r.key, r.label, why) for r, why in skipped] + ['']
    for c, o in pairs:
        r = o.rung
        L += ['## %s: `%s` / `%s`' % (r.label, c.name, o.name), '', '* %s' % r.note,
              '* control: the captured fragment and vertex records of scene %s (donor %s); `%s.rpl` is byte-identical to the plain generator build (checked).' % (r.scene, o.donor, c.name)]
        for s_, label in (('frag', 'fragment'), ('vert', 'vertex')):
            if o.own and o.own[s_]:
                rows, tpl = o.analysis[s_]
                n = source_counts(rows)
                L.append('* own %s record: product %s (%s), %#x bytes; instructions: %d black box, %d verbatim captured, template blocks %s; source `%s.%s`' % (
                    label, o.own[s_]['prod']['name'], o.own[s_]['prod']['rec'], len(o.own[s_]['rec']), n[SRC_BB], n[SRC_CAP], tpl, o.name, 'frag' if s_ == 'frag' else 'vert'))
                bs = o.own[s_]['meta'].get('byte_sources') or {}
                if bs:
                    L.append('    * the compiler json claims: %s black box, %s capture-verbatim, %s template (text copied from the capture, bytes from the black box), %s template-patched; our count differs by the preamble / `end` rows and by the smp block (not decodable by `dis`, found verbatim in a capture, so counted as verbatim here)' % (
                        bs.get('blackbox_instructions'), bs.get('capture_verbatim_instructions'), bs.get('template_instructions'), bs.get('template_patched_instructions')))
                if s_ == 'vert':
                    base_rows, _ = analyse_record(o.cap_vrec, corpus_for_report(), None, ())
                    mr, mb = max_register(rows), max_register(base_rows)
                    L.append('    * RISK (Q24.4): the vertex body names registers up to R%d, the captured vertex program of the base R%d%s; the program stores its outputs through the captured block (verbatim copies, tokens and waits as captured, E23.2)' % (
                        mr, mb, ' (above the captured range)' if mr > mb else ''))
                    mods = op606_modifiers(rows)
                    base_mods = op606_modifiers(base_rows)
                    if mods:
                        L.append('    * RISK (E24.2): register moves `op606` with modifier words %s; the base program has %s, the only captured vertex use is vs_geo with #0x20' % (mods, base_mods or 'none'))
                for u in (o.own[s_]['meta'].get('unproven') or [])[:6]:
                    L.append('    * compiler marks unproven: %s' % u)
                for x in rows:
                    if x[3] == SRC_CAP:
                        L.append('    * verbatim: `%s` [%s] from %s' % (x[2], x[5].hex(), x[4]))
        if o.facts:
            L.append('* linkage: ' + '; '.join(o.facts))
        L += ['', '```glsl'] + o.glsl_frag.rstrip('\n').split('\n') + ['```']
        if o.rename_vertex and o.vglsl:
            L += ['', '```glsl'] + o.vglsl.rstrip('\n').split('\n') + ['```']
        if o.gaps:
            gp = o.gaps
            L.append('* float-compare decision margin %.3g (2^-12, relative to max(1, |a|, |b|)): %d pixels evaluate a compare, %d of them in the required (exact) class; smallest gap among required pixels %.3g; pixels inside the margin (edge class, not required): %d; required pixels within 8 x margin: %d' % (
                gp['margin'], gp['compared'], gp['required'], gp['min_gap_required'] if gp['min_gap_required'] is not None else float('nan'), gp['inside_margin'], gp['inside_8x']))
        L += ['', '* .rpl own vs control: %s (runs %s)' % ('%d bytes differ' % o.vs_ctl['n'] if o.vs_ctl['same_length'] else 'length %d vs %d' % (o.vs_ctl['la'], o.vs_ctl['lb']), o.vs_ctl_runs[:16])]
        for k in sorted(o.targets):
            ct, ot = c.targets[k], o.targets[k]
            L.append('* target %d: pixels (64x64) control %s; own %s; distinct exact colours %d / %d; required pixels a stale program gets wrong: **%d** (+%d edge-only)' % (
                k, px_text(ct['stats']), px_text(ot['stats']), ct['distinct'], ot['distinct'], ot['stats']['discriminating'], ot['stats']['differ_edge_only']))
        L += ['* minimum required pixels per pair and target: %d (the builder refuses fewer); tolerance: exact class equal in all four bytes, approx class within 2 codes, edge class counted never required' % MIN_REQUIRED,
              '* offline verdicts: self %s; cross (a stale program cannot pass): %s' % (', '.join('%s %s' % (t['name'], t['verdict']['status']) for e in (c, o) for t in e.targets.values()), '; '.join('%s: %s (exact differ %d)' % (k, v[0], v[1][1]) for k, v in o.cross.items())),
              '* what a failure points at: ' + FAIL_MEANING.get(r.kind, ''), '']
    L += ['## Run', '',
          '1. Append the rows of `sets-rows.txt` (renumber freely, the files carry no id).',
          '2. Copy `<name>.rpl .crc .txt` and `pixel/<name>.exp .rgba .mask` to /agxreplay/ (the flagged .exp: header flag @0x18 = 1; colour target picked by name `color0`, image 88fd6dda).',
          '3. Per set: `%s`; control first in each pair (the several-target rungs: ctl, ctl_t1..t3, own, own_t1..t3; the _tk sets are the same container, only the judged target differs).  Per-id lines: handover-sequence.md.' % s1.run_sequence(), '',
          '## Provenance (generator log)', ''] + ['    ' + l for l in log] + ['']
    return '\n'.join(L)


def main(argv=None):
    ap = argparse.ArgumentParser(prog='s2 build')
    ap.add_argument('--code-dir', default='./scratch/agx3c-build/s2')
    ap.add_argument('--out', default=None)
    ap.add_argument('--scratch', default='./scratch/agxgen-scratch-s2/b')
    ap.add_argument('--only', default=None, help='comma list of rung keys')
    a = ap.parse_args(argv)
    res = run(a.code_dir, a.out, a.scratch, set(a.only.split(',')) if a.only else None)
    for l in res['log']:
        print(l)
    return 0


if __name__ == '__main__':
    sys.exit(main())
