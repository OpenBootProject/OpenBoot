# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""s1a: the FRAGMENT-SHADER stage of the agx3c compiler (docs/FRAGMENT.md).

GLSL fragment source -> glslangValidator (SPIR-V) -> `agx3c fragment` (spirv_to_nir, back end in fragment mode) -> listing -> capture-schedule adoption (snap.py)
-> black box bytes -> code record (record.py) + json. Command line: python3 -m tools.agx3c.frag fragment SRC.glsl --rt-format rgba8_unorm -o DIR
"""
