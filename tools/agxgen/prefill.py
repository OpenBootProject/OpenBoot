#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen builder (M3e): a render pass that comes after an earlier render pass of the same target.

The finding (m3d-report.md section 2, static analysis / Q16): the earlier pass ("prefill", `setup` of the description) is a SEPARATE command buffer that was committed and waited for.  The driver
recycles the pools of that finished buffer, so the later pass is packed from offset 0 of the SAME pools and writes its own objects over the bytes the earlier pass left there; whatever the later pass
does not write stays as it was.  The recipe the answer gives, and what this module does:

  1. the earlier pass is built with the ordinary builder from a description made out of the setup step (`earlier_pass_description`: the same target, load Clear, store Store, the clear value the
     step names; nothing from a capture);
  2. the later pass is built by the builder of its class with the programs of its own key and its D1 argument blocks packed to what they hold (`compact_blocks`):
       PrefillClearBuilder   colour Clear / Store on a lossless target (TA clear kernels: buildclear.ClearBuilder)
       PrefillBgBuilder      the other load / store actions without draws (background / end-of-tile programs: buildbg.BgBuilder)
       PrefillDrawBuilder    a pass with draws (build._Builder)
  3. `overlay` lays the later pass over the earlier pass's pool image: every byte of the earlier image that the later pass did not write stays, as typed objects / blobs where an object of the
     earlier pass survived whole (and the decoder would type it), as raw `stale` regions (with their address sites) otherwise.  Fields of the later pass's own objects that no rule sets keep the
     earlier bytes (rule earlier_pass_overlay).

The USC heap and ETAB are device-wide and never recycled: the programs of both passes are items of the later pass's blob-store key (plus the heap records of the earlier pass).

Rules (rules.RULES): `earlier_pass_overlay`, `prefill_compact_sets`, `prefill_eot_args`, `bg_words`, `nodraw_pass`.  Words that are not derived are listed in `Built.carried` with the program they travel with.
"""
import copy

try:
    from . import build as B, buildbg, buildclear as BC, blobstore, decode, desc, fbc, layout as L, pack, progprops, rules, scenedesc
    from .gen import agx3_desc_pack as D
    from .packrt import Sym
except ImportError:                        # run as a script from tools/agxgen
    import build as B, buildbg, buildclear as BC, blobstore, decode, desc, fbc, pack, progprops, rules, scenedesc
    import layout as L
    from gen import agx3_desc_pack as D
    from packrt import Sym

DEVICE_ROLES = (L.USC_HEAP, L.ETAB, L.CONST_TABLE, L.PIPE_HEAP, L.DRVPOOL58, L.VA0)          # device-wide allocations: the programs of both passes are items of the later pass's key, nothing is recycled


class EarlierPassError(B.NotSupported):
    pass


def prefill_steps(d):
    return [s for s in d.setup if s.kind == 'prefill_pass']


def is_after_render_pass(d):
    """a description whose setup consists of render (prefill) passes only"""
    return bool(d.setup) and all(s.kind == 'prefill_pass' for s in d.setup)


def earlier_pass_description(d):
    """the description of the earlier pass, from the setup step of `d` alone: the same targets, every attachment loaded with Clear, stored with Store, the clear value the step names.  Returns a
    description without setup; raises NotSupported for what this builder does not cover (several earlier passes, attachments the step does not list)"""
    steps = prefill_steps(d)
    if len(steps) != 1:
        raise B.NotSupported('%d earlier passes (one is built; answer Q18 F: U, the views and the stale argument blocks of several earlier passes are not analysed)' % len(steps), ['several earlier render passes'])
    att = {a['attachment']: a for a in steps[0].detail['attachments']}
    d1 = copy.deepcopy(d)
    d1.setup = []
    d1.draws = []                                              # the earlier pass is an empty render encoder (clear + store only): no draws, no pipeline
    d1.pipelines = []
    t = d1.targets
    for c in t.color:
        a = att.get('color%d' % c.index)
        if a is None:
            raise B.NotSupported('the earlier pass does not list colour attachment %d' % c.index, ['earlier pass setup incomplete'])
        c.load, c.store, c.clear, c.initial = 'clear', 'store', list(a['clear']), None
    if t.depth is not None:
        a = att.get('depth')
        if a is None:
            raise B.NotSupported('the earlier pass does not list the depth attachment', ['earlier pass setup incomplete'])
        t.depth.load, t.depth.store, t.depth.clear, t.depth.initial = 'clear', 'store', a['clear'], None
    if t.stencil is not None:
        a = att.get('stencil')
        if a is None:
            raise B.NotSupported('the earlier pass does not list the stencil attachment', ['earlier pass setup incomplete'])
        t.stencil.load, t.stencil.store, t.stencil.clear, t.stencil.initial = 'clear', 'store', a['clear'], None
    return d1


# ---------------------------------------------------------------- the argument objects of the compact D1 layout (shared by the classes)
def _color(bd):
    """the colour attachment as the description says (the draw builder's plan sees it as Clear / Store: see PrefillDrawBuilder)"""
    return getattr(bd, 'real_color', None) or bd.plan.color


def compact_set_a(bd, off, set_rt, set_tag):
    """CompactSetA at D1+off: the first kernel's arguments (head {+0x20, +0x40}, the read texture state of the target, sampler 0 with max lod 15, the default sampler, 1 0 0 1)"""
    pl = bd.plan
    a = D.CompactSetA()
    bd.u(a, 'tex_list_va', Sym(L.ATTACH, off + 0x20), 'layout')
    bd.u(a, 'second_list_va', Sym(L.ATTACH, off + 0x40), 'layout')
    ts = a.tex[0]
    for k, v in rules.read_state(pl.fmt, pl.width, pl.height, True).items():
        if k == 'srgb':
            bd.u(ts, 'unk_00c_b12', int(v), 'rule:ta_clear_d0')
            continue
        bd.u(ts, k, v, 'rule:read_state')
    bd.u(ts, 'base', set_rt, 'layout')
    bd.u(ts, 'tag', set_tag, 'layout')
    for k, v in rules.ATTACH_SAMPLERS.items():
        if k.startswith('sampler_0.'):
            bd.u(a, k, v, 'rule:attach_template')
    for k, v in rules.DEFAULT_SAMPLER.items():
        bd.u(a, 'sampler_1.' + k, v, 'rule:attach_template')
    bd.u(a, 'unit_pattern[0]', 1.0, 'rule:attach_template')
    bd.u(a, 'unit_pattern[3]', 1.0, 'rule:attach_template')
    return desc.DescObject('CompactSetA', L.ATTACH, off, 0xa0, a, 'D1 compact set A at +0x%x' % off)


def compact_set_b(bd, off, clear):
    """CompactSetB at D1+off: the clear-colour kernel's arguments (head {+0x20, 0}, the default sampler, the clear colour as k / 255 floats)"""
    b = D.CompactSetB()
    bd.u(b, 'tex_list_va', Sym(L.ATTACH, off + 0x20), 'layout')
    for k, v in rules.DEFAULT_SAMPLER.items():
        bd.u(b, 'sampler_0.' + k, v, 'rule:attach_template')
    for j in range(4):
        bd.u(b, 'clear_colour[%d]' % j, clear[j], 'rule:clear_colour')
    return desc.DescObject('CompactSetB', L.ATTACH, off, 0x60, b, 'D1 compact set B at +0x%x' % off)


def store_set(bd, off, rtsym, tagsym):
    """StoreSet1 at D1+off: the PBE write state of the target (the end-of-tile programs' argument), as the draw class's store set"""
    pl = bd.plan
    ss = D.StoreSet1()
    bd.u(ss, 'write_list_va', Sym(L.ATTACH, off + 0x20), 'layout')
    ws = ss.write_state[0]
    for k, v in rules.write_state(pl.fmt, pl.width, pl.height, pl.compressed).items():
        bd.u(ws, k, v, 'rule:write_state')
    bd.u(ws, 'base', rtsym, 'layout')
    if pl.compressed:
        bd.u(ws, 'tag', tagsym, 'layout')
    return desc.DescObject('StoreSet1', L.ATTACH, off, 0x40, ss, 'D1 store set at +0x%x' % off)


def attach_set(bd, off, rtsym, tagsym, clear, index=0):
    """AttachSet1 at D1+off (the plain draw-class set; a later pass's background set has a zero clear colour and no target mask copy for a DontCare load)"""
    pl = bd.plan
    s = D.AttachSet1()
    bd.u(s, 'tex_list_va', Sym(L.ATTACH, off + 0x20), 'layout')
    bd.u(s, 'second_list_va', Sym(L.ATTACH, off + 0x120), 'layout')
    ts = s.tex[0]
    for k, v in rules.read_state(pl.fmt, pl.width, pl.height, pl.compressed).items():
        if k == 'srgb':
            bd.u(ts, 'unk_00c_b12', int(v), 'rule:ta_clear_d0')
            continue
        bd.u(ts, k, v, 'rule:read_state')
    bd.u(ts, 'base', rtsym, 'layout')
    if pl.compressed:
        bd.u(ts, 'tag', tagsym, 'layout')
    for k, v in rules.ATTACH_SAMPLERS.items():
        bd.u(s, k, v, 'rule:attach_template')
    bd.u(s, 'unk_160', Sym(L.ATTACH, off + 0x168), 'layout')
    for k, v in rules.ATTACH_SET[index].items():
        if k == 'target_mask_copy' and _color(bd).load == 'dontcare':          # r2_clr_D_S / D_D: the background set of a DontCare load carries no target mask copy
            continue
        bd.u(s, k, v, 'rule:attach_template')
    for j in range(4):
        bd.u(s, 'clear_colour[%d]' % j, clear[j], 'rule:clear_colour')
    for k, v in rules.ATTACH_COMMON.items():
        bd.u(s, k, v, 'rule:attach_template')
    tfw = BC.CLEAR_FORMATS[pl.color.format][0]
    bd.u(s, 'tile_format[0].tile_format', tfw & 0xff, 'rule:ta_clear_formats')
    if tfw >> 8:
        bd.u(s, 'tile_format[0].unk_000_b8', tfw >> 8, 'rule:ta_clear_formats')
    if pl.fmt.bpp == 16:
        bd.u(s, 'target_mask_word.size_class', 2, 'rule:ta_clear_formats')
    return desc.DescObject('AttachSet1', L.ATTACH, off, 0x300, s, 'D1 set at +0x%x' % off)


def eot_blocks(bd, off, kind, rtsym, tagsym):
    """([DescObject], [Region]) of the argument block of an end-of-tile program at D1+off (rule prefill_eot_args, H): the specialised programs read the store set (0x40 bytes) and a zero word behind
    it; the generic (uber) program reads the whole descriptor template of the draw class, D1 [+0x600, +0xb9b) of a plain pass (store set, the constant tail blocks of rules.attach_tail), copied to
    the block (offsets and pointer targets moved by off - 0x600): the first three blocks lie inside the 0x2c0 bytes the program reads and are written with zeros between them, the fourth stands alone"""
    pl = bd.plan
    objs = [store_set(bd, off, rtsym, tagsym)]
    regs = []
    if kind == 'specialised':
        regs.append(B.Region(L.ATTACH, off + 0x40, bytes(4), [], 'zero word behind the store set of a specialised end-of-tile program', 'rule:prefill_eot_args'))
        return objs, regs
    shift = off - 0x600
    pieces = [(0, 0x40)]
    for (o, data, sites) in rules.attach_tail(pl.color.format):
        data = bytearray(data)
        if o == 0x874:                                         # byte +0 of the second block is the store flag (1 for a stored target, 0 for DontCare: r2_clr_C_D)
            data[0] = int(_color(bd).store != 'dontcare')
        sites = [desc.Site(so, form, None, Sym(L.ATTACH, tgt + shift)) for (so, form, tgt) in sites]
        if o + shift - off < 0x2c0:
            data = data[:0x2c0 - (o + shift - off)]                # clipped to the 0x2c0 bytes the program reads (the third block keeps its first word)
        regs.append(B.Region(L.ATTACH, o + shift, bytes(data), sites, 'eot argument block: descriptor template block', 'rule:prefill_eot_args'))
        if o + shift - off < 0x2c0:
            pieces.append((o + shift - off, o + shift - off + len(data)))
    pieces.sort()
    pos = 0
    for a, b in pieces:
        if a > pos:
            regs.append(B.Region(L.ATTACH, off + pos, bytes(a - pos), [], 'eot argument block: zero fill', 'rule:prefill_eot_args'))
        pos = max(pos, b)
    if pos < 0x2c0:
        regs.append(B.Region(L.ATTACH, off + pos, bytes(0x2c0 - pos), [], 'eot argument block: zero fill', 'rule:prefill_eot_args'))
    return objs, regs


def compact_blocks(self):
    """one argument block per program of the pass, in the order of the programs in D3 (a bump allocation from D1+0): the first program (the partial background, or the background program of a Load)
    gets the kernel argument set A; a second background program gets, by the colour load action, CompactSetB (Clear) or an attachment set with a zero clear colour (DontCare); the generic end-of-tile
    programs get the 0x2c0-byte template block, the specialised A programs the store set, the B programs a block that holds a copy of the D0 header words (when the target is stored)
    (rules prefill_compact_sets / prefill_eot_args, H: one scene per action tuple)"""
    pl, lay = self.plan, self.lay
    c = _color(self)
    rt_role = getattr(self, 'rt_role', None) or pl.rt_role
    rt_off = getattr(self, 'rt_off', None) if getattr(self, 'rt_off', None) is not None else pl.rt_off
    rtsym, tagsym = Sym(rt_role, rt_off), Sym(rt_role, rt_off + pl.data_bytes)
    clear = list(c.clear) + [0.0] * (4 - len(c.clear))
    progs = sorted((self.esl_place[v[0]][1], t) for t, v in self.esl_f.items() if t in ('partial_background', 'background_args', 'eot_a', 'eot_b', 'partial_eot_a', 'partial_eot_b'))
    seen_bg = 0
    self.compact_blocks = {}
    self.extra_regions = []
    for _, tag in progs:
        if tag in ('partial_background', 'background_args'):
            if seen_bg == 0:
                off = lay.reserve(L.ATTACH, 0xa0, 1, key='compact set A', rule='R packed from offset 0')
                self.objs.append(compact_set_a(self, off, rtsym, tagsym))
            elif c.load == 'clear':
                off = lay.reserve(L.ATTACH, 0x60, 1, key='compact set B', rule='R packed from offset 0')
                self.objs.append(compact_set_b(self, off, clear))
            elif c.load == 'dontcare':
                off = lay.reserve(L.ATTACH, 0x300, 1, key='attachment set of the background program', rule='R packed from offset 0')
                self.objs.append(attach_set(self, off, rtsym, tagsym, [0.0] * 4))
            else:
                raise B.NotSupported('a second background program for colour load %s' % c.load, ['colour load / store action after an earlier pass'])
            seen_bg += 1
        else:
            it = self.esl_f[tag][1]
            generic = it.length >= 0x180                      # the uber variant (368 bytes of ESL) against the specialised ones (0xc0 ..)
            size = 0x2c0 if (generic and tag in ('eot_a', 'partial_eot_a')) else 0x60
            off = lay.reserve(L.ATTACH, size, 1, key='end-of-tile argument block of %s' % tag, rule='R packed from offset 0')
            if tag in ('eot_b', 'partial_eot_b') and c.store == 'store':
                ds = Sym(L.CTXSW, 0)
                words = [ds, ds, 0x60000000, 0, ds]
                data = bytearray(0x28)
                sites = []
                for i, w in enumerate(words):
                    if isinstance(w, Sym):
                        sites.append(desc.Site(4 * i, 'va_lo32', None, w))
                    else:
                        data[4 * i:4 * i + 4] = w.to_bytes(4, 'little')
                two_args = any(x.offset == 0x10 and x.role == 'ETAB' for x in it.sites)     # the B program with a constants-record pointer (ESL +0x10, a 0x140-byte ESL block): its argument block holds the copy at +0xd8, the 0xc0-byte one (no constants pointer) at +0x50 (8 of 8 scenes, Q18 A2)
                self.extra_regions.append(B.Region(L.ATTACH, off + (0xd8 if two_args else 0x50), bytes(data), sites, 'D0 header copy in the argument block of %s' % tag, 'rule:prefill_eot_args'))
            if tag in ('eot_a', 'partial_eot_a'):
                o_, r_ = eot_blocks(self, off, 'generic' if generic else 'specialised', rtsym, tagsym)
                self.objs += o_
                self.extra_regions += r_
        self.compact_blocks[tag] = off


# ---------------------------------------------------------------- the builders of the later pass
def _drop_leftovers(self):
    """the donor of the key is a capture of a pass that follows an earlier one: its pools still hold the earlier pass's bytes, which are NOT items of this pass.  Dropped: scene items of the
    attachment pool (the earlier pass's ESL-target block) and every ESL pair of the pass-program class behind the live kernel pairs (the earlier pass's end-of-tile pair)"""
    items = B._Builder._items(self)
    extras = sorted([(it.offset, local) for local, it in items if it.family == 'esl' and it.tag == 'extra'])
    keep = set(local for _, local in extras[:self.live_extras])
    out = []
    for local, it in items:
        if it.role == 'ATT' and it.kind == 'scene':
            continue
        if it.family == 'esl' and it.tag == 'extra' and local not in keep:
            continue
        out.append((local, it))
    return out


def _check_param_sites(self):
    """the end-of-tile programs name argument blocks behind the packed ones (D1 +0x100, +0x160, +0x420 ...): they lie in objects of the EARLIER pass, which this pass did not write (m3d-report 2:
    'end-of-tile args unwritten'); a program that names a block of neither pass is an error"""
    for local, off, role, t in self.param_sites:
        if any(o.role == role and o.offset <= t < o.offset + o.size for o in self.lay.objects):
            continue
        if any(o.role == role and o.offset <= t < o.offset + o.size for o in self.earlier.layout.objects):
            continue
        raise B.NeedsRule('a program site targets %s+0x%x in no object of this pass or of the earlier pass (%s +0x%x)' % (role, t, local, off))


class PrefillClearBuilder(BC.ClearBuilder):
    """the later pass of a (colour Clear / Store) TA clear: the plain builder with the leftovers of the donor's capture dropped and the compact D1 argument sets"""
    earlier_pass = True
    live_extras = 2                                            # the two kernel ESL pairs of the TA clear
    _items = _drop_leftovers
    _check_param_sites = _check_param_sites

    def _d1_sets(self, rtsym, tagsym, set_rt, set_tag, clear):
        pl, lay = self.plan, self.lay
        if (pl.color.load, pl.color.store) != ('clear', 'store'):
            raise B.NotSupported('colour load %s / store %s after an earlier pass' % (pl.color.load, pl.color.store), ['colour load / store action after an earlier pass'])
        if pl.ms or pl.depth is not None or pl.stencil is not None:
            raise B.NotSupported('MSAA / depth after an earlier pass', ['MSAA / depth after an earlier pass'])
        a_off = lay.reserve(L.ATTACH, 0xa0, 1, key='compact set A', rule='R packed from offset 0')
        self.objs.append(compact_set_a(self, a_off, set_rt, set_tag))
        b_off = lay.reserve(L.ATTACH, 0x60, 1, key='compact set B', rule='R packed from offset 0')
        self.objs.append(compact_set_b(self, b_off, clear))
        self.attach_off = [a_off, b_off]
        self.store_off = None
        return []


class PrefillBgBuilder(buildbg.BgBuilder):
    """the later pass of a (load, store) combination other than (Clear, Store) on a lossless target: the draw-class pass without draws (buildbg.py) with the leftovers of the donor's capture dropped
    and the argument blocks of its programs packed from D1 offset 0 (rule prefill_compact_sets)"""
    earlier_pass = True
    live_extras = 0                                            # no TA kernels: every 'extra' pair of the donor is the earlier pass's
    _items = _drop_leftovers
    _check_param_sites = _check_param_sites

    def _bg_attach(self):
        lay = self.lay
        d0 = D.D0Draw()
        self.d0_off = lay.reserve(L.DESC, 0x100, 1, key='D0 descriptor pool', rule='R first object of its pool')
        for k in ('l5_base_008', 'l5_base_00c', 'l5_base_018'):
            self.u(d0, k, Sym(L.CTXSW, 0), 'layout')
        for i, (x, y) in enumerate(rules.sample_positions(1)):
            self.u(d0, 'sample_pos_f[%d]' % (2 * i), x / 16.0, 'rule:sample_positions')
            self.u(d0, 'sample_pos_f[%d]' % (2 * i + 1), y / 16.0, 'rule:sample_positions')
        self.objs.append(desc.DescObject('D0Draw', L.DESC, self.d0_off, 0x100, d0, 'D0 descriptor pool'))
        self.bind_off = lay.reserve(L.BIND, 0xc00, 1, key='fragment data pool', rule='R first object of its pool')
        compact_blocks(self)


class PrefillDrawBuilder(B._Builder):
    """the ordinary draw builder for a pass that follows an earlier pass: its plan is validated on the draw part (the description with the earlier pass removed and the colour action Clear / Store), the
    rules read the real description; the D1 attachment sets of the draw class are replaced by the packed argument blocks of the programs (rule prefill_compact_sets)"""
    earlier_pass = True
    live_extras = 0
    _items = _drop_leftovers
    _check_param_sites = _check_param_sites

    def __init__(self, d, store, lay, props, overrides, ctx, exclude, policy=None):
        dp = copy.deepcopy(d)
        dp.setup = []
        for c in dp.targets.color:
            c.load, c.store, c.initial = 'clear', 'store', None
        B._Builder.__init__(self, dp, store, lay, props, overrides, ctx, exclude, policy)
        self.d = d
        self.real_color = d.targets.color[0]
        self.extra_regions = []

    @property
    def va0_base(self):
        """the VA-0 table of the device holds the driver programs' entries of the earlier pass: this pass's pipelines follow its end (rule va0_slots, H: r2_clrdraw_C_S 0x3c0 = the 0x3c0 bytes of the earlier TA clear's table)"""
        return max(r.offset + len(r.data) for r in self.earlier.regions if r.role == L.VA0)

    def _attach_objects(self):
        self.param_sites = []
        self.objs = []
        self.attach_tail = []
        self.attach_off, self.store_off = [], None
        compact_blocks(self)
        self._d0_and_d5()

    def _submit(self):
        B._Builder._submit(self)
        ub = self.sub.user
        c = self.d.targets.color[0]
        for k, v in rules.load_flags(c.load).items():
            self.u(ub, k, v, 'rule:nodraw_pass')
        bgw, pbgw = rules.background_words(c.load, True)
        self.u(ub, 'background_program_word', bgw, 'rule:bg_words')
        self.u(ub, 'partial_background_word', pbgw, 'rule:bg_words')
        self.B.carried[:] = [x for x in self.B.carried if x[1] not in ('UserBlock.background_program_word', 'UserBlock.partial_background_word')]          # a rule, no longer carried
        if c.load != 'clear':                                  # r2_clrdraw_D_S / L_S, r2_f_fbfetch (against r2_clrdraw_C_S): the tile-background path flags of the pass flags / process_tiles
            for k, v in rules.NODRAW_COMPRESSED_USER.items():
                self.u(ub, k, v, 'rule:nodraw_pass')

    def _regions(self, Bt):
        pl = self.plan
        if rules.reads_framebuffer(pl):          # rule fb_fetch_variant (H, r2_f_fbfetch): a framebuffer-fetch pipeline has a second VA-0 entry at the next slot with the same varying counts
            for o, rec in sorted(self.va0_records.items()):
                self.va0_records[o + 0x80] = copy.copy(rec)
        B._Builder._regions(self, Bt)
        Bt.regions += self.extra_regions


# ---------------------------------------------------------------- the target after the earlier pass
def target_after(b1, d1):
    """{role: bytes} of the render target as the earlier pass leaves it (pre-pass image of the later pass): a cleared lossless colour target is one solid colour, stored by the codec's solid records
    (fbc.encode: solid subtiles, the solid tag).  Colour only, whole-allocation targets only; anything else is refused"""
    rt = b1.rt
    c = d1.targets.color[0] if d1.targets.color else None
    if rt is None or c is None or rt.get('subrange') or b1.depth_rt is not None or c.samples != 1:
        raise EarlierPassError('target after the earlier pass: only a whole-allocation colour target is modelled', ['target after the earlier pass'])
    words = BC.clear_words(c.format, list(c.clear))
    bpp = b1.plan.fmt.bpp
    texel = b''.join(w.to_bytes(4, 'little') for w in words)[:bpp] if bpp >= 4 else (words[0] & ((1 << (8 * bpp)) - 1)).to_bytes(bpp, 'little')
    img = texel * (rt['width'] * rt['height'])
    return {rt['role']: fbc.encode(img, rt['width'], rt['height'], scenedesc.FORMATS[rt['format']])}


# ---------------------------------------------------------------- overlay (rule earlier_pass_overlay)
def _runs(mask):
    out, i = [], 0
    while i < len(mask):
        if mask[i]:
            j = i
            while j < len(mask) and mask[j]:
                j += 1
            out.append((i, j))
            i = j
        else:
            i += 1
    return out


def _inside(o_role, o_off, o_size, stale):
    m = stale.get(o_role)
    return m is not None and all(m[o_off:o_off + o_size]) and o_off + o_size <= len(m)


# which fields of the later pass's typed objects the driver does NOT write (they keep the earlier pass's bytes): a whole object kind (None) or named fields (rule earlier_pass_overlay, H).  D0Draw is
# written field by field (the earlier pass's D0Clear words survive); the attachment sets are copied as templates, except the six words behind the default sampler (+0x148 .. +0x160): the pattern the
# earlier set holds at +0x150 survives in r2_clr_D_S / D_D (the decoder then leaves the set untyped: a non-zero `zero_` field)
STALE_KEPT = {'D0Draw': None, 'AttachSet1': ('zero_148',)}


def merge_unwritten_fields(b2, i1, am):
    """rule earlier_pass_overlay: the later pass writes the fields it sets, not whole objects: a field of one of its typed objects (kinds of STALE_KEPT) that no rule / layout / program set
    (provenance `default`, the XML default zero) keeps the bytes the earlier pass left there.  Sets those fields from the earlier pass's image (decoded with the same struct), tagged
    `rule:earlier_pass_overlay`"""
    spans = sorted((am[r], am[r] + b2.layout.sizes[r], r) for r in b2.layout.sizes if r in am)

    def sym(va):
        if va == 0:
            return None
        for lo, hi, r in spans:
            if lo <= va < hi:
                return Sym(r, va - lo)
        return None
    merged = []
    for o in b2.pass_.objects:
        if o.kind not in STALE_KEPT:
            continue
        only = STALE_KEPT[o.kind]
        pool = i1.pools.get(o.role)
        wr = i1.written.get(o.role)
        if pool is None or not any(wr[o.offset:o.offset + o.size]):
            continue
        cls = type(o.value)
        raw = bytes(pool[o.offset:o.offset + o.size])
        try:
            st = cls.unpack(raw, sym, strict=False)
        except Exception:
            continue
        was_default = {(id(owner), fname): b2.prov.get(owner, fname) == 'default' for (_, owner, fname, _, _) in B.iter_leaves(o.value)}          # the tag is per field name: read it before the first element is changed
        for (nm, owner, fname, idx, v), (_, _, _, _, w) in zip(B.iter_leaves(o.value), B.iter_leaves(st)):
            if not was_default[(id(owner), fname)] or not w or (only is not None and fname not in only):
                continue
            f = [f for f in type(owner).fields() if f['name'] == fname][0]
            if f['kind'] == 'struct' or f['default'] not in (None, 0) or B.leaf_key(f, v) == B.leaf_key(f, w):
                continue
            if idx is None:
                setattr(owner, fname, w)
            else:
                getattr(owner, fname)[idx] = w
            b2.prov.put(owner, fname, 'rule:earlier_pass_overlay')
            merged.append((o.kind, nm, w))
    b2.stale_fields = merged


def untype_dirty_sets(b2, am):
    """an attachment / store set of the later pass whose `zero_` fields hold bytes of the earlier pass is not an object the decoder types (desc._zero_fields_clean): it is a raw region with its sites"""
    keep, raw = [], []
    for o in b2.pass_.objects:
        if o.role == L.ATTACH and o.kind.startswith(('AttachSet', 'StoreSet')):
            data, rel = o.value.pack_ex(am)
            if not desc._zero_fields_clean(o.kind, data):
                sites = []
                for r in rel:
                    form = {'va64': 'q64', 'va_lo32': 'va_lo32'}.get(r.form)
                    if form is None and r.form == 'split' and r.field.endswith(('base', 'tag')):
                        form = 'sh4'
                    if form is None:
                        raise EarlierPassError('untyped set holds an address of form %s' % r.form, ['stale address form'])
                    sites.append(desc.Site(r.offset, form, None, r.sym))
                raw.append(B.Region(o.role, o.offset, data, sites, 'set with bytes of the earlier pass (%s)' % o.kind, 'rule:earlier_pass_overlay'))
                continue
        keep.append(o)
    if raw:
        b2.pass_.objects[:] = keep
        b2.regions = list(b2.regions) + raw
    return raw


class _RenamedLayout(object):
    """a Layout whose pool `old` is called `new` (same size, same place in the address map)"""
    def __init__(self, lay, old, new):
        self._lay, self.old, self.new = lay, old, new
        self.sizes = {(new if r == old else r): n for r, n in lay.sizes.items()}
        self.rts = lay.rts
        self.objects = [L.Object(o.key, new if o.role == old else o.role, o.offset, o.size, o.rule) for o in lay.objects]

    def roles(self):
        return [self.new if r == self.old else r for r in self._lay.roles()]

    def addr_map(self):
        m = self._lay.addr_map()
        m[self.new] = m.pop(self.old)
        return m

    def objects_of(self, role):
        return sorted((o for o in self.objects if o.role == role), key=lambda o: o.offset)

    def __getattr__(self, k):
        return getattr(self._lay, k)


def _rename_role(bt, old, new):
    """rename a pool role in place everywhere a built pass names it (symbols, objects, blobs, regions, layout)"""
    def fn(sym):
        return Sym(new, sym.offset) if sym.role == old else sym
    p = bt.pass_
    L.map_struct(p.submit.header, fn)
    L.map_struct(p.submit.user, fn)
    L.map_struct(p.submit.trailer_header, fn)
    for e in p.submit.entries:
        L.map_struct(e, fn)
    if isinstance(p.stream.stream, Sym):
        p.stream.stream = fn(p.stream.stream)
    for b in p.stream.blocks:
        for x in b.parts:
            L.map_struct(x, fn)
        if b.record is not None:
            L.map_struct(b.record, fn)
    p.objects[:] = [o._replace(role=new) if o.role == old else o for o in p.objects]
    for o in p.objects:
        L.map_struct(o.value, fn)
    for x in p.blobs:
        if x.role == old:
            x.role = new
        x.sites = [type(s)(s.offset, s.form, s.va, fn(s.sym) if s.sym is not None else None) for s in x.sites]
    for r in bt.regions:
        if r.role == old:
            r.role = new
        r.sites = [type(s)(s.offset, s.form, s.va, fn(s.sym) if s.sym is not None else None) for s in r.sites]
    bt.layout = _RenamedLayout(bt.layout, old, new)




def overlay(b1, b2, d_early=None):
    """the Built of the later pass `b2` with the bytes of the earlier pass `b1` that it did not write (b2 is consumed: its objects are completed in place), a new Built is returned"""
    if b1.layout.sizes != b2.layout.sizes or b1.layout.rts != b2.layout.rts:
        raise EarlierPassError('the two passes use different pools', ['earlier pass uses other pools'])
    am = b2.layout.addr_map()
    i1 = pack.pool_image(b1, am)
    merge_unwritten_fields(b2, i1, am)
    untype_dirty_sets(b2, am)
    i2 = pack.pool_image(b2, am)
    stale = {}
    for role, w1 in i1.written.items():
        if role in DEVICE_ROLES:
            continue
        w2 = i2.written.get(role)
        stale[role] = bytearray(1 if (x and not (w2 and w2[k])) else 0 for k, x in enumerate(w1))
    out = copy.copy(b2)
    objs, blobs, regs = list(b2.pass_.objects), list(b2.pass_.blobs), list(b2.regions)
    covered = {r: bytearray(len(m)) for r, m in stale.items()}
    carried_objs = []
    for o in b1.pass_.objects:                               # an object of the earlier pass that survived whole stays typed
        if _inside(o.role, o.offset, o.size, stale):
            carried_objs.append(o)
            covered[o.role][o.offset:o.offset + o.size] = b'\1' * o.size
    live_roles = {x.role for x in b2.pass_.blobs}
    for x in b1.pass_.blobs:
        if x.role in live_roles and _inside(x.role, x.offset, len(x.data), stale):          # the decoder's structure scan types the unnamed ESL pairs of a pool that holds a blob of the pass
            blobs.append(decode.PassBlob(x.role, x.offset, x.data, x.sites, 'structure: ESL pair at the start of a 0x80-aligned block'))
            covered[x.role][x.offset:x.offset + len(x.data)] = b'\1' * len(x.data)
    objs += carried_objs
    order = {'ScissorEntry': 0, 'DepthBiasEntry': 1, 'D0Clear': 4, 'D0Clear2': 4, 'D0Clear3': 4, 'D0Draw': 4}
    objs.sort(key=lambda o: (order.get(o.kind, 2), o.role != L.ATTACH, o.offset))
    for o in carried_objs:
        for nm, owner, fname, idx, v in B.iter_leaves(o.value):
            out.prov.put(owner, fname, b1.prov.get(owner, fname))
    # raw bytes of the earlier pass that were written over in part: stale regions with their address sites
    site_by_role = {}
    for s in i1.sites:
        if s.where != 'command' and s.sym is not None:
            site_by_role.setdefault(s.where, []).append(s)
    unreloc = []
    for role, m in stale.items():
        rest = bytearray(1 if (x and not covered[role][k]) else 0 for k, x in enumerate(m))
        for lo, hi in _runs(rest):
            data = bytearray(i1.pools[role][lo:hi])
            sites = []
            for s in site_by_role.get(role, ()):
                if lo <= s.offset < hi:
                    form = {'va64': 'q64', 'q64': 'q64', 'esl': 'esl', 'shdr': 'shdr', 'jmp': 'jmp', 'sh4': 'sh4'}.get(s.form)
                    if form is None and s.form == 'split' and s.field.endswith(('base', 'tag')):
                        form = 'sh4'
                    if form is None:                                   # PPP pair / 32-bit forms inside bytes nothing reads any more: kept as the absolute words of the layout's address map, listed
                        unreloc.append((role, s.offset, s.form))
                        continue
                    sites.append(desc.Site(s.offset - lo, form, None, s.sym))
            regs.append(B.Region(role, lo, bytes(data), sites, 'stale bytes of the earlier pass', 'rule:earlier_pass_overlay'))
    for r in b1.regions:                                     # the heap records the earlier pass created stay in the device heaps: its programs (kernels) that the later pass's key does not hold
        if r.role in (L.USC_HEAP, L.ETAB, L.PIPE_HEAP) and r.how.startswith('item ') and not any(x.role == r.role and x.offset < r.offset + len(r.data) and r.offset < x.offset + len(x.data) for x in regs):
            regs.append(B.Region(r.role, r.offset, r.data, r.sites, r.how + ' (earlier pass)', r.tag))
    out.pass_ = decode.Pass(b2.pass_.submit, b2.pass_.stream, objs, blobs, b2.pass_.name, 0, rolemap=None)
    out.regions = regs
    held = {'V' if x.how.startswith('stream launch') else 'F' for x in blobs if x.role == L.ESL_V}
    if held == {'V', 'F'}:                                    # the vertex ESL pool also holds a structure-typed pair: the decoder's vocabulary names such a pool ESL_VF (layout.canon_roles)
        _rename_role(out, L.ESL_V, L.ESL_VF)
    amb = out.layout.addr_map()
    out.pass_.blobs.sort(key=lambda x: (amb.get(x.role, 0), x.offset))                  # the decoder lists the blobs by pool address
    out.earlier = b1
    out.stale_unrelocated = unreloc
    out.pre_images = target_after(b1, d_early)
    B.finish_regions(out)
    return out


def build(d, store, layout=None, props=None, overrides=None, ctx=None, exclude=(), policy=None):
    """the Built of a pass that follows an earlier render pass (description with a prefill setup step)"""
    props = props if props is not None else progprops.Props()
    ctx = ctx or B.DEFAULT_CTX
    d1 = earlier_pass_description(d)
    b1 = B.build(d1, store, ctx=ctx, exclude=exclude, props=props, policy=policy)
    c = d.targets.color[0] if d.targets.color else None
    ta_clear = c is not None and (c.load, c.store) == ('clear', 'store') and c.width * c.height > 1
    cls = PrefillDrawBuilder if d.draws else PrefillClearBuilder if ta_clear else PrefillBgBuilder
    bld = cls(d, store, layout, props, overrides, ctx, exclude, policy)
    bld.earlier = b1
    b2 = bld.run()
    return overlay(b1, b2, d1)
