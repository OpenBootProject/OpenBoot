# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""the list of sets that batch m5b corrects (data only: setindex reads it without importing the builders)"""
FACT = ('the pool VA rule of hardware fact (commit 7811c5fb, next = align_up(end + 0x4000, 0x8000): it matches 4431 of 4471 neighbouring allocations of corpus 3, and the 243 generated scenes rebuilt with it have the '
        'capture\'s pool VAs in 236 cases, with the old rule "0x8000 after every allocation" in 181)')
VA_WHY = ('the file on disk was written before ' + FACT + ' replaced the old rule; %s ends 0x4000 past a 0x8000 boundary, so every pool after it sits 0x4000 lower now. '
          'Only pointer words differ: every differing byte is an address site of the same pool + offset')
HEAP_WHY = ('the file on disk maps the pipeline heap with 0x70000 bytes; an MSAA pass has 0x3c000 (rule program_heap_size, commit 8b93d0a0: captured MSAA scenes r3_ms2_sr / r3_ms4_sr / r3_ms8_sr / r3_ms4_depth have the '
            'capture\'s pool VAs with it, not with 0x70000) and every pool after the heap sits 0x38000 lower now (0x34000 from the heap size, 0x4000 from the guard page of hardware fact: the heap then ends 0x4000 past a 0x8000 boundary). Only pointer words differ: every differing byte is an address site of the same pool + offset')
MS_WHY = ('; the two private multisample surfaces are in the opposite order (the captured 4x depth pass r3_ms4_depth has the depth surface first: commit 8b93d0a0), so 14 sites name the other surface; '
          'and ' + FACT.split(' (')[0] + ' moves the pools behind the 0x14000 surfaces')

# (old set, new set, base: m4 combination name, reason)
CORRECTED = [
    ('gen_c_a05_stencil_ref_masks', 'gen_c_a05_stencil_ref_masks_r2', 'a05_stencil_ref_masks', VA_WHY % 'the depth / stencil target (0xc000)'),
    ('gen_c_a07_clear_values_cds', 'gen_c_a07_clear_values_cds_r2', 'a07_clear_values_cds', VA_WHY % 'the depth / stencil target (0xc000)'),
    ('gen_c_a15_odd_size_scissor', 'gen_c_a15_odd_size_scissor_r2', 'a15_odd_size_scissor', VA_WHY % 'the odd-sized colour target (0x14000)'),
    ('gen_c_b02_blend_f16_overlap', 'gen_c_b02_blend_f16_overlap_r2', 'b02_blend_f16_overlap', VA_WHY % 'the rgba16f colour target (0xc000)'),
    ('gen_c_b04_msaa4_scissor_vp_cull', 'gen_c_b04_msaa4_scissor_vp_cull_r2', 'b04_msaa4_scissor_vp_cull', HEAP_WHY),
    ('gen_c_b05_msaa8_overlap_clear', 'gen_c_b05_msaa8_overlap_clear_r2', 'b05_msaa8_overlap_clear', HEAP_WHY),
    ('gen_c_b06_msaa2_scissor_inst', 'gen_c_b06_msaa2_scissor_inst_r2', 'b06_msaa2_scissor_inst', HEAP_WHY),
    ('gen_c_b13_msaa4_depth_cull_zrange', 'gen_c_b13_msaa4_depth_cull_zrange_r2', 'b13_msaa4_depth_cull_zrange', HEAP_WHY + MS_WHY),
]


def kind_of(old):
    return 'm4b' if old.startswith('gen_c2_') else 'm4' if old.startswith('gen_c_') else 'sz'
