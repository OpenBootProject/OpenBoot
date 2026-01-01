# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen: decode and encode GPU render command structures from XML field descriptions.  See README.md.

The modules import their siblings relatively (`from . import capture`) and fall back to flat imports (`import capture`) when tools/agxgen itself is on
sys.path, which is how the tests and `python3 tools/agxgen/<module>.py` run them.  `python3 -m tools.agxgen <cmd>` (from the repo root) is the one CLI.
"""
