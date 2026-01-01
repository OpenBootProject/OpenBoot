#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# data/s3_scenes.h must equal what tools/s3_scene_data.py writes from the batch's build scenes; absent batch = SKIP (visibly)
set -u
cd "$(dirname "$0")"
batch=${AGXUMD_BATCH_DIR:-./scratch/agxgen/s3}
if [ ! -r "$batch/s3_two_tris_own.scene.json" ]; then echo "SKIP check_s3_scene_data ($batch not readable)"; exit 0; fi
if python3 -I tools/s3_scene_data.py "$batch" data/s3_scenes.h --check; then echo "PASS check_s3_scene_data (data/s3_scenes.h equals a fresh run on the batch's scenes)"; else echo "FAIL check_s3_scene_data: data/s3_scenes.h is stale (python3 -I tools/s3_scene_data.py $batch data/s3_scenes.h)"; exit 1; fi
