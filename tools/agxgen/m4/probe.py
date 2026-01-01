# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""build experiments: change ONE property of a captured scene's description, build, and ask whether the builder succeeded with the same donor items."""
import hashlib
import json
import os
import traceback

from tools.agxgen import blobstore, build as B, decode as DEC, scenedesc

HERE = os.path.dirname(os.path.abspath(__file__))
AGX = os.path.dirname(HERE)
SCENES = os.path.join(AGX, 'scenes')
SNAPSHOT = os.path.join(AGX, 'tests', 'data', 'm3_generated.txt')

_store = []


def store():
    if not _store:
        _store.append(blobstore.Store().load())
    return _store[0]


def generated_scenes():
    with open(SNAPSHOT) as f:
        return [l.strip() for l in f if l.strip()]


def scene_dict(name):
    with open(os.path.join(SCENES, name + '.json')) as f:
        return json.load(f)


def policy_of_dict(d):
    return blobstore.buffer_regime(d)               # derived from the description's creation order


def build_dict(d, st=None, **kw):
    """Built of a description dict with the harness policy of its provenance (the corpus-1 capture program -> inline)"""
    desc = scenedesc.from_dict(d)
    return B.build(desc, st or store(), policy=kw.pop('policy', None), **kw)


def blob_signature(built):
    """what the pass takes from the store: the normalised sha of every blob of the pass plus the store-derived regions (heap records, tables): not the vertex data, not the typed objects"""
    h = hashlib.sha256()
    parts = sorted(DEC.normalized_blob_sha(x) for x in built.pass_.blobs)
    h.update(json.dumps(parts).encode())
    reg = sorted((r.role, r.tag, hashlib.sha256(r.data).hexdigest()[:16]) for r in built.regions if r.tag == 'blob')
    h.update(json.dumps(reg).encode())
    return h.hexdigest()[:16]


def try_build(d, base_sig=None):
    """(status, detail, donor, signature): status OK / OK_OTHER_ITEMS (built, but the store items differ from the base build) / REFUSED / ERROR"""
    try:
        b = build_dict(d)
    except B.NotSupported as e:
        return 'REFUSED', '%s [%s]' % (e.reason[:200], ','.join(e.features)), '', ''
    except Exception as e:
        return 'ERROR', '%s: %s' % (type(e).__name__, str(e)[:200]), '', ''
    sig = blob_signature(b)
    return ('OK' if base_sig in (None, sig) else 'OK_OTHER_ITEMS'), '', b.donor, sig
