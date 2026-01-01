#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Regenerate OpenBoot-owned boot logos from source.
set -eu
cd "$(dirname "$0")"
python3 makelogo.py
