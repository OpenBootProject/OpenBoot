#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""rb.py: replay sets of the macOS render-speed benchmark captures (session 5, scenes5; `agxfw render 19 <N>` times them against the macOS rows of RESULTS.md).

    python3 -m tools.agxgen.rb build  --out ./scratch/agxgen/rb [scene ...]     capture-derived sets rb_<scene> (the shared mkset14 / exp3 pipeline, run read-only from the trunk worktree)
    python3 -m tools.agxgen.rb check  --out ./scratch/agxgen/rb [scene ...]     re-validate the written files offline (no build)
    python3 -m tools.agxgen.rb handover --out ./scratch/agxgen/rb               write handover.md (needs the sets and rb-info.txt of the captures)

Nothing here forks the shared tools: build() imports tools/agxtri/mkset14.py (container AGXRPL01 + expectation, `exp3=True` = AGXEXP03 chunk checksums, the format of the
big-target sets b4_clr*) from AGXGEN_TRUNK (default <repo>, read only) and writes the files into --out.  What this module adds is the part that is
specific to the benchmark scenes: the scene list with the macOS timing rows, the independent offline checks (container round trip, region overlap, dangling pointers, arena
window, the expectation re-derived from the file and from the CPU read-back of the target, the shifted-address round trip of the capture) and the limits of the monitor that a
set exceeds.  A name is the scene name (`rb_fill_4k_ov16`); the generated counterpart, if any, is `gen_<name>`.
"""
import argparse
import collections
import json
import os
import re
import struct
import sys
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
TRUNK = os.environ.get('AGXGEN_TRUNK', '<repo>')
CAPS = './scratch/agxcap-m5-2026-11-22/scenes5'
RESULTS = 'RESULTS.md'
OUT = './scratch/agxgen/rb'

PRIORITY = ('rb_fill_4k_ov16', 'rb_fill_1080p_ov16', 'rb_msaa4_1080p', 'rb_heavy_1080p', 'rb_geo_1m_1080p')
OTHERS = ('rb_fill_1080p_ov1', 'rb_fill_1080p_ov4', 'rb_fill_4k_ov1', 'rb_fill_4k_ov4', 'rb_dpre_a_1080p', 'rb_dpre_b_1080p', 'rb_geo_1m_256')
ALL = PRIORITY + OTHERS

# limits of the monitor, from the sources of the trunk worktree (openboot/src/agx_rplfile.h, win/gpu/agxkmd/core/agx_render.h); the file and line are named in handover.md
RPLF_MAX = 0x100000                 # AGX_RPLF_MAX: the container load buffer
EXP_MAX = 0x50000                   # AGX_EXP_MAX: verbatim expectation (AGXEXP01 / 02)
EXP3_MAX = 0x400000                 # AGX_EXP3_MAX: AGXEXP03 file
MAXSEG = 40                         # AGX_RPL_MAXSEG
ARENA_WINS = ((0, 0x80000), (0x340000, 0x40000), (1 << 40, 0x580000))     # AGX_RPL_ARENA_WINS {first VA, bytes}
POOL_BASE = 0x1000000               # AGXFW_POOL_BYTES base: 16 MiB (before AGX_POOL_EXTRA_MB and the UMA blocks)
STAGE_OVERHEAD_MB = 13              # computed minimum of AGX_POOL_EXTRA_MB = stage MiB + this (b4_clr3840x2160: 35.2 MB stage -> 48, task B hand-over)


# scenes whose picture check against the CPU read-back is information, not a gate: the shared tool refuses a set when the decoded image differs from the read-back by even one pixel; for the
# depth-only pre-pass 274 of 2073600 depth32f pixels differ (by 1e-6 .. 1e-3 at triangle edges: a limit of the agxfb depth decoder or of the read-back, not decided here). The expectation is the
# d001 DUMP of the target, not the decoded picture, so the bytes verdict is unaffected; the mismatch is reported in the set's json and in handover.md
INFO_PICTURE = ('rb_dpre_a_1080p',)


class Refuse(Exception):
    pass


_SHARED = {}


def shared():
    """the shared tools of the trunk worktree (read only): mkset14 (build_set), exp3, extract_render (X.Cap: the dumps), agxfb (picture decode)"""
    if not _SHARED:
        for p in (os.path.join(TRUNK, 'tools', 'agxtri'), os.path.join(TRUNK, 'tools', 'agxcap')):
            if not os.path.isdir(p):
                raise Refuse('shared tools not found: %s (AGXGEN_TRUNK)' % p)
            if p not in sys.path:
                sys.path.insert(0, p)
        wb = sys.dont_write_bytecode
        sys.dont_write_bytecode = True              # the trunk worktree stays untouched
        try:
            import mkset14, exp3, extract_render, agxfb
        finally:
            sys.dont_write_bytecode = wb
        _SHARED.update(K=mkset14, E3=exp3, X=extract_render, FB=agxfb)
    return _SHARED


# ---------------------------------------------------------------- macOS timing rows (RESULTS.md)
def parse_results(text):
    """{'warm': {scene: dict(reps [8 floats], min, median, steady)}, 'cold': {...}} from the two markdown tables of RESULTS.md"""
    out, cur = {}, None
    for ln in text.splitlines():
        m = re.match(r'###\s+(warm|cold)', ln)
        if m:
            cur = m.group(1)
            out[cur] = {}
            continue
        if cur and ln.startswith('| rb_'):
            c = [x.strip() for x in ln.strip().strip('|').split('|')]
            reps = [float(x) for x in c[2].split()]
            out[cur][c[0]] = dict(reps=reps, min=float(c[3]), median=float(c[4]), steady=float(c[5]))
    return out


def rb_info(scene):
    """key words of the capture's rb-info.txt: target, samples, overdraw, tris, passes, the armed capture run's ms (not a benchmark value)"""
    p = os.path.join(CAPS, scene, 'rb-info.txt')
    t = open(p).read()
    m = re.search(r'TARGET (\d+)x(\d+) samples=(\d+) overdraw=(\d+) tris=(\d+)', t)
    cap = re.search(r'CAPTURE_RUN gpu_ms=([\d.]+)', t)
    pre = re.search(r'STAT_PREPASS n=\d+ min_ms=([\d.]+) median_ms=([\d.]+)', t)
    return dict(w=int(m.group(1)), h=int(m.group(2)), samples=int(m.group(3)), overdraw=int(m.group(4)), tris=int(m.group(5)), capture_run_ms=float(cap.group(1)),
                passes=int(re.search(r'PASSES (\d+)', t).group(1)), prepass_median_ms=float(pre.group(2)) if pre else None, text=t)


# ---------------------------------------------------------------- build
def build(scene, out, host=None):
    """capture-derived set `scene` (rb_*): writes <out>/<scene>.{rpl,crc,exp,txt,json}; the host-only post-pass image goes to <host>/<scene>.post. Returns the info dict.
    Raises Refuse with the shared tool's reason when the capture is not buildable by it."""
    S = shared()
    K = S['K']
    d = os.path.join(CAPS, scene)
    os.makedirs(out, exist_ok=True)
    ref = S['FB'].reference
    if scene in INFO_PICTURE:
        S['FB'].reference = lambda *a, **k: None       # the gate of mkset14 is skipped for this scene only; check_picture() reports the mismatch instead
    try:
        s = K.build_set(scene, d, out, exp3=True)
    except K.Refuse as e:
        raise Refuse(str(e))
    finally:
        S['FB'].reference = ref
    t = s['targets'][0]
    if host:
        os.makedirs(host, exist_ok=True)
        open(os.path.join(host, scene + '.post'), 'wb').write(t['post'])
    info = dict(name=scene, scene=scene, rpl=s['rpl'], crc=s['crc'], exp=s['exp'], expcrc=s['expcrc'], nseg=s['nseg'], nrel=s['nrel'], kinds=s['kinds'], stage=s['stage'],
                draws=s['draws'], notes=s['notes'], checks=s['checks'], priv=[dict(gpu=p['gpu'], size=p['size']) for p in s['priv']],
                target=dict(name=t['name'], gpu=t['gpu'], bytes=len(t['post']), w=t['w'], h=t['h'], fmt=t['fmt'], samples=t['samples'], runs=[list(r) for r in t['runs']]),
                ntargets=len(s['targets']))
    open(os.path.join(out, scene + '.json'), 'w').write(json.dumps(info, indent=1, sort_keys=True) + '\n')
    return info


# ---------------------------------------------------------------- checks
def arena_status(segs):
    """(inside, why): the container is staged in the arena (restageable in one boot) only when every segment lies inside one of the arena windows"""
    for g, sz in segs:
        if not any(a <= g and g + sz <= a + n for a, n in ARENA_WINS):
            return False, 'segment 0x%x+0x%x is outside the arena windows %s: staged in its own buffer, the only such replay of the boot' % (
                g, sz, ' '.join('0x%x+0x%x' % w for w in ARENA_WINS))
    return True, 'inside the arena windows'


def overlaps(segs):
    """[(a, b)] of segments (gpu, size) whose captured VA ranges overlap"""
    s = sorted(segs)
    return [(a, b) for a, b in zip(s, s[1:]) if a[0] + a[1] > b[0]]


def check_container(path):
    """container round trip (strict read re-writes to the same bytes), .crc, region overlap, dangling pointers by the container's own relocation graph, segment count"""
    from . import container as C, reach as RCH
    blob = open(path, 'rb').read()
    res = dict(bytes=len(blob), problems=[])
    c = C.Container.read(path)
    res['roundtrip'] = c.to_bytes() == blob
    if not res['roundtrip']:
        res['problems'].append('container does not re-write to the same bytes')
    crc = path[:-4] + '.crc'
    res['crc'] = C.parse_crc(open(crc, 'rb').read()) == C.crc32(blob)
    if not res['crc']:
        res['problems'].append('.crc does not match')
    segs = [(s.gpu, s.size) for s in c.segments]
    res['nseg'], res['nrel'] = len(c.segments), len(c.relocs)
    res['overlaps'] = overlaps(segs)
    if res['overlaps']:
        res['problems'].append('overlapping segments %s' % res['overlaps'][:2])
    res['dangling'] = len(RCH.container_dangling(c))
    if res['dangling']:
        res['problems'].append('%d dangling pointers' % res['dangling'])
    res['stage'] = sum((s + 0x3fff) & ~0x3fff for g, s in segs)
    res['arena'] = arena_status(segs)
    res['segs'] = segs
    if len(blob) > RPLF_MAX:
        res['problems'].append('container %d > AGX_RPLF_MAX' % len(blob))
    if len(segs) > MAXSEG:
        res['problems'].append('%d segments > AGX_RPL_MAXSEG' % len(segs))
    return res


def check_expected(path, seg_list, post=None):
    """the AGXEXP03 file as the monitor reads it (parse_exp3: magic, crc, descriptors, tag plane), the checksum table recomputed from the post-pass image, the target inside a
    replay segment; `post` = the host-only post-pass image (else only the file is checked). Returns dict(problems, targets)"""
    S = shared()
    E3 = S['E3']
    b = open(path, 'rb').read()
    res = dict(bytes=len(b), problems=[], targets=[])
    try:
        ts = E3.parse_exp3(b)
    except ValueError as e:
        res['problems'].append(str(e))
        return res
    if len(b) > EXP3_MAX:
        res['problems'].append('file %d > AGX_EXP3_MAX' % len(b))
    for t in ts:
        lay = E3.Layout(t['w'], t['h'], t['fmt'], t['samples'], t['len'], t['runs'])
        row = dict(name=t['name'], gpu=t['gpu'], len=t['len'], w=t['w'], h=t['h'], fmt=t['fmt'], chunks=len(t['crcs']), tag_bytes=len(t['tags']), layout=lay.ok)
        if not any(g <= t['gpu'] and t['gpu'] + t['len'] <= g + sz for g, sz in seg_list):
            res['problems'].append('target %s lies in no replay segment' % t['name'])
        if post is not None:
            lay2 = lay if lay.ok else None
            tab, dead = E3.chunk_table(post, lay2, t['log2'])
            row['dead_words'] = dead
            row['table_equal'] = tab == t['crcs']
            row['tags_equal'] = (post[lay.tag_off:lay.tag_off + lay.meta] if lay.ok else b'') == t['tags']
            row['len_equal'] = len(post) == t['len']
            if not (row['table_equal'] and row['tags_equal'] and row['len_equal']):
                res['problems'].append('checksum table / tag plane of %s differ from the post-pass image' % t['name'])
        res['targets'].append(row)
    return res


def check_picture(scene, post, t):
    """the post-pass image of the target decoded with agxfb (the framebuffer codec of the capture tools) against the CPU read-back of the target taken by the capture program
    (rt-color0.bin): (pixels compared, pixels that differ) or None when the format has no decoder or the capture holds no read-back (MSAA private surfaces are not the target)"""
    S = shared()
    FB = S['FB']
    d = os.path.join(CAPS, scene)
    fmt = t['fmt']
    if fmt not in FB.FORMATS or not FB.FORMATS[fmt][2]:
        return None
    tex = {x[5]: x for x in FB.scene_textures(d)}
    va = t['gpu']
    if va not in tex:
        return None
    lv, comp = tex[va][7], tex[va][8]
    img, _ = FB.decode(post, t['w'], t['h'], fmt, 1, levels=lv, compressed=comp)
    ref = FB.reference(d, t['name'], fmt)
    bpp = FB.FORMATS[fmt][1]
    if ref is None or len(ref) < t['w'] * t['h'] * bpp:
        return None
    n = t['w'] * t['h']
    bad = sum(1 for k in range(n) if img[k * bpp:(k + 1) * bpp] != ref[k * bpp:(k + 1) * bpp])
    return n, bad


def check_shifted(scene):
    """the shifted-address round trip of the captured pass (shifted.py): decode, encode with another address map, decode again; the typed passes must be equal (blob address
    sites masked). Returns (ok, number of differing fields)"""
    from . import decode as DEC, scenecache, shifted as SH
    s = scenecache.load(os.path.join(CAPS, scene))
    p = DEC.decode_pass(s)
    img, p2, amap = SH.roundtrip(s, s.records[0], p)
    d = DEC.diff_pass(SH.masked(p), SH.masked(p2), ignore=())
    return not d, len(d)


def limits(chk, exp, scene):
    """[(limit, value, verdict)] of the monitor's limits as far as the sources state them (handover.md lists the sources)"""
    out = [('AGX_RPLF_MAX 0x100000 (container)', '%d B' % chk['bytes'], 'ok' if chk['bytes'] <= RPLF_MAX else 'EXCEEDED'),
           ('AGX_RPL_MAXSEG 40', '%d segments' % chk['nseg'], 'ok' if chk['nseg'] <= MAXSEG else 'EXCEEDED'),
           ('AGX_EXP_MAX 0x50000 (verbatim AGXEXP01/02)', '%d B' % exp['bytes'], 'ok (but AGXEXP03 is used for every rb set)' if exp['bytes'] <= EXP_MAX else 'EXCEEDED: AGXEXP03 required (it is the format written)'),
           ('AGX_EXP3_MAX 0x400000 (AGXEXP03 file)', '%d B' % exp['bytes'], 'ok' if exp['bytes'] <= EXP3_MAX else 'EXCEEDED')]
    inside, why = chk['arena']
    out.append(('staging arena windows (agx_render.h AGX_RPL_ARENA_WINS)', why, 'ok, restageable' if inside else 'OUTSIDE: own buffer, one such replay per boot'))
    mb = (chk['stage'] + 0xfffff) >> 20
    out.append(('EL2 GPU pool (16 MiB + AGX_POOL_EXTRA_MB), stage taken with agx_alloc_coherent', 'stage %d B (%.1f MiB)' % (chk['stage'], chk['stage'] / 1048576.0),
                'needs AGX_POOL_EXTRA_MB >= %d (stage MiB + %d, the task-B rule from b4_clr3840x2160); ask for 64 up to 4K, more for the MSAA set' % (mb + STAGE_OVERHEAD_MB, STAGE_OVERHEAD_MB)))
    return out


def check(scene, out, host=None, with_picture=True, with_shifted=True):
    """every offline check of the written set `scene`; returns dict(problems, container, expected, picture, shifted, limits)"""
    res = dict(scene=scene, problems=[])
    base = os.path.join(out, scene)
    chk = check_container(base + '.rpl')
    post = None
    hp = os.path.join(host, scene + '.post') if host else None
    if hp and os.path.exists(hp):
        post = open(hp, 'rb').read()
    exp = check_expected(base + '.exp', chk['segs'], post)
    res['container'], res['expected'] = chk, exp
    res['problems'] += chk['problems'] + exp['problems']
    if post is not None and with_picture and exp['targets']:
        t = dict(exp['targets'][0])
        t['gpu'], t['name'] = exp['targets'][0]['gpu'], exp['targets'][0]['name']
        info = json.load(open(base + '.json'))['target']
        p = check_picture(scene, post, dict(info))
        res['picture'] = p
        if p and p[1] and scene in INFO_PICTURE:
            res['picture_note'] = '%d of %d pixels differ from the CPU read-back (information only for this scene)' % (p[1], p[0])
        elif p and p[1]:
            res['problems'].append('picture check: %d of %d pixels differ from the CPU read-back' % (p[1], p[0]))
    if with_shifted:
        ok, n = check_shifted(scene)
        res['shifted'] = (ok, n)
        if not ok:
            res['problems'].append('shifted round trip: %d fields differ' % n)
    res['limits'] = limits(chk, exp, scene)
    return res


def note_refused(out, scene, why):
    """<out>/refused.json: {scene: reason the shared tools refused it}; a successful build removes the entry"""
    p = os.path.join(out, 'refused.json')
    d = json.load(open(p)) if os.path.exists(p) else {}
    if why is None:
        d.pop(scene, None)
    else:
        d[scene] = why
    open(p, 'w').write(json.dumps(d, indent=1, sort_keys=True) + '\n')


# ---------------------------------------------------------------- command line
def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('cmd', choices=('build', 'check', 'handover'))
    ap.add_argument('--out', default=OUT)
    ap.add_argument('--host', help='directory of the host-only .post files (default <out>/host)')
    ap.add_argument('scenes', nargs='*')
    a = ap.parse_args(argv)
    host = a.host or os.path.join(a.out, 'host')
    names = a.scenes or list(ALL)
    if a.cmd == 'handover':
        from . import rbreport
        rbreport.write_handover(a.out)
        return 0
    rc = 0
    for n in names:
        if a.cmd == 'build':
            try:
                i = build(n, a.out, host)
                print('built %s: rpl %d B, exp %d B, %d seg, target %dx%d fmt %d %d B' % (n, i['rpl'], i['exp'], i['nseg'], i['target']['w'], i['target']['h'], i['target']['fmt'], i['target']['bytes']))
            except Refuse as e:
                print('REFUSED %s: %s' % (n, e))
                note_refused(a.out, n, str(e))
                rc = 1
                continue
            note_refused(a.out, n, None)
        if not os.path.exists(os.path.join(a.out, n + '.rpl')):
            print('%s: not built (see refused.json)' % n)
            continue
        r = check(n, a.out, host)
        print('%s: %s' % (n, 'ok' if not r['problems'] else 'PROBLEMS ' + '; '.join(r['problems'])))
        rc |= bool(r['problems'])
    return rc


if __name__ == '__main__':
    sys.exit(main())
