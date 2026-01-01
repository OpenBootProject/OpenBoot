# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The one place that knows the capture corpora: which ones are selected, which scene directories they hold, and a per-process cache of loaded scenes
(loading one scene costs about 0.4 s: the pipeline-heap test reads every allocation).  Used by the tests (tests/corpus.py is a thin pytest layer
over this module), coverage.py, unknowns.py and inventory.py.

Selection of corpora (first match wins):
    select("1,2,3")            in-process override (what `pytest --all-corpora` does)
    AGXGEN_CORPORA=1,2,3       comma list of corpus ids, order kept
    AGXGEN_ALL_CORPORA=1       same as AGXGEN_CORPORA=1,2,3  (and `pytest --all-corpora`)
    default                    corpus 3 only (it re-captures corpora 1 and 2)
Unknown ids are ignored.  A tool with another default (inventory.py and unknowns.py default to all three) passes it as `default=`.

    selection(default=None)    -> [corpus id]
    corpora(ids=None)          -> [(corpus id, root)]
    scene_dirs(ids=None)       -> [(corpus id, scene dir)] of the r* directories
    load(path)                 -> the Scene (loaded once per process, kept open; raises what capture.Scene raised)
    get(path)                  -> the Scene, or None when the capture has no render record or did not load
    iter_scenes(ids=None)      -> yields (corpus id, Scene) for every loadable render scene
    close_all()                -> close and forget every cached scene
"""
import glob
import os

try:
    from . import capture
except ImportError:
    import capture

ROOTS = {'1': './scratch/agxcap-m5-2026-11-19/scenes',
         '2': './scratch/agxcap-m5-2026-11-20/scenes2',
         '3': './scratch/agxcap-m5-2026-11-21/scenes3'}
ALL_IDS = ('1', '2', '3')
DEFAULT_IDS = ('3',)

# Scenes whose capture has no render record at all (the scene did not run a render pass). (corpus, scene) -> reason
CANNOT_LOAD = {
    ('1', 'r_dep_d24s8'): 'rc=7: Depth24Unorm_Stencil8 not supported on this GPU, scene skipped, no dump',
    ('1', 'r_rt'): 'ray-tracing intersection scene: no render submit record in the d000 dump (compute-type submit)',
    ('2', 'r2_f_layered'): 'rc=4: pipeline creation failed (render_target_array_index needs inputPrimitiveTopology), no dump',
    ('2', 'r2_tile_fn'): 'rc=3: shader library did not compile, no dump (extract_render notes this too); recaptured OK in corpus 3',
    ('3', 'r_dep_d24s8'): 'rc=7: Depth24Unorm_Stencil8 not supported, scene skipped, no dump',
    ('3', 'r_rt'): 'ray-tracing intersection scene: no render submit record in the d000 dump',
}

_override = None
_CACHE = {}          # path -> Scene or the Exception capture.Scene raised


def parse(spec):
    """'1,2,3' -> ['1', '2', '3'] (unknown ids dropped, order kept)"""
    return [c for c in spec.replace(' ', '').split(',') if c in ROOTS]


def select(spec):
    """override the selection in this process (None removes the override); spec is a list of ids or a comma string"""
    global _override
    _override = None if spec is None else (parse(spec) if isinstance(spec, str) else [c for c in spec if c in ROOTS])


def explicit():
    """True when the selection comes from select(), AGXGEN_CORPORA or AGXGEN_ALL_CORPORA rather than from the default"""
    return _override is not None or bool(os.environ.get('AGXGEN_CORPORA')) or bool(os.environ.get('AGXGEN_ALL_CORPORA'))


def selection(default=None):
    if _override is not None:
        return list(_override)
    if os.environ.get('AGXGEN_CORPORA'):
        return parse(os.environ['AGXGEN_CORPORA'])
    if os.environ.get('AGXGEN_ALL_CORPORA'):
        return list(ALL_IDS)
    return list(DEFAULT_IDS if default is None else default)


def corpora(ids=None):
    return [(c, ROOTS[c]) for c in (selection() if ids is None else ids)]


def scene_dirs(ids=None):
    out = []
    for cid, root in corpora(ids):
        for d in sorted(glob.glob(os.path.join(root, 'r*'))):
            if os.path.isdir(d):
                out.append((cid, d))
    return out


def load(path):
    s = _CACHE.get(path)
    if s is None:
        try:
            s = capture.Scene(path)
        except Exception as e:
            s = e
        _CACHE[path] = s
    if isinstance(s, Exception):
        raise s
    return s


def get(path):
    try:
        s = load(path)
    except Exception:
        return None
    return s if s.records else None


def iter_scenes(ids=None):
    for cid, d in scene_dirs(ids):
        s = get(d)
        if s is not None:
            yield cid, s


def close_all():
    for s in _CACHE.values():
        if not isinstance(s, Exception):
            s.close()
    _CACHE.clear()


def have_data(every=False):
    """True when the root directories exist: of the selected corpora, or of all three with every=True"""
    ids = ALL_IDS if every else selection()
    return bool(ids) and all(os.path.isdir(ROOTS[c]) for c in ids)
