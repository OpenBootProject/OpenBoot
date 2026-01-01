#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen program properties: words of the submit user block that travel with the compiled programs (static analysis / Q10), as a table keyed by blob-store item names.

The 3D / TA memory-request words (user +0x28.. / +0x550.., the UMA words), the pipeline-class word +0x838 and the two background program words are not computed by any rule the
corpus shows; they are properties of the programs a pass uses (nothing in our driver or the firmware reads them).  This module records them per KEY, a tuple of blob-store item names:

    group     key (item local names)                                  fields
    uma3d     (pipeline0.fs_esl, pass_program.eot_a)                  uma3d_min_pool uma3d_ideal_pool uma3d_word2 uma3d_self_reserve
    uma_ta    (pipeline0.vs_esl, pass_program.kernel, kernel1)        ta_uma_min_pool ta_uma_ideal_pool ta_uma_word2 ta_uma_self_reserve
    f838      (pipeline0.fs_esl, pass_program.eot_a)                  pipeline_class_838
    bgword    (pass_program.background_args,)                         background_program_word
    pbgword   (pass_program.partial_background,)                      partial_background_word

For each key the table holds the majority value and the scenes that disagree (conflicts: the fields are NOT a pure function of the key there; the generator reports them as
"needs a rule").  Status: H (a table of the corpus-3 census, 271 scenes); a key that no scene has makes `Props.get` raise NeedsProp.

    python3 -m tools.agxgen.progprops extract      # decode corpus 3 and write tools/agxgen/blobs/props.json (about 2 minutes)
    python3 -m tools.agxgen.progprops stats        # keys, classes and conflicts per group
"""
import collections
import json
import os
import sys

try:
    from . import blobstore
except ImportError:                        # run as a script from tools/agxgen
    import blobstore

HERE = os.path.dirname(os.path.abspath(__file__))
PROPS_PATH = os.path.join(HERE, 'blobs', 'props.json')

GROUPS = {
    'uma3d': (('pipeline0.fs_esl', 'pass_program.eot_a'), ('uma3d_min_pool', 'uma3d_ideal_pool', 'uma3d_word2', 'uma3d_self_reserve')),
    'uma_ta': (('pipeline0.vs_esl', 'pass_program.kernel', 'pass_program.kernel1'), ('ta_uma_min_pool', 'ta_uma_ideal_pool', 'ta_uma_word2', 'ta_uma_self_reserve')),
    'f838': (('pipeline0.fs_esl', 'pass_program.eot_a'), ('pipeline_class_838',)),
    'bgword': (('pass_program.background_args',), ('background_program_word',)),
    'pbgword': (('pass_program.partial_background',), ('partial_background_word',)),
}


class NeedsProp(KeyError):
    """no program property for this key: the value needs a rule (the open-questions list Q10)"""


def keyname(names):
    return '|'.join('-' if n is None else n for n in names)


def item_names(bundle_or_manifest, locs):
    """store item names of the given local names (None when the scene has no such item); accepts a Bundle or a scenes/<n>.json dict"""
    items = bundle_or_manifest['items'] if isinstance(bundle_or_manifest, dict) else bundle_or_manifest.items
    out = []
    for l in locs:
        it = items.get(l)
        out.append(None if it is None else (it['name'] if isinstance(it, dict) else it.name))
    return tuple(out)


def extract(rows, manifests):
    """rows: [(scene name, UserBlock)] (decoded passes), manifests: {scene: scenes/<scene>.json}.  -> the props dict (JSON-able)"""
    out = {}
    for g, (locs, fields) in GROUPS.items():
        tab = collections.defaultdict(lambda: collections.defaultdict(list))
        for name, user in rows:
            vals = tuple(getattr(user, f) for f in fields)
            tab[keyname(item_names(manifests[name], locs))][vals].append(name)
        d = {}
        for k, votes in sorted(tab.items()):
            best = max(votes.items(), key=lambda kv: (len(kv[1]), -len(kv[0])))
            d[k] = {'values': dict(zip(fields, best[0])), 'scenes': sorted(best[1]),
                    'conflicts': sorted(s for v, ss in votes.items() if v != best[0] for s in ss)}
        out[g] = d
    return out


class Props(object):
    def __init__(self, data=None, path=PROPS_PATH):
        if data is None:
            with open(path) as f:
                data = json.load(f)
        self.data = data

    def get(self, group, names):
        """{field: value} of a group for the item names `names` (the key tuple of GROUPS[group])"""
        k = keyname(names)
        try:
            return dict(self.data[group][k]['values'])
        except KeyError:
            raise NeedsProp('%s: no program property for key %s' % (group, k))

    def without(self, scene):
        """a Props without the votes of one scene (leave-one-out): a key that only `scene` voted for disappears (Props.get then raises NeedsProp: the value would have to come from a rule); a key with
        other voters keeps its value when they still outnumber the dissenters (conflicts list scenes, not values: a key whose remaining voters do not outnumber them is dropped)"""
        import copy
        data = copy.deepcopy(self.data)
        for g, tab in data.items():
            for k in list(tab):
                e = tab[k]
                if scene in e['scenes']:
                    e['scenes'] = [x for x in e['scenes'] if x != scene]
                    if not e['scenes'] or len(e['scenes']) <= len(e['conflicts']):          # the others no longer outvote the dissenters (whose values are not recorded): the value is unknown
                        del tab[k]
                elif scene in e['conflicts']:
                    e['conflicts'] = [x for x in e['conflicts'] if x != scene]
        return Props(data)

    def voters(self, group, names):
        """scenes that voted the recorded value of a key (empty when the key is unknown)"""
        try:
            return list(self.entry(group, names)['scenes'])
        except KeyError:
            return []

    def entry(self, group, names):
        return self.data[group][keyname(names)]

    def stats(self):
        out = []
        for g in GROUPS:
            d = self.data[g]
            out.append('%-8s %3d keys, %3d with conflicts (%d scenes disagree)' % (g, len(d), sum(1 for v in d.values() if v['conflicts']), sum(len(v['conflicts']) for v in d.values())))
        return out


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    if not argv:
        print(__doc__)
        return 2
    if argv[0] == 'extract':
        try:
            from . import scenecache, decode
        except ImportError:
            import scenecache, decode
        manifests = {}
        sd = os.path.join(blobstore.MANIFEST_DIR, 'scenes')
        for fn in os.listdir(sd):
            with open(os.path.join(sd, fn)) as f:
                m = json.load(f)
            manifests[m['scene']] = m
        rows = []
        for cid, s in scenecache.iter_scenes(['3']):
            if s.name in manifests and s.records:
                rows.append((s.name, decode.decode_pass(s, s.records[0]).submit.user))
        data = extract(rows, manifests)
        with open(PROPS_PATH, 'w') as f:
            json.dump(data, f, sort_keys=True, separators=(',', ':'))
            f.write('\n')
        print('\n'.join(Props(data).stats()))
        return 0
    if argv[0] == 'stats':
        print('\n'.join(Props().stats()))
        return 0
    print(__doc__)
    return 2


if __name__ == '__main__':
    sys.exit(main())
