# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""rbgen.py: the agxgen GENERATOR on the benchmark scenes (secondary result of the rb stream).

    python3 -m tools.agxgen.rbgen --scratch ./scratch/agxgen-scratch-rb/gen [--out ./scratch/agxgen/rb] [scene ...]

For each scene: (1) a scene description (agxgen-scene/1) is written by hand from the capture program tools/agxcap/obcap_render5.h (the way mkscenes.py transcribes the corpus-3 programs): the
description is a copy of the closest corpus-3 description with the parts that differ from the program replaced (names, sizes, shaders, draw); (2) the scene's blob bundle is extracted from its OWN
capture into a scratch copy of the blob store (so the programs are the donor 'own capture': the same rule as the corpus-3 scenes with a unique program); (3) the scoreboard evaluates it
(`scoreboard.evaluate`: build, then the byte-coverage / field / dangling / shifted checks against the capture) and the verdict is GENERATED / DIFF / UNSUPPORTED / ERROR with the reason.
No file under ./scratch/agxgen except <out> is written; the committed store (tools/agxgen/blobs, ./scratch/agxgen/blobs) is read only.
"""
import argparse
import copy
import json
import os
import shutil
import sys

try:
    from . import blobstore as BS, decode as DEC, progprops as PP, rb, scenecache, scenedesc, scoreboard as SB
except ImportError:
    import blobstore as BS, decode as DEC, progprops as PP, rb, scenecache, scenedesc, scoreboard as SB

HERE = os.path.dirname(os.path.abspath(__file__))
TMPL = os.path.join(HERE, 'scenes')
CLEAR = [0x11 / 255.0, 0x22 / 255.0, 0x33 / 255.0, 0x44 / 255.0]       # obcap_render5.h: MTLClearColorMake(0x11 / 255.0, ...)
# MSL of obcap_render5.h build_r5_shaders(), verbatim
SRC = {
    'vs_fsuv': ('vertex VOut vs_fsuv(uint v [[vertex_id]]) { const float2 p[3] = { float2(-1.0f, -1.0f), float2(3.0f, -1.0f), float2(-1.0f, 3.0f) };\n'
                '    VOut o; o.pos = float4(p[v], 0.5f, 1.0f); o.col = float4(0.02f, 0.01f, 0.005f, 0.01f); o.uv = p[v] * 0.5f + float2(0.5f); return o; }'),
    'fs_fillc': 'fragment float4 fs_fillc(VOut in [[stage_in]]) { return in.col; }',
    'fs_heavy32': ('fragment float4 fs_heavy32(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {\n'
                   '    float4 a = float4(0.0f); for (int i = 0; i < 32; i++) { float fi = float(i); a += t.sample(s, in.uv * 3.0f + float2(fi * 0.037f, fi * 0.061f)); } return a * (1.0f / 32.0f); }'),
    'fs_heavy32p': ('fragment float4 fs_heavy32p(float4 p [[position]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {\n'
                    '    float2 uv = p.xy * 0.001f; float4 a = float4(0.0f); for (int i = 0; i < 32; i++) { float fi = float(i); a += t.sample(s, uv * 3.0f + float2(fi * 0.037f, fi * 0.061f)); } return a * (1.0f / 32.0f); }'),
}
# scene -> (template, program kind, per-scene numbers) from RBadd() rows of obcap_render5.h
ROWS = {
    'rb_fill_1080p_ov1': ('fill', 1920, 1080, 1, 0, 0.0), 'rb_fill_1080p_ov4': ('fill', 1920, 1080, 4, 0, 0.0), 'rb_fill_1080p_ov16': ('fill', 1920, 1080, 16, 0, 0.0),
    'rb_fill_4k_ov1': ('fill', 3840, 2160, 1, 0, 0.0), 'rb_fill_4k_ov4': ('fill', 3840, 2160, 4, 0, 0.0), 'rb_fill_4k_ov16': ('fill', 3840, 2160, 16, 0, 0.0),
    'rb_geo_1m_256': ('geo', 256, 256, 1, 1000000, 0.01), 'rb_geo_1m_1080p': ('geo', 1920, 1080, 1, 1000000, 0.003),
    'rb_msaa4_1080p': ('msaa', 1920, 1080, 1, 200000, 0.01), 'rb_heavy_1080p': ('heavy', 1920, 1080, 1, 0, 0.0),
    'rb_dpre_a_1080p': ('dpre_a', 1920, 1080, 1, 2048, 0.1), 'rb_dpre_b_1080p': ('dpre_b', 1920, 1080, 1, 2048, 0.1),
}


def _t(name):
    with open(os.path.join(TMPL, name + '.json')) as f:
        return json.load(f)


def _size(d, w, h):
    """target / texture / viewport sizes of a description"""
    d['targets']['width'], d['targets']['height'] = w, h
    for c in d['targets']['color']:
        c['width'], c['height'] = w, h
        for t in (c['texture'], c.get('resolve')):
            if t:
                t['width'], t['height'] = w, h
    for k in ('depth', 'stencil'):
        x = d['targets'].get(k)
        if x:
            x['width'], x['height'] = w, h
            x['texture']['width'], x['texture']['height'] = w, h
    for r in d['raster_states'].values():
        for v in r['viewports']:
            v['w'], v['h'] = float(w), float(h)


def _shaders(d, vs, fs):
    pre = next(iter(d['shaders'].values()))['prelude']
    d['shaders'] = {}
    for n, stage in ((vs, 'vertex'), (fs, 'fragment')):
        if n:
            d['shaders'][n] = dict(stage=stage, entry=n, source=SRC[n], prelude=pre, language_version='default', fast_math=True)


def describe(name):
    """the scene description dict of benchmark scene `name`"""
    kind, w, h, ov, tris, tsize = ROWS[name]
    prov_src = 'tools/agxcap/obcap_render5.h'
    if kind == 'fill':
        d = _t('r_bl_add')
        _shaders(d, 'vs_fsuv', 'fs_fillc')
        d['pipelines'][0].update(vs='vs_fsuv', fs='fs_fillc')
        dr = d['draws'][0]
        dr.update(vertex_count=3, instance_count=ov, bindings=[])
        d['resources']['buffers'] = []
        d['creation_order'] = ['queue', 'targets', 'pipelines']
    elif kind == 'heavy':
        d = _t('r_tex_repeat')
        _shaders(d, 'vs_fsuv', 'fs_heavy32')
        d['pipelines'][0].update(vs='vs_fsuv', fs='fs_heavy32')
        d['resources']['buffers'] = []
        d['draws'][0].update(vertex_count=3, bindings=[b for b in d['draws'][0]['bindings'] if b['kind'] != 'buffer'])
        d['creation_order'] = ['queue', 'targets', 'buffers', 'pipelines']
    elif kind == 'geo':
        d = _t('r3_geo_1m_256')
        d['draws'][0]['bindings'][0]['data'] = {'f32': [float(__import__('struct').unpack('<f', __import__('struct').pack('<f', tsize))[0])]}
        d['draws'][0]['vertex_count'] = tris * 3
    elif kind == 'msaa':
        d = _t('r3_ms4_resolve')
        g = _t('r3_geo_1m_256')
        d['shaders'] = g['shaders']
        d['pipelines'][0].update(vs='vs_geo', fs='fs_min')
        d['resources']['buffers'] = []
        dr = d['draws'][0]
        dr.update(vertex_count=tris * 3, bindings=copy.deepcopy(g['draws'][0]['bindings']))
        dr['bindings'][0]['data'] = {'f32': [float(__import__('struct').unpack('<f', __import__('struct').pack('<f', tsize))[0])]}
        d['creation_order'] = ['queue', 'targets', 'pipelines']
    elif kind in ('dpre_a', 'dpre_b'):
        # dpre_b is described PARTIALLY (the depth attachment of the shading pass with its Load / DontCare actions, the pre-pass depth not as a setup step, no colour attachment / texture / 32-sample
        # shader): enough for the builder to give its refusal reason, NOT a faithful description; its capture has no counterpart in the store and the verdict is not a generation attempt
        d = _t('r3_d32_only')
        g = _t('r3_geo_1m_256')
        d['shaders'] = {'vs_geo': g['shaders']['vs_geo']}
        d['pipelines'][0].update(vs='vs_geo', fs=None)
        d['resources']['buffers'] = []
        d['draws'] = d['draws'][:1]
        dr = d['draws'][0]
        dr.update(vertex_count=tris * 3, bindings=copy.deepcopy(g['draws'][0]['bindings']))
        dr['bindings'][0]['data'] = {'f32': [float(__import__('struct').unpack('<f', __import__('struct').pack('<f', tsize))[0])]}
        d['creation_order'] = ['queue', 'targets', 'pipelines']
    else:
        raise ValueError('no description for %s (%s)' % (name, kind))
    if kind == 'dpre_b':
        d['targets']['depth'].update(load='load', store='dontcare')
        d['notes'] = ['PARTIAL description (see rbgen.describe): only to obtain the builder\'s refusal reason']
    d['name'] = name
    d['provenance'] = dict(source_file=prov_src, source_line=1, table='RBadd() row in build_r5() of obcap_render5.h', run_function='run_rbench', why=None, gate=None, table_row={},
                           captured_pass='the scene\'s one armed render pass', notes=['derived from the corpus-3 description %s; shaders, sizes, draw and clear from obcap_render5.h' % kind])
    if d['targets'].get('color'):
        for c in d['targets']['color']:
            c['clear'] = CLEAR
    _size(d, w, h)
    d['notes'] = d.get('notes') or []
    return d


def make_store(scratch):
    """a store = the committed one + the bundles of the benchmark scenes, in a scratch payload directory (the committed payloads are copied, never written)"""
    pay = os.path.join(scratch, 'payload')
    if not os.path.isdir(pay):
        shutil.copytree(BS.PAYLOAD_DIR, pay)
    st = BS.Store(pay, BS.MANIFEST_DIR).load()
    return st


def own_props(store, names, scratch):
    """scratch props.json = the committed table + the program-property votes of the benchmark scenes' own captures for keys the table does not have (the values travel with the programs: the
    same status as the corpus-3 votes, progprops.py); returns (path, {scene: number of keys added})"""
    base = PP.Props().data
    rows = []
    for n in names:
        s = scenecache.load(os.path.join(rb.CAPS, n))
        rows.append((n, DEC.decode_pass(s, s.records[0]).submit.user))
    new = PP.extract(rows, store.scenes)
    added = {}
    for g, tab in new.items():
        for k, e in tab.items():
            if k not in base[g]:
                base[g][k] = e
                for sc in e['scenes']:
                    added[sc] = added.get(sc, 0) + 1
    path = os.path.join(scratch, 'props.json')
    with open(path, 'w') as f:
        json.dump(base, f, sort_keys=True, separators=(',', ':'))
    return path, added


def write_gen_set(n, store, sd, out):
    """gen_<scene>.{rpl,crc,exp,txt} next to the capture-derived set <scene> in `out`, and the comparison of the two by the machinery of the earlier generated sets (gensets.one: dangling pointers,
    cmpset byte classes corpus / unreached / wrong / omitted, relocation sites, user block; the capture-derived container plays the proven set). The expected image of a pass does not depend on who
    built the container: the capture-derived .exp (AGXEXP03; pack.write_set can only write AGXEXP02) is copied. Returns the row of gensets.one without its objects"""
    from . import gensets, pack
    gensets.REPLAY['rb'] = out                        # gensets.one finds the 'proven' container as REPLAY[<prefix of the name>]/<name>.rpl
    row = gensets.one(n, n, '', store, out, write=False, name='gen_' + n)
    pk = row.pop('pk', None)
    row.pop('cm', None)
    if pk is None:
        return row
    from . import container as C
    blob = pk.container.to_bytes()
    base = os.path.join(out, 'gen_' + n)
    open(base + '.rpl', 'wb').write(blob)
    open(base + '.crc', 'w').write(C.crc_text(blob))
    shutil.copyfile(os.path.join(out, n + '.exp'), base + '.exp')
    cls = row['classes']
    hdr = ['set gen_%s generated by tools/agxgen (rbgen.py: build.py + pack.make_container) from the description of %s; donor of the blob-store items: %s' % (n, n, row['donor']),
           'expectation: copy of %s.exp (AGXEXP03, the macOS post-pass image: it does not depend on who built the container)' % n,
           'compared with %s.rpl (the capture-derived set): wrong %s, omitted %s, byte classes %s, relocation sites (both / only capture-derived / only generated) %s, user-block fields that differ %s, dangling %d' % (
               n, row['wrong'], row['omitted'], cls, row['sites'], row['user'], len(row['dangling'])), '']
    open(base + '.txt', 'w').write('\n'.join(hdr) + '\n' + pk.container.listing('generated pass gen_%s from donor items of %s' % (n, row['donor'])))
    row['rpl'] = len(blob)
    row.pop('pk', None)
    return {k: v for k, v in row.items() if k in ('name', 'status', 'placement', 'donor', 'classes', 'wrong', 'omitted', 'compared', 'compared_why', 'sites', 'user', 'dangling', 'hold', 'note', 'rpl', 'site_class_counts',
                                                    'sites_unexplained', 'unmatched_proven_nonzero', 'same_vas', 'reached_missing')} | {'dangling': len(row['dangling'])}


def run(names, scratch, gen_out=None):
    """{scene: result dict of scoreboard.evaluate, or dict(status='NO DESCRIPTION', reasons=[..])}"""
    sd = os.path.join(scratch, 'scenes')
    if not os.path.isdir(sd):
        shutil.copytree(TMPL, sd)                       # the corpus-3 descriptions: donors are found through them (blobstore._scene_json)
    store = make_store(scratch)
    old = (SB.SCENES, scenecache.ROOTS['3'], BS.SCENES_DIR, PP.Props.__init__.__defaults__)
    SB.SCENES, scenecache.ROOTS['3'], BS.SCENES_DIR = sd, rb.CAPS, sd
    for n in names:                                     # every description first: a donor is found through its description file
        if n in ROWS:
            with open(os.path.join(sd, n + '.json'), 'w') as f:
                json.dump(describe(n), f, indent=1)
    for n in names:
        if n in ROWS:
            store.add(BS.extract(scenecache.load(os.path.join(rb.CAPS, n))))
    ch = BS.chains()                                    # record chains of the heaps: the committed file has corpus 3 only; the benchmark scenes' own chains are added in memory
    ch_old = dict(ch)
    for n in names:
        if n in ROWS:
            ch[n] = BS.scene_chains(scenecache.load(os.path.join(rb.CAPS, n)))
    ppath, added = own_props(store, [n for n in names if n in ROWS], scratch)
    PP.Props.__init__.__defaults__ = (None, ppath)
    out = {}
    try:
        for n in names:
            try:
                d = describe(n)
            except ValueError as e:
                out[n] = dict(scene=n, status='NO DESCRIPTION', reasons=[str(e)], features=[], n=0, groups={})
                continue
            p = os.path.join(scratch, 'scenes', n + '.json')
            try:
                scenedesc.load(p)                                  # schema validation
                out[n] = SB.evaluate(n, store)
                out[n]['props_added'] = added.get(n, 0)
                if gen_out and out[n]['status'] == 'GENERATED':
                    out[n]['gen'] = write_gen_set(n, store, sd, gen_out)
            except Exception as e:
                out[n] = dict(scene=n, status='ERROR', reasons=['%s: %s' % (type(e).__name__, str(e)[:300])], features=[], n=0, groups={})
    finally:
        SB.SCENES, scenecache.ROOTS['3'], BS.SCENES_DIR, PP.Props.__init__.__defaults__ = old
        ch.clear()
        ch.update(ch_old)
        scenecache.close_all()
    return out


def reason(r):
    if r['status'] == 'GENERATED' and r.get('gen'):
        g = r['gen']
        return 'gen_%s written (%s B); vs the capture-derived set: wrong %s omitted %s classes %s sites %s dangling %s hold %s; own-capture program properties added %s; donor %s' % (
            r['scene'], g.get('rpl'), g.get('wrong'), g.get('omitted'), g.get('classes'), g.get('sites'), g.get('dangling'), g.get('hold') or 'none', r.get('props_added', 0), r.get('donor', ''))
    if r['status'] == 'GENERATED':
        return 'own-capture program properties added: %s; donor %s' % (r.get('props_added', 0), r.get('donor', ''))
    if r['status'] == 'UNSUPPORTED':
        return '%s | %s' % ('; '.join(r['reasons']), ' | '.join(r['features']))
    if r['status'] == 'DIFF':
        return SB.top_reasons(r)
    return '; '.join(r['reasons'])


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument('--scratch', required=True)
    ap.add_argument('--out')
    ap.add_argument('scenes', nargs='*')
    a = ap.parse_args(argv)
    res = run(a.scenes or list(rb.ALL), a.scratch, a.out)
    for n, r in res.items():
        print('%s\t%s\t%s\t%s' % (n, r['status'], r.get('n', ''), reason(r)))
    if a.out:
        keep = {n: {k: v for k, v in r.items() if k in ('scene', 'status', 'reasons', 'features', 'donor', 'props_added', 'gen', 'placement', 'n', 'indep')} for n, r in res.items()}
        with open(os.path.join(a.out, 'generator.json'), 'w') as f:
            json.dump(keep, f, indent=1, sort_keys=True, default=str)
        with open(os.path.join(a.out, 'generator.tsv'), 'w') as f:
            f.write('scene\tstatus\tn_diff_fields\treason\n')
            for n, r in res.items():
                f.write('%s\t%s\t%s\t%s\n' % (n, r['status'], r.get('n', ''), reason(r).replace('\t', ' ')))
    return 0


if __name__ == '__main__':
    sys.exit(main())
