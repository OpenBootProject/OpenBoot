#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen s1: render sets whose FRAGMENT shader code is given (a listing assembled by the black box) instead of copied from a capture.

Design and findings  This module is the generator side of the s1 spike:

  * `code_record(main, pre)`: a USC heap record of a render shader, laid out as every captured one (166 of 166 pipeline / pass-program records of corpus 3):
    +0x00 u16 record size, zeros to +0x40; +0x40 the 64-byte preamble block (a small program ending with `end`, the rest 2-byte nops 0600); +0x80 the main program
    (the ESL ldshdr points here), zeros up to the next multiple of 0x40.
  * `size_class(record bytes)`: byte 2 of the ldshdr instruction of the ESL block = 0x40 | class << 3, class = min(3, size // 128 - 1): census over the 166 ldshdr sites of
    the blob store, 0 exceptions (192 -> 0, 256 / 320 -> 1, 384 / 448 -> 2, >= 512 -> 3; compute rule #1008 / #1050 and ISA reference 3.4 are the same scale).
  * `OverlayStore`: the loaded blob store plus synthetic scenes; `substitute_fragment` adds a scene that is a copy of a captured scene's manifest whose fragment code record and
    fragment ESL block are replaced by new items (ESL block: same bytes, ldshdr re-targeted by its site, size class byte from the rule).  The builder then takes the synthetic
    scene as the context donor through its normal key lookup (blobstore.scene_key): nothing in build.py / compose.py changes, no byte of an .rpl is patched.
  * program properties (progprops: user-block words keyed by the fragment ESL item name) are CARRIED for the new ESL item from the replaced one (`aliased_props`), listed
    in the set's notes as copied from the capture.

A replacement record of ANOTHER size (stage S1b2) goes through the M3f chain allocator (`rechain`: rule usc_chain, compose.allocate): every later record of the USC chain moves, every
pointer into a USC record (ESL sites, the fragment record's CF pointer) is re-resolved, the size class byte follows the rule.

    python3 -m tools.agxgen.s1 build --code-dir ./scratch/agx3c-build/s1 --out ./scratch/agxgen/s1      (batch builder: s1b.py)
    python3 -m tools.agxgen.s1_t0 --scratch ./scratch/agxgen-scratch-s1/spike --out ./scratch/agxgen/s1  (the rung-1 spike pair)
"""
import argparse
import contextlib
import copy
import hashlib
import json
import os
import re
import struct
import sys

try:
    from . import blobstore, build as B, compose, container as C, decode as DEC, m5e, pack, progprops, reach as RCH, scenedesc, shifted as SH
    from .m4 import run as M4RUN
    from .refrast import render, shaders as RS
except ImportError:                                   # run as a script from tools/agxgen
    import blobstore, build as B, compose, container as C, decode as DEC, m5e, pack, progprops, reach as RCH, scenedesc, shifted as SH
    from m4 import run as M4RUN
    from refrast import render, shaders as RS

HERE = os.path.dirname(os.path.abspath(__file__))
REC_GRAN = 0x40
PRE_OFF = 0x40
MAIN_OFF = 0x80
END = b'\x0e\x00\x00\x00'               # op706 end (4 bytes), ISA reference / DB op 706
NOP = b'\x06\x00'                       # op14404 nop (2 bytes)


# ---------------------------------------------------------------- the record and the ldshdr class
def size_class(n):
    if n < 128 or n % REC_GRAN:
        raise ValueError('record size %#x: not a multiple of 0x40 of at least 0x80' % n)
    return min(3, n // 128 - 1)


def class_byte(n):
    return 0x40 | size_class(n) << 3


def code_record(main, pre=END):
    """record bytes for a main program and a preamble program (both ending with `end`)"""
    if len(pre) > 0x40 or pre[-4:] != END or len(pre) % 2:
        raise ValueError('preamble must end with end and fit 64 bytes')
    if main[-4:] != END or len(main) % 2:
        raise ValueError('main program must end with end (render shaders: end on a 2-byte boundary occurs, s1-design.md F3)')
    size = (MAIN_OFF + len(main) + REC_GRAN - 1) // REC_GRAN * REC_GRAN
    rec = bytearray(size)
    struct.pack_into('<H', rec, 0, size)
    rec[PRE_OFF:PRE_OFF + len(pre)] = pre
    for o in range(PRE_OFF + len(pre), MAIN_OFF, 2):
        rec[o:o + 2] = NOP
    rec[MAIN_OFF:MAIN_OFF + len(main)] = main
    return bytes(rec)


def split_record(rec):
    """(preamble bytes up to its end, main bytes up to the last non-zero byte rounded to the end) of a captured record; checks the layout"""
    size = struct.unpack_from('<H', rec, 0)[0]
    assert size == len(rec) and not any(rec[2:PRE_OFF]), 'record header'
    pre = rec[PRE_OFF:MAIN_OFF]
    k = pre.find(END)
    assert k >= 0 and k % 2 == 0 and all(pre[o:o + 2] == NOP for o in range(k + 4, 0x40, 2)), 'preamble block'
    main = rec[MAIN_OFF:].rstrip(b'\0')
    main = main + b'\0\0\0'                         # end = 0e 00 00 00: the strip took its three zero bytes
    assert main[-4:] == END and len(main) % 2 == 0 and len(main) <= len(rec) - MAIN_OFF, 'main program does not end with end'
    return pre[:k + 4], main


# ---------------------------------------------------------------- the overlay store
class OverlayStore(blobstore.Store):
    """a loaded Store plus items / scenes / scene descriptions added in memory (nothing written to the store directories)"""
    def __init__(self, base=None):
        base = base or blobstore.Store().load()
        blobstore.Store.__init__(self, base.payload_dir, base.manifest_dir)
        self.items = dict(base.items)
        self.scenes = dict(base.scenes)
        self.extra_payloads = {}            # sha256 -> bytes
        self.descriptions = {}              # synthetic scene name -> description dict
        self.added = {}                     # synthetic scene name -> info

    def payload(self, name):
        sha = self.items[name]['sha256']
        if sha in self.extra_payloads:
            return self.extra_payloads[sha]
        return blobstore.Store.payload(self, name)

    def add_item(self, it, scene, kind_tag, origin):
        if it.name in self.items:                    # identical to a stored (captured) item: it IS that item, its provenance stays the capture's
            return it.name
        m = dict(it.meta())
        m['kinds'] = {kind_tag: 1}
        m['scenes'] = [scene]
        m['origin'] = origin
        self.items[it.name] = m
        self.extra_payloads[it.sha256] = it.payload
        return it.name


@contextlib.contextmanager
def descriptions_visible(store):
    """blobstore._scene_json answers for the synthetic scenes of `store` as well (the key lookups of compose read descriptions through it)"""
    orig = blobstore._scene_json

    def look(name):
        if name in store.descriptions:
            return copy.deepcopy(store.descriptions[name])
        return orig(name)
    blobstore._scene_json = look
    try:
        yield
    finally:
        blobstore._scene_json = orig
        for cache in (blobstore._KEYS, blobstore._IKEYS, blobstore._IKEYS_DF):
            for k in list(cache):
                if (k[0] if isinstance(k, tuple) else k) in store.descriptions:
                    del cache[k]


class Blocked(ValueError):
    """what the design marks as blocked, with the question ids that say why (s1-design.md sections 1.3, 5)"""


BLOCKED = {
    'vertex code': 'E21.1 (every vertex shader writes its outputs through U-destination forms the black box cannot encode) and Q24.1 (output slot map per pipeline)',
    'texture': 'E21.1 (texture coordinates go through f32mul with a U destination), E21.4 (preamble copy) and E21.5 (smp is not decoded by dis inside a program)',
    'depth output': 'E21.1 (copy 612 / depthf 10786 with a U destination)',
    'discard': 'E21.1 (the coverage word is written by copy 612 with a U destination)',
    'fragment uniform buffer': 'Q24.2 (no captured fragment shader reads a [[buffer(n)]]: no binding precedent)',
    'sample mask': 'E21.1 (same U-destination forms as discard)',
}


# ---------------------------------------------------------------- the hardware command sequence of a pixel-verdict set
# The sequence the hardware run runs per set (HANDOVER-FOR-HW.md "RESULTS s1", 2026-11-22; regress.py does the same for pixel sets): select the set, load its expected
# picture (.rgba / .mask, the in-monitor pixel verdict needs it), stage it at the captured VAs, run, verdict.  The s1 texts before 2026-11-22 lacked `render 17 <id>` and `render 9 1`.
RUN_SEQUENCE = ('agxfw render 11 <id>', 'render 17 <id>', 'render 9 1', 'render 6', 'render 12')


def run_sequence(set_id=None):
    """the per-set command line (`<id>` filled in when set_id is given)"""
    s = '; '.join(RUN_SEQUENCE)
    return s if set_id is None else s.replace('<id>', str(int(set_id)))


def sequence_markdown(rows, title, pairs=True):
    """markdown text: the corrected per-set sequence and the commands of every set of `rows` = [(id, name)], control / own pairs back to back in one boot"""
    L = ['# %s: command sequence per set (corrected)' % title, '',
         'Per set, in this order (the in-monitor pixel verdict needs the expected picture loaded by `render 17` and the stage `render 9 1` before the run):', '',
         '    ' + run_sequence(), '',
         'Correction of the earlier text (handover.md, s1 READY): it said `agxfw render 11 <id>; render 6; render 12` and lacked `render 17 <id>` and `render 9 1`. '
         'The sequence above is the one the hardware run ran for RESULTS s1 (as regress.py does for pixel sets).', '',
         '## Commands per set%s' % (' (pairs: control first, then own, in one boot)' if pairs else ''), '']
    for i, (sid, name) in enumerate(rows):
        if pairs and i % 2 == 0 and i:
            L.append('')
        L.append('    %s      # %s' % (run_sequence(sid), name))
    return '\n'.join(L) + '\n'


def read_rows(path):
    """sets-rows.txt -> [(id, name)]"""
    out = []
    for ln in open(path):
        f = ln.rstrip('\n').split('\t')
        if len(f) >= 2 and f[0].strip().isdigit():
            out.append((int(f[0]), f[1]))
    return out


def refuse(what):
    """raise Blocked naming the question ids of a blocked feature"""
    raise Blocked('%s is blocked: %s' % (what, BLOCKED[what]))


def uvst_count(dis_text):
    """number of `uvst` (op17766, vertex output store) before the first `end` in the black-box `dis` text of a vertex program"""
    n = 0
    for l in dis_text.splitlines():
        l = l.strip()
        if not l:
            continue
        rest = l.split(None, 1)[1] if len(l.split(None, 1)) > 1 else ''
        if rest.startswith('<'):
            continue
        if rest.startswith('op706'):
            break
        if rest.startswith('op17766'):
            n += 1
    return n


def outputs_word(n):
    """rule outputs_word: the vertex-launch word of a pipeline with n vertex outputs (n = number of uvst before the first end) = n | n << 8; P by census: 227 of 227 pipelines of corpus 3 (tests/test_s1_rules.py)"""
    return n | n << 8


def blocked_features(desc, launch=0):
    """[(feature, why)] of what a scene description needs that the design marks blocked, for the fragment shader of pipeline `launch` (texture, depth output, discard, sample mask,
    fragment buffer binding).  Vertex code is blocked by definition for an own vertex program (`refuse('vertex code')`)"""
    d = desc if isinstance(desc, dict) else scenedesc.to_dict(desc)
    p = d['pipelines'][launch]
    src = d['shaders'][p['fs']].get('source', '') if p.get('fs') else ''
    out = []

    def add(f):
        out.append((f, BLOCKED[f]))
    if re.search(r'texture[123]d|texturecube|\.sample\(|\.read\(|\.gather\(', src):
        add('texture')
    if '[[depth' in src:
        add('depth output')
    if 'discard_fragment' in src:
        add('discard')
    if '[[sample_mask]]' in src:
        add('sample mask')
    if re.search(r'\[\[buffer\(\d+\)\]\]', src) or any(b.get('stage') == 'fragment' and b.get('kind') == 'buffer' for dr in d.get('draws', []) for b in (dr.get('bindings') or [])):
        add('fragment uniform buffer')
    return out


def check_supported(desc, launch=0, allow=()):
    """raise Blocked (citing the question ids) when the base scene's fragment stage needs something blocked; `allow` names features the caller has an answer for (s2: texture and
    discard under decision D2, with the fixed blocks verbatim)"""
    bl = [x for x in blocked_features(desc, launch) if x[0] not in allow]
    if bl:
        raise Blocked('; '.join('%s is blocked: %s' % x for x in bl))


def usc_tokens(base_scene):
    """[(offset, size)] of the USC record chain of a scene behind the device prefix (every record the driver put there; blobs/chains.json or an in-memory addition)"""
    return [tuple(t) for t in blobstore.chains()[base_scene]['USC']]


def rechain(store, m, base_scene, code_local, new_len):
    """S1b2: a copy of the manifest `m` (of `base_scene`) in which the USC record `code_local` has `new_len` bytes and every later record sits where the M3f allocator (rule usc_chain,
    compose.allocate) puts it; every pointer into a USC record (ESL sites through site_targets, the fragment record's CF pointer) is re-resolved, locals named after their offset are
    renamed.  Returns (manifest, info) with info = {'moved': {old offset: new offset}, 'tokens': new chain, 'renamed': {old local: new local}}.  Refuses a chain that outgrows the heap."""
    m = copy.deepcopy(m)
    toks = usc_tokens(base_scene)
    it = m['items'][code_local]
    k = [i for i, (o, sz) in enumerate(toks) if o == it['offset']]
    if len(k) != 1:
        raise ValueError('%s: record %s (offset %#x) is not in the chain of %s' % (base_scene, code_local, it['offset'], base_scene))
    new = list(toks)
    new[k[0]] = (toks[k[0]][0], new_len)
    placed = compose.allocate([(o, sz) for o, sz in new], 'USC')
    newoff = dict(placed)                                          # old offset -> new offset
    size = m['roles']['USC']['size']
    reached = {d['offset'] for d in m['items'].values() if d['role'] == 'USC'}
    trimmed = 0
    end = placed[-1][1] + new[-1][1]
    if end > size:
        # the LAST record of the captured chain is one the pass does not reach (a driver variant record: its bytes are never read, only its size placed later records); when the
        # chain is pushed over the end of the heap that tail record gives way (H: what the driver would do with a bigger heap is not known, nothing reads the tail)
        last = new[-1]
        trimmed = (end - size + REC_GRAN - 1) // REC_GRAN * REC_GRAN
        if last[0] in reached or last[1] - trimmed < REC_GRAN:
            raise ValueError('%s: the USC chain would end at %#x, the heap has %#x bytes (record %#x -> %#x) and the last record cannot give way' % (base_scene, end, size, toks[k[0]][1], new_len))
        new[-1] = (last[0], last[1] - trimmed)
        placed = compose.allocate([(o, sz) for o, sz in new], 'USC')
        newoff = dict(placed)

    def conv(t):
        for o, sz in toks:
            if o <= t < o + sz:
                return newoff[o] + (t - o)
        raise ValueError('pointer %#x into the USC heap lands in no chain record' % t)
    renamed, moved = {}, {}
    for local, d in list(m['items'].items()):
        if d['role'] == 'USC' and d['offset'] >= blobstore.USC_PREFIX:
            o2 = newoff[d['offset']]
            if o2 != d['offset']:
                moved[d['offset']] = o2
            suffix = '_%x' % d['offset']
            if local.endswith(suffix):
                renamed[local] = local[:-len(suffix)] + '_%x' % o2
    for local, d in m['items'].items():
        if d['role'] == 'USC' and d['offset'] >= blobstore.USC_PREFIX:
            d['offset'] = newoff[d['offset']]
    m['items'][code_local]['length'] = new_len
    for local, tg in m['site_targets'].items():
        usc_sites = {s[0] for s in store.items[m['items'][local]['name']]['sites'] if s[2] == 'USC' and s[4]}     # sites into a USC record item
        for off in list(tg):
            if int(off) in usc_sites:
                tg[off] = conv(tg[off])
    for p in m['pipelines']:
        fr = p.get('fragment_record')
        if fr and fr.get('has_cf_bindings'):
            fr['cf_binding_va_low'] = conv(fr['cf_binding_va_low'])
            fr['words'] = list(fr['words'])
            fr['words'][2] = fr['cf_binding_va_low']
    # rename locals (all at once: a record may move onto the old offset of another)
    m['items'] = {renamed.get(l, l): d for l, d in m['items'].items()}
    for l, d in list(m['site_targets'].items()):
        if l in renamed:
            m['site_targets'][renamed[l]] = m['site_targets'].pop(l)
    for p in m['pipelines']:
        for key, val in list(p.items()):
            if isinstance(val, str) and val in renamed:
                p[key] = renamed[val]
        p['items'] = sorted(renamed.get(x, x) for x in p['items'])
    return m, dict(moved=moved, tokens=[(newoff[o], nsz) for (o, _), (_, nsz) in zip(toks, new)], renamed=renamed, old_tokens=toks, trimmed_tail=trimmed)


def substitute_fragment(store, base_scene, new_scene, desc, record, launch=0, provenance='', force_rechain=False, allow=()):
    """add `new_scene` to the overlay: the manifest of `base_scene` with the fragment code record of pipeline `launch` replaced by `record` and the fragment ESL block
    re-targeted to it.  desc = the description dict of the new scene (its pipeline's fs source differs, so its key selects this scene only).  A record of another size than
    the captured one goes through the M3f chain allocator (`rechain`, stage S1b2): later records move, pointers are re-resolved, the size class byte follows the rule.  -> info dict"""
    check_supported(desc, launch, allow)
    m = copy.deepcopy(store.scenes[base_scene])
    p = m['pipelines'][launch]
    code_l, esl_l = p['fs_code'], p['fs_esl']
    old_code, old_esl = m['items'][code_l]['name'], m['items'][esl_l]['name']
    old_rec = store.payload(old_code)
    resized = len(record) != len(old_rec) or force_rechain
    info_chain = None
    if resized:
        m, info_chain = rechain(store, m, base_scene, code_l, len(record))
        code_l = info_chain['renamed'].get(code_l, code_l)
        blobstore.chains()[new_scene] = {'USC': [list(t) for t in info_chain['tokens']], 'ETAB': blobstore.chains()[base_scene]['ETAB']}
    elif base_scene in blobstore.chains():
        blobstore.chains().setdefault(new_scene, blobstore.chains()[base_scene])         # a scene made from a synthetic scene (s2: fragment first, then vertex)
    oc = store.item(old_code)
    ci = blobstore.Item(code_l, 'pipeline', 'fs_code', oc.role, m['items'][code_l]['offset'], record, oc.sites, oc.holes, family='code')
    new_code = store.add_item(ci, new_scene, 'pipeline/fs_code', {'scene': new_scene, 'local': code_l, 'role': ci.role, 'offset': ci.offset, 'why': provenance})
    esl_l = p['fs_esl']
    oe = store.item(old_esl)
    pl = bytearray(oe.payload)
    sites, nshdr = [], 0
    for s in oe.sites:
        if s.kind == 'shdr' and s.item == old_code:
            pl[s.offset + 2] = class_byte(len(record))
            s = s._replace(item=new_code)
            nshdr += 1
        sites.append(tuple(s))
    if nshdr != 1:
        raise ValueError('%s: fragment ESL block has %d ldshdr sites into the code record' % (old_esl, nshdr))
    ei = blobstore.Item(esl_l, 'pipeline', 'fs_esl', oe.role, m['items'][esl_l]['offset'], bytes(pl), sites, oe.holes, family='esl')
    new_esl = store.add_item(ei, new_scene, 'pipeline/fs_esl', {'scene': new_scene, 'local': esl_l, 'role': ei.role, 'offset': ei.offset, 'why': 'fragment ESL block of %s re-targeted' % base_scene})
    m['scene'] = new_scene
    m['items'][code_l]['name'], m['items'][esl_l]['name'] = new_code, new_esl
    info = blobstore.passinfo_of(desc)
    fsname = desc['pipelines'][0]['fs']
    p = m['pipelines'][launch]
    p['scene_pipeline']['fs_name'], p['scene_pipeline']['fs'] = fsname, info['pipelines'][0]['fs']
    store.scenes[new_scene] = m
    store.descriptions[new_scene] = desc
    store.added[new_scene] = dict(base=base_scene, code=(old_code, new_code), esl=(old_esl, new_esl), record=len(record), class_byte=class_byte(len(record)),
                                  same_code=(new_code == old_code), same_esl=(new_esl == old_esl), old_record=len(old_rec), chain=info_chain)
    return store.added[new_scene]


def chain_conv(info):
    """old USC heap offset -> new USC heap offset of a `rechain` result (the allocator's move of the record that holds the offset)"""
    toks = info['old_tokens']
    newtok = info['tokens']

    def conv(t):
        for (o, sz), (o2, _) in zip(toks, newtok):
            if o <= t < o + sz:
                return o2 + (t - o)
        raise ValueError('offset %#x is in no record of the chain' % t)
    return conv


def explain_chain_diff(base_built, new_built, info):
    """compare a build of the base scene with the build of the re-chained scene: every blob (same role / offset / length), every site symbol; a USC_HEAP pointer must have moved
    by the allocator's rule (old -> new), nothing else may differ except what the caller says (the fragment ESL's size class byte).  Returns (explained [str], unexplained [str])
    with the stream-level differences of decode.diff_pass listed in `explained` only when they are the CF pointer / the sites / the FS record that holds it."""
    conv = chain_conv(info)
    exp, bad = [], []
    A, Bp = base_built.pass_, new_built.pass_
    if len(A.blobs) != len(Bp.blobs):
        return exp, ['blob count %d vs %d' % (len(A.blobs), len(Bp.blobs))]
    for a, b in zip(A.blobs, Bp.blobs):
        if (a.role, a.offset, len(a.data), a.how) != (b.role, b.offset, len(b.data), b.how):
            bad.append('blob layout %s@%#x' % (a.how, a.offset))
            continue
        if len(a.sites) != len(b.sites) or [(x.offset, x.form) for x in a.sites] != [(x.offset, x.form) for x in b.sites]:
            bad.append('sites of %s@%#x' % (a.how, a.offset))
            continue
        for x, y in zip(a.sites, b.sites):
            sa, sb = x.sym, y.sym
            ra, oa = sa.role, sa.offset
            rb, ob = sb.role, sb.offset
            if (ra, oa) == (rb, ob):
                continue
            if ra == rb == 'USC_HEAP' and conv(oa) == ob:
                exp.append('%s@%#x site +%#x: USC+%#x -> USC+%#x' % (a.how, a.offset, x.offset, oa, ob))
            else:
                bad.append('%s@%#x site +%#x: %r -> %r' % (a.how, a.offset, x.offset, sa, sb))
        if a.data != b.data:
            offs = [i for i in range(len(a.data)) if a.data[i] != b.data[i]]
            exp.append('%s@%#x data bytes differ at %s' % (a.how, a.offset, [hex(o) for o in offs[:12]]))
    return exp, bad


def aliased_props(store, props=None):
    """progprops with every key that names a replaced fragment ESL item also under the new item's name (the value is CARRIED from the captured program)"""
    props = props or progprops.Props()
    data = copy.deepcopy(props.data)
    carried = []
    for sc, a in store.added.items():
        mp = {}
        for x in (a, a.get('frag_info')):                 # s2: a scene with both a new fragment ESL and a new vertex ESL (substitute_vertex keeps the fragment substitution in frag_info)
            if x and x['esl'][0] != x['esl'][1]:
                mp[x['esl'][0]] = x['esl'][1]
        if not mp:
            continue
        for g, tab in data.items():
            for k in list(tab):
                parts = k.split('|')
                if any(p_ in mp for p_ in parts):
                    nk = '|'.join(mp.get(x, x) for x in parts)
                    tab[nk] = copy.deepcopy(tab[k])
                    carried.append((g, k, nk))
    return progprops.Props(data), carried


# ---------------------------------------------------------------- one set
def register_fragment(name, source, rgba):
    """refrast: a constant-colour fragment function under (name, hash of `source`)"""
    h = RS.src_hash(source)
    if name in RS.REGISTRY and h in RS.REGISTRY[name]:
        return h
    col = tuple(float(x) for x in rgba)

    @RS.fragment(name, h)
    def _fs(c, v):
        return RS.FOut({0: RS._fp(*col)})
    return h


def description_from(base_desc_path, name, fs_name, fs_source, why):
    d = json.load(open(base_desc_path))
    d['name'] = name
    d['provenance'] = dict(d['provenance'], why=why, notes=list(d['provenance'].get('notes') or []) + ['s1: fragment shader replaced, base description %s' % os.path.basename(base_desc_path)])
    old_fs = d['pipelines'][0]['fs']
    sh = copy.deepcopy(d['shaders'][old_fs])
    sh['entry'], sh['source'] = fs_name, fs_source
    del d['shaders'][old_fs]
    d['shaders'][fs_name] = sh
    d['pipelines'][0]['fs'] = fs_name
    return d


class SetResult(object):
    pass


def build_set(store, props, desc):
    D = scenedesc.from_dict(copy.deepcopy(desc))
    with descriptions_visible(store):
        return B.build(D, store, props=props)


def make_set(store, props, desc, out_dir, notes, base=None, post=None):
    """build one set from a description through the overlay store, run the checks of the other batches (dangling pointers against the base set, shifted-address round trip),
    write .rpl .crc .exp .txt .json .rgba .mask.  base = (Built, packed) of the reference set (gen_t0); post = the after-pass target bytes for the .exp (default: refrast through fbc.py)"""
    r = SetResult()
    r.desc = desc
    r.built = build_set(store, props, desc)
    built = r.built
    r.pk = pack.make_container(built, desc['name'])
    r.imgs = render(scenedesc.from_dict(copy.deepcopy(desc)))
    r.post = M4RUN.post_images(built, r.imgs) if post is None else post
    rt = built.rt
    w, h = rt['width'], rt['height']
    r.rgba = M4RUN.rgba_view(rt['format'], r.imgs['color0'].to_bytes(), w, h)
    R = RCH.built_reach(built, r.pk.pools)
    if base is not None:
        b0, pk0 = base
        R0 = RCH.built_reach(b0, pk0.pools)
        r.dangling = RCH.new_dangling(R, R0) + RCH.container_dangling(r.pk.container, pk0.container, RCH.runtime_ranges(built))
    else:
        r.dangling = None
    img, p2, amap = SH.built_roundtrip(built)
    r.shifted_ok = not DEC.diff_pass(SH.masked(built.pass_), SH.masked(p2), ignore=())
    if r.dangling or not r.shifted_ok:
        raise ValueError('%s: dangling %s, shifted round trip %s: not written' % (desc['name'], r.dangling, r.shifted_ok))
    r.files = pack.write_set(built, out_dir, desc['name'], r.post, notes)
    base = os.path.join(out_dir, desc['name'])
    with open(base + '.json', 'w') as f:
        f.write(json.dumps(desc, indent=1) + '\n')
    M4RUN.rgba_file(base + '.rgba', r.rgba, w, h)
    r.imgs['color0'].to_mask_file(base + '.mask')
    r.files += [base + '.json', base + '.rgba', base + '.mask']
    return r


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    if argv and argv[0] == 'build':
        try:
            from . import s1b
        except ImportError:
            import s1b
        return s1b.main(argv[1:])
    ap = argparse.ArgumentParser(prog='s1')
    ap.add_argument('cmd', choices=['classes', 'sequence'])
    ap.add_argument('--rows', default='./scratch/agxgen/s1/sets-rows.txt', help='sequence: the sets-rows.txt of the batch')
    ap.add_argument('--title', default='agxgen s1 batch')
    ap.add_argument('--out', default=None, help='sequence: write here (default stdout); never the pinned handover.md')
    a = ap.parse_args(argv)
    if a.cmd == 'sequence':
        if a.out and os.path.basename(a.out) == 'handover.md':
            raise SystemExit('refused: handover.md is pinned; write handover-sequence.md')
        txt = sequence_markdown(read_rows(a.rows), a.title)
        if a.out:
            with open(a.out, 'w') as f:
                f.write(txt)
        else:
            sys.stdout.write(txt)
        return 0
    if a.cmd == 'classes':
        for n in (128, 192, 256, 320, 384, 448, 512, 1024):
            print('%#6x -> class %d byte %#x' % (n, size_class(n), class_byte(n)))
    return 0


if __name__ == '__main__':
    sys.exit(main())
