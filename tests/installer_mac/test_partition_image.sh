#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Runs the real stage 1 partitioning and `remove --stub-only` on DISK IMAGES (hdiutil sparse images attached as virtual
# disks) on a Mac. Never touches a real disk: every write is checked to target the image first, the image is detached and
# deleted afterwards. Runs as the normal user. 512-byte LBAs (hdiutil has no 4096-byte option): OB_TEST_IMAGE=1.
#   test_partition_image.sh            run the driver
#   test_partition_image.sh facts      only measure diskutil (probe_diskutil_facts.py), writes nothing outside the image
set -eu
[ "$(uname)" = Darwin ] || { echo "SKIP: needs macOS (hdiutil, diskutil)"; exit 0; }
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
if [ "${1:-}" = facts ]; then
    exec python3 "$here/probe_diskutil_facts.py"
fi
export OB_TEST_IMAGE=1
python3 "$here/partition_image_driver.py" "$root"
