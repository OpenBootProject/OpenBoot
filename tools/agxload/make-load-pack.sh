#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Builds the Load program pack of the plain triangle class (LOAD.md) from a PRIVATE copy of the agxgen tree.
#   make-load-pack.sh ~/the generator tree ./scratch/agx-load-build
# Output: $WORK/batch (a test batch: the s3 batch's files linked, packs/s2_r6_both_own_load.pack, the *_load shader entries with donor r2_f_fbfetch, the Load scene json).
# The pack holds captured bytes: never committed.
set -e
SRC=${1:?agxgen worktree}; WORK=${2:?work dir}
HERE=$(cd "$(dirname "$0")" && pwd)
rm -rf "$WORK/agxg" "$WORK/batch"; mkdir -p "$WORK/agxg" "$WORK/batch/packs"
cp -r "$SRC/tools" "$WORK/agxg/tools"
(cd "$WORK/agxg" && patch -p1 < "$HERE/agxgen-load.patch")
for f in ./scratch/agxgen/s3/*; do b=$(basename "$f"); [ "$b" = shaders.json ] || [ "$b" = packs ] || ln -s "$f" "$WORK/batch/$b"; done
for f in ./scratch/agxgen/s3/packs/*; do ln -s "$f" "$WORK/batch/packs/$(basename "$f")"; done
[ -e "$WORK/s2" ] || ln -s ./scratch/agxgen/s2 "$WORK/s2"
python3 - "$WORK" <<'PY'
import json, sys
w = sys.argv[1]
d = json.load(open('./scratch/agxgen/s3/shaders.json'))
for k in ('vs_s2_r6_both_own', 'fs_s2_r6_both_own'):
    e = dict(d['shaders'][k]); e['donor'] = 'r2_f_fbfetch'; d['shaders'][k + '_load'] = e
json.dump(d, open(w + '/batch/shaders.json', 'w'), indent=1)
sd = json.load(open('./scratch/agxgen/s3/s2_r6_both_own.scene.json'))
sd['name'] = 's2_r6_both_own_load'; sd['target']['color'][0]['load'] = 'load'; sd['target']['color'][0]['clear'] = [0.0, 0.0, 0.0, 0.0]
sd['pipeline']['vs'] = 'vs_s2_r6_both_own_load'; sd['pipeline']['fs'] = 'fs_s2_r6_both_own_load'
json.dump(sd, open(w + '/batch/s2_r6_both_own_load.scene.json', 'w'), indent=1)
PY
(cd "$WORK/agxg" && python3 -m tools.agxgen blobpack write "$WORK/batch/s2_r6_both_own_load.scene.json" "$WORK/batch/packs/s2_r6_both_own_load.pack")
echo "host test: AGXGEN_LOAD_NO_OVERLAY=1 AGXUMD_BATCH_DIR=$WORK/batch AGXGEN_DIR=$WORK/agxg tests/agxumd_host/build/test_gen1"
