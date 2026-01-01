# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""refrast: tiny reference rasteriser computing the expected image of a scene description (see tools/agxgen/REFRAST.md)."""
from .image import Image, compose, EXACT, EDGE, APPROX, CLASS_NAMES
from .pipeline import render
from .texture import Unsupported

__all__ = ['render', 'Image', 'compose', 'Unsupported', 'EXACT', 'EDGE', 'APPROX', 'CLASS_NAMES']
