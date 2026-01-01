# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""python3 -m tools.agxgen <command> [args]: one entry point that forwards to the CLI of each module (nothing is implemented here).

    decode-stream  <scene dir>...        readable VDM stream and PPP records             (stream.py)
    decode-submit  <scene dir>...        typed submit header, user block, trailer         (userblock.py)
    decode-desc    <scene dir>...        descriptor objects and ESL blobs                 (desc.py)
    coverage       [--corpus] ...        byte coverage of a pass / of the corpora         (coverage.py)
    unknowns       [--corpus N] ...      values of the U/H fields of stream and PPP       (unknowns.py)
    inventory      [--out DIR] ...       block / record histograms over the corpora       (inventory.py)
    genpack        [xml] [--all|--check|--stats]  regenerate / check / count the generated codecs (genpack.py)
    container info <file.rpl>...         summary of replay containers                     (container.py)
    diff           <sceneA> <sceneB>     field-level diff of two decoded passes           (decode.py)
    build          <scene.json> --out DIR --name gen_x   build a pass from a description and package it as a replay set (build.py, pack.py)
    rules                                the rule table of the builder                    (rules.py)
    build-scene    <scene.json> <out.rpl> [--shaders DIR] [--pack FILE]   set from a build scene description  (bscene.py)
    dump-scene     <set.json> <out.scene.json>   build scene description of a set                 (bscene.py)
    blobpack       write|show|check|build ...    program packs                                    (blobpack.py)

`diff` takes a scene directory or a bare scene name (r2_t0, looked up in the selected corpora, scenecache.py); the others take scene directories.
"""
import importlib
import sys

COMMANDS = {
    'decode-stream': ('stream', 'main', 'readable VDM stream and PPP records'),
    'decode-submit': ('userblock', 'main', 'typed submit header, user block and trailer'),
    'decode-desc': ('desc', 'main', 'descriptor objects and ESL blobs'),
    'coverage': ('coverage', 'main', 'byte coverage of a pass or of the corpora'),
    'unknowns': ('unknowns', 'main', 'values of the U/H fields of stream and PPP structs'),
    'inventory': ('inventory', 'main', 'block / record histograms over the corpora'),
    'genpack': ('genpack', 'main', 'regenerate, check or count the generated codecs'),
    'container': ('container', 'main', 'container info <file.rpl>...'),
    'diff': ('decode', 'diff_main', 'field-level diff of two decoded passes'),
    'build': ('pack', 'main', 'build a pass and package it as a replay set'),
    'rules': ('rules', 'main', 'the rule table of the builder'),
    'build-scene': ('bscene', 'main', 'build a set from a build scene description (agxgen-buildscene/1)'),
    'dump-scene': ('bscene', 'dump_main', 'dump the build scene description of a set'),
    'blobpack': ('blobpack', 'main', 'program pack: write / show / check / build through a pack'),
}


def _module(name):
    pkg = __package__ or 'tools.agxgen'
    return importlib.import_module('%s.%s' % (pkg, name))


def main(argv=None):
    argv = sys.argv[1:] if argv is None else list(argv)
    if not argv or argv[0] in ('-h', '--help', 'help'):
        print(__doc__)
        return 0 if argv else 2
    cmd, rest = argv[0], argv[1:]
    if cmd not in COMMANDS:
        print('agxgen: unknown command %r (try --help)' % cmd, file=sys.stderr)
        return 2
    mod, fn, _ = COMMANDS[cmd]
    rc = getattr(_module(mod), fn)(rest)
    return rc if isinstance(rc, int) else 0


if __name__ == '__main__':
    sys.exit(main())
