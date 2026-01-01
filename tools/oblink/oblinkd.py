#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Entry point: python3 tools/oblink/oblinkd.py [--listen 127.0.0.1:7766] ..."""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from oblink.__main__ import main  # noqa: E402

sys.exit(main(["daemon"] + sys.argv[1:]))
