# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The instruction ids of the hardware-proven subset (MC opcode ids of Apple's AGX3 target, as numbered by the ISA reference, appendix A) with the mnemonic used here.

Source of the ids and of the names (section 7 tables). A name is ours; Apple's text names are not shipped.
This module is pure data: the interpreter registers semantics for ids in interp/ops.py, the decoder learns encodings for exactly these ids (gen_forms.py).
"""
NAMES = {
    # 7.1 moves, immediates, special registers
    606: 'copy', 610: 'copy16', 612: 'copy_u', 574: 'ldimm0', 575: 'ldimm0h', 12715: 'ldimm', 14980: 'rld', 14981: 'rld16',
    # 7.2 integer
    11079: 'iadd_imm', 11082: 'iadd', 12592: 'isub', 11756: 'imul', 11757: 'imad', 11084: 'sxt16', 11758: 'imad16', 12591: 'isub_imm', 11754: 'imad_imm',
    # 7.3 float
    1020: 'fadd', 3312: 'fmul', 2212: 'ffma', 3680: 'frcp', 3872: 'frsqrt', 1294: 'fexp2', 2592: 'flog2', 3320: 'fsetexp',
    # 7.4 compare, select
    10605: 'fsel', 12290: 'isel', 12297: 'isel_cmp', 12299: 'isel3', 11169: 'icmp_flag_imm', 11170: 'icmp_flag', 11172: 'icmp_flag16', 5659: 'fcmp_flag',
    # 7.5 logic and shifts
    443: 'and', 14496: 'or', 17880: 'xor', 15312: 'shl', 17166: 'lshr', 16959: 'ashr', 15311: 'shl_imm', 16957: 'ashr_imm', 17165: 'lshr_imm',
    # 7.6 conversions
    12104: 'int2flt', 10225: 'flt2int',
    # 7.9 control flow
    602: 'if_push', 603: 'if_push_not', 597: 'pop', 595: 'mask_ret', 478: 'jump', 482: 'jump_cond', 599: 'brk', 598: 'brk_not', 706: 'end', 14404: 'nop',
    # 7.9 memory
    13555: 'ld32', 13519: 'ld_sub', 13564: 'ld64', 13582: 'ld128', 13573: 'ld96', 17333: 'st32', 17297: 'st_sub', 17342: 'st64', 17360: 'st128', 17351: 'st96',
    17339: 'st32_off', 13237: 'tg_ld', 13234: 'tg_ld_v', 14209: 'tg_st', 14206: 'tg_st_v', 466: 'barrier', 615: 'st_stack',
    10914: 'atom_dev_lane', 10918: 'atom_dev', 10919: 'atom_dev_b', 10915: 'atom_dev_lane_b', 10962: 'atom_dev_ret', 10963: 'atom_dev_cas', 12634: 'atom_tg', 12635: 'atom_tg_cas',
    12667: 'atom_tg_b',
    # 7.7 simd reductions
    17026: 'simd_iadd', 17050: 'simd_smin', 17042: 'simd_smax', 17066: 'simd_umin', 17058: 'simd_umax', 16982: 'simd_and', 17034: 'simd_or', 17074: 'simd_xor',
}
