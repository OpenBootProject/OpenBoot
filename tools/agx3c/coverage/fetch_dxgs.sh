#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# DirectX-Graphics-Samples (MIT), pinned commit of the coverage run of 2026-11-24
set -e
D=${1:-./scratch/agx-cov-corpus/src/dxgs}
[ -d "$D/.git" ] || git clone -q https://github.com/microsoft/DirectX-Graphics-Samples.git "$D"
git -C "$D" checkout -q 68a2b1e97f71642924e74c7757ca21756ad221b5
