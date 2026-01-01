#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen builder (M3e): the draw-class pass WITHOUT draws, whose colour load / store actions run through the tile background / end-of-tile programs (no TA clear kernels).

Stream: the three PPP records of every draw-class pass (pass init, two full-state records) and the terminator.  D1: the two attachment sets and the store set of the draw class (build._Builder
._attach_sets_colour, the same rule code), D0: the draw descriptor pool, user block: the draw-class words (rules.USER_DRAW_PASS) with the words a pass without draws changes (below), the programs
of the key (partial_background, background_args, eot_a, partial_eot_b ... : blob-store items by KEY, their sites resolved against our layout), words that travel with the programs
(blobs/props.json).  The 1x1 clear (r2_clrsz_1x1) is the plain member of the class (no earlier pass); passes after an earlier pass are prefill.py's PrefillBgBuilder.

Words a pass without draws sets differently from a pass with draws (census against r2_t0 / r_tri, rules `nodraw_pass`): ptc_gtp_reload 0x54b (the TA-clear word, no draw term), user4b_a738_flag 0,
zls_pass_654 0, vertex_buffer_va 0 (no vertex data), pipeline_class_838 and the TA words through the program properties of the key.
"""
import struct

try:
    from . import build as B, buildclear as BC, blobstore, decode, desc, formats, layout as L, progprops, rules, userblock
    from .gen import agx3_desc_pack as D
    from .gen import agx3_pack as P
    from .gen import agx3_user_pack as U
    from .packrt import Sym
except ImportError:                        # run as a script from tools/agxgen
    import build as B, buildclear as BC, blobstore, decode, desc, formats, progprops, rules, userblock
    import layout as L
    from gen import agx3_desc_pack as D
    from gen import agx3_pack as P
    from gen import agx3_user_pack as U
    from packrt import Sym

mk = B.mk


class BgPlan(object):
    """what the description says, reduced to what this class builds; raises NotSupported (stable keys) for the rest"""
    def __init__(self, d, earlier_pass=False):
        feats = []

        def bad(feature, detail=None):
            feats.append((feature, detail or feature))
        t = d.targets
        if len(t.color) != 1:
            bad('no colour attachment' if not t.color else 'multiple render targets')
        if t.depth is not None or t.stencil is not None:
            bad('depth / stencil in a pass without draws')
        if d.draws:
            bad('draws in the no-draw class')
        if d.setup and not earlier_pass:
            bad('setup steps (a pass with an earlier pass)')
        if t.visibility_buffer is not None or t.layers != 1 or t.render_target_array_length:
            bad('visibility buffer / layers')
        if any(p.kind != 'render' for p in d.pipelines):
            bad('pipeline kind other than plain render')
        c = t.color[0] if t.color else None
        if c is not None:
            if c.samples != 1 or c.resolve is not None:
                bad('MSAA / resolve')
            if c.format not in BC.CLEAR_FORMATS:
                bad('colour format other than rgba8_unorm / bgra8_unorm', 'colour format %s (no row in the corpus)' % c.format)
            if c.texture is not None and (c.texture.compression != 'lossless' or not c.texture.allow_gpu_optimized_contents):
                bad('uncompressed / lossy colour target')
            if t.width != c.width or t.height != c.height:
                bad('render area differs from the colour attachment extent')
        if feats:
            raise B.NotSupported('; '.join(x[1] for x in feats), [x[0] for x in feats])
        self.desc = self.d = d
        self.color = c
        self.width, self.height = t.width, t.height
        self.fmt = formats.FORMATS[c.format]
        self.compressed = not (self.width == 1 and self.height == 1)          # build._attach_sets_colour: a 1x1 target is not compressed
        self.ncolor, self.samples, self.ms, self.ms_only, self.lossy, self.layers = 1, 1, False, False, False, 1
        self.ms_data = self.ms_tag = self.ms_seg = 0
        self.ms_role = 'RT_MS0'
        self.data_bytes, self.tag_bytes, self.rt_alloc = formats.rt_layout(c.format, t.width, t.height, self.compressed)
        self.subrange = formats.is_subrange(c.format, t.width, t.height, self.compressed)
        self.rt_role, self.rt_off = (L.CONST_TABLE, L.small_alloc_offset(self.data_bytes + self.tag_bytes, 0, self.tag_bytes > 0)) if self.subrange else ('RT_COLOR0', 0)
        self.zls = None
        self.launches = []
        self.smp = self.tex = None


class BgBuilder(BC.ClearBuilder):
    earlier_pass = False

    def __init__(self, d, store, lay, props, overrides, ctx, exclude, policy=None):
        self.plan = BgPlan(d, self.earlier_pass)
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
            self.lay = L.Layout([] if pl.subrange else [('RT_COLOR0', pl.rt_alloc)], extra_pools=self.pool_extra)
        Bt.layout = self.lay
        Bt.depth_rt = None
        self.rt_role, self.rt_off = pl.rt_role, pl.rt_off
        Bt.rt = {'role': pl.rt_role, 'offset': pl.rt_off, 'subrange': pl.subrange, 'compressed': pl.compressed, 'format': pl.color.format, 'width': pl.width, 'height': pl.height,
                 'data': pl.data_bytes, 'tag': pl.tag_bytes, 'alloc': pl.rt_alloc}
        self.vb, self.attach_tail, self.sampler_regions, self.va0_records, self.param_sites = [], [], [], {}, []
        self._place_items()
        if self.kernels or self.extras:
            raise B.NeedsRule('the donor of this key has TA kernels (%d) / ESL pairs (%d): not a background-path pass' % (len(self.kernels), len(self.extras)))
        self.objs = []
        self._bg_attach()
        self._stream_bg()
        self._submit_bg()
        self._objects_bg()
        self._apply_overrides()
        return Bt

    # -- D1 sets (the draw class's), D0 pool
    def _bg_attach(self):
        B._Builder._attach_sets_colour(self)
        pl, lay = self.plan, self.lay
        for (o, data, sites) in self.attach_tail:
            pass
        d0 = D.D0Draw()
        self.d0_off = lay.reserve(L.DESC, 0x100, 1, key='D0 descriptor pool', rule='R first object of its pool')
        for k in ('l5_base_008', 'l5_base_00c', 'l5_base_018'):
            self.u(d0, k, Sym(L.CTXSW, 0), 'layout')
        for i, (x, y) in enumerate(rules.sample_positions(1)):
            self.u(d0, 'sample_pos_f[%d]' % (2 * i), x / 16.0, 'rule:sample_positions')
            self.u(d0, 'sample_pos_f[%d]' % (2 * i + 1), y / 16.0, 'rule:sample_positions')
        self.objs.append(desc.DescObject('D0Draw', L.DESC, self.d0_off, 0x100, d0, 'D0 descriptor pool'))
        self.bind_off = lay.reserve(L.BIND, 0xc00, 1, key='fragment data pool', rule='R first object of its pool')

    # -- the three PPP records of the pass
    def _stream_bg(self):
        lay = self.lay
        blocks, off = [], [0]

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
        ppp(mk(self.prov, P.PppPassInit, {}, 'rule:pass_init'), 'pass init 1')
        ppp(mk(self.prov, P.PppFullState, {'header': 'First'}, 'rule:full_state'), 'full state 1')
        ppp(mk(self.prov, P.PppFullState, {}, 'rule:full_state'), 'full state 2')
        add('end', [P.Terminator()])
        so = lay.reserve(L.STREAM, off[0], 1, key='control stream', rule='R first object of its pool')
        assert so == 0
        self.stream = B._mkstream(Sym(L.STREAM, so), blocks)

    # -- submit header, user block, trailer
    def _submit_bg(self):
        pl, lay, Bt, ctx, d = self.plan, self.lay, self.B, self.ctx, self.d
        hd, ub = U.SubmitHeader(), U.UserBlock()
        u = self.u
        u(hd, 'cmd_size', 8 + 0xc0 + userblock.USER_SIZE + 16 + 24, 'rule:submit_size')
        u(hd, 'trailer_bytes', 24, 'rule:submit_size')
        for k, v in dict(rules.SUBMIT_HEADER, **rules.NODRAW_HEADER).items():
            u(hd, k, v, 'rule:pass_class' if k not in rules.NODRAW_HEADER else 'rule:nodraw_pass')
        u(ub, 'stream_va', Sym(L.STREAM, 0), 'layout')
        u(ub, 'ctxsw_base_va', Sym(L.CTXSW, 0), 'layout')
        u(ub, 'ctxsw_second_va', Sym(L.CTXSW, 0xc0), 'layout')
        u(ub, 'ctxsw_state_va', Sym(L.CTXSW, 0x980), 'layout')
        u(ub, 'scissor_array_va', Sym(L.SCISSOR, 0), 'layout')
        u(ub, 'depth_bias_array_va', Sym(L.DEPTHBIAS, 0), 'layout')
        u(ub, 'd5_fragment_data_va', Sym(L.BIND, 0), 'layout')
        for k, v in rules.USER_DRAW_PASS.items():
            u(ub, k, v, 'rule:pass_class')
        for k, v in rules.load_flags(pl.color.load).items():
            u(ub, k, v, 'rule:nodraw_pass')
        for k, v in dict(rules.NODRAW_USER, **(rules.NODRAW_COMPRESSED_USER if pl.compressed else {})).items():
            u(ub, k, v, 'rule:nodraw_pass')
        u(ub, 'render_width', pl.width, 'rule:target_size')
        u(ub, 'render_height', pl.height, 'rule:target_size')
        u(ub, 'target_width', pl.width, 'rule:target_size')
        u(ub, 'target_height', pl.height, 'rule:target_size')
        u(ub, 'sample_count', 1, 'rule:target_size')
        for i, (x, y) in enumerate(rules.sample_positions(1)):
            u(ub, 'sample_pos[%d].x' % i, x, 'rule:sample_positions')
            u(ub, 'sample_pos[%d].y' % i, y, 'rule:sample_positions')
        u(ub, 'tile_bytes_per_pixel', max(8, pl.fmt.bpp), 'rule:tile_bytes_per_pixel')
        u(ub, 'pass_id', ctx.pass_id, 'ctx')
        u(ub, 'f247_flag', rules.f247_flag(d, launches=[]), 'rule:f247_flag')
        u(ub, 'load_store_flag_645', rules.flag_645(d), 'rule:flag_bytes_64x')
        u(ub, 'ta_kernel_clear_646', 0, 'rule:flag_bytes_64x')          # +0x646 is 1 when the clear runs as TA kernels (rules.flag_646): this class has none
        u(ub, 'integer_colour_64d', rules.flag_64d(d), 'rule:flag_bytes_64x')
        u(ub, 'd16_64e', rules.flag_64e(d), 'rule:flag_bytes_64x')
        esl = {t: self.esl_place[v[0]] for t, v in self.esl_f.items() if t != 'fs_esl'}
        ptr = {}
        ptr['background_args_va'] = esl.get('background_args')
        ptr['partial_background_va'] = esl.get('partial_background') or esl.get('background_args')
        ptr['eot_a_va'] = esl.get('eot_a')
        ptr['eot_b_va'] = esl.get('eot_b') or esl.get('eot_a')
        ptr['partial_eot_a_va'] = esl.get('partial_eot_a') or esl.get('eot_a')
        ptr['partial_eot_b_va'] = esl.get('partial_eot_b') or esl.get('eot_b')
        for k, v in ptr.items():
            if v is None:
                raise B.NeedsRule('no program for user word %s' % k)
            u(ub, k, Sym(*v), 'layout')
        self.user_ptr = ptr
        g = self.props.get
        names = lambda locs: progprops.item_names(self.bun, locs)
        bgw, pbgw = rules.background_words(pl.color.load, bool(d.setup))
        u(ub, 'background_program_word', bgw, 'rule:bg_words')
        u(ub, 'partial_background_word', pbgw, 'rule:bg_words')
        for grp, (locs, fields) in progprops.GROUPS.items():
            if grp in ('bgword', 'pbgword'):
                continue
            vals = g(grp, names(locs))
            Bt.props_used[grp] = progprops.keyname(names(locs))
            for k in fields:
                u(ub, k, vals[k], 'props:' + grp)
                Bt.carried.append((grp, 'UserBlock.' + k, vals[k], 'program property group %s (blobs/props.json)' % grp))
        th = U.TrailerHeader()
        u(th, 'count', 1, 'rule:submit_size')
        slots = ctx.slot_ids or B.default_slots(ctx, 1)
        te = U.TrailerEntry()
        u(te, 'va', Sym(pl.rt_role, pl.rt_off), 'layout')
        u(te, 'slot_id', slots[0], 'ctx')
        u(te, 'size_128b', pl.data_bytes // 128, 'rule:trailer_entry')
        for k, v in rules.TRAILER_ENTRY.items():
            u(te, k, v, 'rule:trailer_entry')
        u(te, 'share_pct', 100, 'rule:trailer_entry')
        self.sub = userblock.Submit(hd, ub, th, [te])

    def _objects_bg(self):
        pl, Bt = self.plan, self.B
        objs = list(self.objs)
        e0 = P.ScissorEntry()
        self.u(e0, 'max_x', pl.width, 'rule:scissor_array')
        self.u(e0, 'max_y', pl.height, 'rule:scissor_array')
        self.lay.reserve(L.SCISSOR, 16, 16, key='scissor entry 0', rule='R array entries in order')
        objs.append(desc.DescObject('ScissorEntry', L.SCISSOR, 0, 16, e0, 'array entry 0'))
        order = {'ScissorEntry': 0, 'DepthBiasEntry': 1, 'AttachSet1': 2, 'CompactSetA': 2, 'CompactSetB': 2, 'StoreSet1': 3, 'D0Draw': 4}
        objs.sort(key=lambda o: (order[o.kind], o.offset))
        blobs = []
        for local, it in sorted(((l, i) for l, i in self.local_of.items() if i.family == 'esl'), key=lambda x: self.esl_place[x[0]]):
            tag = it.tag
            how = {'partial_background': 'user.partial_background_va', 'background_args': 'user.background_args_va', 'eot_a': 'user.eot_a_va', 'eot_b': 'user.eot_b_va',
                   'partial_eot_a': 'user.partial_eot_a_va', 'partial_eot_b': 'user.partial_eot_b_va'}.get(tag, 'structure: ESL pair at the start of a 0x80-aligned block')
            blobs.append(self._blob(local, it, how))
        blobs.sort(key=lambda b: (b.role, b.offset))
        self._regions(Bt)
        Bt.regions += getattr(self, 'extra_regions', [])
        if pl.subrange:                                        # the target sits inside the constants pool: its pre-pass image (zero data, raw tag plane) is part of that pool
            if pl.tag_bytes:
                Bt.regions.append(B.Region(L.CONST_TABLE, pl.rt_off + pl.data_bytes, bytes([pl.fmt.tag_fill]) * pl.tag_bytes, [], 'sub-range target tag plane', 'rule:subrange_target'))
        Bt.pass_ = decode.Pass(self.sub, self.stream, objs, blobs, self.d.name, 0, rolemap=None)
        self._check_param_sites()
        B.finish_regions(Bt)


def build(d, store, layout=None, props=None, overrides=None, ctx=None, exclude=(), policy=None):
    props = props if props is not None else progprops.Props()
    return BgBuilder(d, store, layout, props, overrides, ctx or B.DEFAULT_CTX, exclude, policy).run()
