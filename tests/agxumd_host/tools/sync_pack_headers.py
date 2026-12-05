#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Copy / check the genpack-generated C pack headers under win/gpu/agxumd/gen/.

The headers are OUR generated code (genpack.py of the agxgen worktree reads our XML descriptions agx3_cmd.xml, agx3_user.xml, agx3_desc.xml).
They are produced here by running the generator into a temporary directory (the agxgen worktree is not written), so a stale committed copy
is detected even when nobody ran `genpack.py --all` there.  agx3_packrt.h is hand-written in agxgen and copied as is.

Usage:  sync_pack_headers.py [--agxgen DIR] <win/gpu/agxumd/gen>           regenerate and copy
        sync_pack_headers.py [--agxgen DIR] --check <win/gpu/agxumd/gen>   exit 1 and name the files that differ
"""
import os
import subprocess
import sys
import tempfile

DEFAULT_AGXGEN = os.environ.get('AGXGEN_DIR', '~/the generator tree')
XMLS = {'agx3_cmd.xml': 'agx3_pack', 'agx3_user.xml': 'agx3_user_pack', 'agx3_desc.xml': 'agx3_desc_pack'}


def fresh(root, tmp):
    tools = os.path.join(root, 'tools', 'agxgen')
    out = {}
    for xml, mod in XMLS.items():
        h = os.path.join(tmp, mod + '.h')
        py = os.path.join(tmp, mod + '.py')
        r = subprocess.run([sys.executable, '-B', os.path.join(tools, 'genpack.py'), os.path.join(tools, xml), '--py', py, '--h', h],
                           capture_output=True, text=True, env={'PYTHONDONTWRITEBYTECODE': '1'}, cwd=tmp)
        if r.returncode != 0:
            sys.stderr.write(r.stdout + r.stderr)
            raise SystemExit(2)
        out[mod + '.h'] = open(h, 'rb').read()
    out['agx3_packrt.h'] = open(os.path.join(tools, 'gen', 'agx3_packrt.h'), 'rb').read()
    return out


def main(argv):
    root = DEFAULT_AGXGEN
    args = list(argv)
    if '--agxgen' in args:
        i = args.index('--agxgen')
        root = args[i + 1]
        del args[i:i + 2]
    check = '--check' in args
    if check:
        args.remove('--check')
    dest = args[0]
    with tempfile.TemporaryDirectory() as tmp:
        files = fresh(root, tmp)
    bad = []
    for name, data in sorted(files.items()):
        path = os.path.join(dest, name)
        if check:
            if not os.path.exists(path) or open(path, 'rb').read() != data:
                bad.append(name)
        else:
            os.makedirs(dest, exist_ok=True)
            open(path, 'wb').write(data)
    if bad:
        sys.stderr.write('stale: %s\n' % ' '.join(bad))
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
