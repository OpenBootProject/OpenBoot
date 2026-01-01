#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The device descriptors validate and the generator's own tests pass (tools/devgen).
set -eu
cd "$(dirname "$0")/../.."
python3 -I tools/devgen/devgen.py --devices devices --check
python3 -I -m unittest discover -s tools/devgen/tests -q
echo "check_devgen: PASS"
