#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Runs the real adopt stage 1 (stub alone in a gap, slot rebind, read-only ESP check, rollback object, step 2 staging) and
# `remove --stub-only` on a DISK IMAGE (an hdiutil sparse image attached as a virtual disk) that holds a fake legacy install, on a Mac.
# Never touches a real disk: every write is checked to target the image first, the image is detached and deleted afterwards.
# Runs as the normal user: no sudo, no NVRAM, no bless, no reboot. 512-byte LBAs (hdiutil has no 4096-byte option): OB_TEST_IMAGE=1.
set -eu
[ "$(uname)" = Darwin ] || { echo "SKIP: needs macOS (hdiutil, diskutil)"; exit 0; }
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
export OB_TEST_IMAGE=1
python3 -I -B "$here/adopt_image_driver.py" "$root"
