# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""the list of sets that batch m5a corrects (data only: setindex reads it without importing the builders)"""
FLAG_WHY = ('tile_bg_program_flag: the old file has it True (the earlier census threshold: outputs < 36); the driver rule (hardware fact, endRenderPassCommon: set only when the pass counts fewer than 5 primitives) '
            'gives False for this pass (%s). The two files differ in exactly one byte (the flag in the user block, +0xec0 of the container); every other byte is the same')

# (old set, new set, base: sz spec name / m4 combination name / m4b spec name, reason)
CORRECTED = [
    ('gen_sz_256x256_tl64', 'gen_sz_256x256_tl64_r2', 'gen_sz_256x256_tl64',
     'region clip of a viewport narrower than the render area without a scissor: the old file has max_x = max_y = 7 (the whole 256x256 render area, the earlier reading); answer Q17 item 1 / hardware fact '
     '(driver code) says the clip rectangle is the viewport intersected with the scissor and the render area: tiles 0..1, as gen_t0 (64x64 target)'),
    ('gen_c_a10_many_tris_depth', 'gen_c_a10_many_tris_depth_r2', 'a10_many_tris_depth', FLAG_WHY % 'many triangles on a depth target'),
    ('gen_c2_g03_strip_depth_two_draws_cull', 'gen_c2_g03_strip_depth_two_draws_cull_r2', 'g03_strip_depth_two_draws_cull', FLAG_WHY % 'a triangle strip over two draws, at least 5 primitives'),
]


def kind_of(old):
    return 'm4b' if old.startswith('gen_c2_') else 'm4' if old.startswith('gen_c_') else 'sz'
