# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""the list of sets that batch m5c corrects (data only: setindex reads it without importing the builders)"""
G09_WHY = ('the reference rasteriser did the viewport depth-range transform in double precision: with the range 0.25..0.75 the vertex depths 0.4f and 0.7f land exactly halfway between two float32 values and it broke '
           'the tie per pixel (104 pixels of 0x3ee66667, 12 of 0x3f199999, 88 of them EXACT class); the device gives one constant, round to nearest even (0x3ee66666 / 0x3f19999a). refrast now rounds the '
           'transformed vertex depth to float32. Only the expected depth image (.depth.bin, .exp, the legend counts of the .txt) changes: the container (.rpl) is byte-identical')

# (old set, new set, m4b combination name, reason)
CORRECTED = [
    ('gen_c2_g09_depthonly_96x80_three_draws', 'gen_c2_g09_depthonly_96x80_three_draws_r2', 'g09_depthonly_96x80_three_draws', G09_WHY),
]
