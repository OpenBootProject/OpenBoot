#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen s2: generator side of render sets whose VERTEX shader code is given instead of copied.

  * `substitute_vertex`: the s1 overlay mechanism (s1.substitute_fragment) for the vertex stage: a synthetic scene = the manifest of a captured scene whose vertex code
    record and vertex ESL block are new items (ESL: same bytes, ldshdr re-targeted by its site, size class byte by the s1 rule).  Same size only (a vertex record of another
    size needs the S1b2 chain allocator for the vertex record: not wired, refused).
  * `vs_spike`: the s2 vertex spike, OFFLINE ONLY.  It never writes into ./scratch/agxgen: the bytes of the own vertex program come partly from a source the maintainer's rule
    does not list (verbatim captured instructions for the four U-destination copies, E21.1), see the per-instruction provenance it prints and the s2 design decision D2.

    python3 -m tools.agxgen.s2 vs-spike --scratch ./scratch/agxgen-scratch-s2/spike
"""
import argparse
import copy
import json
import os
import sys

try:
    from . import blobstore, build as B, m5e, pack, s1, scenedesc
    from .refrast import shaders as RS
    from .refrast.shaders import VOut, _vtx, _fp
except ImportError:                                   # run as a script from tools/agxgen
    import blobstore, build as B, m5e, pack, s1, scenedesc
    from refrast import shaders as RS
    from refrast.shaders import VOut, _vtx, _fp

sys.path.insert(0, os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..')))
from tools.agx3c.asm import blackbox as BB          # noqa: E402  (the black box: run only)

HERE = os.path.dirname(os.path.abspath(__file__))
SPIKE_BASE_SCENE = 'r_tri'                           # = gen_rtri (byte PASS on hardware, batch m2) / g12_rtri
SPIKE_BASE_DESC = os.path.join(HERE, 'scenes', 'r_tri.json')
SPIKE_CTL, SPIKE_OWN = 's2_vs_spike_ctl', 's2_vs_spike_own'

# byte sources of an instruction (the s2 design section 2; the maintainer's encoder rule)
SRC_BB = 'black box'                                  # allowed
SRC_CAP = 'captured instruction (verbatim)'           # NOT in the maintainer's list for own programs: decision D2
SRC_OWN = 'own encoder (table v2, zero-mismatch id)'  # allowed; no vertex-stage id qualifies (E21.1 table)


def substitute_vertex(store, base_scene, new_scene, desc, record, launch=0, provenance='', force_rechain=False):
    """add `new_scene` to the overlay: manifest of `base_scene` with the vertex code record of pipeline `launch` replaced and the vertex ESL ldshdr re-targeted (size class byte by the s1
    rule).  A record of ANOTHER size than the captured one goes through the M3f chain allocator exactly as the fragment record does (s1.rechain, rule usc_chain: later USC records move,
    pointers into the chain are re-resolved).  The vertex launch's outputs_word stays the captured one: the number of outputs of an own vertex program must equal the base scene's
    (`check_linkage` refuses otherwise: the varying counts / slot map of the fragment side are keyed by it, Q24.1)"""
    m = copy.deepcopy(store.scenes[base_scene])
    p = m['pipelines'][launch]
    code_l, esl_l = p['vs_code'], p['vs_esl']
    old_code, old_esl = m['items'][code_l]['name'], m['items'][esl_l]['name']
    old_rec = store.payload(old_code)
    info_chain = None
    if len(record) != len(old_rec) or force_rechain:
        m, info_chain = s1.rechain(store, m, base_scene, code_l, len(record))
        code_l = info_chain['renamed'].get(code_l, code_l)
        blobstore.chains()[new_scene] = {'USC': [list(t) for t in info_chain['tokens']], 'ETAB': blobstore.chains()[base_scene]['ETAB']}
    elif base_scene in blobstore.chains():
        blobstore.chains().setdefault(new_scene, blobstore.chains()[base_scene])
    oc = store.item(old_code)
    ci = blobstore.Item(code_l, 'pipeline', 'vs_code', oc.role, m['items'][code_l]['offset'], record, oc.sites, oc.holes, family='code')
    new_code = store.add_item(ci, new_scene, 'pipeline/vs_code', {'scene': new_scene, 'local': code_l, 'role': ci.role, 'offset': ci.offset, 'why': provenance})
    oe = store.item(old_esl)
    pl = bytearray(oe.payload)
    sites, nshdr = [], 0
    for s in oe.sites:
        if s.kind == 'shdr' and s.item == old_code:
            pl[s.offset + 2] = s1.class_byte(len(record))
            s = s._replace(item=new_code)
            nshdr += 1
        sites.append(tuple(s))
    if nshdr != 1:
        raise ValueError('%s: vertex ESL block has %d ldshdr sites into the code record' % (old_esl, nshdr))
    ei = blobstore.Item(esl_l, 'pipeline', 'vs_esl', oe.role, m['items'][esl_l]['offset'], bytes(pl), sites, oe.holes, family='esl')
    new_esl = store.add_item(ei, new_scene, 'pipeline/vs_esl', {'scene': new_scene, 'local': esl_l, 'role': ei.role, 'offset': ei.offset, 'why': 'vertex ESL block of %s re-targeted' % base_scene})
    m['scene'] = new_scene
    m['items'][code_l]['name'], m['items'][esl_l]['name'] = new_code, new_esl
    info = blobstore.passinfo_of(desc)
    p = m['pipelines'][launch]
    p['scene_pipeline']['vs_name'], p['scene_pipeline']['vs'] = desc['pipelines'][launch]['vs'], info['pipelines'][launch]['vs']
    store.scenes[new_scene] = m
    store.descriptions[new_scene] = desc
    store.added[new_scene] = dict(base=base_scene, code=(old_code, new_code), esl=(old_esl, new_esl), vs_esl=(old_esl, new_esl), record=len(record),
                                  class_byte=s1.class_byte(len(record)), same_code=(new_code == old_code), same_esl=(new_esl == old_esl), old_record=len(old_rec), chain=info_chain)
    return store.added[new_scene]


def description_vs(base_desc_path, name, vs_name, vs_source, why):
    d = json.load(open(base_desc_path))
    d['name'] = name
    d['provenance'] = dict(d['provenance'], why=why, notes=list(d['provenance'].get('notes') or []) + ['s2: vertex shader replaced, base description %s' % os.path.basename(base_desc_path)])
    old = d['pipelines'][0]['vs']
    sh = copy.deepcopy(d['shaders'][old])
    sh['entry'], sh['source'] = vs_name, vs_source
    del d['shaders'][old]
    d['shaders'][vs_name] = sh
    d['pipelines'][0]['vs'] = vs_name
    return d


def register_vertex(name, source, fn):
    h = RS.src_hash(source)
    if name not in RS.REGISTRY or h not in RS.REGISTRY[name]:
        RS.vertex(name, h)(fn)
    return h


# ---------------------------------------------------------------- the vertex spike (offline only)
VS_OWN_SRC = ('vertex VOut vs_s2_zscale(const device Vtx *v [[buffer(0)]], uint vid [[vertex_id]]) { VOut o; o.pos = v[vid].pos; o.pos.xy = o.pos.xy * o.pos.z; '
              'o.col = v[vid].col; o.uv = v[vid].uv; return o; }   // s2 spike: r_tri positions scaled by their own z (0.5 in the vertex buffer)')
VS_CTL_SRC = ('vertex VOut vs_s2_ctl(const device Vtx *v [[buffer(0)]], uint vid [[vertex_id]]) { VOut o; o.pos = v[vid].pos; o.col = v[vid].col; o.uv = v[vid].uv; return o; }'
              '   // s2 spike control: = vs_main (captured code)')


def _vs_zscale(c, vid, iid, binst):
    f = _vtx(c, vid)
    x, y, z, w = _fp(*f[0:4])
    return VOut(_fp(x * z, y * z, z, w), {'col': f[4:8], 'uv': f[8:10]})


def _vs_ctl(c, vid, iid, binst):
    f = _vtx(c, vid)
    return VOut(f[0:4], {'col': f[4:8], 'uv': f[8:10]})


# inserted after the lddev of the captured r_tri vertex program (code/8fa00e6ba853a9fe +0x80, offset 16): pos.xy *= pos.z; wait-for-load (flags bit 31) on the first reader of the load,
# as the captured vs_inst does (`op3312 R4, #0x80000020, R4, #0x10, U5/4, #0x0`, r_inst, hardware-passed as gen_inst).  Registers stay R0..R3 (Q24.4: no register above the captured range).
SPIKE_INSERT_AFTER = 2                                # index of the lddev in the captured main program
SPIKE_INSERT = ['op3312 R0, #0x80000020, R0, #0x10, R2, #0x0',
                'op3312 R1, #0x20, R1, #0x10, R2, #0x0']


def program_items(main):
    """captured main program -> [(index, offset, length, text, captured bytes)] by black-box dis"""
    ds = BB.tool_dis(main + b'\0' * 4)
    out = []
    for k, l in enumerate(ds):
        if l.op is None:
            raise ValueError('undecodable at %d' % l.offset)
        nxt = ds[k + 1].offset if k + 1 < len(ds) else len(main)
        out.append((k, l.offset, nxt - l.offset, l.text, main[l.offset:nxt]))
        if l.op == 706:
            break
    return out


def assemble_mixed(lines):
    """[(text, captured bytes or None)] -> (bytes, [(text, source, hex, note)]): black box for every line; where the black box does not reproduce the captured bytes of an
    unchanged captured instruction (E21.1) the captured bytes are kept verbatim and the source says so"""
    out, prov = b'', []
    for text, cap in lines:
        try:
            b = BB.tool_asm(text + '\n')
        except BB.BlackBoxError as e:
            b = None
            note = 'black box refused: %s' % e
        if cap is not None and b == cap:
            out += b
            prov.append((text, SRC_BB, b.hex(), 'black box == captured'))
        elif cap is not None:
            out += cap
            prov.append((text, SRC_CAP, cap.hex(), 'black box gives %s (token lost, E21.1)' % (b.hex() if b else '-')))
        else:
            if b is None:
                raise ValueError('new instruction refused by the black box: %s' % text)
            out += b
            prov.append((text, SRC_BB, b.hex(), 'new instruction'))
    return out, prov


def vs_spike(scratch):
    os.makedirs(scratch, exist_ok=True)
    base = blobstore.Store().load()
    log = []
    m0 = base.scenes[SPIKE_BASE_SCENE]
    cap_name = m0['items'][m0['pipelines'][0]['vs_code']]['name']
    cap_rec = base.payload(cap_name)
    pre_b, main_b = s1.split_record(cap_rec)
    items = program_items(main_b)
    # control: the captured record unchanged (the black box cannot rebuild it: its four copies lose their token)
    ctl_lines = [(t, b) for (_, _, _, t, b) in items]
    ctl_main, ctl_prov = assemble_mixed(ctl_lines)
    assert s1.code_record(ctl_main, pre_b) == cap_rec
    own_lines = []
    for (k, _, _, t, b) in items:
        own_lines.append((t, b))
        if k == SPIKE_INSERT_AFTER:
            own_lines += [(x, None) for x in SPIKE_INSERT]
    own_main, own_prov = assemble_mixed(own_lines)
    own_rec = s1.code_record(own_main, pre_b)
    back = [l.text for l in BB.tool_dis(own_main + b'\0' * 4)][:len(own_lines)]
    assert back == [t for t, _ in own_lines], 'black-box dis of the own program is not the listing'
    log.append('captured vertex record %s (%d bytes, scene %s); own record %d bytes (main %d -> %d bytes)' % (cap_name, len(cap_rec), SPIKE_BASE_SCENE, len(own_rec), len(main_b), len(own_main)))
    for nm, prov in (('ctl', ctl_prov), ('own', own_prov)):
        n = {}
        for _, s, _, _ in prov:
            n[s] = n.get(s, 0) + 1
        log.append('%s instruction sources: %s' % (nm, n))
    with open(os.path.join(scratch, 'provenance.tsv'), 'w') as f:
        f.write('set\tindex\tinstruction\tsource\tbytes\tnote\n')
        for nm, prov in ((SPIKE_CTL, ctl_prov), (SPIKE_OWN, own_prov)):
            for i, (t, s, h, note) in enumerate(prov):
                f.write('%s\t%d\t%s\t%s\t%s\t%s\n' % (nm, i, t, s, h, note))
    open(os.path.join(scratch, SPIKE_OWN + '.vs.s'), 'w').write('; s2 vertex spike (OFFLINE): captured r_tri vertex program %s with pos.xy *= pos.z inserted after the lddev\n' % cap_name +
                                                              '\n'.join(t for t, _ in own_lines) + '\n')
    open(os.path.join(scratch, SPIKE_OWN + '.vs.rec.bin'), 'wb').write(own_rec)
    # overlay store, descriptions, refrast
    st = s1.OverlayStore(base)
    descs = {}
    for name, vsn, src, fn, rec, what in ((SPIKE_CTL, 'vs_s2_ctl', VS_CTL_SRC, _vs_ctl, cap_rec, 'control: captured vertex record'),
                                          (SPIKE_OWN, 'vs_s2_zscale', VS_OWN_SRC, _vs_zscale, own_rec, 'own: pos.xy *= pos.z (2 inserted fmul), copies kept verbatim')):
        d = description_vs(SPIKE_BASE_DESC, name, vsn, src, 's2 vertex spike (%s)' % what)
        register_vertex(vsn, src, fn)
        a = substitute_vertex(st, SPIKE_BASE_SCENE, name, d, rec, provenance=what)
        descs[name] = d
        log.append('%s: vertex code item %s (%s), vertex ESL %s (%s), class byte %#x' % (name, a['code'][1], 'same as capture' if a['same_code'] else 'new', a['vs_esl'][1],
                                                                                      'same' if a['same_esl'] else 'new, re-targeted', a['class_byte']))
    props, carried = s1.aliased_props(st)
    b0 = B.build(scenedesc.load(SPIKE_BASE_DESC), base)
    pk0 = pack.make_container(b0, 'gen_rtri')
    res = {}
    for name in (SPIKE_CTL, SPIKE_OWN):
        notes = ['agxgen s2 vertex spike, OFFLINE ONLY (not for hardware: decision D2 of the s2 design). Base gen_rtri (r_tri).',
                 'vertex code: %s' % ('captured record unchanged' if name == SPIKE_CTL else 'captured r_tri program + 2 black-box fmul (pos.xy *= pos.z); the 4 U-destination copies are VERBATIM CAPTURED instructions (the black box loses their token, E21.1)'),
                 'everything else from the capture via the blob store (donor r_tri); vertex ESL re-targeted by its ldshdr site']
        res[name] = s1.make_set(st, props, descs[name], scratch, notes, base=(b0, pk0))
    g0 = pk0.container.to_bytes()
    ctl_b = open(os.path.join(scratch, SPIKE_CTL + '.rpl'), 'rb').read()
    own_b = open(os.path.join(scratch, SPIKE_OWN + '.rpl'), 'rb').read()
    log.append('ctl .rpl == plain gen_rtri build: %s; == ./scratch/agxgen/m2/gen_rtri.rpl: %s' % (ctl_b == g0, ctl_b == open('./scratch/agxgen/m2/gen_rtri.rpl', 'rb').read()))
    nd = sum(1 for a, b in zip(ctl_b, own_b) if a != b) if len(ctl_b) == len(own_b) else None
    log.append('own vs ctl .rpl: %s' % ('%d bytes differ' % nd if nd is not None else 'length %d vs %d' % (len(own_b), len(ctl_b))))
    pixdir = os.path.join(scratch, 'pixel')
    os.makedirs(pixdir, exist_ok=True)
    verdicts = {}
    for name in (SPIKE_CTL, SPIKE_OWN):
        eb, rg, mk, info = m5e.variant(scratch, name)
        for ext, data in (('.exp', eb), ('.rgba', rg), ('.mask', mk)):
            open(os.path.join(pixdir, name + ext), 'wb').write(data)
        verdicts[name] = m5e.pixel_verdict(eb, rg, mk)
    xc = {}
    for a, b in ((SPIKE_CTL, SPIKE_OWN), (SPIKE_OWN, SPIKE_CTL)):
        v = m5e.pixel_verdict(open(os.path.join(pixdir, a + '.exp'), 'rb').read(), open(os.path.join(pixdir, b + '.rgba'), 'rb').read(), open(os.path.join(pixdir, b + '.mask'), 'rb').read())
        xc['%s exp vs %s image' % (a, b)] = (v['status'], v['exact'])
    log.append('pixel self-verdicts %s; cross %s' % ({k: (v['status'], v['exact'], v['edge']) for k, v in verdicts.items()}, xc))
    lit = {}
    for name in (SPIKE_CTL, SPIKE_OWN):
        px = res[name].rgba
        lit[name] = sum(1 for i in range(0, len(px), 4) if px[i:i + 4] != px[0:4])
    log.append('pixels differing from pixel (0,0) (= triangle area incl. edges): %s' % lit)
    open(os.path.join(scratch, 's2_vs_spike.log'), 'w').write('\n'.join(log) + '\n')
    return log


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    if argv and argv[0] == 'build':
        try:
            from . import s2b
        except ImportError:
            import s2b
        return s2b.main(argv[1:])
    ap = argparse.ArgumentParser(prog='s2')
    ap.add_argument('cmd', choices=['vs-spike'])
    ap.add_argument('--scratch', required=True, help='offline output; ./scratch/agxgen is refused')
    a = ap.parse_args(argv)
    if os.path.abspath(a.scratch).startswith('./scratch/agxgen'):
        raise SystemExit('refused: the vertex spike carries verbatim captured instructions (decision D2): offline only')
    for l in vs_spike(a.scratch):
        print(l)
    return 0


if __name__ == '__main__':
    sys.exit(main())
