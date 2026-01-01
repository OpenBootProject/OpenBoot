# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""the list of sets that batch m5d corrects (data only: setindex reads it without importing the builders)"""
A14_WHY = ('the index-list trailer word (IndexTrailer.buffer_words_m1, the index buffer size in words - 1 measured from the index buffer address; DB render_state "indexed draw words") was written from the '
           'indirect arguments\' index count (6 x 2 = 12 bytes, words_m1 2) while the index buffer address is the buffer start and the device fetches indices [first_index, first_index + count) = [2, 8): '
           'with a 12-byte extent only [2, 6) is inside, one whole triangle, which is exactly what the hardware drew (regression run reg-2611211704, id 302: 0 of 3820 readable pixels differ from the '
           'description rendered with one triangle per instance). Rule indexed_draw now gives an indirect indexed draw the index buffer bytes after its offset (16 bytes, words_m1 3): the driver cannot know the '
           'count of an indirect draw. Every capture has first index 0 and a buffer of exactly count x size bytes, where both readings coincide. Only that one stream word differs from the old .rpl; '
           'the expected picture and every sidecar are unchanged')

# (old set, new set, m4 combination name, reason)
CORRECTED = [
    ('gen_c_a14_indirect_idx_first_base_inst', 'gen_c_a14_indirect_idx_first_base_inst_r2', 'a14_indirect_idx_first_base_inst', A14_WHY),
]
