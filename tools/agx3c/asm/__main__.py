# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""python3 -m tools.agx3c.asm asm FILE | dis HEX | kernel NAME | bytes [DIR..] | verify | ktab | compare | pipeline KERNEL --policy P

  asm FILE        listing (our syntax: labels @Lk allowed) -> hex on stdout (through the black box; cached)
  dis HEX         hex -> listing (the tool's own text, notes as comments)
  kernel NAME     a hand-over kernel (k03, k1-ra/k03, k2/probes/e4_break_in_if ...): hex, per-instruction layout, alignment info
  bytes           write X.bin / X.hex / X.bytes.json next to every hand-over listing (k1, k2, k1-ra, k2-ra)
  verify          (a) roundtrip and (b) interpreter check of every hand-over kernel
  ktab            (c) the black box against the 223 hardware kernels (writes the corrected exemplar tsv with --tsv PATH)
  compare         own encoder against the black box on every hand-over kernel and on the 223 (writes the tsv with --tsv PATH)
  twin DIR        own-encoder twins X.own.bin / .hex / .bytes.json for the kernels under DIR (asm/twin.py; --dry-run writes nothing, --only SUBSTR)
  pipeline K      compile K (--policy trivial|compact|corpus), bytes, check, comparison
"""
import argparse
import json
import os
import sys

from . import blackbox as B
from . import kernelbytes as observation


def find_listing(name: str) -> str:
    cands = [p for p in observation.listings() if p.endswith('/' + name + '.agx3s') or p[len(observation.HANDOVER) + 1:-6] == name]
    if os.path.exists(name):
        return name
    if not cands:
        raise SystemExit('no hand-over listing named %s' % name)
    if len(cands) > 1:
        raise SystemExit('%s is ambiguous: %s' % (name, ', '.join(c[len(observation.HANDOVER) + 1:] for c in cands)))
    return cands[0]


def main(argv=None):
    ap = argparse.ArgumentParser(prog='python3 -m tools.agx3c.asm', description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd', required=True)
    sub.add_parser('asm').add_argument('file')
    sub.add_parser('dis').add_argument('hex')
    sub.add_parser('kernel').add_argument('name')
    sub.add_parser('bytes')
    sub.add_parser('verify')
    k = sub.add_parser('ktab')
    k.add_argument('--tsv')
    c = sub.add_parser('compare')
    c.add_argument('--tsv')
    t = sub.add_parser('twin')
    t.add_argument('dir')
    t.add_argument('--dry-run', action='store_true')
    t.add_argument('--only')
    p = sub.add_parser('pipeline')
    p.add_argument('kernel')
    p.add_argument('--policy', default='trivial', choices=['trivial', 'compact', 'corpus'])
    p.add_argument('--out')
    p.add_argument('--listing')
    a = ap.parse_args(argv)
    ok, why = B.available()
    if not ok:
        raise SystemExit(why)
    try:
        if a.cmd == 'asm':
            print(B.assemble(open(a.file).read()).hex())
        elif a.cmd == 'dis':
            sys.stdout.write(B.disassemble(bytes.fromhex(a.hex.strip())))
        elif a.cmd == 'kernel':
            rec = observation.bytes_record(find_listing(a.name))
            print(rec['data'].hex())
            for i in rec['json']['instructions']:
                print('%5d %3d  %-60s %s%s' % (i['offset'], i['length'], i['text'][:60], i['hex'], '   <- alignment nop' if i['inserted'] else ''))
            print('alignment:', json.dumps({k: v for k, v in rec['json']['alignment'].items() if k != 'rule'}))
        elif a.cmd == 'bytes':
            for path in observation.listings():
                rec = observation.write_files(path)
                print('%-40s %4d bytes%s' % (rec['json']['listing'], len(rec['data']), '  (+ alignment nop)' if rec['json']['alignment']['nop_inserted'] else ''))
        elif a.cmd == 'verify':
            from . import verify as V
            for path in observation.listings():
                r = V.verify_listing(path)
                cs = r['cases']
                n = lambda key: sum(1 for c in cs if c[key])
                print('%-34s roundtrip mismatches %d, decode %s, seeds %d: text=expected %d, bytes=text %d, bytes=expected %d, dis=text %d, interp-decoder=text %d' % (
                    r['name'], len(r['roundtrip_bad']), r.get('decode_sources'), len(cs), n('text_equals_expected'), n('bytes_equals_text'), n('bytes_equals_expected'),
                    n('dis_equals_text'), n('interp_equals_text')))
        elif a.cmd == 'ktab':
            from . import ktabcheck as KC
            rows = KC.collect()
            s = KC.summarize(rows)
            print(json.dumps({k: v for k, v in s.items() if k != 'per_kernel'}, indent=1))
            if a.tsv:
                KC.write_tsv(rows, a.tsv)
        elif a.cmd == 'compare':
            from . import compare as C
            rows = C.all_rows()
            print(C.counts(rows))
            if a.tsv:
                C.write_tsv(rows, a.tsv)
        elif a.cmd == 'twin':
            from . import twin as TW
            TW.run(a.dir, write=not a.dry_run, only=a.only)
        elif a.cmd == 'pipeline':
            from . import pipeline as P
            out = a.out or os.path.join('./scratch/agx3c-bb/pipeline', a.policy)
            P.run(a.kernel, a.policy, out, listing=a.listing)
    except B.BlackBoxError as e:
        print('black box: %s' % e, file=sys.stderr)
        if e.cmd:
            print('command: %s' % e.cmd, file=sys.stderr)
        if e.output:
            print('output: %s' % e.output[-600:], file=sys.stderr)
        return 2
    return 0


if __name__ == '__main__':
    sys.exit(main())
