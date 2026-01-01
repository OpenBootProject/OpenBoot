#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxoracle: Apple's own G17X (M5 Pro / Max GPU) compiled shader code on demand, without booting the M5 into macOS.

The M1 Mac (macOS 26.5) carries the G17X backend compiler (AGXMetalG17X / AGXCompilerCore).  A shim in the M1 process makes the Metal device report
the G17X target (CPU subtype 355), so MTLCompilerService compiles MSL -> AIR -> G17X machine code; the result is serialized as an MTLBinaryArchive
(pipelines.metallib), the same container the M5 gapkit captures contain. .

  agxoracle.py msl FILE.metal --kernel NAME [--fast|--no-fast] [--lang 3.1] -o OUT      compute pipeline
  agxoracle.py msl FILE.metal --vertex V --fragment F --color RGBA8Unorm [--depth Depth32Float] [--vattr 0=float4 ...] -o OUT
  agxoracle.py hlsl FILE.hlsl --stage cs|vs|ps --entry NAME [-I DIR] -o OUT                dxc -spirv + SPIRV-Cross, then as msl
  agxoracle.py corpus MANIFEST.tsv --out DIR [--only SUBSTR] [--limit N]                   the coverage corpus (one scene dir per shader)
  agxoracle.py scenes OUT_DIR MANIFEST.tsv DEST                                            gpudb corpus O layout (DEST/scenesO/o_<shader>/)
  agxoracle.py proof SCENES_G_DIR --out DIR                                                every gapkit case under the shim vs the M5 captures
  agxoracle.py compare OUT_DIR CAPTURE_DIR                                                 __text of every program: oracle vs M5 capture
Each job leaves OUT/<name>/{pipelines.metallib, result.json, src.msl, text-N.bin, pipelines.dis} ; pipelines.dis is the agx3 decode of the code.
env: AGXORACLE_HOST (M1, default 192.0.2.1), AGXORACLE_DXC, AGXORACLE_SPIRVCROSS, AGXORACLE_DISMETALLIB.
"""
import argparse, glob, hashlib, json, os, re, shutil, struct, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
HOST = os.environ.get('AGXORACLE_HOST', '192.0.2.1')
RDIR = 'agxoracle'                                   # ~/agxoracle on the M1: the only place the oracle touches there
DXC = os.environ.get('AGXORACLE_DXC', './scratch/agxdxil-build/dl-dxc/bin/dxc')
SPIRVCROSS = os.environ.get('AGXORACLE_SPIRVCROSS', './scratch/agxoracle-bin/spirv-cross')
SPIRVCROSS_SRC = os.environ.get('AGXORACLE_SPIRVCROSS_SRC', './scratch/agxdxil-build/src-dxil-spirv/third_party/SPIRV-Cross')
DISMETALLIB = os.environ.get('AGXORACLE_DISMETALLIB', './scratch/agx-capgc-wt/tools/agx3c/capg/dismetallib.py')
DISPY = os.environ.get('AGXORACLE_DISPY', './scratch/agxmetal-g17x/emu/uv/bin/python')   # python with unicorn (the agx3 decoder needs it)
TARGET_SUBTYPE = 355                                  # G17X, the Apple M5 Pro / Max GPU (CPU subtype of the captured programs)


# ------------------------------------------------------------------ the M1
def ssh(cmd, **kw):
    return subprocess.run(['ssh', '-o', 'BatchMode=yes', '-o', 'ConnectTimeout=15', HOST, cmd], capture_output=True, text=True, **kw)

def ensure_host():
    """Build oracle_host on the M1 when the sources there differ from ours (clang from the command line tools; no sudo)."""
    srcs = ['oracle_host.m', 'oracle_interpose.m']
    h = hashlib.sha256(b''.join(open(os.path.join(HERE, s), 'rb').read() for s in srcs)).hexdigest()[:16]
    r = ssh('cat %s/.built 2>/dev/null' % RDIR)
    if r.stdout.strip() == h:
        return
    subprocess.run(['ssh', '-o', 'BatchMode=yes', HOST, 'mkdir -p %s' % RDIR], check=True)
    subprocess.run(['scp', '-q'] + [os.path.join(HERE, s) for s in srcs] + ['%s:%s/' % (HOST, RDIR)], check=True)
    r = ssh('cd %s && clang -arch arm64 -fobjc-arc -O1 -o oracle_host oracle_host.m -framework Foundation -framework Metal 2>&1 && '
            'clang -arch arm64 -fobjc-arc -dynamiclib -o oracle_interpose.dylib oracle_interpose.m -framework Foundation -framework Metal 2>&1 && echo %s > .built' % (RDIR, h))
    if r.returncode:
        sys.exit('building oracle_host on the M1 failed:\n' + r.stdout + r.stderr)

def run_jobs(jobs, files, outdir):
    """jobs: list of dicts for jobs.json; files: {relative name: text}.  Returns {job name: result dict}; fills outdir/<job>/."""
    ensure_host()
    run = 'run-%d' % os.getpid()
    with tempfile.TemporaryDirectory() as tmp:
        jd = os.path.join(tmp, 'job'); os.makedirs(jd)
        for n, t in files.items():
            open(os.path.join(jd, n), 'w').write(t)
        json.dump(jobs, open(os.path.join(jd, 'jobs.json'), 'w'))
        subprocess.run(['scp', '-q', '-r', jd, '%s:%s/%s' % (HOST, RDIR, run)], check=True)
        r = ssh('cd %s && mkdir -p %s-out && MTL_SHADER_CACHE_SIZE=0 ./oracle_host %s %s-out' % (RDIR, run, run, run))
        os.makedirs(outdir, exist_ok=True)
        subprocess.run(['scp', '-q', '-r', '%s:%s/%s-out/.' % (HOST, RDIR, run), outdir], check=True)
        ssh('cd %s && rm -rf %s %s-out' % (RDIR, run, run))
    sys.stderr.write(r.stderr[-400:])
    res = {}
    for j in jobs:
        d = os.path.join(outdir, j['name'])
        try:
            res[j['name']] = json.load(open(os.path.join(d, 'result.json')))
        except Exception:
            res[j['name']] = {'ok': False, 'error': 'no result (host crashed?)'}
        if j['msl'] in files:
            open(os.path.join(d, 'src.msl'), 'w').write(files[j['msl']])
    return res


# ------------------------------------------------------------------ metallib
def programs(d):
    """[(offset, cpu subtype, filetype, __text bytes or None)] of every Mach-O in a metallib / binary archive."""
    out, k = [], 0
    while True:
        k = d.find(b'\xcf\xfa\xed\xfe', k)
        if k < 0:
            break
        try:
            cpu, sub, ft = struct.unpack_from('<III', d, k + 4)
            ncmds = struct.unpack_from('<I', d, k + 16)[0]
            p, txt = k + 32, None
            for _ in range(ncmds):
                cmd, sz = struct.unpack_from('<II', d, p)
                if cmd == 0x19:
                    nsec = struct.unpack_from('<I', d, p + 64)[0]; q = p + 72
                    for _ in range(nsec):
                        sn = d[q:q + 16].rstrip(b'\0'); size, off = struct.unpack_from('<QI', d, q + 40)
                        if sn == b'__text':
                            txt = d[k + off:k + off + size]
                        q += 80
                p += sz
            out.append((k, sub, ft, txt))
        except Exception:
            pass
        k += 4
    return out

def post(outdir, names):
    """Per scene: text-N.bin (the code of each program) and pipelines.dis (agx3 decode)."""
    for n in names:
        f = os.path.join(outdir, n, 'pipelines.metallib')
        if not os.path.exists(f):
            continue
        d = open(f, 'rb').read(); i = 0
        for k, sub, ft, txt in programs(d):
            if txt:
                open(os.path.join(outdir, n, 'text-%d.bin' % i), 'wb').write(txt); i += 1
        if os.path.exists(DISMETALLIB):
            r = subprocess.run([DISPY if os.path.exists(DISPY) else sys.executable, DISMETALLIB, f], capture_output=True, text=True)
            open(os.path.join(outdir, n, 'pipelines.dis'), 'w').write(r.stdout + (('\n# stderr\n' + r.stderr) if r.returncode else ''))


# ------------------------------------------------------------------ MSL front end
ENTRY = re.compile(r'^(vertex|fragment|kernel)\s+[\w:<>]+\s+(\w+)\s*\(', re.M)
def entries(msl):
    return [(m.group(1), m.group(2)) for m in ENTRY.finditer(msl)]

def struct_members(msl, tyname):
    m = re.search(r'struct\s+%s\s*\{(.*?)\};' % re.escape(tyname), msl, re.S)
    if not m:
        return []
    return re.findall(r'^\s*([\w:<>]+)\s+(\w+)\s*(?:\[\d+\])?\s*\[\[([^\]]+)\]\]', m.group(1), re.M)

def entry_in_struct(msl, fn):
    m = re.search(r'\b%s\s*\(\s*(\w+)\s+\w+\s*\[\[stage_in\]\]' % re.escape(fn), msl)
    return m.group(1) if m else None

def entry_out_struct(msl, fn):
    m = re.search(r'\b(\w+)\s+%s\s*\(' % re.escape(fn), msl)
    return m.group(1) if m and m.group(1) not in ('void', 'vertex', 'fragment', 'kernel') else None

# render target format guessed from a fragment output type (the HLSL says nothing about it): as many components as the shader writes, 8-bit unorm for float4
COLOR_FMT = {'float': 'R32Float', 'float2': 'RG32Float', 'float3': 'RG11B10Float', 'float4': 'RGBA8Unorm', 'half': 'R16Float', 'half2': 'RG16Float', 'half3': 'RG11B10Float', 'half4': 'RGBA16Float',
             'uint': 'R32Uint', 'uint2': 'RG32Uint', 'uint4': 'RGBA32Uint', 'int': 'R32Sint', 'int2': 'RG32Sint', 'int4': 'RGBA32Sint'}

def render_pipeline_for(msl, kind, fn, default_color='RGBA8Unorm', depth='Depth32Float'):
    """Return (extra MSL text, pipeline dict) for a lone vertex or fragment function: the missing stage is generated.
    vs: dummy fragment function; vertex inputs from [[attribute(N)]] members.  ps: dummy vertex function with the matching [[user(...)]] outputs;
    colour formats from the [[color(N)]] outputs, depth when the shader writes depth."""
    extra, pipe = '', {'kind': 'render'}
    if kind == 'vertex':
        pipe['vertex'] = fn
        ins = entry_in_struct(msl, fn)
        pipe['vattrs'] = [{'i': int(re.search(r'attribute\((\d+)\)', a).group(1)), 'fmt': t} for t, nme, a in struct_members(msl, ins) if 'attribute(' in a] if ins else []
        extra = '\nfragment float4 ao_dummy_fs() { return float4(0.0); }\n'      # Metal wants a fragment function (or a void vertex function) for a pipeline
        pipe['fragment'], pipe['colors'] = 'ao_dummy_fs', [default_color]
        return extra, pipe
    ins = entry_in_struct(msl, fn)
    members = [(t, n, a) for t, n, a in struct_members(msl, ins) if 'user(' in a or 'position' in a] if ins else []
    users = [(t, n, a) for t, n, a in members if 'user(' in a]
    outs = struct_members(msl, entry_out_struct(msl, fn)) if entry_out_struct(msl, fn) else []
    cols = {}
    for t, n, a in outs:
        m = re.match(r'color\((\d+)', a)
        if m:
            cols[int(m.group(1))] = COLOR_FMT.get(t, default_color)
    pipe['colors'] = [cols.get(i, 'Invalid') for i in range(max(cols) + 1)] if cols else []
    if any('depth' in a for t, n, a in outs):
        pipe['depth'] = depth
    body = ''.join('  float4 %s [[user(%s)]];\n' % (n, re.search(r'user\(([^)]*)\)', a).group(1)) for t, n, a in users)
    # fragment inputs that are not float4: declare with the same type as the fragment says
    body = ''.join('  %s %s [[user(%s)]];\n' % (t, n, re.search(r'user\(([^)]*)\)', a).group(1)) for t, n, a in users)
    extra = '\nstruct ao_vs_out {\n  float4 ao_pos [[position]];\n%s};\nvertex ao_vs_out ao_dummy_vs(uint ao_vid [[vertex_id]]) {\n  ao_vs_out o = {};\n  o.ao_pos = float4(float(ao_vid & 1u), float(ao_vid >> 1), 0.0, 1.0);\n  return o;\n}\n' % body
    pipe['vertex'], pipe['fragment'] = 'ao_dummy_vs', fn
    return extra, pipe

def make_job(name, msl, pipelines, fast=True, lang='2.3'):
    return {'name': name, 'msl': name + '.msl', 'fast': fast, 'lang': lang, 'pipelines': pipelines}


# ------------------------------------------------------------------ HLSL front end
def ensure_spirvcross():
    if os.path.exists(SPIRVCROSS):
        return
    os.makedirs(os.path.dirname(SPIRVCROSS), exist_ok=True)
    s = SPIRVCROSS_SRC
    srcs = ['main', 'spirv_cfg', 'spirv_cross', 'spirv_cross_parsed_ir', 'spirv_cross_util', 'spirv_glsl', 'spirv_hlsl', 'spirv_msl', 'spirv_parser', 'spirv_reflect', 'spirv_cpp']
    r = subprocess.run(['g++', '-O1', '-std=c++17', '-I' + s] + ['%s/%s.cpp' % (s, x) for x in srcs] + ['-o', SPIRVCROSS], capture_output=True, text=True)
    if r.returncode:
        sys.exit('building SPIRV-Cross failed:\n' + r.stderr[-1500:])

def hlsl_to_msl(path, stage, entry, incs=(), hv='2021', decoration_binding=False):
    """dxc -spirv (same flags as gpubench's build-shaders.cmd) then SPIRV-Cross (gpubench's MSL version; resource indices auto-assigned per class unless decoration_binding: HLSL t0 and u0 share binding 0).  Returns (msl text or None, error text)."""
    ensure_spirvcross()
    with tempfile.TemporaryDirectory() as tmp:
        spv = os.path.join(tmp, 'x.spv')
        # -fvk-*-shift: HLSL b0 / t0 / u0 / s0 would all become binding 0 (SPIRV-Cross then aliases them); give each class its own range
        cmd = [DXC, '-nologo', '-spirv', '-fspv-target-env=vulkan1.1', '-fvk-t-shift', '64', 'all', '-fvk-u-shift', '128', 'all', '-fvk-s-shift', '192', 'all',
               '-T', stage + '_6_0', '-E', entry, '-HV', hv, '-Fo', spv] + sum([['-I', i] for i in incs], []) + [path]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode:
            return None, 'dxc: ' + (r.stderr or r.stdout)[-600:]
        sc = {'vs': 'vert', 'ps': 'frag', 'cs': 'comp'}[stage]
        r = subprocess.run([SPIRVCROSS, '--msl', '--msl-version', '20300'] + (['--msl-decoration-binding'] if decoration_binding else []) + ['--entry', entry, '--stage', sc, '--output', os.path.join(tmp, 'x.msl'), spv],
                           capture_output=True, text=True)
        if r.returncode:
            return None, 'spirv-cross: ' + (r.stderr or r.stdout)[-600:]
        return open(os.path.join(tmp, 'x.msl')).read(), ''

def job_from_msl(name, msl, stage, fast=True):
    ent = entries(msl)
    if not ent:
        return None, 'no entry point in the MSL'
    kind, fn = ent[-1]
    if stage == 'cs' or kind == 'kernel':
        return make_job(name, msl, [{'kind': 'compute', 'function': fn}], fast), msl
    extra, pipe = render_pipeline_for(msl, kind, fn)
    return make_job(name, msl + extra, [pipe], fast), msl + extra


# ------------------------------------------------------------------ commands
def cmd_msl(a):
    msl = open(a.file).read()
    if a.kernel:
        pipes = [{'kind': 'compute', 'function': k} for k in a.kernel]
    else:
        pipes = [{'kind': 'render', 'vertex': a.vertex, 'colors': a.color or [], 'vattrs': [{'i': int(x.split('=')[0]), 'fmt': x.split('=')[1]} for x in (a.vattr or [])]}]
        if a.fragment:
            pipes[0]['fragment'] = a.fragment
        if a.depth:
            pipes[0]['depth'] = a.depth
    name = os.path.splitext(os.path.basename(a.file))[0]
    job = make_job(name, msl, pipes, a.fast, a.lang)
    res = run_jobs([job], {job['msl']: msl}, a.out)
    post(a.out, res)
    report(res, a.out)

def cmd_hlsl(a):
    msl, err = hlsl_to_msl(a.file, a.stage, a.entry, a.I or [os.path.dirname(os.path.abspath(a.file))])
    if msl is None:
        sys.exit(err)
    name = '%s__%s' % (os.path.splitext(os.path.basename(a.file))[0], a.entry)
    job, text = job_from_msl(name, msl, a.stage, a.fast)
    if job is None:
        sys.exit(text)
    res = run_jobs([job], {job['msl']: text}, a.out)
    post(a.out, res)
    report(res, a.out)

SRC_BASES = ('./scratch/agx-cov-wt', './scratch/agx-cov-corpus', '<repo>', './scratch/agxoracle-wt')   # the manifest has repo-relative paths for the own / scene shaders
def resolve_src(src):
    if os.path.isabs(src) and os.path.exists(src):
        return src
    for b in SRC_BASES:
        if os.path.exists(os.path.join(b, src)):
            return os.path.join(b, src)
    return src

def corpus_includes(src):
    incs = [os.path.dirname(src)]
    m = re.match(r'(.*/MiniEngine)/', src)
    if m:
        incs += [m.group(1) + '/Core/Shaders', m.group(1) + '/Core']
    return incs

def cmd_corpus(a):
    rows = [l.rstrip('\n').split('\t') for l in open(a.manifest) if l.strip()]
    if a.only:
        rows = [r for r in rows if a.only in r[0]]
    if a.limit:
        rows = rows[:a.limit]
    os.makedirs(a.out, exist_ok=True)
    def front(r):
        name, stage, group, src, entry = r[:5]
        src = resolve_src(src)
        msl, err = hlsl_to_msl(src, stage, entry, corpus_includes(src))
        if msl is None:
            return name, None, err
        job, text = job_from_msl(name, msl, stage)
        return name, (job, text), '' if job else text
    fails = {}
    jobs, files = [], {}
    with ThreadPoolExecutor(a.jobs) as ex:
        for name, jt, err in ex.map(front, rows):
            if jt is None or jt[0] is None:
                fails[name] = err
                continue
            jobs.append(jt[0]); files[jt[0]['msl']] = jt[1]
    print('front end: %d of %d shaders gave MSL' % (len(jobs), len(rows)), file=sys.stderr)
    res = {}
    for i in range(0, len(jobs), a.batch):               # one ssh round trip per batch
        res.update(run_jobs(jobs[i:i + a.batch], {j['msl']: files[j['msl']] for j in jobs[i:i + a.batch]}, a.out))
    post(a.out, [n for n, r in res.items() if r.get('ok')])
    summary = {'rows': len(rows), 'front_end_failed': fails, 'results': {n: {'ok': r.get('ok'), 'error': r.get('error'), 'pipelines': r.get('pipelines')} for n, r in res.items()}}
    json.dump(summary, open(os.path.join(a.out, '_summary.json'), 'w'), indent=1)
    nok = sum(1 for r in res.values() if r.get('ok'))
    print('compiled %d of %d (front end failed %d, backend failed %d); %s/_summary.json' % (nok, len(rows), len(fails), len(res) - nok, a.out))

def cmd_compare(a):
    tot = eq = 0
    for d in sorted(os.listdir(a.oracle)):
        fo, fc = os.path.join(a.oracle, d, 'pipelines.metallib'), os.path.join(a.capture, d, 'pipelines.metallib')
        if not (os.path.exists(fo) and os.path.exists(fc)):
            continue
        po = [p[3] for p in programs(open(fo, 'rb').read()) if p[3]]
        pc = [p[3] for p in programs(open(fc, 'rb').read()) if p[3]]
        n = sum(1 for x in pc if x in po)
        tot += len(pc); eq += n
        print('%-28s capture programs %d oracle programs %d byte-identical __text %d%s' % (d, len(pc), len(po), n, '' if n == len(pc) == len(po) else '   <-- differs'))
    print('total: %d of %d captured programs reproduced byte for byte' % (eq, tot))

def cmd_scenes(a):
    """Corpus run output -> gpudb corpus O layout: DEST/scenesO/o_<shader>/{pipelines.metallib, src.msl, scene.txt}."""
    man = {r[0]: r for r in (l.rstrip('\n').split('\t') for l in open(a.manifest) if l.strip())}
    dst = os.path.join(a.dest, 'scenesO'); n = 0
    for name in sorted(os.listdir(a.out)):
        f = os.path.join(a.out, name, 'pipelines.metallib')
        if name not in man or not os.path.exists(f):
            continue
        d = os.path.join(dst, 'o_' + name); os.makedirs(d, exist_ok=True)
        shutil.copy(f, d)
        if os.path.exists(os.path.join(a.out, name, 'src.msl')):
            shutil.copy(os.path.join(a.out, name, 'src.msl'), d)
        r = man[name]
        open(os.path.join(d, 'scene.txt'), 'w').write('WHY oracle: Apple G17X compile on the M1 of %s [%s] entry %s (%s), via dxc -spirv + SPIRV-Cross + Metal\nRESULT o_%s rc=0\n' % (r[3], r[1], r[4], r[2], name))
        n += 1
    open(os.path.join(dst, '_README.txt'), 'w').write('agxoracle corpus run: one scene per coverage-corpus shader; pipelines.metallib is Apple\'s G17X (CPU subtype 355) code, compiled on the M1.\nSee tools/agxoracle and\n')
    print('%d scenes -> %s' % (n, dst))

def cmd_proof(a):
    """Run every gapkit case under the shim on the M1 (nothing is dispatched) and compare its code with the M5 capture of the same case."""
    ensure_host()
    subprocess.run(['scp', '-q', a.gapcase_m, os.path.join(HERE, 'proof-run.sh'), '%s:%s/' % (HOST, RDIR)], check=True)
    r = ssh('cd %s && clang -arch arm64 -fobjc-arc -O1 -w -o gapcase gapcase.m -framework Metal -framework Foundation 2>&1 && chmod +x proof-run.sh && ./proof-run.sh' % RDIR)
    print(r.stdout[-300:], r.stderr[-300:])
    os.makedirs(a.out, exist_ok=True)
    subprocess.run(['scp', '-q', '-r', '%s:%s/out/.' % (HOST, RDIR), a.out], check=True)
    a.oracle, a.capture = a.out, a.capture_root
    cmd_compare(a)

def report(res, out):
    for n, r in res.items():
        print('%s: %s %s' % (n, 'ok' if r.get('ok') else 'FAILED', r.get('error') or ''))
        for i, p in enumerate(r.get('pipelines') or []):
            if not p.get('ok'):
                print('  pipeline %d: %s' % (i, p.get('error')))
        if r.get('ok'):
            print('  -> %s/%s/pipelines.metallib, pipelines.dis, text-N.bin' % (out, n))

def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sp = ap.add_subparsers(dest='cmd', required=True)
    p = sp.add_parser('msl'); p.add_argument('file'); p.add_argument('--kernel', action='append'); p.add_argument('--vertex'); p.add_argument('--fragment')
    p.add_argument('--color', action='append'); p.add_argument('--depth'); p.add_argument('--vattr', action='append', help='INDEX=float4')
    p.add_argument('--fast', dest='fast', action='store_true', default=True); p.add_argument('--no-fast', dest='fast', action='store_false'); p.add_argument('--lang', default='2.3')
    p.add_argument('-o', '--out', required=True); p.set_defaults(f=cmd_msl)
    p = sp.add_parser('hlsl'); p.add_argument('file'); p.add_argument('--stage', required=True, choices=('cs', 'vs', 'ps')); p.add_argument('--entry', required=True)
    p.add_argument('-I', action='append'); p.add_argument('--fast', dest='fast', action='store_true', default=True); p.add_argument('--no-fast', dest='fast', action='store_false')
    p.add_argument('-o', '--out', required=True); p.set_defaults(f=cmd_hlsl)
    p = sp.add_parser('corpus'); p.add_argument('manifest'); p.add_argument('--out', required=True); p.add_argument('--only'); p.add_argument('--limit', type=int)
    p.add_argument('--jobs', type=int, default=8); p.add_argument('--batch', type=int, default=80); p.set_defaults(f=cmd_corpus)
    p = sp.add_parser('scenes'); p.add_argument('out'); p.add_argument('manifest'); p.add_argument('dest'); p.set_defaults(f=cmd_scenes)
    p = sp.add_parser('proof'); p.add_argument('capture_root', help='e.g. ./scratch/agxcap-m5-2026-11-24/scenesG'); p.add_argument('--out', required=True)
    p.add_argument('--gapcase-m', default='./scratch/gapkit-wt/tools/agxcap/gapkit/gapcase.m'); p.set_defaults(f=cmd_proof)
    p = sp.add_parser('compare'); p.add_argument('oracle'); p.add_argument('capture'); p.set_defaults(f=cmd_compare)
    a = ap.parse_args(); a.f(a)

if __name__ == '__main__':
    main()
