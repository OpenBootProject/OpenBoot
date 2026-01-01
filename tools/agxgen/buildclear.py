#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen builder (M3b): the passes whose fragment work is a clear done by TA kernels (no draws).

Reference 5.8 "fast-clear recipe": a colour attachment with load = Clear that is stored, on a compressed target, is cleared before the 3D job by two driver kernels the VDM stream
launches (the pass has no background program, its end-of-tile programs load zero descriptors).  Every user-side byte is a formula of (W, H, colour):

    t32 = ceil(W / 32) * ceil(H / 32)              launches of 1 and 2 kernel groups: IndexCount t32 and 2 * t32           rule ta_clear_stream
    D0Clear                                        packed colour, blocks_x = ceil(W / 16), blocks_y = ceil(H / 16),
                                                   groups_x64 = ceil(W / 64) << 12, the tag plane and the storage plane      rule ta_clear_d0
    D1 sets                                        the two attachment sets of the draw class with the colour as k / 255 floats

The programs (two kernels, two ESL pairs, two end-of-tile blocks) are blob-store items selected by KEY (the scene key of a no-draw pass), their sites resolved against our layout.
This module builds only the `ClearBuilder`; `build.build` dispatches here for a description without draws.  Everything the class cannot do raises NotSupported with a stable key.
"""
import math
import struct

try:
    from . import build as B, blobstore, decode, desc, fbc, formats, layout as L, progprops, rules, userblock
    from .gen import agx3_desc_pack as D
    from .gen import agx3_pack as P
    from .gen import agx3_user_pack as U
    from .packrt import Sym
except ImportError:                        # run as a script from tools/agxgen
    import build as B, blobstore, decode, desc, fbc, formats, progprops, rules, userblock
    import layout as L
    from gen import agx3_desc_pack as D
    from gen import agx3_pack as P
    from gen import agx3_user_pack as U
    from packrt import Sym

mk, setf = B.mk, B.setf
Region = B.Region
SUBRANGE_OFFSET = 0x5000        # rule subrange_target (H)


def ceil_div(a, b):
    return (a + b - 1) // b


# per format: (tile format word of D1 +0x2d0, D0 tag fill word, texel encoding).  Every row is read from the capture of the r2_clrfmt_* scene of that format (64x64) [H: one scene per row]
CLEAR_FORMATS = {
    'rgba8_unorm': (0x83, 0x03030303, 'unorm8'), 'bgra8_unorm': (0x83, 0x03030303, 'bgra8'), 'rgba8_unorm_srgb': (0x183, 0x03030303, 'srgb8'),
    'r8_unorm': (0x23, 0x60606060, 'r8'), 'rg8_unorm': (0x43, 0x01010101, 'rg8'), 'r16_float': (0x2c, 0x01010101, 'r16f'),
    'r32_float': (0x31, 0x03030303, 'r32f'), 'rg16_float': (0x4c, 0x03030303, 'rg16f'), 'rgb10a2_unorm': (0x93, 0x03030303, 'rgb10a2'),
    'rgba16_float': (0x8c, 0x07070707, 'rgba16f'), 'rgba16_unorm': (0x87, 0x07070707, 'rgba16u'), 'rgba32_float': (0x91, 0x07070707, 'rgba32f'),
}
# launch counts of the two kernels as multiples of t32, by bytes per pixel (rule ta_clear_stream)
LAUNCH_MULT = {1: (1, 1), 2: (1, 1), 4: (1, 2), 8: (1, 4), 16: (2, 16)}


def _srgb8(x):
    x = max(0.0, min(1.0, x))
    v = x * 12.92 if x <= 0.0031308 else 1.055 * (x ** (1 / 2.4)) - 0.055
    return int(round(v * 255.0))


def _f16(x):
    return struct.unpack('<H', struct.pack('<e', x))[0]


def _f32(x):
    return struct.unpack('<I', struct.pack('<f', x))[0]


def _fl(x):
    """the clear value as the single-precision float the API passes (the hardware converts that value: rule ta_clear_float32, H: 0.9 / 0.1 / 0.3 / 0.7 of the prefill passes give 0xe5 / 0x1a / 0x4d / 0xb2 in the
    solid records of the target after the pass, 0.9 * 255 = 229.5 in double precision would give 0xe6)"""
    return struct.unpack('<f', struct.pack('<f', x))[0]


def _u8(x):
    return max(0, min(255, int(round(_fl(x) * 255.0))))


def _u16(x):
    return max(0, min(65535, int(round(x * 65535.0))))


def clear_words(fmt, clear):
    """the four D0 clear words (entries[0].value[0..3]): the texel in the memory layout of the format, repeated to fill a 32-bit word when the texel is smaller (rule ta_clear_d0)"""
    c = [float(x) for x in list(clear) + [0.0] * (4 - len(clear))]
    kind = CLEAR_FORMATS[fmt][2]
    w = [0, 0, 0, 0]
    if kind == 'unorm8':
        w[0] = _u8(c[0]) | _u8(c[1]) << 8 | _u8(c[2]) << 16 | _u8(c[3]) << 24
    elif kind == 'bgra8':
        w[0] = _u8(c[2]) | _u8(c[1]) << 8 | _u8(c[0]) << 16 | _u8(c[3]) << 24
    elif kind == 'srgb8':
        w[0] = _srgb8(c[0]) | _srgb8(c[1]) << 8 | _srgb8(c[2]) << 16 | _u8(c[3]) << 24
    elif kind == 'r8':
        w[0] = _u8(c[0]) * 0x01010101
    elif kind == 'rg8':
        w[0] = (_u8(c[0]) | _u8(c[1]) << 8) * 0x00010001
    elif kind == 'r16f':
        w[0] = _f16(c[0]) * 0x00010001
    elif kind == 'r32f':
        w[0] = _f32(c[0])
    elif kind == 'rg16f':
        w[0] = _f16(c[0]) | _f16(c[1]) << 16
    elif kind == 'rgb10a2':
        w[0] = int(round(c[0] * 1023)) | int(round(c[1] * 1023)) << 10 | int(round(c[2] * 1023)) << 20 | int(round(c[3] * 3)) << 30
    elif kind == 'rgba16f':
        w[0], w[1] = _f16(c[0]) | _f16(c[1]) << 16, _f16(c[2]) | _f16(c[3]) << 16
    elif kind == 'rgba16u':
        w[0], w[1] = _u16(c[0]) | _u16(c[1]) << 16, _u16(c[2]) | _u16(c[3]) << 16
    elif kind == 'rgba32f':
        w = [_f32(x) for x in c]
    return w


def packed_colour(fmt, clear):
    """D0 +0x88 word 0 of the clear colour (see clear_words)"""
    return clear_words(fmt, clear)[0]


class ClearPlan(object):
    """what the description says, reduced to what the TA clear builds; raises NotSupported (stable keys) for the rest"""
    def __init__(self, d, earlier_pass=False):
        feats = []

        def bad(feature, detail=None):
            feats.append((feature, detail or feature))
        t = d.targets
        if len(t.color) > 1:
            bad('multiple render targets')
        if len(t.color) == 0:
            bad('no colour attachment')
        zat = t.depth if t.depth is not None else t.stencil
        if zat is not None:                                   # M3c (rule ta_clear_depth): colour + depth32f or depth32f_stencil8, every plane cleared and stored
            ok = t.color and zat.format in ('depth32_float', 'depth32_float_stencil8') and t.depth is not None
            ok = ok and (t.depth.load, t.depth.store) == ('clear', 'store')
            ok = ok and (t.stencil is None or (zat.format == 'depth32_float_stencil8' and (t.stencil.load, t.stencil.store) == ('clear', 'store')))
            ok = ok and (t.depth.texture is None or (t.depth.texture.compression == 'lossless' and t.depth.texture.allow_gpu_optimized_contents)) and t.depth.samples == 1
            if not ok:
                bad('depth / stencil in a TA clear pass', 'depth / stencil in a TA clear pass (after an earlier pass: answer Q18 F / Q16 a, U / H: the TA clear of the earlier pass\'s depth plane and the argument shapes are not derived; no corpus scene is the plain counterpart)')
        if d.setup and not earlier_pass:
            bad('setup steps (a pass with an earlier pass)')
        c = t.color[0] if t.color else None
        if c is not None:
            ms_ok = c.samples == 4 and c.resolve is not None and (c.load, c.store) == ('clear', 'resolve') and not t.depth and not t.stencil          # rule msaa_ta_clear (H, r_clear_ms4, r2_clrsz_ms4_1920x1080)
            if (c.samples != 1 or c.resolve is not None) and not ms_ok:
                bad('MSAA / resolve')
            if (c.load, c.store) != ('clear', 'store') and not ms_ok:
                bad('colour load / store action other than clear / store', 'colour load %s / store %s' % (c.load, c.store))
            if c.format not in CLEAR_FORMATS:
                bad('colour format other than rgba8_unorm / bgra8_unorm', 'colour format %s (no TA-clear row in the corpus)' % c.format)
            if c.texture is not None and (c.texture.compression != 'lossless' or not c.texture.allow_gpu_optimized_contents):
                bad('uncompressed / lossy colour target')
            if t.width != c.width or t.height != c.height:
                bad('render area differs from the colour attachment extent')
            if c.width * c.height == 1:
                bad('1x1 target (uncompressed: tile background path)')
        if t.visibility_buffer is not None or t.layers != 1 or t.render_target_array_length:
            bad('visibility buffer / layers')
        if any(p.kind != 'render' for p in d.pipelines):
            bad('pipeline kind other than plain render')
        if feats:
            raise B.NotSupported('; '.join(x[1] for x in feats), [x[0] for x in feats])
        self.d = self.desc = d
        self.depth = t.depth
        self.stencil = t.stencil
        self.tex = self.smp = None
        self.zls = formats.zls_layout(t.depth.format, t.width, t.height) if t.depth is not None else None
        self.zsub = False
        self.width, self.height = t.width, t.height
        self.color = c
        self.fmt = formats.FORMATS[c.format]
        self.data_bytes, self.tag_bytes, self.rt_alloc = formats.rt_layout(c.format, t.width, t.height)
        self.t32 = ceil_div(self.width, 32) * ceil_div(self.height, 32)
        self.ms = c.samples > 1
        self.samples = c.samples
        self.ms_role, self.zms, self.zms_seg, self.ms_only, self.lossy = 'RT_MS0', False, 0, False, False
        self.ms_data = self.ms_tag = self.ms_seg = 0
        # launches: two kernels per plane (multiples by bytes per pixel), colour, depth, stencil; the stream orders them by multiple (rule ta_clear_depth, H: r2_clrsz_dcs_1920x1080 = 1 1 1 1 2 2)
        mults = list(LAUNCH_MULT[self.fmt.bpp]) + (list(LAUNCH_MULT[4]) if self.depth is not None else []) + (list(LAUNCH_MULT[1]) if self.stencil is not None else [])
        self.launches = [self.t32 * m for m in sorted(mults)]
        if self.ms:                                           # rule msaa_ta_clear (H): the stretched multisample surface (2x2 per pixel at 4x) is cleared by its own two kernels besides the resolve target's; launches sorted by multiple
            self.ms_data, self.ms_tag, self.ms_seg = formats.ms_layout(c.format, t.width, t.height, c.samples)
            self.t32_ms = ceil_div(self.width * 2, 32) * ceil_div(self.height * 2, 32)
            self.launches = [n for _, _, n in sorted([(m, i, (self.t32_ms if i == 0 else self.t32) * m) for m in LAUNCH_MULT[4] for i in (0, 1)])]
        self.subrange = formats.is_subrange(c.format, t.width, t.height)


class ClearBuilder(B._Builder):
    earlier_pass = False                                       # prefill.py: the pass follows an earlier render pass (its builder sets this)

    def __init__(self, d, store, lay, props, overrides, ctx, exclude, policy=None):
        self.plan = ClearPlan(d, self.earlier_pass)
        self.d, self.store, self.props, self.ctx = d, store, props, ctx
        self.policy = policy
        self.overrides = dict(overrides or {})
        self.exclude = exclude
        self.B = B.Built()
        self.prov = self.B.prov
        self.B.plan = self.plan
        self.lay = lay

    def run(self):
        pl, Bt = self.plan, self.B
        self._take_items()
        if self.lay is None:
            self.lay = L.Layout(([] if pl.subrange else [('RT_COLOR0', pl.rt_alloc)]) + ([('RT_MS0', pl.ms_data)] if pl.ms else []) + ([('RT_COLOR1', pl.zls[5])] if pl.zls is not None else []), extra_pools=self.pool_extra)
        Bt.layout = self.lay
        Bt.depth_rt = None
        if pl.zls is not None:
            if pl.subrange:
                raise B.NotSupported('colour sub-range with depth in a TA clear', ['sub-range colour and depth targets'])
            z = pl.zls
            runs = [(z[0], z[1], 0x7f)] + ([(z[2] + z[3], z[4], 0x1f)] if z[2] is not None else [])
            Bt.depth_rt = {'role': 'RT_COLOR1', 'offset': 0, 'subrange': False, 'format': pl.depth.format, 'width': pl.width, 'height': pl.height, 'alloc': z[5], 'runs': runs}
        self.rt_role, self.rt_off = (L.CONST_TABLE, L.small_alloc_offset(pl.data_bytes + pl.tag_bytes, 0, pl.tag_bytes > 0)) if pl.subrange else ('RT_COLOR0', 0)
        Bt.rt = {'role': self.rt_role, 'offset': self.rt_off, 'subrange': pl.subrange, 'format': pl.color.format, 'width': pl.width, 'height': pl.height, 'data': pl.data_bytes, 'tag': pl.tag_bytes, 'alloc': pl.rt_alloc}
        self.vb, self.attach_tail, self.sampler_regions, self.va0_records, self.param_sites = [], [], [], {}, []
        self._place_items()
        if len(self.kernels) != len(pl.launches) or len(self.extras) != 2:
            raise B.NeedsRule('the donor has %d kernels / %d ESL pairs (this TA clear has %d / 2)' % (len(self.kernels), len(self.extras), len(pl.launches)))
        self._attach()
        self._stream_clear()
        self._submit_clear()
        self._objects_clear()
        self._apply_overrides()
        return Bt

    # -- D1 sets, D0 clear descriptor
    def _attach(self):
        pl, lay, prov = self.plan, self.lay, self.prov
        f = pl.fmt
        self.objs = []
        rtsym, tagsym = Sym(self.rt_role, self.rt_off), Sym(self.rt_role, self.rt_off + pl.data_bytes)
        set_rt, set_tag = (Sym('RT_MS0', 0), Sym('RT_MS0', pl.ms_data)) if pl.ms else (rtsym, tagsym)          # the D1 sets describe the multisample surface of an MSAA clear (rule msaa_ta_clear)
        clear = list(pl.color.clear) + [0.0] * (4 - len(pl.color.clear))
        tail = self._d1_sets(rtsym, tagsym, set_rt, set_tag, clear)
        nent = 1 + (1 if pl.depth is not None else 0) + (1 if pl.stencil is not None else 0) + (1 if pl.ms else 0)
        d0 = {1: D.D0Clear, 2: D.D0Clear2, 3: D.D0Clear3}[nent]()
        d0_size = {1: 0x100, 2: 0x180, 3: 0x1e0}[nent]
        self.d0_off = lay.reserve(L.DESC, d0_size, 1, key='D0 descriptor pool', rule='R first object of its pool')
        sp = rules.sample_positions(pl.samples)
        for i, (x, y) in enumerate(sp):
            self.u(d0, 'sample_pos_f[%d]' % (2 * i), x / 16.0, 'rule:sample_positions')
            self.u(d0, 'sample_pos_f[%d]' % (2 * i + 1), y / 16.0, 'rule:sample_positions')
        bpp = pl.fmt.bpp
        tw = fbc.TILE[bpp][0]

        def fill_entry(e, w_, h_):
            for j, wv in enumerate(clear_words(pl.color.format, clear)):
                if wv:
                    self.u(e, 'value[%d]' % j, wv, 'rule:ta_clear_d0')
            self.u(e, 'tag_fill', CLEAR_FORMATS[pl.color.format][1], 'rule:ta_clear_formats')
            self.u(e, 'blocks_x', ceil_div(w_, 16), 'rule:ta_clear_d0')
            self.u(e, 'blocks_y', ceil_div(h_, 8 if bpp == 16 else 16), 'rule:ta_clear_formats')
            self.u(e, 'groups_x64', ceil_div(w_, tw) << (14 - bpp.bit_length() + 1), 'rule:ta_clear_formats')
            if bpp == 16:
                self.u(e, 'flags', 0x1020008, 'rule:ta_clear_formats')
        if pl.ms:                                                 # rule msaa_ta_clear (H): entry 0 = the stretched multisample surface (samples 4, 2W x 2H), entry 1 = the resolve target
            fill_entry(d0.entries[0], pl.width * 2, pl.height * 2)
            self.u(d0.entries[0], 'samples', pl.samples, 'rule:msaa_ta_clear')
            fill_entry(d0.entries[1], pl.width, pl.height)
        else:
            fill_entry(d0.entries[0], pl.width, pl.height)
        planes = [(0x88, set_tag, set_rt)] + ([(0xb8, tagsym, rtsym)] if pl.ms else [])
        W, H = pl.width, pl.height
        if pl.depth is not None:                                  # rule ta_clear_depth (H, r2_clrsz_dcs_1920x1080): entry 1 = depth value as f32, 4-byte plane geometry
            e1 = d0.entries[1]
            self.u(e1, 'value[0]', _f32(pl.depth.clear), 'rule:ta_clear_depth')
            self.u(e1, 'tag_fill', 0x03030303, 'rule:ta_clear_depth')
            self.u(e1, 'blocks_x', ceil_div(W, 16), 'rule:ta_clear_depth')
            self.u(e1, 'blocks_y', ceil_div(H, 16), 'rule:ta_clear_depth')
            self.u(e1, 'groups_x64', ceil_div(W, 64) << 12, 'rule:ta_clear_depth')
            planes.append((0xb8, Sym('RT_COLOR1', pl.zls[0]), Sym('RT_COLOR1', 0)))
        if pl.stencil is not None:                                # entry 2 = the stencil byte replicated, 1-byte plane geometry (tile 128 wide, tag fill 0x60)
            e2 = d0.entries[2]
            self.u(e2, 'value[0]', (pl.stencil.clear & 0xff) * 0x01010101, 'rule:ta_clear_depth')
            self.u(e2, 'tag_fill', 0x60606060, 'rule:ta_clear_depth')
            self.u(e2, 'blocks_x', ceil_div(W, 16), 'rule:ta_clear_depth')
            self.u(e2, 'blocks_y', ceil_div(H, 16), 'rule:ta_clear_depth')
            self.u(e2, 'groups_x64', ceil_div(W, 128) << 14, 'rule:ta_clear_depth')
            planes.append((0xe8, Sym('RT_COLOR1', pl.zls[2] + pl.zls[3]), Sym('RT_COLOR1', pl.zls[2])))
        for i, (eo, tsym, ssym) in enumerate(planes):             # tag pairs in plane order, storage pairs in reverse order (D0Clear3 / D0Clear2 XML evidence)
            self.u(d0.tag_pairs[i], 'entry_va', Sym(L.DESC, self.d0_off + eo), 'layout')
            self.u(d0.tag_pairs[i], 'plane_va', tsym, 'layout')
            j = i if pl.ms else len(planes) - 1 - i                # MSAA clear: storage pairs in entry order (r_clear_ms4), else reverse (r2_clrds_CC)
            self.u(d0.storage_pairs[j], 'entry_va', Sym(L.DESC, self.d0_off + eo), 'layout')
            self.u(d0.storage_pairs[j], 'plane_va', ssym, 'layout')
        self.objs.append(desc.DescObject({1: 'D0Clear', 2: 'D0Clear2', 3: 'D0Clear3'}[nent], L.DESC, self.d0_off, d0_size, d0, 'D0 descriptor pool'))
        self.attach_tail = []
        self.attach_tail_blocks = tail
        if pl.ms:                                                 # rule msaa_ta_clear (H): the partial end-of-tile program of an MSAA pass names an (unwritten) argument block at D1+0xb80
            lay.fixed(L.ATTACH, 0xb80, 8, key='msaa end-of-tile argument block', rule='H rule msaa_ta_clear')

    def _d1_sets(self, rtsym, tagsym, set_rt, set_tag, clear):
        """the plain draw-class D1 objects of a TA clear: two attachment sets at +0 / +0x300, the store set at +0x600, the descriptor tail blocks; returns the tail blocks.  prefill.py overrides it (compact sets)"""
        pl, lay, prov = self.plan, self.lay, self.prov
        f = pl.fmt
        self.attach_off = [lay.reserve(L.ATTACH, 0x300, 1, key='attach set %d' % i, rule='C attachment sets at +0 and +0x300') for i in (0, 1)]
        self.store_off = lay.reserve(L.ATTACH, 0x40, 1, key='store set', rule='C store set at +0x600')
        tail = rules.attach_tail(pl.color.format)
        for (o, data, sites) in tail:
            lay.fixed(L.ATTACH, o, len(data), key='attach tail block +0x%x' % o, rule='C descriptor template block')
        for i, base in enumerate(self.attach_off):
            s = D.AttachSet1()
            self.u(s, 'tex_list_va', Sym(L.ATTACH, base + 0x20), 'layout')
            self.u(s, 'second_list_va', Sym(L.ATTACH, base + 0x120), 'layout')
            ts = s.tex[0]
            for k, v in rules.read_state(f, pl.width, pl.height, True).items():
                if k == 'srgb':                                       # D1 sets: sRGB is word 3 bit 12, not bit 29 (reference 5.9 gives bit 29 for texture states)
                    self.u(ts, 'unk_00c_b12', int(v), 'rule:ta_clear_d0')
                    continue
                self.u(ts, k, v, 'rule:read_state')
            self.u(ts, 'base', set_rt, 'layout')
            self.u(ts, 'tag', set_tag, 'layout')
            if pl.ms:
                self.u(ts, 'type', 'Tex2DMS', 'rule:msaa_ta_clear')
                self.u(ts, 'sample_code', pl.samples.bit_length() - 2 if pl.samples > 2 else 0, 'rule:msaa_ta_clear')
            for k, v in rules.ATTACH_SAMPLERS.items():
                self.u(s, k, v, 'rule:attach_template')
            self.u(s, 'unk_160', Sym(L.ATTACH, base + 0x168), 'layout')
            for k, v in rules.ATTACH_SET[i].items():
                self.u(s, k, v, 'rule:attach_template')
            for j in range(4):
                self.u(s, 'clear_colour[%d]' % j, clear[j], 'rule:clear_colour')
            for k, v in rules.ATTACH_COMMON.items():
                self.u(s, k, v, 'rule:attach_template')
            tfw = CLEAR_FORMATS[pl.color.format][0]
            self.u(s, 'tile_format[0].tile_format', tfw & 0xff, 'rule:ta_clear_formats')
            if tfw >> 8:
                self.u(s, 'tile_format[0].unk_000_b8', tfw >> 8, 'rule:ta_clear_formats')
            if pl.fmt.bpp == 16:
                self.u(s, 'target_mask_word.size_class', 2, 'rule:ta_clear_formats')
            if pl.ms:
                self.u(s, 'target_mask_word.msaa_code', rules.msaa_target_mask(pl.samples) >> 4, 'rule:msaa_ta_clear')
            self.objs.append(desc.DescObject('AttachSet1', L.ATTACH, base, 0x300, s, 'D1 set at +0x%x' % base))
        return tail

    # -- VDM stream: the eight PPP records of a pass, then two kernel launches
    def _stream_clear(self):
        pl, lay, prov = self.plan, self.lay, self.prov
        blocks, off = [], [0]
        self.block_off_launch = {}

        def add(kind, parts, record=None):
            b = B._mkblock(kind, parts, record)
            off[0] += sum(type(x).SIZE for x in parts)
            blocks.append(b)

        def ppp(record, name):
            size = type(record).SIZE
            o = lay.reserve(L.STATE, size, 1, key=name, rule='R bump in stream order')
            pair = P.PppPair()
            self.u(pair, 'size_words', size // 4, 'rule:ppp_records')
            self.u(pair, 'record', Sym(L.STATE, o), 'layout')
            add('ppp', [pair], record)
        ppp(mk(prov, P.PppPassInit, {}, 'rule:pass_init'), 'pass init')
        ppp(mk(prov, P.PppFullState, {'header': 'First'}, 'rule:full_state'), 'full state 1')
        ppp(mk(prov, P.PppFullState, {}, 'rule:full_state'), 'full state 2')
        ppp(mk(prov, P.PppFr2, rules.TA_CLEAR_FR2, 'rule:ta_clear_stream'), 'fragment control 2')
        ppp(mk(prov, P.PppFr, rules.TA_CLEAR_FR, 'rule:ta_clear_stream'), 'fragment control')
        ppp(mk(prov, P.PppOs, {}, 'rule:ta_clear_stream'), 'output select')
        ppp(mk(prov, P.PppRec00840002, {'unk_2': 0x20080}, 'rule:ta_clear_stream'), 'record 0x00840002')
        ppp(mk(prov, P.PppCull, {}, 'rule:ta_clear_stream'), 'cull')
        for k, (local, it, eoff) in enumerate(self.kernels):
            vh = mk(prov, P.VdmStateHeader, {'vs_b1': True, 'vs_b2': True, 'vs_b3': True, 'vs_b5': True}, 'rule:ta_clear_stream')
            vs = mk(prov, P.VdmVertexShader, {'loads_via_buffer_6': True, 'outputs_count1': 4, 'outputs_count2': 4, 'driver_kernel_tag': 0x24}, 'rule:ta_clear_stream')
            self.u(vs, 'shader', Sym(L.ESL_V, eoff), 'layout')
            self.block_off_launch[k] = off[0]
            add('vdm_state', [vh, vs])
            ih = mk(prov, P.IndexListHeader, {'has_count': True, 'has_instances': True, 'has_start': True}, 'rule:ta_clear_stream')
            ic = mk(prov, P.IndexCount, {'count': pl.launches[k]}, 'rule:ta_clear_stream')
            ii = mk(prov, P.IndexInstances, {'instances': 1}, 'rule:ta_clear_stream')
            add('index_list', [ih, ic, ii, P.IndexStart(), P.IndexExtra()])
        add('barrier', [P.Barrier()])
        add('end', [P.Terminator()])
        so = lay.reserve(L.STREAM, off[0], 1, key='control stream', rule='R first object of its pool')
        assert so == 0
        self.stream = B._mkstream(Sym(L.STREAM, so), blocks)

    # -- submit header, user block, trailer
    def _submit_clear(self):
        pl, lay, prov, Bt, ctx = self.plan, self.lay, self.prov, self.B, self.ctx
        hd, ub = U.SubmitHeader(), U.UserBlock()
        u = self.u
        ntr = 1 + (1 if pl.depth is not None else 0) + (1 if pl.ms else 0)
        u(hd, 'cmd_size', 8 + 0xc0 + userblock.USER_SIZE + 16 + 24 * ntr, 'rule:submit_size')
        u(hd, 'trailer_bytes', 24 * ntr, 'rule:submit_size')
        for k, v in rules.TA_CLEAR_SUBMIT_HEADER.items():
            u(hd, k, v, 'rule:ta_clear_pass')
        u(ub, 'stream_va', Sym(L.STREAM, 0), 'layout')
        u(ub, 'ctxsw_base_va', Sym(L.CTXSW, 0), 'layout')
        u(ub, 'ctxsw_second_va', Sym(L.CTXSW, 0xc0), 'layout')
        u(ub, 'ctxsw_state_va', Sym(L.CTXSW, 0x980), 'layout')
        u(ub, 'scissor_array_va', Sym(L.SCISSOR, 0), 'layout')
        u(ub, 'depth_bias_array_va', Sym(L.DEPTHBIAS, 0), 'layout')
        u(ub, 'd5_fragment_data_va', Sym(L.BIND, 0), 'layout')
        for k, v in rules.TA_CLEAR_USER.items():
            u(ub, k, v, 'rule:ta_clear_pass')
        u(ub, 'render_width', pl.width, 'rule:target_size')
        u(ub, 'render_height', pl.height, 'rule:target_size')
        u(ub, 'target_width', pl.width, 'rule:target_size')
        u(ub, 'target_height', pl.height, 'rule:target_size')
        u(ub, 'sample_count', pl.samples, 'rule:target_size')
        if pl.ms:                                                  # rule msaa_ta_clear (H, r_clear_ms4): tile 32 x 16, user word +0x57c = 1, pass flag 7d8 bit 1 clear, msaa_mode 0 (the draw class has 0x40000)
            u(ub, 'tile_width', rules.MSAA_USER[pl.samples]['tile_width'], 'rule:msaa_ta_clear')
            u(ub, 'tile_height', rules.MSAA_USER[pl.samples]['tile_height'], 'rule:msaa_ta_clear')
            u(ub, 'unk_57c', 1, 'rule:msaa_ta_clear')
        for i, (x, y) in enumerate(rules.sample_positions(pl.samples)):
            u(ub, 'sample_pos[%d].x' % i, x, 'rule:sample_positions')
            u(ub, 'sample_pos[%d].y' % i, y, 'rule:sample_positions')
        u(ub, 'tile_bytes_per_pixel', max(8, pl.fmt.bpp), 'rule:tile_bytes_per_pixel')
        u(ub, 'pass_id', ctx.pass_id, 'ctx')
        u(ub, 'f247_flag', rules.f247_flag(self.d, launches=pl.launches), 'rule:f247_flag')
        u(ub, 'load_store_flag_645', rules.flag_645(self.d), 'rule:flag_bytes_64x')
        u(ub, 'ta_kernel_clear_646', rules.flag_646(self.d), 'rule:flag_bytes_64x')
        u(ub, 'integer_colour_64d', rules.flag_64d(self.d), 'rule:flag_bytes_64x')
        u(ub, 'd16_64e', rules.flag_64e(self.d), 'rule:flag_bytes_64x')
        esl = {t: self.esl_place[v[0]] for t, v in self.esl_f.items() if t not in ('fs_esl', 'extra')}
        ptr = {'eot_a_va': esl.get('eot_a'), 'eot_b_va': esl.get('eot_b') or esl.get('eot_a')}
        ptr['partial_eot_a_va'], ptr['partial_eot_b_va'] = esl.get('partial_eot_a') or ptr['eot_a_va'], ptr['eot_b_va']          # MSAA: the partial end-of-tile program is a block of its own
        for k, v in ptr.items():
            if v is None:
                raise B.NeedsRule('no program for user word %s' % k)
            u(ub, k, Sym(*v), 'layout')
        self.user_ptr = dict(ptr, background_args_va=None, partial_background_va=None)
        g = self.props.get
        names = lambda locs: progprops.item_names(self.bun, locs)
        for grp, (locs, fields) in progprops.GROUPS.items():
            if grp in ('f838', 'bgword', 'pbgword'):
                continue
            vals = g(grp, names(locs))
            Bt.props_used[grp] = progprops.keyname(names(locs))
            for k in fields:
                u(ub, k, vals[k], 'props:' + grp)
        th = U.TrailerHeader()
        targets = ([('RT_COLOR1', 0, pl.zls[0])] if pl.depth is not None else []) + [(self.rt_role, self.rt_off, pl.data_bytes)] + ([('RT_MS0', 0, pl.ms_data)] if pl.ms else [])       # depth entry first, as in the draw class; the multisample surface last (r_ms4)
        u(th, 'count', len(targets), 'rule:submit_size')
        slots = ctx.slot_ids or B.default_slots(ctx, len(targets))
        total = sum(t_[2] for t_ in targets)
        entries = []
        for (role, roff, data), slot in zip(targets, slots):
            te = U.TrailerEntry()
            u(te, 'va', Sym(role, roff), 'layout')
            u(te, 'slot_id', slot, 'ctx')
            u(te, 'size_128b', data // 128, 'rule:trailer_entry')
            for k, v in rules.TRAILER_ENTRY.items():
                u(te, k, v, 'rule:trailer_entry')
            u(te, 'share_pct', (200 * data + total) // (2 * total) if len(targets) > 1 else 100, 'rule:trailer_entry')
            entries.append(te)
        self.sub = userblock.Submit(hd, ub, th, entries)

    def _objects_clear(self):
        pl, Bt = self.plan, self.B
        objs = list(self.objs)
        e0 = P.ScissorEntry()
        self.u(e0, 'max_x', pl.width, 'rule:scissor_array')
        self.u(e0, 'max_y', pl.height, 'rule:scissor_array')
        self.lay.reserve(L.SCISSOR, 16, 16, key='scissor entry 0', rule='R array entries in order')
        objs.append(desc.DescObject('ScissorEntry', L.SCISSOR, 0, 16, e0, 'array entry 0'))
        order = {'ScissorEntry': 0, 'DepthBiasEntry': 1, 'AttachSet1': 2, 'CompactSetA': 2, 'CompactSetB': 2, 'StoreSet1': 3, 'D0Clear': 4, 'D0Clear2': 4, 'D0Clear3': 4}
        objs.sort(key=lambda o: (order[o.kind], o.offset))
        blobs = []
        for k, (local, it, eoff) in enumerate(self.kernels):
            blobs.append(self._blob(local, it, 'stream launch @0x%x' % self.block_off_launch[k]))
        for local, it, eoff in self.extras:
            blobs.append(self._blob(local, it, 'structure: ESL pair at the start of a 0x80-aligned block'))
        for f in ('partial_eot_a_va', 'eot_a_va', 'eot_b_va'):
            if f == 'partial_eot_a_va' and self.user_ptr[f] == self.user_ptr['eot_a_va']:
                continue                                          # the usual case: one program serves both words (the blob is named after eot_a_va)
            for local, it in [(l, i) for t, (l, i) in self.esl_f.items() if t in ('partial_eot_a', 'eot_a', 'eot_b')]:
                if self.esl_place[local] == self.user_ptr[f] and not any(b.how == 'user.' + f for b in blobs):
                    blobs.append(self._blob(local, it, 'user.' + f))
                    break
        blobs.sort(key=lambda b: (b.role, b.offset))
        self._regions(Bt)
        if pl.subrange:                                        # the target sits inside the constants pool: its pre-pass image (zero data, raw tag plane) is part of that pool
            Bt.regions.append(Region(L.CONST_TABLE, self.rt_off + pl.data_bytes, bytes([pl.fmt.tag_fill]) * pl.tag_bytes, [], 'sub-range target tag plane', 'rule:subrange_target'))
        Bt.pass_ = decode.Pass(self.sub, self.stream, objs, blobs, self.d.name, 0, rolemap=None)
        self._check_param_sites()
        B.finish_regions(Bt)

    def _check_param_sites(self):
        for local, off, role, t in self.param_sites:
            if not any(o.role == role and o.offset <= t < o.offset + o.size for o in self.lay.objects):
                raise B.NeedsRule('a program site targets %s+0x%x where the layout has no object (%s +0x%x)' % (role, t, local, off))
