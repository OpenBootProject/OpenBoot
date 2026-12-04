#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Deletes an encrypted, locked Data+System volume group inside a DISK IMAGE (hdiutil sparse image attached as a virtual disk) three
# ways and records what diskutil does (see FACTS.md, section "Volume group deletion on images"). Image evidence only: not the
# Secure-Enclave-keyed internal SSD. Every write is checked to target the image first. No sudo, no NVRAM, no reboot.
set -eu
[ "$(uname)" = Darwin ] || { echo "SKIP: needs macOS (hdiutil, diskutil)"; exit 0; }
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
export OB_TEST_IMAGE=1
python3 -I -B "$here/group_delete_image_driver.py" "$root"
