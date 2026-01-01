#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen rules of the builder (M2): the functions and constant tables behind every `rule:<id>` tag of build.py, with status and evidence.

Status: P = proven (reference statement, one-change scene pair, ANSWER block of the open-questions list); H = inference or census (a class constant: the value seen in every captured pass of
the class, the exceptions listed); C = a convention copied from macOS (a value, not a derivation).  `RULES[id]` = (status, rule, evidence).  Census numbers are corpus 3 (271 scenes) and
are recomputed by tests/test_build_rules.py, so a rule text cannot drift from the data.

    python3 -m tools.agxgen.rules       # the rule table as text (m2-report.md embeds it)
"""
import math
import sys

try:
    from . import formats
    from .gen import agx3_desc_pack as D
    from .gen import agx3_pack as P
except ImportError:                        # run as a script from tools/agxgen
    import formats
    from gen import agx3_desc_pack as D
    from gen import agx3_pack as P

class NotSupported(ValueError):
    """the builder does not handle this description.  `reason` is the text, `features` the stable keys of every unsupported feature found (the scoreboard ranks by them)"""
    def __init__(self, reason, features=None):
        ValueError.__init__(self, reason)
        self.reason = reason
        self.features = list(features) if features else [_feature_of(reason)]


def _feature_of(reason):
    import re
    return re.sub(r'\s+', ' ', re.sub(r'[0-9]+(x[0-9]+)?', 'N', reason.split(' (')[0])).strip()


SW3 = {v: k for k, v in D.ENUMS['Swizzle3'].items()}
SW2 = {v: k for k, v in D.ENUMS['Swizzle2'].items()}

COMPARE_TO_ZFUNC = {'never': 'Never', 'less': 'Less', 'equal': 'Equal', 'less_equal': 'LessEqual', 'greater': 'Greater', 'not_equal': 'NotEqual', 'greater_equal': 'GreaterEqual', 'always': 'Always'}


# ---------------------------------------------------------------- texture states (reference 5.9, texfmt.build_state)
def _tex_common(f, w, h, compressed, lossy=False):
    d = {'type': 'Tex2D', 'format_hi': f.code >> 8, 'format_lo': f.code & 0xff, 'width_m1': w - 1, 'height_m1': h - 1, 'srgb': f.srgb,
            'compressed_w1': compressed, 'compressed_w3': compressed}
    if lossy:                      # rule lossy_target (H, r3_fbc_lossy): byte 3 of word 5 = 0x30 for a lossy compressed target
        d['unk_014_b24'] = 0x30
    return d


def read_state(f, w, h, compressed, lossy=False, layers=1):
    """TexStateRead fields of a 2-D, 1-level, 1-sample render-target texture (the read form of the attachment sets)"""
    d = _tex_common(f, w, h, compressed, lossy)
    for i, nm in enumerate(('swz_r', 'swz_g', 'swz_b', 'swz_a')):
        d[nm] = SW3[f.rswz >> (3 * i) & 7]
    if layers > 1:                                    # rule layered_target (H, r2_f_layered): array texture, depth - 1 = layers - 1, word 3 bit 30
        d.update({'type': 'Tex2DArray', 'depth_m1': layers - 1, 'unk_00c_b30': 1})
    return d


def write_state(f, w, h, compressed, lossy=False, layers=1):
    """TexStateWrite (PBE store state) fields: the same words with the 8-bit write swizzle"""
    d = _tex_common(f, w, h, compressed, lossy)
    d['srgb'] = False              # the PBE store state carries no sRGB bit (r_fmt_srgb8 equals r_tri here; the conversion is in the shader)
    for i, nm in enumerate(('swz_r', 'swz_g', 'swz_b', 'swz_a')):
        d[nm] = SW2[f.wswz >> (2 * i) & 3]
    if layers > 1:                                    # rule layered_target (H): the PBE state keeps the layer count in unk_00c_b26 (4 for four layers)
        d.update({'type': 'Tex2DArray', 'depth_m1': layers - 1, 'unk_00c_b26': layers})
    return d


# ---------------------------------------------------------------- descriptor templates (corpus constants of the class "one colour target, draw pass")
ATTACH_SAMPLERS = {'sampler_0.max_lod': 15.0, 'sampler_0.pixel_coords': 1, 'sampler_0.compare_unk': 0xe,
                   'sampler_1.wrap_s': 'Border', 'sampler_1.wrap_t': 'Border', 'sampler_1.wrap_r': 'Border', 'sampler_1.pixel_coords': 1, 'sampler_1.compare_unk': 0xe}
ATTACH_SET = [{'unk_168': 2, 'target_mask_copy': 1}, {'unk_168': 0x1000002}]          # set 0 / set 1 of AttachSet1
NOCOLOUR_ATTACH_SET = {'target_mask_word.size_class': 1, 'target_mask_word.unk_000_b19': 8}          # AttachSet0 of a pass without colour attachment (H: r2_t_depthonly)
ATTACH_COMMON = {'unk_1f0[0]': 1.0, 'unk_1f0[3]': 1.0, 'tile_format[0].tile_format': 0x83, 'tile_format[0].tile_slot': 0x40,
                 'target_mask_word.target_mask': 1, 'target_mask_word.size_class': 1}
DEFAULT_SAMPLER = {'wrap_s': 'Border', 'wrap_t': 'Border', 'wrap_r': 'Border', 'pixel_coords': 1, 'compare_unk': 0xe}


def attach_tail(fmt='rgba8_unorm', ncolor=1, samples=1, layers=1):
    """[(offset in ATTACH, bytes, [(site offset in the block, form, target offset in ATTACH)])]: four constant blocks of the attachment pool that no typed object covers (Q9: "D1 +0x820 /
    +0x874 / +0x8bc / +0xb7c blocks equal in 210/210 draw scenes", H copy).  The first holds a pointer to ATTACH+0x828 (a q64 site in every proven container).  For the other colour formats
    two bytes of it (+0x82d = tile format word & 0x1f, +0x82f = 4 * components) and, for 16-byte formats, two bytes of the second block (+0x878 / +0x879 = 01 01) follow the format (rule
    attach_tail_format, H: r_fmt_* scenes, 11 formats)"""
    word = formats.TILE_FORMAT_WORD[fmt] & 0x1f
    ncomp = formats.NCOMP[fmt]
    b1 = bytearray(bytes(8) + bytes.fromhex('0000000000030210'))
    b1[13] = word
    b1[15] = 4 * ncomp
    if layers > 1:                                               # rule layered_target (H): byte +0x82e = the low nibble of the texture type (2 = Tex2D, 3 = Tex2DArray, 4 = Tex2DMS in the MSAA tail)
        b1[14] = 0x03
    elif samples > 1:
        b1[14] = 0x04
    b2 = bytearray(bytes.fromhex('01000000810040000000000000000000'))
    if formats.FORMATS[fmt].bpp == 16:
        b2[4], b2[5] = 0x01, 0x01
    if samples > 1:                                              # rule msaa_store_only (H, r3_ms4_store): the one-target tail with 0x80 | samples at +0x878
        b2[4] = 0x80 | samples
    if ncolor > 1:                                              # rule mrt_attachments (H, r_mrt4, r_mrt4_f16): one 4-byte record (word, 02, 4 * components, 00) per target from +0x82d, the target mask at +0x874,
        bpp = formats.FORMATS[fmt].bpp                          # (01, log2(total bytes / 8), 40) at +0x878 instead of (0x81, 00, 40), the byte offset i * bpp of target i at +0x880 + 4 * (i - 1)
        b1 = bytearray(bytes(8) + bytes(5) + bytes(4 * ncolor + 3))
        for ti in range(ncolor):
            b1[13 + 4 * ti: 16 + 4 * ti] = bytes((word, 0x02, 4 * ncomp))
        b2 = bytearray(0x18)
        b2[0] = (1 << ncolor) - 1
        tile = max(8, (bpp * ncolor + 7) // 8 * 8)             # G3DEC 2.a (g3_rgba8x6_cs, g3_f16x8): the tile bytes are a multiple of 8 (NOT a power of two) and the halfword = (tile / 8) << 7 | samples
        hw = (tile // 8) << 7 | 1
        b2[4], b2[5], b2[6] = hw & 0xff, hw >> 8, 0x40
        for ti in range(1, ncolor):
            b2[12 + 4 * (ti - 1)] = ti * bpp
    return [(0x820, bytes(b1), [(0, 'q64', 0x828)]),
            (0x874, bytes(b2), []),
            (0x8bc, bytes.fromhex('ffffffff000000000000000000000000'), []),
            (0xb89, bytes.fromhex('800600008006000000006000000000008006'), [])]


def integer_attach_tail(fmt, ncolor, data_bytes, write_state, rt_sym, tag_sym):
    """rule integer_tail (H, r3_fmt_r32uint, r3_fmt_rgba8uint, r3_fmt_rgba32sint): the end-of-tile program of an integer colour format reads a second set of descriptors: a copy of the store set at
    +0x8c0 (its list pointer names +0x8e0, 24 bytes of ff, the PBE write state at +0x8e0) and a copy of the tail blocks of +0x820 .. +0x8bc at +0xae0 .. +0xb7c (+0x2c0; the first pointer names +0xae8,
    the word at +0xb34 is 1).  `write_state` = the 32 bytes of the PBE write state (base / tag are sites), rt_sym / tag_sym its two targets.  Returns the blocks of the whole tail"""
    try:
        from .packrt import Sym
    except ImportError:
        from packrt import Sym
    base = attach_tail(fmt, ncolor)
    keep = [(o, d, st) for (o, d, st) in base if o != 0x8bc]
    word = formats.TILE_FORMAT_WORD[fmt] & 0x1f
    ncomp = formats.NCOMP[fmt]
    b2 = [x for x in base if x[0] == 0x874][0][1]
    out = keep + [(0x8bc, bytes.fromhex('ffffffff'), []),
                  (0x8c0, bytes(8), [(0, 'q64', Sym('ATTACH', 0x8e0))]),
                  (0x8c8, b'\xff' * 24, []),
                  (0x8e0, bytes(write_state), [(8, 'sh4', rt_sym), (16, 'sh4', tag_sym)]),
                  (0xae0, bytes(8), [(0, 'q64', Sym('ATTACH', 0xae8))]),
                  (0xaed, bytes((word, 0x02, 4 * ncomp)), []),
                  (0xb34, bytes([1]) + bytes(3) + bytes(b2[4:7]), []),
                  (0xb7c, bytes.fromhex('ffffffff0000000000000000'), [])]
    return out


def msaa_attach_tail(n, ms_data, state_ms, state_resolve, resolve_data, store_and_resolve=False, ms_role='RT_MS0'):
    """the attachment-pool tail of a pass with an MSAA colour target and a resolve target (rule msaa_surface, H: r_ms2, r_ms4, r_ms8; the 4x scenes share the 4x block): constants, the bit pattern
    0x80 | samples at +0x878 / +0xb38, two texture states (the multisample surface at +0x8e0, the resolve target at +0x9e0) and pointers (q64 to the pool itself, sh4 words of the two states, a q64 to the
    start of the USC heap).  [(offset in ATTACH, bytes, [(site offset in the block, form, target Sym)])]; state_ms / state_resolve = the 32-byte texture states (their base / tag words are sites)"""
    try:
        from .packrt import Sym
    except ImportError:
        from packrt import Sym
    A = 'ATTACH'
    z = bytes
    blocks = [
        (0x820, bytes(8), [(0, 'q64', Sym(A, 0x828))]),
        (0x82d, bytes.fromhex('030410'), []), (0x84d, bytes.fromhex('030210'), []), (0x874, bytes((1, 0, 0, 0, 0x80 | n, 0x00, 0x40)), []),
        (0x8bc, bytes.fromhex('ffffffff'), []),
        (0x8c0, bytes(8), [(0, 'q64', Sym(A, 0x8e0))]),
        (0x8c8, b'\xff' * 24, []),
        (0x720, bytes(state_resolve), [(8, 'sh4', Sym('RT_COLOR0', 0)), (16, 'sh4', Sym('RT_COLOR0', resolve_data))]),
        (0x8e0, bytes(state_ms), [(8, 'sh4', Sym(ms_role, 0)), (16, 'sh4', Sym(ms_role, ms_data))]),
        (0x9e0, bytes(state_resolve), [(8, 'sh4', Sym('RT_COLOR0', 0)), (16, 'sh4', Sym('RT_COLOR0', resolve_data))]),
        (0xae0, bytes(8), [(0, 'q64', Sym(A, 0xae8))]),
        (0xaed, bytes.fromhex('030410'), []), (0xb0d, bytes.fromhex('030210'), []),
        (0xb30, bytes.fromhex('0000000001010000'), []) if store_and_resolve else (0xb30, bytes(8), [(0, 'q64', Sym('USC_HEAP', 0))]),     # store-and-resolve: a literal 0x10100000000 (r3_ms4_sr), resolve only: a pointer to the USC heap
        (0xb38, bytes((0x80 | n, 0x00, 0x40)), []),
        (0xb7c, bytes.fromhex('ffffffff000000000000000000000000'), []),
        (0xe49, bytes.fromhex('800600008006000000006000000000008006'), []),
    ]
    return blocks


def nocolour_attach_tail():
    """a pass without colour attachment keeps one block of the attachment pool tail, at +0x301 (the colour class has it at +0xb89): rule nocolour_attach, H (r2_t_depthonly, r3_d*_only, r3_s8_only)"""
    return [(0x301, bytes.fromhex('800600008006000000006000000000008006'), [])]


# ---------------------------------------------------------------- submit command constants of the class "draw pass" (one colour target, TA path without kernels)
SUBMIT_HEADER = {'unk_088': 4, 'stage_mask': 0x8, 'stage_mask_2': 0x10}
USER_DRAW_PASS = {'ptc_gtp_reload': 0x4054b, 'ptc_frg_reload': 0x104054b, 'user4b_a738_flag': 1, 'tile_bg_marker': 0x4040404, 'tile_bg_program_flag': True,
                  'tile_program_flag': 0x100000, 'unk_6ac': 8, 'flag_63c_b8': True, 'flag_63c_b9': True, 'pass_flag_7d8_b0': 1, 'zls_pass_654': 1, 'tile_width': 0x20,
                  'tile_height': 0x20, 'msaa_mode': 0, 'process_tiles': True, 'depth_clear_value': 0x3f800000, 'layer_count': 1}
BG_BASE = 0xffff800000000000


def load_flags(load):
    """user bits that follow the colour load action (rule nodraw_pass, H): pass_flag_7d8_b0 = 1 for Clear (the draw class's 1 in every Clear scene), flag_63c_b9 = 1 unless the load is DontCare; census of
    the no-draw background-path scenes of corpus 3 (r2_clrsz_1x1, r2_clr_C_D / D_S / D_D / L_S / L_D) and the 158 clear / store draw scenes"""
    return {'pass_flag_7d8_b0': int(load == 'clear'), 'flag_63c_b9': load != 'dontcare'}


def background_words(load, earlier_pass):
    """(background_program_word, partial_background_word) of a pass whose programs include the background ones (rule bg_words, H): 0xffff800000000000 | 0x40 when no earlier render pass wrote the target
    (every draw scene, r2_clrsz_1x1), without the 0x40 bit when one did (r2_clr_C_D, L_S, L_D, the clrdraw scenes); a DontCare load after an earlier pass has the bare 0x40 as background word and the
    plain 0xffff800000000000 as partial word (r2_clr_D_S, D_D, r2_clrdraw_D_S).  Exceptions of the census (carried, not derived): r3_rt_cube3 / r3_rt_slice1 have 0x40 in the partial word"""
    if not earlier_pass:
        return BG_BASE | 0x40, BG_BASE | 0x40
    if load == 'dontcare':
        return 0x40, BG_BASE
    return BG_BASE, BG_BASE


NODRAW_HEADER = {'stage_mask': 0}          # rule nodraw_pass (H): submit header stage_mask of a pass without vertex work (r2_clrsz_1x1; 8 with draws)
NODRAW_COMPRESSED_USER = {'pass_flag_7d8_b2': 1, 'process_tiles': False}          # rule nodraw_pass (H): the same, for a compressed target (the five load / store scenes after a prefill pass; the uncompressed 1x1 keeps the draw-class 0 / True)
NODRAW_USER = {'ptc_gtp_reload': 0x54b, 'user4b_a738_flag': 0, 'zls_pass_654': 0}          # rule nodraw_pass (H): the words a draw-class pass without draws sets differently from one with draws (r2_clrsz_1x1 against r2_t0)
TRAILER_ENTRY = {'unk_010': 0xc}


# ---------------------------------------------------------------- the TA clear class (no draws; buildclear.py; reference 5.8 fast-clear recipe)
TA_CLEAR_FR2 = {'fragment_control.tag_write_disable': True, 'front_face.conservative_depth': 0, 'front_face.object_type': 'PointSprite', 'back_face.conservative_depth': 0, 'back_face.object_type': 'PointSprite'}
TA_CLEAR_FR = {'fragment_control.stencil_test_enable': True, 'front_face.depth_write_disable': True, 'front_face.unk_22': 3, 'front_face.depth_function': 'Always', 'back_face.depth_write_disable': True,
               'back_face.unk_22': 3, 'back_face.depth_function': 'Always', 'front_stencil.compare': 'Always', 'back_stencil.compare': 'Always'}
TA_CLEAR_SUBMIT_HEADER = {'unk_088': 4, 'stage_mask': 0x10, 'stage_mask_2': 0x10}
TA_CLEAR_USER = {'ptc_gtp_reload': 0x54b, 'ptc_frg_reload': 0x104054b, 'ta_clear_flag_245': 1, 'ta_clear_flag_249': 1, 'unk_6ac': 8, 'tile_width': 0x20, 'tile_height': 0x20, 'layer_count': 1}


COLOUR_FORMATS = ('rgba8_unorm', 'bgra8_unorm')          # the colour formats whose attachment-set words are derived and checked (r2_t0 class, r_fmt_bgra8)
DEPTH_FORMATS = ('depth32_float', 'depth32_float_stencil8', 'depth16_unorm')
STENCIL_OPS = {'keep': 'Keep', 'zero': 'Zero', 'replace': 'Replace', 'increment_clamp': 'IncrClamp', 'decrement_clamp': 'DecrClamp', 'invert': 'Invert', 'increment_wrap': 'IncrWrap', 'decrement_wrap': 'DecrWrap'}


def depth_user(pl):
    """user-block words of a depth / stencil attachment (cleared, stored or not): ZLS control bits 2 / 6 (compressed depth load / store, i.e. tag plane) and 19 (store), extent, pass count (2 when a
    plane is stored, else 1: r_dep_s8 = 1, r3_st_s8_store = 2, r_dep_d32s8 = 2), clear value as f32 (reference 5.6; r2_t_depth0 against r2_t0).  Plane addresses are layout symbols.
    depth16_unorm (M3c, H, r_dep_d16 / r3_d16_only): z_format D16, device flag +0x133c, clear value = round(clear * 65535).  Stencil alone (r_dep_s8): no depth bits"""
    import struct
    d = pl.depth
    st = pl.desc.targets.stencil
    stored = (d is not None and d.store == 'store') or (st is not None and st.store == 'store')
    spec = {'zls_width_m1': pl.width - 1, 'zls_height_m1': pl.height - 1, 'zls_pass_654': 2 if stored else 1}
    if d is not None:
        spec.update({'unk_3c8_b2': True, 'z_tag_plane': True, 'z_store': d.store == 'store'})
        if d.store != 'store':                  # rule depth_dontcare (H, r_ms4_depth: one scene): user flag +0x7d8 bit 3 set, z_store clear
            spec['pass_flag_7d8_b3'] = 1
        if d.format == 'depth16_unorm':
            spec.update({'z_format': 'D16', 'device_flag_133c': True, 'depth_clear_value': int(round(d.clear * 65535))})
        else:
            spec['depth_clear_value'] = struct.unpack('<I', struct.pack('<f', d.clear))[0]
    if st is not None:                        # stencil: compressed + tag plane bits, clear value; the flag at +0x7dc is set when the stencil is NOT stored (r_dep_d32s8 vs r_dep_d32; r3_st_*_store: 0)
        spec.update({'unk_3c8_b4': True, 's_tag_plane': True, 'stencil_clear_value': st.clear & 0xff, 'pass_flag_7dc': 0 if st.store == 'store' else 1, 's_store': st.store == 'store'})
    return spec


SAMPLE_POSITIONS = {1: [(8, 8)],
                    2: [(12, 12), (4, 4)],
                    4: [(6, 2), (14, 6), (2, 10), (10, 14)],
                    8: [(9, 5), (7, 11), (13, 9), (5, 3), (3, 13), (1, 7), (11, 15), (15, 1)]}
MSAA_USER = {2: {'msaa_mode': 0x20000, 'tile_width': 0x20, 'tile_height': 0x20}, 4: {'msaa_mode': 0x40000, 'tile_width': 0x20, 'tile_height': 0x10},
             8: {'msaa_mode': 0x40000, 'tile_width': 0x10, 'tile_height': 0x10}}


def sample_positions(n):
    """[(x, y)] in 1/16 pixel of the standard sample pattern of n samples (user words +0x84c..; D0 +0x40.. as x / 16, y / 16): 1 = the pixel centre; 2, 4 and 8 samples from r_ms2, r_ms4, r_ms8 (P: the
    positions of the user block and the D0 floats agree in every MSAA scene)"""
    if n in SAMPLE_POSITIONS:
        return SAMPLE_POSITIONS[n]
    raise NotSupported('MSAA sample positions')


def size_class(bytes_per_pixel):
    """TargetMaskWord.size_class: per-pixel size class of all colour targets together (H): <= 8 bytes 1, 16 bytes 2, 32 bytes 4 (r_mrt4, r_mrt4_f16; = bytes / 8)"""
    return max(1, bytes_per_pixel // 8)


def msaa_target_mask(n):
    """D1 target_mask_word bits 4..: 0x50 / 0xa0 / 0xf0 for 2 / 4 / 8 samples = 5 * log2(samples) in the second nibble (H: r_ms2, r_ms4, r_ms8)"""
    return (5 * (n.bit_length() - 1)) << 4


def output_class(outputs):
    """IndexExtra.output_class (Q7, H): 7 for <= 9 vertex outputs (243 scenes), 6 for 10, 0 for 36; 11..35 outputs are in no scene"""
    if outputs <= 9:
        return 7
    if outputs == 10:
        return 6
    if outputs == 36:
        return 0
    raise NotSupported('index-list output class of N vertex outputs unknown (Q7)')


# ---------------------------------------------------------------- PPP records
def _viewport(pl):
    v = pl.raster.viewports[0]
    return v


def clip_rect(pl, k=0):
    """(min_x, min_y, max_x, max_y): the draw's viewport rectangle intersected with its scissor rectangle (if any) and the render area, in whole pixels.  k = viewport / scissor index (several
    viewports: rule viewport_array); with one scissor and several viewports every viewport takes that scissor"""
    v = pl.raster.viewports[min(k, len(pl.raster.viewports) - 1)]
    x0, y0, x1, y1 = max(0, int(v.x)), max(0, int(v.y)), min(pl.width, int(v.x + v.w)), min(pl.height, int(v.y + v.h))
    sc = pl.raster.scissors or []
    for s in (sc[min(k, len(sc) - 1):][:1] if len(sc) > 1 else sc):
        x0, y0, x1, y1 = max(x0, s.x), max(y0, s.y), min(x1, s.x + s.w), min(y1, s.y + s.h)
    return x0, y0, x1, y1


def vs_source(pl):
    return (pl.desc.shaders[pl.pipeline.vs].source or '') if pl.pipeline.vs is not None else ''


def uses_layer_index(pl):
    """the vertex function writes [[render_target_array_index]] (rule layered_target): not a varying; PppOs.output_select.unk_19 = 3"""
    return '[[render_target_array_index]]' in vs_source(pl)


def uses_viewport_array(pl):
    """the vertex function writes [[viewport_array_index]] (rule viewport_array): the output is not a varying and PppOs.output_select.unk_19 is set"""
    return '[[viewport_array_index]]' in vs_source(pl)


def n_viewports(pl):
    return len(pl.raster.viewports)


def viewport_array_record(pl):
    """PppViewportArray2 (two viewports, rule viewport_array, H: r3_scis_array): per viewport k the region clip of clip_rect(k) in 32-pixel tiles and the transform of viewport k"""
    if n_viewports(pl) != 2:
        raise NotSupported('%d viewports' % n_viewports(pl))
    spec = {}
    for k, v in enumerate(pl.raster.viewports):
        x0, y0, x1, y1 = clip_rect(pl, k)
        for nm, val in (('min_x', x0 // 32), ('min_y', y0 // 32), ('max_x', (x1 - 1) // 32), ('max_y', (y1 - 1) // 32)):
            spec['region_clip[%d].%s' % (k, nm)] = val
        spec.update({'viewport[%d].translate_x' % k: v.x + v.w / 2.0, 'viewport[%d].scale_x' % k: v.w / 2.0, 'viewport[%d].translate_y' % k: v.y + v.h / 2.0,
                     'viewport[%d].scale_y' % k: -v.h / 2.0, 'viewport[%d].translate_z' % k: v.znear, 'viewport[%d].scale_z' % k: v.zfar - v.znear})
    return spec


def scissor_entries(pl):
    """[entry spec] of the scissor array beyond entry 0: one per scissor rectangle when the draw sets several (rule viewport_array: entry k + 1 = viewport k intersected with scissor k),
    else the single entry of scissor_entry"""
    if n_viewports(pl) > 1:
        out = []
        for k in range(n_viewports(pl)):
            x0, y0, x1, y1 = clip_rect(pl, k)
            out.append({'min_x': x0, 'min_y': y0, 'max_x': x1, 'max_y': y1})
        return out
    e = scissor_entry(pl)
    return [e] if e is not None else []


def tile_aligned(pl):
    """True when every edge of clip_rect is a multiple of the 32-pixel tile or lies on the render area's edge: the region clip alone does the clipping (r2_t_scis32 / 64 / 128 / 256),
    otherwise the draw also selects a scissor entry (r2_t_scis16 / 48, r2_t_scissor, r2_t_vp).  H: 6 one-change scissors and the viewport scenes of corpus 3"""
    x0, y0, x1, y1 = clip_rect(pl)
    return all(e % 32 == 0 or e == lim for e, lim in ((x0, 0), (y0, 0), (x1, pl.width), (y1, pl.height)))


def scissor_entry(pl):
    """the scissor entry the draw selects, or None (rule scissor_region_clip, H): needed unless the clip rectangle (viewport and scissor intersected) is tile-aligned.
    Entry fields are integers (r2_t_vp one-change pair against r2_t0; r2_t_scissor, r2_t_scis16 / 48)."""
    if tile_aligned(pl):
        return None
    x0, y0, x1, y1 = clip_rect(pl)
    return {'min_x': x0, 'min_y': y0, 'max_x': x1, 'max_y': y1}


def program_heap_size(samples):
    """size of the program (pipeline) heap allocation: 0x3c000 for a multisampled pass, else 0x70000 (rule program_heap_size, H by answer Q19 E: the allocation class of the encoder; census 20 of 20
    multisampled single-heap scenes and 229 of 229 others, tests/test_m5a_rules.py).  Replaces the size of the context donor's heap item"""
    return 0x3c000 if samples > 1 else 0x70000


def region_clip(pl):
    """PppViewport.region_clip: the 32-pixel tile range of the clip rectangle, i.e. the viewport intersected with the scissor and the render area (answer Q17 item 1, P: ClipRectContextGen3::
    updateClipRegions; min = x0 >> 5, max = (x1 - 1) >> 5): the viewport narrows the region clip.  Census over the captured single-viewport draw passes: tests/test_m5a_rules.py"""
    x0, y0, x1, y1 = clip_rect(pl)
    if x1 <= x0 or y1 <= y0:
        raise NotSupported('empty clip rectangle (the driver writes {0x80000000, 0}: not captured)', ['empty_clip_rect'])
    return {'region_clip.min_x': x0 // 32, 'region_clip.min_y': y0 // 32, 'region_clip.max_x': (x1 - 1) // 32, 'region_clip.max_y': (y1 - 1) // 32}


def viewport_record(pl):
    """PppViewport: region clip over the render area in 32-pixel tiles (last tile index, reference 5.5) and the viewport transform tx = x + w/2, sx = w/2, ty = y + h/2, sy = -h/2,
    tz = znear, sz = zfar - znear"""
    v = _viewport(pl)
    spec = region_clip(pl)
    spec.update({'viewport.translate_x': v.x + v.w / 2.0, 'viewport.scale_x': v.w / 2.0, 'viewport.translate_y': v.y + v.h / 2.0, 'viewport.scale_y': -v.h / 2.0,
            'viewport.translate_z': v.znear, 'viewport.scale_z': v.zfar - v.znear})
    return spec


PRIMITIVE_ENUM = {'points': 'Points', 'lines': 'Lines', 'line_strip': 'LineStrip', 'triangles': 'Triangles', 'triangle_strip': 'TriangleStrip'}
OBJECT_TYPE = {'points': 'PointSprite', 'lines': 'Line', 'line_strip': 'Line', 'triangles': 'Triangle', 'triangle_strip': 'Triangle'}


def is_triangle_class(primitive):
    return primitive in ('triangles', 'triangle_strip')


def draw_primitives(x):
    """primitives the driver counts for one draw (drawPrimitives / drawIndexedPrimitives, hardware fact): points n, lines n >> 1, line strip n - 1, triangles n // 3, triangle strip n - 2 (never below 0),
    times the instance count; n = the vertex count, for an indexed draw the index count.  None when the count is not known (indirect, mesh, patch draws, tile dispatch)"""
    if x.indirect is not None or x.kind not in ('draw', 'draw_indexed'):
        return None
    n = x.index.count if x.kind == 'draw_indexed' else x.vertex_count
    if n is None:
        return None
    p = {'points': n, 'lines': n >> 1, 'line_strip': n - 1, 'triangles': n // 3, 'triangle_strip': n - 2}[x.primitive]
    return max(p, 0) * (x.instance_count or 1)


def primitive_count_flag(d):
    """tile_bg_program_flag by the driver's own rule (rule tile_bg_program_flag, P: hardware fact, endRenderPassCommon line 517; answers Q13 C and Q16): bit set iff the pass has at least one
    draw, the primitive count is known (no indirect / mesh / patch draw) and the sum of primitives * instances is below 5.  Census: 233 of the 234 captured passes with a draw; the exception is the
    tile dispatch r2_tile_fn (flag True), which the builder refuses"""
    if not d.draws:
        return False
    total = 0
    for x in d.draws:
        c = draw_primitives(x)
        if c is None:
            return False
        total += c
    return total < 5


def tile_bg_program_flag(d, outputs=None, loads_via_buffer=False):
    """user flag tile_bg_program_flag: the driver's primitive-count rule (primitive_count_flag); outputs / loads_via_buffer are no longer inputs (they were the stand-ins of the earlier census
    threshold: the 36-output class and the buffer-loading programs are exactly the scenes with 5 or more primitives)"""
    return primitive_count_flag(d)


def _fs_source(pl):
    return (pl.desc.shaders[pl.pipeline.fs].source or '') if pl.pipeline.fs is not None else ''


def interpolation(pl):
    """'flat' / 'noperspective' / 'smooth': the interpolation qualifier of the fragment shader's stage_in colour ([[flat]], [[center_no_perspective]]); it applies to all varying components
    (r2_f_interp_flat: flat 4 smooth 0; r2_f_interp_noperspective; the corpus has no mixed case, H)"""
    s = _fs_source(pl)
    return 'flat' if '[[flat]]' in s else 'noperspective' if '[[center_no_perspective]]' in s else 'smooth'


def uses_barycentric(pl):
    return '[[barycentric_coord]]' in _fs_source(pl)


def uses_point_coord(pl):
    return '[[point_coord]]' in _fs_source(pl)


def cf_binding_count(smooth, flat, noperspective, pl):
    """PppFs.cf_binding_count (P over 199 of 201 pipelines of the GENERATED scenes, static analysis: the count belongs to the compiled pipeline, H): sum over smooth / flat / noperspective of
    ceil(components / 4), plus 1 when any component is smooth (the perspective W coefficient); `[[barycentric_coord]]` adds 2 (r2_f_bary, one scene) and `[[point_coord]]` adds 1 (r2_f_pointcoord, one
    scene): those two are H.  has_cf_bindings (word 1 bit 8) is count > 0 (P, 271 of 271)"""
    n = sum((c + 3) // 4 for c in (smooth, flat, noperspective)) + (1 if smooth else 0)
    return n + (2 if uses_barycentric(pl) else 0) + (1 if uses_point_coord(pl) else 0)


def writes_depth(pl):
    """the fragment function has a depth output (`[[depth(any)]]` / `[[depth(less)]]` / `[[depth(greater)]]`); rule depth_output"""
    return '[[depth(' in _fs_source(pl)


def output_select_varyings(outputs):
    """PppOs.output_select.varyings: the vertex shader writes varyings beyond the 4-component position-class outputs (outputs > 4); H, census by tests/test_build_rules.py"""
    return outputs > 4


def cull_record(pl):
    """CullWord: cull front / back, front face CCW (bit 16), depth clip (bit 10); reference 5.4"""
    rs = pl.raster
    return {'cull.cull_front': rs.cull == 'front', 'cull.cull_back': rs.cull == 'back', 'cull.front_face_ccw': rs.front_face == 'ccw',
            'cull.depth_clip': rs.depth_clip == 'clip', 'cull.depth_clamp': rs.depth_clip == 'clamp'}


def stencil_face(f):
    return {'write_mask': f.write_mask & 0xff, 'read_mask': f.read_mask & 0xff, 'depth_pass_op': STENCIL_OPS[f.pass_op], 'depth_fail_op': STENCIL_OPS[f.depth_fail_op],
            'stencil_fail_op': STENCIL_OPS[f.fail_op], 'compare': COMPARE_TO_ZFUNC[f.compare]}


def stencil_active(ds):
    """the stencil test is programmed when a face has a compare other than Always or an op other than Keep (r_dep_d32s8: default stencil state with a stencil attachment -> test off, masks 0)"""
    return any(f.compare != 'always' or f.pass_op != 'keep' or f.fail_op != 'keep' or f.depth_fail_op != 'keep' for f in (ds.front_stencil, ds.back_stencil))


def fragment_record(pl, ds=None):
    """PppFr.  Without depth / stencil attachment the driver programs depth Always / no write and stencil compare Always / Keep with the stencil test enabled whatever the depth-stencil
    state says (184 of 184 scenes without attachments, tests/test_build_rules.py); with a depth-only attachment the depth function and write come from the state and the stencil test is off
    (r2_t_depth0 against r2_t0).  Scissor enable when the draw selects a scissor entry.  ds: the draw's depth-stencil state (default: the plan's)"""
    wire = pl.raster.fill == 'lines'
    ds = ds or pl.ds
    ds = ds or pl.ds
    has_st = pl.desc.targets.stencil is not None and stencil_active(ds)
    spec = {'fragment_control.disable_tri_merging': (not is_triangle_class(pl.draw.primitive)) or wire, 'fragment_control.stencil_test_enable': pl.depth is None or has_st,
            'fragment_control.depth_bias_enable': pl.raster.depth_bias is not None,
            'fragment_control.scissor_enable': scissor_entry(pl) is not None,
            'front_stencil.compare': 'Always', 'back_stencil.compare': 'Always'}
    for face in ('front_face', 'back_face'):
        spec[face + '.polygon_mode'] = 'Line' if wire else 'Fill'
        spec[face + '.depth_write_disable'] = True if pl.depth is None else not ds.depth_write
        spec[face + '.depth_function'] = 'Always' if pl.depth is None else COMPARE_TO_ZFUNC[ds.depth_compare]
        spec[face + '.stencil_ref'] = pl.draw.stencil_ref & 0xff if has_st else 0
    if has_st:
        spec['fragment_control.two_sided_stencil'] = True          # also for equal faces (r_st_repl_ne, r_st_inc_eq: both draws)
        for face, sf in (('front_stencil', ds.front_stencil), ('back_stencil', ds.back_stencil)):
            for k, v in stencil_face(sf).items():
                spec[face + '.' + k] = v
    return spec


def reads_framebuffer(pl):
    """True when the fragment function takes the destination colour as an INPUT, `float4 prev [[color(0)]]` in its parameter list (framebuffer fetch); a `[[color(n)]]` in an output struct is no fetch"""
    import re
    if pl.pipeline.fs is None:
        return False
    sh = pl.desc.shaders[pl.pipeline.fs]
    for m in re.finditer(r'fragment\s+[\w:<>]+\s+(\w+)\s*\(([^)]*)\)', sh.source or ''):
        if m.group(1) == (sh.entry or m.group(1)) and '[[color(' in m.group(2):
            return True
    return False


def pass_type(pl):
    """PppFr2.fragment_control.pass_type: Translucent when a colour attachment blends, PunchThrough when the fragment shader discards or the pipeline enables alpha to coverage, else Opaque (r_bl_* pairs against r_bl_off, r_discard; H)"""
    if any(c.blend is not None and c.blend.enabled for c in pl.pipeline.color_attachments):
        return 'Translucent'
    if reads_framebuffer(pl):                              # a fragment shader that reads the destination colour (framebuffer fetch) is translucent (H: r2_f_fbfetch)
        return 'Translucent'
    if pl.pipeline.fs is not None and 'discard_fragment' in (pl.desc.shaders[pl.pipeline.fs].source or ''):
        return 'PunchThrough'
    if pl.pipeline.fs is not None and '[[sample_mask]]' in (pl.desc.shaders[pl.pipeline.fs].source or ''):          # a fragment shader that writes the coverage mask (H: r2_f_smask, r3_ms4_smask)
        return 'PunchThrough'
    if writes_depth(pl):                                    # a shader depth output also makes the pass punch-through (H: r_depth_out)
        return 'PunchThrough'
    if pl.pipeline.alpha_to_coverage:                      # alpha to coverage also makes the pass punch-through (H, r3_a2c_1x: a2c pipeline on a 1x target)
        return 'PunchThrough'
    return 'Opaque'


def fragment_record2(pl):
    """PppFr2: pass type, colour channel enables of RT0 from the write mask (r g b a = bits 0..3), the written-extension field 0x1fff for every non-zero mask (r2_t_wmask0: mask 0 -> 0;
    r_bl_mask: mask r,a -> 0x1fff) and flag_26 for non-triangle primitives and punch-through passes"""
    m = pl.pipeline.color_attachments[0].write_mask if pl.pipeline.color_attachments else ''          # no colour attachment: mask 0 (rule nocolour_attach, H)
    bits = sum(1 << 'rgba'.index(c) for c in m)
    wire = pl.raster.fill == 'lines'
    ot = 'LineFilledTriangle' if wire and is_triangle_class(pl.draw.primitive) else OBJECT_TYPE[pl.draw.primitive]
    pt = pass_type(pl)
    nocol = {'fragment_control.tag_write_disable': True} if pl.color is None else {}            # no colour target: no tag writes (rule nocolour_attach, H: r2_t_depthonly, r3_d*_only, r3_s8_only)
    nocol.update({'colour_mask.rt0_mask': bits, 'colour_mask.rt0_written_ext': 0x1fff if bits else 0, 'fragment_control.pass_type': pt,
            'fragment_control.flag_26': (not is_triangle_class(pl.draw.primitive)) or pt == 'PunchThrough' or wire or uses_barycentric(pl),
            'front_face.polygon_mode_2': wire, 'back_face.polygon_mode_2': wire, 'front_face.object_type': ot, 'back_face.object_type': ot})
    if writes_depth(pl):                                          # rule depth_output (H, r_depth_out): conservative depth 0 for both faces
        nocol.update({'front_face.conservative_depth': 0, 'back_face.conservative_depth': 0})
    return nocol


# ---------------------------------------------------------------- Q10 / Q11 answers (hardware fact): flag bytes of the user block
def primitives(draw):
    """primitives of one direct draw: triangles v/3, strips v-2, lines v/2, line strips v-1, points v (instances not multiplied; indexed draws count their indices)"""
    v = draw.index.count if draw.index is not None and draw.index.count is not None else draw.vertex_count
    p = draw.primitive
    return {'triangles': v // 3, 'triangle_strip': max(0, v - 2), 'lines': v // 2, 'line_strip': max(0, v - 1), 'points': v}[p]


def f247_flag(d, launches=None):
    """user byte +0x247 (P, hardware fact, user-mode driver: byte = (work counter < 63) ? flag : 0).  ONE rule for every pass: the counter is the work the pass launches.
    A pass with direct draws: the counter sums the primitives of the DIRECT draws; the flag is cleared by mesh, tessellation and indirect / executeCommandsInBuffer draws.  A pass without draws runs its
    clears as TA kernels: the counter is the sum of the kernel launch counts (`launches`, buildclear.ClearPlan.launches: 64x64 rgba32f = 64 >= 63 gives 0, rgba8 at 64x64 = 4 gives 1; census over the
    no-draw scenes of corpus 3).  Without `launches` a no-draw pass has no value: NotSupported.  `d` = scenedesc.SceneDesc"""
    draws = list(d.draws)
    if any(x.kind in ('draw_patches', 'draw_mesh') or x.indirect is not None for x in draws) or any(p.kind == 'mesh' or p.tessellation for p in d.pipelines):
        return 0
    direct = [x for x in draws if x.kind in ('draw', 'draw_indexed')]
    if not direct:
        if launches is None:
            raise NotSupported('user byte +0x247 of a pass without draws needs the clear launch counts (sum < 63)', ['f247 without launch counts'])
        return 1 if sum(launches) < 63 else 0
    return 1 if sum(primitives(x) for x in direct) < 63 else 0


def _atts(d):
    t = d.targets
    return list(t.color) + [a for a in (t.depth, t.stencil) if a is not None]


def flag_645(d):
    """user byte +0x645 bit 0 (hardware fact, census 271 scenes: 0 exceptions): 1 when EVERY attachment of the pass is Load-ed and Stored (not "any": r2_clrds_CL / r2_clrds_LC have one such attachment and read 0)"""
    atts = _atts(d)
    return int(bool(atts) and all(a.load == 'load' and a.store == 'store' for a in atts))


def flag_646(d):
    """user byte +0x646 (H, #1741): 1 when the clear runs as TA kernels: a pass without draws (and without tile / mesh pipelines) that clears an attachment it stores"""
    draws = [x for x in d.draws if x.kind in ('draw', 'draw_indexed', 'draw_patches', 'draw_mesh')]
    if draws or any(p.kind in ('mesh', 'tile') for p in d.pipelines):
        return 0
    return int(any(a.load == 'clear' and a.store != 'dontcare' for a in _atts(d)))


def attach_clear(fmt, clear):
    """the four clear colour floats of the D1 attachment sets: the colour as given; integer formats take the integer part of each component as an integer in the 32-bit slot (rule attach_clear_integer,
    H: the integer-format scenes of corpus 3 all clear 0.067 .. 0.267, captured as zero)"""
    c = list(clear) + [0.0] * (4 - len(clear))
    if 'sint' in fmt or 'uint' in fmt:
        import struct
        return [struct.unpack('<f', struct.pack('<I', int(x) & 0xffffffff))[0] for x in c]
    return c


def flag_64d(d):
    """user byte +0x64d (H, #1741): 1 for integer colour formats (it reaches a fast-blit register bit in the kext)"""
    return int(any('sint' in c.format or 'uint' in c.format for c in d.targets.color))


def flag_64e(d):
    """user byte +0x64e (H, #1741): 1 for a D16 depth attachment"""
    return int(d.targets.depth is not None and 'depth16' in d.targets.depth.format)


# ---------------------------------------------------------------- the rule table
RULES = {
    'spare_texture': ('P', 'a texture the scene creates and never attaches (r3_ms4_store: the harness 1x colour texture) has its memory allocated at creation (not at first use) and takes its VA slot in creation order, like a resolve target (0x8000, raw tag fill 0x7f in 0x80 bytes at +0x4000); carried in the description as spare_resolve', 'hardware fact (answer Q19 C: the dump holds the allocation although no pass touched it; the harness runs one process per scene); r3_ms4_store'),
    'program_heap_size': ('H', 'program (pipeline) heap allocation 0x3c000 for a multisampled pass, 0x70000 otherwise; the cause (allocation class of the encoder / pipeline set) is U', 'answer Q19 E (H by census): 20 of 20 multisampled and 229 of 229 other single-heap scenes (tests/test_m5a_rules.py); replaces the size of the context donor\'s heap item'),
    'usc_chain': ('P', 'the USC heap after the 0x26c0 prefix is a CONTIGUOUS chain of code records, each starting 0x40-aligned with a u64 header holding its total size; the shared 0x5fc0-byte end-of-tile record is the last; its offset = 0x26c0 + the sum of the sizes of the records created before it (pipeline programs in creation order, the driver variants for the state, the two pass programs of sizes 0xc0 / 0x100). The offset is NOT semantic: no alignment, no gap (placement is ours). Implemented as compose.allocate (M3f): the records of the pass are allocated contiguously in the context donor\'s chain order, a pipeline launch taken from another scene swaps its records in, every pointer into the heap is re-resolved to the new offsets. The driver VARIANT records (the unreached 0xc0 / 0x100 / 0x80 / 0x40 records between the pipeline records and the end-of-tile record) are carried from the context donor as sizes only (gap tokens, no bytes written): the RE list of states that add one (depth Always / Greater, stencil invert / two-sided, clamp, a2c, base vertex, restart32, lossy, blend off: 0xc0; non-default viewport / unaligned scissor: 0x40) does not reproduce over corpus 3: identical states give different lists (r_st_inc_eq against r3_st_inc_store, r_st_twosided against r3_st_twosided_store, r3_fmt_rgba16unorm against r_fmt_rgba16u, r_tex_bc1 against r3_tex_bc4; the open-questions list Q19 A), so a scene whose list differs from its context donor\'s is a placement-only scene', 'static analysis, table agxgen-usc-chain.tsv (249 scenes of corpus 3); tests/test_compose.py (the allocator reproduces the chains of all 271 captures from the record sizes); the per-state extra records are NOT derived (Q19 A)'),    'cf_bindings': ('P', 'PppFs.cf_binding_count = sum over smooth / flat / noperspective of ceil(components / 4), + 1 when any component is smooth (the perspective W coefficient), + 2 for [[barycentric_coord]] and + 1 for [[point_coord]] (the last two terms H: r2_f_bary, r2_f_pointcoord, one scene each); has_cf_bindings (word 1 bit 8) = count > 0 (P, 271 of 271)', 'static analysis (static analysis): P 199 of 201 pipelines of the GENERATED scenes by the first two terms; tests/test_checks_fix1.py::test_cf_binding_count_is_derived_from_the_varyings_not_carried'),
    'msaa_store_only': ('H', 'MSAA store without a resolve target: the multisample surface is the only trailer entry (size 0x200), no resolve blocks in the attachment tail (the one-target tail with 0x80 | samples at +0x878 and 4 at +0x82e), pass flag +0x7d8 bit 1 clear; the unreferenced 1x texture of the harness is carried as spare_resolve (rule spare_texture) and placed like a resolve target', 'r3_ms4_store (diff of everything but that allocation)'),
    'msaa_ta_clear': ('H', 'a no-draw pass that clears a 4x MSAA colour target (store = resolve): the stretched multisample surface (2W x 2H, pool RT_MS0 after the resolve target) is cleared by its own two TA kernels besides the resolve target\'s, four launches sorted by multiple (MS x1, resolve x1, MS x2, resolve x2; IndexCount 4 * t32 / t32 / 8 * t32 / 2 * t32), D0Clear2 entry 0 = the surface (samples 4, blocks and groups_x64 of 2W x 2H), entry 1 = the resolve target, tag pairs and storage pairs both in entry order, the D1 sets describe the surface (Tex2DMS, sample code 1, target mask 0xa0), user: sample count 4, positions of the pattern, tile 32 x 16, +0x57c = 1, trailer = resolve target then the surface, the partial end-of-tile program is its own block, D1+0xb80 holds an 8-byte unwritten argument block named by a program', 'r_clear_ms4 (64x64), r2_clrsz_ms4_1920x1080'),
    'layered_target': ('H', 'a four-slice 2d_array colour target rendered with [[render_target_array_index]] = instance id (4 instances): user layer_count = 4, texture states of the D1 sets / store state are Tex2DArray with depth - 1 = 3 (read states also word 3 bit 30, the PBE state unk_00c_b26 = 4), D1 +0x168 words | 0x10000, the slices follow each other in the target (stride = one slice), the tag planes of all slices after them, trailer entry = one slice; PppOs.output_select.unk_19 = 3 and the index output is not a varying', 'r2_f_layered (one scene: H) ANSWER Q16 = U (layered target D1+0x168 bit 16 / PBE / PppOs unk_19: no driver code located)'),
    'msaa_depth': ('H', 'a 4x MSAA pass with a depth32f attachment of 4 samples: the depth plane is a private multisample surface (pool RT_MS0 = the stretched 4x surface, tag plane right after the data, zero fill, segment rounded to 0x4000), the colour surface becomes RT_MS1; the trailer lists the depth entry (size 0x200), the resolve target and the colour surface with share_pct by plane size; depth_load / store / copy words name RT_MS0 and its tag plane', 'r3_ms4_depth (depth Stored), r_ms4_depth (depth DontCare)'),
    'depth_dontcare': ('H', 'depth attachment with store DontCare: user z_store clear, pass flag +0x7d8 bit 3 set', 'r_ms4_depth (one scene)'),
    'lossy_target': ('H', 'a colour target with compressionType lossy (private storage): the data plane is half the lossless size (64x64 rgba8: 0x2000, tag plane 0x80 right after), the allocation is a sub-range of the driver pool at 0x10000058000 + 0x800, byte 3 of texture-state word 5 (unk_014_b24) = 0x30 in every state naming the target', 'r3_fbc_lossy (one scene: H; sizes of other formats / extents unknown); static analysis: P pair (hardware fact, r3_fbc_lossy against r_tri): lossy = texture state and PBE write state qword 2 bits 56-61 = 0x30, half-size data plane, tag right behind it, size_128b 0x40; other formats / sizes / ratios U (one scene), the 0x2:1 meaning of 0x30 is H ANSWER Q16 = U (lossy placement and sizes beyond 64x64)'),
    'viewport_array': ('H', 'several viewports / scissors (setViewports count 2): PppViewportArray2 (header TwoViewports, region clip and transform per viewport), the scissor array holds entry 0 = the whole target and entry k + 1 = viewport k intersected with scissor k, the IPF record selects entry 1; a vertex function writing [[viewport_array_index]] has PppOs.output_select.unk_19 = 1 and the output is not counted as a varying (smooth = outputs - 5)', 'r3_scis_array (one scene)'),
    'depth_output': ('H', 'a fragment function with a depth output ([[depth(any)]]): pass type PunchThrough with flag_26, conservative depth 0 in both faces of PppFr2, one of the varying components flat (smooth n - 1, flat 1), D5 word +0xb80 = a pointer to +0x30 of a 0xc0-byte DepthOutBlock at D1+0xb80 (L5-base words, count 1, 32 words of 0xffffffff) instead of the default sampler', 'r_depth_out (one scene: H; the real quantity behind each value is unknown, Q14 C/F); static analysis / Q13 K: P pair (hardware fact, r_depth_out against r_dep_d32): PunchThrough, flag_26, conservative_depth 0, one flat varying, D5+0xb80 pointer to the DepthOutBlock at D1+0xbb0 (0x90 bytes); conservative-depth codes for greater / less U; flag_26 also appears with PunchThrough, depth output, lines / points, wire, barycentric (H: the shader must run before visibility is known)'),
    'ta_clear_stream': ('H', 'a no-draw pass that clears and stores a compressed colour target: after the usual eight PPP records the VDM stream launches two driver kernels as point lists (state 0x4000002e, loads_via_buffer_6, outputs 4 / 4, kernel tag 0x24; IndexCount t32 and 2 * t32 with t32 = ceil(W/32) * ceil(H/32)), then a barrier 0x182; the PPP records carry no draw state (Fr2 tag write disable, point-sprite object type; Fr stencil test on, depth always, no depth write)', 'reference 5.8 (#1220, #1221); r2_clrsz_* (13 sizes), r_clear, r_clear50, r2_clrfmt_bgra8'),
    'earlier_pass_overlay': ('H', 'a pass after an earlier render pass of the same target (a separate command buffer, committed and waited for: the driver recycles its pools): the later pass is packed from offset 0 of the SAME pools and writes only its own objects; every byte of the earlier pass that it does not write stays (the earlier pass is built with the ordinary builder from the setup step: same target, Clear / Store, the step\'s clear value); the programs of both passes are items of the later pass\'s key (USC heap, ETAB are device-wide); the render target holds what the earlier pass left in it (a cleared lossless target = solid records of the clear colour)', 'static analysis / Q16 (hardware fact); r2_clr_C_S (leaf diff, byte level and shifted round trip equal) ANSWERS (static analysis 3, 15:40Z): Q16 c = P for the 11 captured later-pass scenes (pools reused from offset 0), U whether every later command buffer recycles; Q18 B = U/H (a stale range is the earlier object\'s bytes minus the new object\'s allocation; the six default-sampler words are filled by another path, H); Q18 F = U (depth / stencil after an earlier pass, views: not analysed, those scenes stay refused)'),
    'prefill_compact_sets': ('H', 'argument sets of the two TA kernels of a pass after an earlier pass, packed from D1+0: CompactSetA (0xa0: head {+0x20, +0x40}, the read texture state of the target, sampler 0 (max lod 15), the default sampler, 1 0 0 1) then, for colour Clear, CompactSetB (0x60: head {+0x20, 0}, the default sampler, the clear colour as k / 255 floats); the end-of-tile programs name two further 0x60-byte argument blocks (+0x100, +0x160, the targets of their parameter sites) that a Clear / Store pass leaves unwritten; other (load, store) shapes are not built', 'r2_clr_C_S (one scene: the other five action tuples have other shapes, see Q18) ANSWERS: Q16 a = H (kernel A always; the second object follows the load action; no driver function located: one row per action tuple stays carried); Q16 b = H / U (the trigger is the draw / primitive count, not \'already written\')'),
    'prefill_eot_args': ('H', 'argument blocks of the end-of-tile programs of a pass after an earlier pass, bump-allocated in program order after the kernel / background sets: a specialised (0xc0-byte ESL) A program reads the store set (0x40 bytes in a 0x60 allocation, plus a zero word at +0x40); the generic (uber, 0x180 bytes) program a 0x2c0-byte block that is the draw class\'s descriptor template [+0x600, +0x8c0) (store set, the tail blocks of attach_tail, the second block\'s byte 0 = the store flag, zeros between) with the fourth tail block (the D0 header words) standing alone behind it; a B program\'s block holds a copy of D0 +0x08 .. +0x30 at +0x50 when the target is stored; blocks that nothing writes keep the earlier pass\'s bytes', 'r2_clr_C_D, D_S, D_D, L_S, L_D (one scene per action tuple); not derived: the position of the D0 copy in r2_clrdraw_C_S (+0xd8, not +0x50) ANSWERS: Q18 A1 = H (the 192 / 368 byte selector; ESL length >= 0x180 is a proxy), A2 / Q19 D = H / U (the layout belongs to the program: the 0xc0 and the 0x140 ESL variants are different programs; the 0x88 bytes between are not identified, so the ESL property stays the key), A3 = U (told or read cannot be separated)'),
    'bg_words': ('H', 'background_program_word / partial_background_word of a pass with background programs: 0xffff800000000000 | 0x40 in both when no earlier render pass wrote the target (every draw scene, r2_clrsz_1x1); without the 0x40 bit when one did (Clear / Load); a DontCare load after an earlier pass has the bare 0x40 as background word and 0xffff800000000000 as partial word; census of 271 scenes, exceptions r3_rt_cube3 / r3_rt_slice1 (partial word with 0x40)', 'tests/test_prefill.py census over the background-path scenes; the 28 TA-clear scenes have 0 / 0 (no background program) ANSWER Q18 C = U (the user bits +0x7d8 bits 0..3, +0x63c bit 9 and the 0x40 bit of the background words: no writer found; note this+0x7d8 in endRenderPassCommon is a RenderContext pointer, not the user word)'),
    'nodraw_pass': ('H', 'a draw-class pass without draws (background path): ptc_gtp_reload 0x54b (the TA-clear word), user4b_a738_flag 0, zls_pass_654 0, submit stage_mask 0, +0x646 = 0 (no TA kernels), pass_flag_7d8_b0 = (colour load is Clear), flag_63c_b9 = (load is not DontCare); on a compressed target pass_flag_7d8_b2 = 1 and process_tiles False (the same pair for a pass with draws whose colour load is not Clear)', 'r2_clrsz_1x1 against r2_t0; r2_clr_C_D / D_S / D_D / L_S / L_D, r2_clrdraw_D_S / L_S, r2_f_fbfetch ANSWERS: Q16 = U for the 1x1 target on the tile-background path (threshold between 1 and 31 pixels is H); hardware fact: a pass without draws has tile_bg_program_flag False by construction'),
    'va0_slots': ('H', 'the first VA-0 table slot of a pipeline of a pass after an earlier pass follows the end of the earlier pass\'s table (0x3c0 after the TA clear\'s: slot = 0x3c0 + 0x80 * index instead of 0x1c0 + 0x80 * index); a framebuffer-fetch pipeline has a second entry at the next slot with the same varying counts', 'r2_clrdraw_L_S / D_S, r2_f_fbfetch ANSWER Q18 D = H (slot 0x3c0 = 0x1c0 + 0x200: the next free entry of a device-wide table that grows per pipeline instance; why fbfetch has a second entry: U)'),
    'ta_clear_float32': ('P', 'the clear colour is the single-precision float the API passes; the hardware converts float32 * 255 rounded to nearest (0.9 / 0.1 / 0.3 / 0.7 give 0xe5 / 0x1a / 0x4d / 0xb2 in the solid records of the target after the pass: 229.5 in double precision would round to 0xe6); the D0 / D1 clear words keep the raw float32; exact half-way ties: U (no scene)', 'hardware fact (answer Q18 E); r2_clr_C_S render-target image after the earlier pass; unchanged for every earlier clear colour (k / 255)'),
    'ta_clear_d0': ('H', 'D0Clear: packed colour (unorm8 bytes in memory order of the format) at +0x88, tag fill 0x03030303, blocks_x / blocks_y = ceil(W/16) / ceil(H/16), groups_x64 = ceil(W/64) << 12, tag pair (D0+0x88, tag plane), storage pair (D0+0x88, storage); the two D1 sets are those of the draw class', 'reference 5.8 recipe table (D0, D1); r2_clrsz_*'),
    'ta_clear_pass': ('H', 'submit header stage mask 0x10 (draw passes 0x8); user words of the class: ptc_gtp_reload 0x54b, ptc_frg_reload 0x104054b, TA clear flags +0x245 / +0x249 = 1, +0x6ac = 8, tile 32x32, one layer; no tile background marker, no tile program flag, no per-pass vertex buffer; the memory-request words travel with the kernels (uma_ta) and the end-of-tile program (uma3d)', 'reference 5.8; r2_clrsz_*'),
    'ta_clear_formats': ('H', 'TA clear of the other colour formats, one row per format from its r2_clrfmt_* scene (64x64; rgba16f also 1920x1080): D1 tile format word (rgba8 / bgra8 0x83, sRGB 0x183, r8 0x23, rg8 0x43, r16f 0x2c, r32f 0x31, rg16f 0x4c, rgb10a2 0x93, rgba16f 0x8c, rgba16 unorm 0x87, rgba32f 0x91), D0 tag fill word (0x03030303 for 4-byte, 0x60606060 r8, 0x01010101 2-byte, 0x07070707 8 / 16-byte), the clear texel in the memory layout of the format repeated to a word, groups_x64 = ceil(W / tile width) << (15 - bit_length(bpp)), blocks_y = ceil(H / 16) (16-byte: ceil(H / 8) and flags 0x01020008, size class 2); launch counts (t32 * 1, t32 * 1) for 1 / 2-byte, (1, 2) 4-byte, (1, 4) 8-byte, (2, 16) 16-byte; user f247 = 1 when the two launch counts sum to < 63 (the work counter of hardware fact)', 'r2_clrfmt_* (12 formats), r2_clrsz_*'),
    'nocolour_attach': ('H', 'a pass without colour attachment (depth / stencil only): ONE attachment set (AttachSet0, no texture state, target_mask size class 1 and bit 18 = 16) at D1+0, no second set, no store set, one tail block at +0x301 (the colour class has its tail blocks at +0x820 / +0x874 / +0x8bc / +0xb89), an empty D5 pool, no FS record / fragment ESL (the user word partial_background_va names the background program), background / partial background words 0x40, ZLS flag bit 0 (zls_no_colour_with_depth) when a depth plane exists, pass flag 7d8 bit 2, FR2 tag_write_disable and colour mask 0, trailer = the depth entry alone', 'r2_t_depthonly, r3_d32_only, r3_d32s8_only, r3_d16_only, r3_s8_only (decode of corpus 3; against r2_t_depth0)'),
    'zls_planes': ('H', 'depth / stencil plane geometry: depth16_unorm = the plane of a 2-byte target (data 0x2000 + tag 0x80 at 64x64, tag fill 0x3f), stencil8 = 1-byte plane (0x1000 + 0x80 at 64x64; tiles 128x128 above one tile: 1920x1080 data 0x21c000, tag 0x20000), S8 alone starts at offset 0; the stencil plane of depth32f_stencil8 follows the rounded depth allocation', 'r_dep_d16, r_dep_s8, r3_st_s8_store, r3_d16_only, r3_s8_only, r2_clrsz_dcs_1920x1080'),
    'zls_subrange': ('H', 'a depth / stencil plane set whose data + tag plane is under 16 KiB is a sub-range of the constants pool at +0x5000 (like a small colour target); D16: depth at +0x5000, tag at +0x7000; S8: stencil at +0x5000, tag at +0x6000', 'r_dep_d16, r_dep_s8, r3_st_s8_store, r3_d16_only, r3_s8_only'),
    'd16_pass': ('H', 'depth16_unorm attachment: user z_format D16, device flag +0x133c, depth clear value = round(clear * 65535), flag +0x64e; the depth-bias array entry 0 holds one D16 step (f32 1/65535) when no bias is set (explicit bias with D16 is refused)', 'r_dep_d16, r3_d16_only'),
    'trailer_share': ('H', 'TrailerEntry share_pct is proportional to the plane size (depth 0x40 + colour 0x80 -> 33 / 67, stencil 0x20 + colour 0x80 -> 20 / 80, equal planes 50 / 50)', 'r_dep_d16, r_dep_s8, r_dep_d32'),
    'ta_clear_depth': ('H', 'TA clear of colour + depth32f (+ stencil8): D0Clear3 entries at +0x88 / +0xb8 / +0xe8 (colour, depth value as f32, stencil byte replicated), tag fill 0x03030303 / 0x60606060, groups_x64 = ceil(W/64) << 12 for 4-byte planes and ceil(W/128) << 14 for the stencil plane, tag pairs in plane order and storage pairs in reverse order; six kernel launches (two per plane, multiples (1,2) (1,2) (1,1), ordered by multiple); the user block carries no depth words (the TA kernels clear the planes), the trailer lists the depth and colour entries; vertex ESL kernels are placed 0x40-aligned', 'r2_clrsz_dcs_1920x1080'),
    'sampled_texture': ('H', 'one sampled texture (2-D, array, 3-D or cube; plain colour or block-compressed format) and one sampler at slot 0 of the fragment stage: D5 binding table at +0xb80 {texture array +0xba0, sampler array +0xbc0}, the 32-byte texture state at +0xba0 (type, format code, read swizzle, size - 1, levels - 1, depth - 1, lossless-compression marks for the 2-D colour class, sRGB = word 3 bit 12), the user sampler at +0xbc0 and the default sampler at +0xbe0', 'r_tex_*, r_texf_*, r3_tex_* (31 scenes; the code / swizzle row of every format is read from its scene)'),
    'sampler_state': ('H', 'user sampler: filters, wrap modes (clamp_to_edge, repeat, mirror -> Mirror, clamp_to_border -> Border), max LOD 15.0 for an unbounded clamp, log2 of the anisotropy, border colour code (transparent_black 0, opaque_black 1 (H), opaque_white 2), pixel_coords off for normalized coordinates, compare_unk 15 (compare "never" only)', 'r_tex_* (12 samplers)'),
    'texture_memory': ('H', 'the sampled texture memory is a pure function of the description generator: 2-D colour textures = levels in the Morton storage of fbc.Layout, each level padded to 128 bytes, then the tag plane filled with the raw tag of the format (0x7f for 4 bytes); array / cube / 3-D = one Morton image per slice (stride = slice padded to 128 bytes), no tag plane; block formats = blocks in Morton order over the block grid', 'all 31 textured scenes: the generated bytes equal the capture memory byte for byte (tests/test_texstate.py)'),
    'texture_placement': ('H', 'sampled texture memory sits in the constants pool: a texture with a tag plane at +0x5000, a plain one at +0x4f00 (small-allocation heap bumped from +0x4f00; tag-plane storage aligned to 0x1000)', '31 textured scenes, one texture each; fix pass 1: the offsets +0x4f00 / +0x5000 are the results of ONE allocator rule, layout.SmallHeap (cursor 0x4d00 + the bound buffers; a block with a tag plane is aligned to 0x1000, others to 0x100; static analysis / Q15 small-allocation bump, H), tests over all textured scenes'),
    'sampler_record': ('P', 'inline layout regime only: the driver writes the bound sampler as 8 bytes at +0x40 of the constants scene block: u16 +2 = 0x000f | linear * 0x0280 | mip linear 0x1000 | aniso16 0x40 | wrap << 13, u16 +4 = 0x0780 + 9 * wrap, byte +7 = 0x40 for an opaque white border (fix pass 1: now a pure function of the sampler, P)', 'r_tex_* (10 distinct samplers); the region-regime r3_tex_* scenes have zeros there; fix pass 1: the 8 bytes are the hardware sampler word (texstate.sampler_word), P by the static analysis (SamplerStateFields): min / mag filter bits 25 / 23, mip bits 27 / 28, wrap per axis at 29 / 32 / 35, anisotropy log2 at 20, border at 61; nearest mip, pixel coordinates and a custom border stay NotSupported (bits 39-40 unverified); all 10 fitted corpus samplers reproduce'),
    'msaa_pass': ('H', 'MSAA colour pass (clear + resolve / store-and-resolve, 2 / 4 / 8 samples, 64x64): user sample_count, msaa_mode 0x20000 (2x) / 0x40000 (4x, 8x), tile 32x32 / 32x16 / 16x16, words +0x57c and pass flag 7d8 bit 1 set, the standard sample positions (user +0x84c.. in 1/16 pixel, D0 floats x / 16); the pipeline sample count equals the target count; the end-of-tile programs are taken from the donor in the donor\'s order (partial_eot_a before eot_a)', 'r_ms2, r_ms4, r_ms8 and 12 more MSAA scenes of corpus 3 (15 flipped)'),
    'msaa_surface': ('H', 'the private multisample surface (not mapped by the capture): a pool RT_MS0 after RT_COLOR0 of data bytes = the stretched surface (x * sx, y * sy), its tag plane right after the data (in the gap), the segment data + tag rounded up to 0x4000, zero fill; D1 sets and PBE store state describe it (type Tex2DMS, sample_code 0 / 1 / 2, target mask word bits 4.. = (5 * log2 samples) << 4); the attachment pool tail holds the end-of-tile blocks: two PBE write states (surface at +0x8e0, resolve target at +0x720 / +0x9e0), constants, 0x80 | samples at +0x878 / +0xb38, a literal 0x10100000000 at +0xb30 for store-and-resolve; the trailer lists the resolve target then the surface; the capture decode names the unmapped surface RT_MS<k> (layout.private_surfaces)', 'r_ms2, r_ms4, r_ms8, r3_ms4_sr, r3_ms2_sr, r3_ms8_sr (three sample counts, resolve and store-and-resolve); static analysisSAA word: P (capture r3_ms4_resolve / r3_ms4_sr / r_ms4): D1 +0xb30 = USC heap BASE 2^40 (resolve) or 2^40 | 1 << 32 (store-and-resolve): "USC base | store flag at bit 32", not a pointer to a record; the mask word 5 * log2(samples) stays H beyond the 3 captured sample counts'),
    'mrt_attachments': ('H', 'four equal clear / store colour targets (AttachSet4 / StoreSet4): tex[i] = target i, tile slot 0x40 + i * bytes / 4, clear colour [4 i + j], unk_1f0[6 i] and [6 i + 3] = 1.0, target mask 0xf, unk_168 = 2 per target (+ mask at bit 24 in the second set), size class = total bytes / 8, tile_bytes_per_pixel = max(8, sum of bytes), tail records (word, 02, 4 * components) from +0x82d, mask at +0x874, (01, log2(total / 8), 40) at +0x878, i * bpp at +0x880.., the trailer lists the last target first', 'r_mrt4, r_mrt4_f16'),
    'integer_tail': ('P', 'integer colour formats: the second descriptor set read by their own end-of-tile program: a copy of the store set at +0x8c0 (list pointer -> +0x8e0, write state at +0x8e0) and a copy of the tail blocks at +0x2c0 (+0xae0 .. +0xb7c), the word at +0xb34 = 1; the clear colour slots hold the integer part (attach_clear_integer)', 'r3_fmt_r32uint, r3_fmt_rgba8uint, r3_fmt_rgba32sint; static analysis: P (hardware fact, 3 of 3 scenes): the block at D1+0x8c0 is a byte copy of the store set at D1+0x600 with only the list pointer changed (+0x600 -> +0x8e0); the rule is confirmed; why only the integer formats: H (their own end-of-tile program eot_b reads the store state through a second descriptor)'),
    'indirect_draw': ('H', 'indirect draw (one draw): the index-list block has no count / instances / start words but an indirect block holding the address of the argument buffer, which follows the vertex and index buffers (rounded to 0x100) in the constants heap; the index trailer of an indexed draw is the index buffer bytes after its offset (rule indexed_draw: the driver cannot know the argument count; a14-report.md); f247 = 0 and tile_bg_program_flag False as for every indirect draw', 'r_indirect, r_indirect_idx'),
    'subrange_target': ('H', 'a render target whose data plus tag plane is smaller than 16 KiB is no allocation of its own: it sits at +0x5000 of the constants pool (CONST_TABLE), its tag plane right after the data, pre-filled with the raw tag; the layout has no RT pool then', 'r2_clrsz_31x31, r2_clrfmt_r8 / rg8 / r16f (0x1080 / 0x2080); batch2-prep-report section 1; fix pass 1: +0x4d00 (data 0x80, no tag plane: 1x1) / +0x5000 (tag plane present) are results of layout.SmallHeap (static analysis); the 16 KiB size class (0x2080 in, 0x4080 out) is the only observation'),
    'attach_tail_format': ('H', 'the attachment pool tail block at +0x828 holds the format: byte +5 = tile format word & 0x1f, byte +7 = 4 * components; for 16-byte formats the block at +0x874 carries 01 01 at +4 / +5 (instead of 81 00); the PBE store state has no sRGB bit', 'r_fmt_* (r32f, rgb10a2, rgba16f, rgba16u, rgba32f, srgb8, rg16f, r8, rg8, r16f), r_bl_f16 against r_tri'),
    'attach_clear_integer': ('H', 'integer colour formats: the D1 clear colour slots hold the integer part of each clear component as a 32-bit integer (0.067 .. 0.267 -> 0)', 'r3_fmt_r32uint, r3_fmt_rgba8uint, r3_fmt_rgba32sint'),
    'base_instance': ('H', 'D0 draw descriptor +0x8c holds the base instance of the draw (all draws of a pass share it)', 'r3_baseinst (base 2) against the same program with base 0; one scene'),
    'vertex_buffer_slots': ('H', 'a second vertex buffer (slot 1) is placed like the first (rounded up to 0x100, after it) and its address (+ bind offset) is the D0 word at +0xa8; slot 0 stays at +0xa0', 'r3_vattr16 (276-byte vertex buffer at +0x4d00, 16-byte instance buffer at +0x4f00 -> D0 +0xa8); one scene'),
    'pass_init': ('P', 'state record 0x00000001, six constant words, at the start of every stream and again before the draw state (Q2 ANSWER)', 'hardware fact, 271 of 271'),
    'full_state': ('P', 'two zero-initialised "full PPP state" records, header First (0x13d03762) then Second (0x13d03760) (Q6 ANSWER)', 'hardware fact, 271 of 271'),
    'vertex_launch': ('P', 'VDM state 0x4000002e with presence bits 1,2,3,5; the words of the pipeline come from the blob-store manifest (flag words, output counts, tail)', 'Q7 ANSWER, #1693'),
    'varying_counts': ('P', 'VA-0 table record {0x500, 0x1c0 + 0x80 * pipeline slot}: varying components = vertex outputs - 4 (- 1 for a point-size output) in the smooth (or flat / noperspective, rule interpolation) bits', 'Q6 ANSWER #1685; 210 of 217'),
    'ppp_records': ('P', 'PPP pair {size in words, VA} and the fixed tokens of records 0x00840002, 0x00000400, output select (vertex outputs from the pipeline)', 'Q8 ANSWER; 271 of 271 per kind'),
    'fragment_control': ('H', 'PppFr: without depth / stencil attachment depth Always, no write, stencil test on with compare Always / Keep (184 of 184 scenes); with a depth attachment the depth function / write come from the draw\'s state and the stencil test is off unless a stencil attachment with a non-trivial stencil state exists (then on, two-sided, reference / masks / ops / compare from the state); depth-bias enable; scissor enable iff a scissor entry is selected; disable_tri_merging and polygon mode by primitive / fill', '184 of 184 scenes without attachments (M2); r2_t_depth0, r_dep_d32s8, r_st_* (M3)'),
    'fragment_control2': ('P', 'PppFr2 colour mask word: rt0_mask = write mask bits; written ext 0x1fff for every non-zero mask; pass type Opaque / Translucent (blend on) / PunchThrough (discard); flag_26 for non-triangle primitives and punch-through', 'reference 5.7; r2_t_wmask0, r_bl_mask, r_bl_alpha, r_discard pairs'),
    'viewport': ('P', 'region clip (see scissor_region_clip) and tx = x + w/2, sx = w/2, ty = y + h/2, sy = -h/2, tz = znear, sz = zfar - znear', 'reference 5.5; r2_t_vp, r2_t_vp_depth, r_viewport pairs'),
    'const_region': ('H', 'layout policy "region" (default; the policy is an explicit builder input, no description property predicts it; the harness picks "inline" for the corpus-1 capture program): the run_render2 / run_r3_geom programs: the driver tables of the donor record at CONST+0x2d00 (first 0x2000 bytes) and the buffers from CONST+0x4d00, each rounded up to 0x100; D0 vertex_buffer_va = +0x4d00 + binding offset', 'r2_t_vsbuf / r2_t_vbo16..4096 / r3_vbuf_multi / r3_restart16 / r3_basevertex (decode of corpus 3); fix pass 1: the regime comes from the description field `creation_order` (blobstore.creation_regime; static analysis strong: buffer created before the targets / pipeline / queue = first suballocation of the device small-allocation heap, after them = past the driver 0x2d00 record + 8 KiB table); the harness policy lookup from provenance.run_function is deleted; census over every buffer scene: tests/test_checks_fix1.py'),
    'inline_vertex_constant': ('H', 'setVertexBytes of one 4-byte constant: the word is D0+0x90 and D0.vertex_buffer_va points at D0+0x90', 'r2_geo_* / r3_geo_*_256 against r2_t0'),
    'tile_bg_program_flag': ('P', 'user tile_bg_program_flag = the pass has at least one draw, the primitive count is known (no indirect / mesh / patch draw) and the sum of primitives * instances is below 5 (points n, lines n / 2, line strip n - 1, triangles n / 3, triangle strip n - 2, times instances; indexed draws count the indices): the driver rule of endRenderPassCommon. Replaces the census threshold (36-output class / buffer-loading programs / restart strips) of M2', 'hardware fact (answers Q13 C, Q16); census over the 222 captured draw passes: 221 equal, the exception is the tile dispatch r2_tile_fn (refused); tests/test_m5a_rules.py'),
    'stencil_attachment': ('H', 'depth32f_stencil8 attachment: stencil compressed + tag-plane bits, clear value, stencil planes after the rounded depth allocation (data, then tag), flag +0x7dc when stencil is not stored, stencil store bit; FR: stencil test on only for a non-trivial stencil state (default state: off, masks 0), two-sided always when on (also equal faces), reference, masks, ops, compare from the state', 'r_dep_d32s8 against r_dep_d32; r_st_repl_ne, r3_st_*_store (decode of corpus 3)'),
    'depth_attachment': ('H', 'depth32f attachment, clear + store: user ZLS bits (compressed load / store, store), extent, pass count 2, clear value, plane addresses; trailer entry for the depth plane first (size in 128-byte units) with 50 % share each', 'r2_t_depth0 against r2_t0; reference 5.6'),
    'depth_bias': ('H', 'depth bias: FR depth_bias_enable; depth-bias array entry k = (constant, slope, clamp) as f32 for the k-th distinct raster state; a raster change between draws re-emits pass init, FR, FR2 and a per-draw record with entry k', 'r2_t_bias_* pairs against r2_t_depth0; r_depth_bias (second draw)'),
    'indexed_draw': ('H', 'indexed draw: VDM restart-index state (0xffff / 0xffffffff by index size) before the index list; header index size, buffer + trailer present, restart_enable for strips only; index buffer in the constants heap after the vertex buffers; IndexStart = base vertex; trailer = index buffer size from the index buffer address in words - 1 (rounded up): direct draw index count x size, indirect draw the buffer bytes after the offset (the device fetches [first_index, first_index + count) from the buffer start; a count-sized extent drew one triangle of set 302 on hardware, a14-report.md). Every capture has first index 0 and a buffer of exactly count x size, so which of the two the driver writes for a direct draw with a longer buffer is open (Q22)', 'r_idx16 / r_idx32 / r3_restart16 / r3_restart32 / r3_basevertex (decode-stream); reference 5.3'),
    'fill_lines': ('H', 'fill mode lines (wireframe): FR polygon_mode Line on both faces, disable_tri_merging, FR2 polygon_mode_2, flag_26 and object type LineFilledTriangle', 'r_bl_off against r_wire'),
    'primitive_class': ('H', 'points / lines / line strips: IndexListHeader.primitive, FR disable_tri_merging, FR2 flag_26 and object type PointSprite / Line (strips and triangles: Triangle), output select point_size for points', 'r_tri against r_points / r_lines / r_lstrip / r_tstrip pairs'),
    'blend_constant': ('H', 'blend constant colour: four f32 at BIND+0xb80+0x20*launches (after the default samplers; the fragment ESL block then points at BIND+0xb80)', 'r_bl_const against r_bl_add (one scene)'),
    'interpolation': ('H', 'varying-count record: all varying components go to the flat / noperspective count when the fragment stage_in colour is [[flat]] / [[center_no_perspective]], else smooth', 'r2_f_interp_flat / r2_f_interp_noperspective against r_tri2 (one-change pairs); centroid / sample (MSAA scenes) are not covered: no one-change pair'),
    'barycentric': ('H', 'a fragment shader with [[barycentric_coord]]: output select barycentric + varyings flags, FR2 flag_26', 'r2_f_bary against r_tri2 (one scene)'),
    'output_select_varyings': ('H', 'output select: varyings flag = vertex outputs > 4', 'r_tri / r_tri2 pair; census of the corpus'),
    'cull': ('P', 'cull front / back, front face CCW, depth clip', 'reference 5.4; r2_t_cull_* pairs'),
    'per_draw_record': ('H', 'IPF record 0x300: depth-bias entry 0 always valid; scissor entry selected when a scissor is needed', 'Q3 ANSWER (222 of 222 draw scenes)'),
    'draw': ('P', 'index-list block: primitive, count / instances / start from the draw', 'reference 5.3; Mesa layout'),
    'f247_flag': ('P', 'user byte +0x247 = 1 iff the direct draws total < 63 primitives and no mesh / tessellation / indirect draw (a pass without draws: the sum of its TA clear kernel launch counts < 63, buildclear.ClearPlan.launches)', 'hardware fact (driver), #1739 (capture, 271 scenes); exceptions listed by tests/test_build_rules.py'),
    'flag_bytes_64x': ('H', 'user bytes +0x645 bit 0 (EVERY attachment Load + Store, hardware fact), +0x646 (clear as TA kernels), +0x64d (integer colour), +0x64e (D16); no address words at +0x640..+0x64f', 'hardware fact (kext), #1741 (capture); analysis result to the end-of-tile selector / +0x645 (static analysis 03:13Z): +0x645 bit 0 P as a corpus rule (every attachment Load + Store and none cleared; 0 for L/D, Clear + Load mixes and every clear), driver writes it when this[0x843] == 0 and (this[0x844] == 1 or (this[0x842] == 1 and this[0x840] != 1)); tests/test_flags_fix1.py census 271 scenes, 0 exceptions'),
    'output_class': ('H', 'IndexExtra word by vertex-output count: 7 (<= 9), 6 (10), 0 (36)', 'Q7 ANSWER'),
    'submit_size': ('P', 'cmd_size = 8 + 0xc0 + 0x9d0 + 16 + 24 n; trailer_bytes = 24 n', '271 of 271'),
    'pass_class': ('H', 'class constants of a draw pass with one colour target (header and user-block words that do not vary inside the class)', 'tests/test_build_rules.py: census over the 166 one-target draw scenes; exceptions listed in m2-report.md'),
    'target_size': ('P', 'render / target width and height, sample count, layer count from the render area', 'Q9; 271 of 271'),
    'sample_positions': ('H', 'sample position table: 1 sample (8, 8) in 1/16 pixel; 2 / 4 / 8 samples the tables of r_ms2 / r_ms4 / r_ms8 (equal to the D3D standard patterns, tests/test_refrast_unit.py); D0 floats = position / 16', 'captured tables (user block +0x84c and D0 floats agree in every MSAA scene of corpus 3); no reference statement for 2 / 4 / 8 samples'),
    'tile_bytes_per_pixel': ('H', '+0x88c = max(8, colour bytes per pixel)', 'Q9 ANSWER (271 of 271)'),
    'trailer_entry': ('H', 'trailer entry per target (depth first, then color0): surface size in 128-byte units (data plane), share proportional to the plane size (rule trailer_share: 33 / 67, 20 / 80, 50 / 50), word 0xc', 'review of M1 (m1-review.md); r2_t_depth0 (two entries, 50 % each)'),
    'read_state': ('P', 'texture state (read form) of the render target: type, format code, swizzle, size, compression marks', 'ref 5.9; texfmt.build_state reproduces 44 captured states'),
    'write_state': ('P', 'texture state (PBE write form) of the render target', 'ref 5.9; texfmt.build_state'),
    'attach_template': ('H', 'constants of the attachment sets / default sampler / tile format words (samplers, +0x1f0 float pattern, tile format 0x83 slot 0x40, target mask)', 'corpus constants of AttachSet1 (varying.py: no variation outside the listed fields)'),
    'clear_colour': ('P', 'clear colour as four f32 in both attachment sets (+0x170)', 'r2_t0 vs r_tri pair; render-recipe-report section 2'),
    'scissor_array': ('P', 'scissor array entry 0 = the whole render area', 'reference 5.5; r2_t0'),
    'scissor_from_viewport': ('H', 'a viewport smaller than the render area becomes scissor entry 1 = the viewport rectangle (integers)', 'r2_t_vp pair against r2_t0'),
    'scissor_region_clip': ('P', 'clip rectangle = viewport intersected with the scissor and the render area; region clip = its 32-pixel tile range (min = x0 >> 5, max = (x1 - 1) >> 5): the viewport narrows it too; a scissor entry (entry 1) only when an edge is not tile-aligned, else the region clip does it alone and scissor_enable is off', 'hardware fact (driver code ClipRectContextGen3::updateClipRegions, answer Q17 item 1) and #1778; r2_t_scis16/32/48/64/128/256, r2_t_scissor, r2_t_vp_scissor, r_scissor pairs (corpus 3); census over the captured single-viewport draw passes tests/test_m5a_rules.py; a viewport narrowing the tile range alone is in no capture (set gen_sz_256x256_tl64_r2)'),
    'const_inline': ('H', 'inline buffer data goes to the start of the constants heap, each buffer rounded up to 0x100; the driver tables follow at the offsets of the donor, shifted by the same amount', 'r_tri vs r2_t0 (shift 0x100 for a 144-byte buffer); 60 of 273 scenes without buffers shift 0'),
    'attach_tail': ('H', 'four constant blocks of the attachment pool (+0x820, +0x874, +0x8bc, +0xb89), copied template', 'Q9; 164 of 164 one-target draw scenes'),
}


# Rules that are LOOKUPS, not rules (review B8): one scene (or a handful) fixes the value, a gate in build.Plan keeps them at the captured point, a table has one row per captured case.  They are
# right for the corpus and say nothing about other sizes / counts / shapes.  The scoreboard counts the leaves they set (`fields_by_lookup`, Built.lookup_counts).
LOOKUPS = {
    'base_instance': 'one scene (r3_baseinst)', 'vertex_buffer_slots': 'one scene (r3_vattr16)', 'depth_dontcare': 'one scene (r_ms4_depth)', 'lossy_target': 'one scene (r3_fbc_lossy), 64x64 rgba8 only',
    'viewport_array': 'one scene (r3_scis_array), two viewports only', 'depth_output': 'one scene (r_depth_out)', 'layered_target': 'one scene (r2_f_layered), four slices only', 'barycentric': 'one scene (r2_f_bary)',
    'blend_constant': 'one scene (r_bl_const)', 'inline_vertex_constant': 'one program family (r2_geo_* / r3_geo_*_256)', 'msaa_store_only': 'one scene (r3_ms4_store)',
    'prefill_compact_sets': 'one scene per action tuple (Q18 A)', 'prefill_eot_args': 'one scene per action tuple (Q18 A); the D0-copy offset: 8 scenes, two variants', 'va0_slots': 'three scenes (r2_clrdraw_L_S / D_S, r2_f_fbfetch)',
    'msaa_ta_clear': 'two scenes (r_clear_ms4, r2_clrsz_ms4_1920x1080)', 'mrt_attachments': 'two scenes (r_mrt4, r_mrt4_f16), four equal targets only', 'integer_tail': 'three scenes', 'msaa_depth': 'two scenes (r3_ms4_depth, r_ms4_depth)',
    'output_class': 'a 3-point table (<= 9 / 10 / 36 outputs)', 'sampler_record': 'fitted to 10 samplers', 'sampler_state': 'fitted to 12 samplers',
    'ta_clear_formats': 'one row per captured format (12)',
}


def kind(rule_id):
    """'lookup' for a rule that is a table / one-scene value (LOOKUPS), else 'rule'"""
    return 'lookup' if rule_id in LOOKUPS else 'rule'


def table():
    rows = ['%-24s %s%s  %s  [%s]' % (k, v[0], ' LOOKUP (%s)' % LOOKUPS[k] if k in LOOKUPS else '', v[1], v[2]) for k, v in sorted(RULES.items())]
    return '\n'.join(rows)


def main(argv=None):
    print(table())
    return 0


if __name__ == '__main__':
    sys.exit(main())
