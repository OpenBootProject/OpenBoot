#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""[B2 copy of a development stream tools/avd-re/h264_fp.py (62a12396): one added field, 'dpb', in Seq.pictures(); the fp / patch output is unchanged.]
Build the Hibiscus (M5 Pro AVD, hwType 0x1b1) H.264 frame-params block (fp) for one IDR I-frame.

The layout follows AVD.md section 2.3 (static RE of AppleVideoDecoder CAHDecHibiscusAvc and of the
AppleAVD kext). On Hibiscus the Apple M3 firmware turns the fp into the VP instruction FIFO, so this
tool emits the fp plus the DVA patch list the KMD resolves, not FIFO words.

usage:
  h264_fp.py <in.h264> [-o fp.bin] [--patches patches.tsv]   Annex-B, first SPS/PPS/IDR slice used
  h264_fp.py --selftest                                       synthetic stream round trip + invariants
"""
import argparse, struct, sys

FP_SIZE = 0xd2a08 + 2 * 3000 * 0x2c          # work-unit areas of VP0 and VP1 (kernel loop bound 3000)
SLICE_BASE, SLICE_STRIDE = 0x918, 0x3bc
WORK_BASE, WORK_STRIDE = 0xd2a08, 0x2c

# ---------------------------------------------------------------- bitstream
class Bits:
    def __init__(self, rbsp): self.b, self.p = rbsp, 0
    def u(self, n):
        v = 0
        for _ in range(n):
            v = (v << 1) | ((self.b[self.p >> 3] >> (7 - (self.p & 7))) & 1); self.p += 1
        return v
    def ue(self):
        z = 0
        while self.u(1) == 0: z += 1
        return (1 << z) - 1 + self.u(z)
    def se(self):
        k = self.ue(); return (k + 1) // 2 if k & 1 else -(k // 2)

def nals(data):
    i, out = 0, []
    starts = []
    while True:
        j = data.find(b'\x00\x00\x01', i)
        if j < 0: break
        starts.append(j + 3); i = j + 3
    for k, s in enumerate(starts):
        e = starts[k + 1] - 3 if k + 1 < len(starts) else len(data)
        while e > s and data[e - 1] == 0: e -= 1
        out.append((s, data[s:e]))
    return out

def rbsp(nal):
    out, z = bytearray(), 0
    for c in nal[1:]:
        if z >= 2 and c == 3: z = 0; continue
        out.append(c); z = z + 1 if c == 0 else 0
    return bytes(out)

def parse_sps(r):
    b = Bits(r); s = {}
    s['profile_idc'] = b.u(8); b.u(8); s['level_idc'] = b.u(8); s['id'] = b.ue()
    s['chroma_format_idc'], s['bit_depth_luma_minus8'], s['bit_depth_chroma_minus8'] = 1, 0, 0
    s['seq_scaling_matrix_present'] = 0; s['separate_colour_plane'] = 0
    if s['profile_idc'] in (100, 110, 122, 244, 44, 83, 86, 118, 128, 138, 139, 134, 135):
        s['chroma_format_idc'] = b.ue()
        if s['chroma_format_idc'] == 3: s['separate_colour_plane'] = b.u(1)
        s['bit_depth_luma_minus8'] = b.ue(); s['bit_depth_chroma_minus8'] = b.ue(); b.u(1)
        s['seq_scaling_matrix_present'] = b.u(1)
        if s['seq_scaling_matrix_present']: raise SystemExit('SPS scaling matrices: not handled by this tool yet')
    s['log2_max_frame_num'] = b.ue() + 4
    s['poc_type'] = b.ue()
    if s['poc_type'] == 0: s['log2_max_poc_lsb'] = b.ue() + 4
    elif s['poc_type'] == 1: raise SystemExit('poc_type 1: not handled')
    s['max_num_ref_frames'] = b.ue(); s['gaps_allowed'] = b.u(1)
    s['wmb'] = b.ue() + 1; s['hmap'] = b.ue() + 1
    s['frame_mbs_only'] = b.u(1)
    if not s['frame_mbs_only']: raise SystemExit('interlaced: not supported by AVD')
    s['direct_8x8_inference'] = b.u(1)
    s['hmb'] = s['hmap']
    return s

def parse_pps(r):
    b = Bits(r); p = {}
    p['id'] = b.ue(); p['sps_id'] = b.ue(); p['entropy_coding_mode'] = b.u(1)
    p['bottom_field_pic_order'] = b.u(1)
    if b.ue() != 0: raise SystemExit('slice groups: not handled')
    p['num_ref_idx_l0_default'] = b.ue() + 1; p['num_ref_idx_l1_default'] = b.ue() + 1
    p['weighted_pred'] = b.u(1); p['weighted_bipred_idc'] = b.u(2)
    p['pic_init_qp_minus26'] = b.se(); b.se(); p['chroma_qp_index_offset'] = b.se()
    p['deblocking_filter_control_present'] = b.u(1); p['constrained_intra_pred'] = b.u(1)
    p['redundant_pic_cnt_present'] = b.u(1)
    p['transform_8x8_mode'] = 0; p['pic_scaling_matrix_present'] = 0
    p['second_chroma_qp_index_offset'] = p['chroma_qp_index_offset']
    if b.p < len(r) * 8 - 8:   # more_rbsp_data, good enough for encoder output
        p['transform_8x8_mode'] = b.u(1); p['pic_scaling_matrix_present'] = b.u(1)
        if p['pic_scaling_matrix_present']: raise SystemExit('PPS scaling matrices: not handled yet')
        p['second_chroma_qp_index_offset'] = b.se()
    return p

def parse_idr_slice(r, sps, pps, nal_ref_idc):
    b = Bits(r); h = {}
    h['first_mb'] = b.ue(); h['slice_type'] = b.ue() % 5; b.ue()
    if h['slice_type'] != 2: raise SystemExit('first slice is not I: this tool does I-frames only')
    b.u(sps['log2_max_frame_num'])
    h['idr_pic_id'] = b.ue()
    if sps['poc_type'] == 0: b.u(sps['log2_max_poc_lsb'])
    if nal_ref_idc: b.u(1); b.u(1)                  # dec_ref_pic_marking for IDR
    h['slice_qp_delta'] = b.se()
    h['disable_deblocking_filter_idc'], h['alpha'], h['beta'] = 0, 0, 0
    if pps['deblocking_filter_control_present']:
        h['disable_deblocking_filter_idc'] = b.ue()
        if h['disable_deblocking_filter_idc'] != 1: h['alpha'] = b.se(); h['beta'] = b.se()
    h['header_bits'] = b.p + 8                        # + the NAL header byte
    return h

# ---------------------------------------------------------------- A4a: P/B slices, POC, DPB (H.264 8.2.1, 8.2.4, 8.2.5; frames only)
def rbsp_map(nal):
    """rbsp() plus, for each RBSP byte, its index in the NAL (emulation-prevention bytes removed)"""
    out, idx, z = bytearray(), [], 0
    for k in range(1, len(nal)):
        c = nal[k]
        if z >= 2 and c == 3: z = 0; continue
        out.append(c); idx.append(k); z = z + 1 if c == 0 else 0
    return bytes(out), idx

def _mods(b):
    m = []
    while True:
        idc = b.ue()
        if idc == 3: return m
        if idc > 5: raise SystemExit('bad modification_of_pic_nums_idc %d' % idc)
        v = b.ue()
        m.append((idc, v + 1 if idc in (0, 1) else v))   # idc 0/1: abs_diff_pic_num (= minus1 + 1); idc 2: long_term_pic_num

def _pwt(b, sps, h):
    w = {'luma_log2': b.ue(), 'chroma_log2': b.ue() if sps['chroma_format_idc'] else 0}
    for lx in (0, 1):
        n = h['num_ref_idx_l%d' % lx]
        lst = []
        for _ in range(n):
            lw = (b.se(), b.se()) if b.u(1) else None
            cw = None
            if sps['chroma_format_idc'] and b.u(1): cw = [(b.se(), b.se()), (b.se(), b.se())]
            lst.append((lw, cw))
        w['l%d' % lx] = lst
        if h['slice_type'] != 1: w['l1'] = []; break
    return w

def parse_slice(r, sps, pps, nal_type, nal_ref_idc):
    """Full slice header of a frame (frame_mbs_only) I/P/B slice (7.3.3). header_bits counts the NAL header byte."""
    b = Bits(r); h = {'nal_type': nal_type, 'nal_ref_idc': nal_ref_idc}
    h['first_mb'] = b.ue(); h['slice_type'] = st = b.ue() % 5; h['pps_id'] = b.ue()
    if st > 2: raise SystemExit('SP/SI slices: not handled')
    h['frame_num'] = b.u(sps['log2_max_frame_num'])
    h['idr_pic_id'] = b.ue() if nal_type == 5 else None
    h['poc_lsb'], h['delta_poc_bottom'] = 0, 0
    if sps['poc_type'] == 0:
        h['poc_lsb'] = b.u(sps['log2_max_poc_lsb'])
        if pps['bottom_field_pic_order']: h['delta_poc_bottom'] = b.se()
    if pps['redundant_pic_cnt_present']:
        if b.ue(): raise SystemExit('redundant pictures: not handled')
    h['direct_spatial'] = b.u(1) if st == 1 else 0
    l0, l1 = pps['num_ref_idx_l0_default'], pps['num_ref_idx_l1_default']
    if st != 2 and b.u(1):
        l0 = b.ue() + 1
        if st == 1: l1 = b.ue() + 1
    h['num_ref_idx_l0'] = l0 if st != 2 else 0
    h['num_ref_idx_l1'] = l1 if st == 1 else 0
    h['mod_l0'] = _mods(b) if st != 2 and b.u(1) else []
    h['mod_l1'] = _mods(b) if st == 1 and b.u(1) else []
    h['weights'] = _pwt(b, sps, h) if (pps['weighted_pred'] and st == 0) or (pps['weighted_bipred_idc'] == 1 and st == 1) else None
    h['no_output_of_prior'], h['long_term_ref'], h['mmco'] = 0, 0, []
    if nal_ref_idc:
        if nal_type == 5: h['no_output_of_prior'] = b.u(1); h['long_term_ref'] = b.u(1)
        elif b.u(1):
            while True:
                op = b.ue()
                if op == 0: break
                a = {'op': op}
                if op in (1, 3): a['diff'] = b.ue() + 1
                if op == 2: a['ltpn'] = b.ue()
                if op in (3, 6): a['lt_idx'] = b.ue()
                if op == 4: a['max_plus1'] = b.ue()
                h['mmco'].append(a)
    h['cabac_init_idc'] = b.ue() if pps['entropy_coding_mode'] and st != 2 else 0
    h['slice_qp_delta'] = b.se()
    h['disable_deblocking_filter_idc'], h['alpha'], h['beta'] = 0, 0, 0
    if pps['deblocking_filter_control_present']:
        h['disable_deblocking_filter_idc'] = b.ue()
        if h['disable_deblocking_filter_idc'] != 1: h['alpha'] = b.se(); h['beta'] = b.se()
    h['header_bits'] = b.p + 8
    return h

class RefPic:
    __slots__ = ('slot', 'poc', 'frame_num', 'lt', 'lt_idx', 'order', 'col_intra', 'fnw')
    def __init__(self, **k):
        for n in self.__slots__: setattr(self, n, k.get(n))

def pick_slot(busy, nslots):
    """DPB slot of the picture about to be decoded: the lowest slot no reference picture holds [O: macOS pools differently; any free slot is
    correct because the slot only names the four per-picture buffers]"""
    for s in range(nslots):
        if s not in busy: return s
    raise SystemExit('no free DPB slot (%d slots, %d busy)' % (nslots, len(busy)))

def init_ref_lists(st, cur_poc, dpb, cur_fn, max_fn):
    """8.2.4.2.1 (P: short-term by PicNum descending, long-term by LongTermPicNum ascending) and 8.2.4.2.3 (B: POC order) for frames."""
    for p in dpb:
        p.fnw = p.frame_num - max_fn if p.frame_num > cur_fn else p.frame_num
    st_refs = [p for p in dpb if not p.lt]; lt_refs = sorted((p for p in dpb if p.lt), key=lambda p: p.lt_idx)
    if st == 0:
        return sorted(st_refs, key=lambda p: -p.fnw) + lt_refs, []
    before = sorted((p for p in st_refs if p.poc < cur_poc), key=lambda p: -p.poc)
    after = sorted((p for p in st_refs if p.poc > cur_poc), key=lambda p: p.poc)
    l0, l1 = before + after + lt_refs, after + before + lt_refs
    if len(l1) > 1 and l1 == l0: l1[0], l1[1] = l1[1], l1[0]
    return l0, l1

def modify_list(lst, n, mods, dpb, cur_fn, max_fn):
    """8.2.4.3 for frames: CurrPicNum = frame_num, MaxPicNum = MaxFrameNum."""
    lst = (lst[:n] + [None] * n)[:n]
    pred, ref_idx = cur_fn, 0
    for idc, v in mods:
        if idc in (0, 1):
            nw = pred - v if idc == 0 else pred + v
            nw = nw + max_fn if nw < 0 else (nw - max_fn if nw >= max_fn else nw)
            pred = nw
            pn = nw - max_fn if nw > cur_fn else nw
            pic = next((p for p in dpb if not p.lt and p.fnw == pn), None)
        elif idc == 2:
            pic = next((p for p in dpb if p.lt and p.lt_idx == v), None)
        else: raise SystemExit('modification idc %d (MVC): not handled' % idc)
        if pic is None: raise SystemExit('reference list modification names a picture not in the DPB')
        lst = lst + [None]
        for c in range(n, ref_idx, -1): lst[c] = lst[c - 1]
        lst[ref_idx] = pic; ref_idx += 1; k = ref_idx
        for c in range(ref_idx, n + 1):
            if lst[c] is not pic: lst[k] = lst[c]; k += 1
        lst = lst[:n]
    return lst

class Seq:
    """The H.264 decoding process the VideoToolbox plugin runs in user space before it fills the fp (AVD.md 2.5: createDPB, insertFrame, the ref-list
    builders): POC (types 0 and 2), frame_num, reference marking (sliding window + MMCO 1-6), reference lists, and the DPB slot of every picture.
    pictures() yields one dict per picture in decoding order."""
    def __init__(self, data, nslots=None):
        self.data, self.nslots = data, nslots

    def access_units(self):
        sps_t, pps_t, cur = {}, {}, None
        for off, n in nals(self.data):
            t = n[0] & 0x1f
            if t == 7: s = parse_sps(rbsp(n)); sps_t[s['id']] = s
            elif t == 8: p = parse_pps(rbsp(n)); pps_t[p['id']] = p
            elif t in (1, 5):
                r, idx = rbsp_map(n)
                b = Bits(r); b.ue(); b.ue(); pps = pps_t[b.ue()]; sps = sps_t[pps['sps_id']]
                h = parse_slice(r, sps, pps, t, n[0] >> 5)
                hb = _hb(h, pps)
                k = (hb - 8) >> 3                        # RBSP byte of the first slice-data byte
                h['data_start'] = idx[k] if k < len(idx) else len(n)
                h['data_size'] = len(n) - h['data_start']
                h['nal'] = n; h['nal_off'] = off
                if h['first_mb'] == 0:
                    if cur: yield cur
                    cur = {'sps': sps, 'pps': pps, 'slices': []}
                elif cur is None or h['frame_num'] != cur['slices'][0]['frame_num']:
                    raise SystemExit('slice with first_mb %d does not continue a picture (ASO / lost slices: not handled)' % h['first_mb'])
                cur['slices'].append(h)
        if cur: yield cur

    def pictures(self):
        dpb, order = [], 0
        prev_msb = prev_lsb = 0; prev_fn_off = 0; prev_fn = 0; prev_ref_fn = 0; max_lt = None
        for au in self.access_units():
            sps, pps, sls = au['sps'], au['pps'], au['slices']
            h0 = sls[0]
            idr = h0['nal_type'] == 5
            max_fn = 1 << sps['log2_max_frame_num']
            nslots = self.nslots or max(sps['max_num_ref_frames'], 1) + 1
            fn = h0['frame_num']
            if idr:
                dpb = []; max_lt = None
            elif fn != prev_ref_fn and fn != (prev_ref_fn + 1) % max_fn:
                raise SystemExit('gaps in frame_num (%d after %d): not handled' % (fn, prev_ref_fn))
            # POC (8.2.1)
            if sps['poc_type'] == 0:
                if idr: prev_msb = prev_lsb = 0
                ml = 1 << sps['log2_max_poc_lsb']; lsb = h0['poc_lsb']
                if lsb < prev_lsb and prev_lsb - lsb >= ml // 2: msb = prev_msb + ml
                elif lsb > prev_lsb and lsb - prev_lsb > ml // 2: msb = prev_msb - ml
                else: msb = prev_msb
                top = msb + lsb; poc = min(top, top + h0['delta_poc_bottom'])
            elif sps['poc_type'] == 2:
                fn_off = 0 if idr else (prev_fn_off + max_fn if prev_fn > fn else prev_fn_off)
                poc = 0 if idr else 2 * (fn_off + fn) - (0 if h0['nal_ref_idc'] else 1)
                top = poc
            else:
                raise SystemExit('poc_type 1: not handled')
            slot = pick_slot({p.slot for p in dpb}, nslots)
            refs = list(dpb)                             # ctx+0x1a98: the reference frames, in decoding order (eiln rlm dpb_list) [I medium]
            if len(refs) > 16: raise SystemExit('more than 16 references')
            pos = {id(p): i for i, p in enumerate(refs)}
            out_sl = []
            for h in sls:
                st = h['slice_type']
                if st != 2:
                    l0, l1 = init_ref_lists(st, poc, dpb, fn, max_fn)
                    l0 = modify_list(l0, h['num_ref_idx_l0'], h['mod_l0'], dpb, fn, max_fn) if h['mod_l0'] else (l0[:h['num_ref_idx_l0']] + [None] * h['num_ref_idx_l0'])[:h['num_ref_idx_l0']]
                    if st == 1:
                        l1 = modify_list(l1, h['num_ref_idx_l1'], h['mod_l1'], dpb, fn, max_fn) if h['mod_l1'] else (l1[:h['num_ref_idx_l1']] + [None] * h['num_ref_idx_l1'])[:h['num_ref_idx_l1']]
                    else: l1 = []
                    h['refidx_l0'] = [pos[id(p)] if p is not None else None for p in l0]
                    h['refidx_l1'] = [pos[id(p)] if p is not None else None for p in l1]
                    h['col'] = h['refidx_l1'][0] if st == 1 and l1 else None
                    h['list_pocs'] = ([p.poc if p else None for p in l0], [p.poc if p else None for p in l1])
                out_sl.append(h)
            col_intra = [bool(p.col_intra) for p in refs]
            yield {'order': order, 'idr': idr, 'poc': poc, 'frame_num': fn, 'cur_slot': slot, 'nslots': nslots, 'sps': sps, 'pps': pps,
                   'refs': [(p.slot, p.poc, 1 if p.lt else 0) for p in refs], 'col_intra': col_intra, 'slices': out_sl,
                   'types': ''.join('PBI'[h['slice_type']] for h in sls), 'nal_ref_idc': h0['nal_ref_idc'],
                   'dpb': [(p.slot, p.poc, 1 if p.lt else 0, p.frame_num, p.lt_idx, p.order) for p in refs]}   # B2 copy: the marked DPB for the DXVA packer
            # reference marking (8.2.5) after the picture
            cur = RefPic(slot=slot, poc=poc, frame_num=fn, lt=False, lt_idx=None, order=order, col_intra=(not idr and not refs))
            mmco5 = False
            if h0['nal_ref_idc']:
                if idr:
                    if h0['long_term_ref']: cur.lt, cur.lt_idx, max_lt = True, 0, 0
                elif h0['mmco']:
                    for p in dpb: p.fnw = p.frame_num - max_fn if p.frame_num > fn else p.frame_num
                    for a in h0['mmco']:
                        op = a['op']
                        if op in (1, 3):
                            pn = fn - a['diff']
                            x = next((p for p in dpb if not p.lt and p.fnw == pn), None)
                            if x is None: raise SystemExit('MMCO %d names a picture not in the DPB' % op)
                            if op == 1: dpb.remove(x)
                            else:
                                dpb[:] = [p for p in dpb if not (p.lt and p.lt_idx == a['lt_idx'])]
                                x.lt, x.lt_idx = True, a['lt_idx']
                        elif op == 2: dpb[:] = [p for p in dpb if not (p.lt and p.lt_idx == a['ltpn'])]
                        elif op == 4:
                            max_lt = a['max_plus1'] - 1 if a['max_plus1'] else None
                            dpb[:] = [p for p in dpb if not (p.lt and (max_lt is None or p.lt_idx > max_lt))]
                        elif op == 5: dpb[:] = []; max_lt = None; mmco5 = True
                        elif op == 6:
                            dpb[:] = [p for p in dpb if not (p.lt and p.lt_idx == a['lt_idx'])]
                            cur.lt, cur.lt_idx = True, a['lt_idx']
                else:
                    if len(dpb) >= max(sps['max_num_ref_frames'], 1):
                        sts = [p for p in dpb if not p.lt]
                        if not sts: raise SystemExit('sliding window with no short-term reference')
                        for p in sts: p.fnw = p.frame_num - max_fn if p.frame_num > fn else p.frame_num
                        dpb.remove(min(sts, key=lambda p: p.fnw))
                if mmco5:
                    cur.poc, cur.frame_num = poc - min(poc, top), 0
                dpb.append(cur)
                prev_ref_fn = 0 if mmco5 else fn
                if sps['poc_type'] == 0:
                    prev_msb, prev_lsb = (0, top - min(top, poc)) if mmco5 else (msb, lsb)
            if sps['poc_type'] == 2:
                prev_fn_off = 0 if mmco5 else fn_off
            prev_fn = 0 if mmco5 else fn
            order += 1

def pic_bitstream(pic):
    """The bitstream buffer of one picture: 00 00 00 01 + NAL per slice; returns (bytes, {'slice<i>_off': offset of slice i's data})."""
    bs, offs = bytearray(), {}
    for i, h in enumerate(pic['slices']):
        bs += b'\x00\x00\x00\x01'
        offs['slice%d_off' % i] = len(bs) + h['data_start']
        bs += h['nal']
    return bytes(bs), offs

def build_seq_pic(pic, out_mode=2):
    return build_pic(pic['sps'], pic['pps'], pic['slices'], pic, out_mode)

# ---------------------------------------------------------------- fp build
class FP:
    def __init__(self): self.m = bytearray(FP_SIZE); self.patches = []
    def w32(self, off, v): struct.pack_into('<I', self.m, off, v & 0xffffffff)
    def r32(self, off): return struct.unpack_from('<I', self.m, off)[0]
    def w16(self, off, v): struct.pack_into('<H', self.m, off, v & 0xffff)
    def dva(self, lo, hi, buf, addend=0, shift=8, hibits=0x3ff, hisize=4):
        """A 42-bit DVA split as the VT plugin does it (vendor function pairs)."""
        self.patches.append((lo, buf, addend, 0xffffffff, shift, (0xffffffff << shift) & 0xffffffff, 4))
        if hi is not None:
            self.patches.append((hi, buf, addend, 0x3ffffffffff, 32, hibits, hisize))

FIFO_COUNT, FIFO_SIZE = 15, 0x100000   # CAvdApCommHibiscus::getVPInstrFifoRequirement (kext <kext address>)

def clog2(n): return 0 if n <= 1 else (n - 1).bit_length()

def swr_stride(width, bd_luma_m8, bd_chroma_m8, sub_width_c, mode):
    """getSWRStride (plugin vendor function): linear output strides for fp 0x260 / 0x264.
    mode 1 = 10-bit packed 'p420'-class, mode 2 = everything else ('420v' NV12, 16-bit containers)."""
    d = (max(bd_luma_m8, bd_chroma_m8) + 1) & ~1
    if mode != 1: d = (d + 7) & ~7
    a64 = lambda v: (v + 0x3f) & ~0x3f
    if d == 0: return a64(width), a64(2 * width // sub_width_c)          # 8-bit
    if d == 8: return a64(2 * width), a64(4 * width // sub_width_c)      # 16-bit container
    raise SystemExit('packed 10/12-bit output (mode 1): stride formula not ported')

def sizes(sps):
    """Byte sizes of the session and per-picture buffers (CAHDecHibiscusAvc slots 18 and 20, plugin 0xc7df8 /
    0xc8114). Every buffer is page-rounded by the allocator (vm_allocate) and zeroed."""
    W, H, wmb, hmb, cf = sps['wmb'] * 16, sps['hmb'] * 16, sps['wmb'], sps['hmb'], sps['chroma_format_idc']
    bd = (max(sps['bit_depth_luma_minus8'], sps['bit_depth_chroma_minus8']) + 9) & 0x1fe
    c1 = 0x10 if cf == 0 else (0x30 if cf == 3 else 0x20)
    c2 = 0x40 if cf == 0 else (0xc0 if cf == 3 else 0x80)
    hdr_y = ((0x20 << (clog2((W + 31) // 32) + clog2((H + 31) // 32))) + 0x7f) & ~0x7f
    hdr_c = 0
    if cf:
        wc = W << (cf == 3); hc = (H + (cf == 1)) >> (cf == 1)
        hdr_c = ((8 << (clog2((wc + 31) // 32) + clog2((hc + 15) // 16))) + 0x7f) & ~0x7f
    return {
        'vp_fifo[15]': FIFO_SIZE,                         # kernel shared memory, one per fp 0x5c + 4i
        'pps_tile[4]': 20 * wmb,                          # fp 0xd8 + 4i (ctx 0x3eb0)
        'work0': (bd * c1 >> 3) * wmb,                    # fp 0xe8 (ctx 0x4170)
        'work1': (bd * c2 >> 3) * wmb,                    # fp 0xec (ctx 0x4220)
        'work2': 0x24 * wmb,                              # fp 0xf0 (ctx 0x42d0)
        'sps_work': 0x24 * wmb,                           # fp 0x100 (ctx 0x2d80)
        'colocated_mv[pic]': 0x4c * wmb * hmb,            # fp 0x104 (ctx 0x2e30 + idx); always allocated
        'hdr_luma[pic]': hdr_y,                           # fp 0x108 (ctx 0x230 + idx); only when ctx+0xa58 == 0
        'hdr_chroma[pic]': hdr_c,                         # fp 0x110 (ctx 0x12b0 + idx); idem
    }

def ref_layout(sps):
    """Uncompressed reference picture ('420v' path of the 'AVDvideodecoder_references' pool, plugin vendor function,
    hwType index > 0x13): bytes-per-row 64-aligned, planes 256-aligned, width extended to 32, height to
    max(align32(H), 2 * align16(H / 2)). Returns (luma stride, chroma plane offset, total size). [I medium]"""
    W, H = sps['wmb'] * 16, sps['hmb'] * 16
    Wp = (W + 31) & ~31; Hp = max((H + 31) & ~31, 2 * (((H // 2) + 15) & ~15))
    st = (Wp + 63) & ~63; y = (st * Hp + 0xff) & ~0xff
    return st, y, y + ((st * (Hp // 2) + 0xff) & ~0xff)

def build(sps, pps, sl, nal_len, out_mode=2):
    """One IDR picture with one slice (the A3 job): the slice data starts at bitstream offset 'slice0_off'."""
    sl = dict(sl, slice_type=sl.get('slice_type', 2), cabac_init_idc=0, data_size=nal_len - (_hb(sl, pps) >> 3))
    return build_pic(sps, pps, [sl], {'idr': True, 'nref': 0}, out_mode)

def _hb(sl, pps):
    """slice header bits including the NAL header byte; CABAC: rounded up to a byte (cabac_alignment_one_bit)"""
    hb = sl['header_bits']
    return (hb + 7) & ~7 if pps['entropy_coding_mode'] else hb

def ref_hdr_word(nref, poc_delta, long_term, b_capable=0):
    """fp 0x118 + 4r (plugin 0xc53f8, lines 683-720 of the static analysis): (nref-1) << 28 | B-capable (ctx+0xac4, 0 here) << 25 | 1 << 24 |
    long_term << 17 | POC delta (current - reference) clamped: >= 0x8000 -> 0x7fff, < -0x8000 -> 0x18000, else & 0x1ffff. The M3 forwards
    (word 0 >> 28) + 1 reference records of 9 words each (avdM3-hibiscus vendor function case 6)."""
    d = poc_delta
    d = 0x7fff if d >= 0x8000 else (0x18000 if d < -0x8000 else d & 0x1ffff)
    return ((nref - 1) & 0xf) << 28 | (b_capable & 1) << 25 | 0x1000000 | (long_term & 1) << 17 | d

def slice_word4(st, sl, col_flag=0):
    """slice record +0x04 (plugin 0xc42c8): 0x2d000000 | cabac_init_idc << 5 | P/B: (num_ref_idx_l0_active - 1) << 11 | B: (l1 - 1) << 7 |
    B temporal direct: 0x8000 | P 0x10000, I 0x20000, B 0 | B: colocated flag 0x40000 (load the list-1[0] MV store from +0x398) or 0x10."""
    w = (sl.get('cabac_init_idc', 0) & 3) << 5
    if st != 2: w |= ((sl['num_ref_idx_l0'] - 1) & 0xf) << 11
    if st == 1:
        w |= ((sl['num_ref_idx_l1'] - 1) & 0xf) << 7
        if not sl['direct_spatial']: w |= 0x8000
        w |= col_flag
    elif st == 0: w |= 0x10000
    else: w |= 0x20000
    return w & 0x77ffff | 0x2d000000

def weight_words(sl, pps, sps):
    """slice +0x88 (count), +0x8c (denominators), +0x90 / +0x210 (weights / offsets) (plugin 0xc42c8 lines 260-350; eiln halv3 set_weights)."""
    st = sl['slice_type']; wt = sl.get('weights')
    flag = pps['weighted_pred'] if st == 0 else (pps['weighted_bipred_idc'] if st == 1 else 0)
    d = 0x2dd00000 | (flag & 3) << 6
    if wt: d |= (wt['luma_log2'] & 7) << 3 | ((wt['chroma_log2'] & 7) if sps['chroma_format_idc'] else 0)
    if st == 1 and pps['weighted_bipred_idc'] == 2: d = d & 0x2dd000c0 | 0x2d      # implicit: both denominators 5
    ws, os_ = [], []
    if wt and (st == 0 and pps['weighted_pred'] == 1 or st == 1 and pps['weighted_bipred_idc'] == 1):
        for lx, lb, cb in ((0, 0x2de04000, 0x2de08000), (1, 0x2de06000, 0x2de0a000)):
            if lx == 1 and st != 1: break
            for i, (lw, cw) in enumerate(wt['l%d' % lx]):
                if lw: ws.append(lb | (i & 0xf) << 9 | lw[0] & 0x1ff); os_.append(0x2df00000 | lw[1] & 0xffff)
                if cw:
                    for c in (0, 1):
                        ws.append(cb | (i & 0xf) << 9 | c << 14 | cw[c][0] & 0x1ff); os_.append(0x2df00000 | cw[c][1] & 0xffff)
    return len(ws), d, ws, os_

def build_pic(sps, pps, slices, pic, out_mode=2):
    """The fp of one picture. slices: parsed slice headers, each with 'data_size' (bytes from the slice-data start to the NAL end) and, for P/B,
    'refidx_l0' / 'refidx_l1' (positions in pic['refs'] or None for a missing entry) and 'col' (B: the list-1[0] reference's index in refs or None).
    pic: 'idr', 'poc', 'refs' = [(slot, poc, long_term), ...] in the order of the plugin's picture-level reference array (ctx+0x1a98, 7000 = count),
    'cur_slot'. The patches name per-slot buffers ('ref_pic<s>', 'hdr_luma<s>', ...) when pic has 'cur_slot', the A3 single names otherwise.
    Slice i's data starts at bitstream offset 'slice<i>_off'."""
    f = FP(); W, H = sps['wmb'] * 16, sps['hmb'] * 16
    refs = pic.get('refs', [])
    nref = len(refs)
    assert nref <= 16 and len(slices) >= 1
    sfx = (lambda s: str(s)) if 'cur_slot' in pic else (lambda s: '')
    cur = pic.get('cur_slot', 0)
    f.w32(0x10, 0)                                      # picture slot (only the fp 0xd4 addend uses it; the M3 ignores command word 3)
    f.m[0x18] = 1; f.m[0x19] = 1                        # u16 0x101 (plugin 0xc41a0); bit 0 of each goes into the M3 command
    f.w16(0x1a, len(slices)); f.w16(0x1c, len(slices)); f.w16(0x1e, 0); f.w32(0x20, WORK_BASE)
    f.w32(0x28, ((sps['hmb'] - 1) & 0xfff) << 17 | ((sps['wmb'] - 1) & 0xfff) << 1 | 0x10001)
    x = (sps['chroma_format_idc'] & 3) << 24 | (sps['separate_colour_plane'] & 1) << 23
    x |= (sps['bit_depth_luma_minus8'] & 0xf) << 19
    if sps['chroma_format_idc']: x |= (sps['bit_depth_chroma_minus8'] & 0xf) << 15
    x |= 0x2800 | (pps['transform_8x8_mode'] & 1) << 7 | (sps['direct_8x8_inference'] & 1)
    f.w32(0x2c, x)
    # bit 13: IDR (nal 5), and also set for a picture with no reference at all (plugin 0xc53f8 line 670); 0x2a0 base (0x2b0 with ctx+0xac4,
    # prop 0x3c); 0x40 always; bits 0-3 = luma/chroma compression format of the reference store (ctx 0xa72/0xa73, props 0x32/0x33) = 0
    cmd = 0x2db00000 | 0x2a0 | 0x40
    if pic['idr'] or nref == 0: cmd |= 0x2000
    if out_mode: cmd |= 0x1000                          # extra output to a linear surface (fp 0x258..0x264)
    if out_mode == 1: cmd |= 0x400                      # 10-bit packed 'p420'/'pf20' output format
    f.w32(0x34, cmd)                                    # bits 17-19 = ctx 0xa5e/0xa5d/0xa5c (prop 0x30), 0 by default
    struct.pack_into('<Q', f.m, 0x38, 0x01000000)
    f.w32(0x3c, (H - 1) << 16 | (W - 1)); f.w32(0x40, 0)
    f.w32(0x44, (pps['entropy_coding_mode'] & 1) << 20 | (0 if pic['idr'] else 0x200000))  # bit 21 = non-IDR; bits 18/19 [O]
    f.w32(0x48, (pps['chroma_qp_index_offset'] & 0x1f) << 5 | (pps['second_chroma_qp_index_offset'] & 0x1f))
    f.w32(0x50, 0); f.w32(0x54, f.r32(0x3c))           # ctx 0x45b8 / 0x45bc: (0,0)..(W-1,H-1) (plugin 0xc7df8)
    f.w32(0x58, 0x30003a)
    for i in range(15):
        f.dva(0x5c + 4 * i, 0x268 + 4 * i, f'vp_fifo{i}')
        f.w32(0x98 + 4 * i, (FIFO_SIZE >> 9) << 9)      # ctx 0x45a0 = the kernel's FIFO entry size
    for i in range(4): f.dva(0xd8 + 4 * i, 0x2a8 + 4 * i, f'pps_tile{i}')
    for k, off in enumerate((0xe8, 0xec, 0xf0)): f.dva(off, off + 0x1d0, f'work{k}')
    # fp 0xf4 / 0xf8 (ctx 0x4380 / 0x4430): no Hibiscus Avc slot allocates them, so they stay 0
    f.dva(0x100, 0x2d0, 'sps_work'); f.dva(0x104, 0x2d4, 'colocated_mv' + sfx(cur))
    # current picture: separate tile-header buffers + the reference surface's plane offsets (descriptor +0x34 /
    # +0x38, i.e. wrapper +0x3c / +0x40), all DVA >> 7
    f.dva(0x108, 0x2d8, 'hdr_luma' + sfx(cur), 0, 7); f.dva(0x10c, 0x2dc, 'ref_pic' + sfx(cur), 'ref_luma_off', 7)
    f.dva(0x110, 0x2e0, 'hdr_chroma' + sfx(cur), 0, 7); f.dva(0x114, 0x2e4, 'ref_pic' + sfx(cur), 'ref_chroma_off', 7)
    # references (plugin 0xc53f8 lines 680-1010, a58 == 0 branch): header word, then hdr_luma (ctx 0x230 + idx), surface + plane-0 offset,
    # hdr_chroma (ctx 0x12b0 + idx), surface + plane-1 offset of the reference's DPB slot idx (pic + 0x20)
    for r, (slot, rpoc, lt) in enumerate(refs):
        f.w32(0x118 + 4 * r, ref_hdr_word(nref, pic['poc'] - rpoc, lt))
        f.dva(0x158 + 4 * r, 0x2e8 + 4 * r, f'hdr_luma{slot}', 0, 7)
        f.dva(0x198 + 4 * r, 0x328 + 4 * r, f'ref_pic{slot}', 'ref_luma_off', 7)
        f.dva(0x1d8 + 4 * r, 0x368 + 4 * r, f'hdr_chroma{slot}', 0, 7)
        f.dva(0x218 + 4 * r, 0x3a8 + 4 * r, f'ref_pic{slot}', 'ref_chroma_off', 7)
    if out_mode:
        f.dva(0x258, 0x3e8, 'out_nv12', 'out_luma_off', 6); f.dva(0x25c, 0x3ec, 'out_nv12', 'out_chroma_off', 6)
        sub_w = 1 if sps['chroma_format_idc'] == 3 else 2
        ys, cs = swr_stride(W, sps['bit_depth_luma_minus8'], sps['bit_depth_chroma_minus8'], sub_w, out_mode)
        f.w32(0x260, ((ys >> 6) & 0xfff) << 6); f.w32(0x264, ((cs >> 6) & 0x1fff) << 6)
    f.w32(0x450, 0)                                     # no DRM
    col_loaded = None                                   # ctx 0x45ac / 0x45e8, cleared per picture (plugin 0xc41a0)
    for i, sl in enumerate(slices):
        s = SLICE_BASE + i * SLICE_STRIDE
        st = sl['slice_type']
        col_flag = 0
        if st == 1:
            c = sl.get('col')
            # list-1[0] usable (not long-term-like byte 3 [O: 0 here], not an intra-only non-IDR picture ctx+0x1cc[idx]): load its MV store once
            # per change (bit 18 + slice +0x398); otherwise bit 4
            if c is not None and not pic['col_intra'][c]:
                if col_loaded != c: col_flag = 0x40000; col_loaded = c
            else: col_flag = 0x10
        f.w32(s + 0x04, slice_word4(st, sl, col_flag))
        if st != 2:
            k = 0
            for lx, base in ((0, 0x2dc00000), (1, 0x2dc00100)):
                if lx == 1 and st != 1: break
                for j, ri in enumerate(sl['refidx_l%d' % lx]):
                    # 0x2dc00000 | list << 8 | entry << 4 | position in the picture-level reference array; a missing entry keeps position 0
                    f.w32(s + 8 + 4 * k, base | (j & 0xf) << 4 | ((ri if ri is not None else 0) & 0xf)); k += 1
            assert k <= 32
        n, d, ws, os_ = weight_words(sl, pps, sps)
        f.w32(s + 0x88, n); f.w32(s + 0x8c, d)
        for j, (w, o) in enumerate(zip(ws, os_)): f.w32(s + 0x90 + 4 * j, w); f.w32(s + 0x210 + 4 * j, o)
        qp = pps['pic_init_qp_minus26'] + sl['slice_qp_delta']
        f.w32(s + 0x390, ((qp * 0x400 + 0x6800) & 0x1fc00) | 0x2d900000)
        idc = sl['disable_deblocking_filter_idc']
        d = 0 if idc else 0x20000
        if idc != 1: d |= 0x10000 | (sl['alpha'] & 0xf) << 8 | (sl['beta'] & 0xf) << 12
        f.w32(s + 0x394, d | 0x2da00000)
        if col_flag == 0x40000:                         # colocated MV store of list-1[0] (ctx 0x2e30 + idx), DVA >> 8, high in +0x3b8
            cs_ = refs[sl['col']][0]
            f.dva(s + 0x398, s + 0x3b8, f'colocated_mv{cs_}', 0, 8)
        hb = _hb(sl, pps)
        bitoff = 0 if pps['entropy_coding_mode'] else hb & 7
        f.w32(s + 0x39c, bitoff << 15 | 0x2d800000)
        f.patches.append((s + 0x39c, 'bitstream', f'slice{i}_off', 0x3ffffffffff, 32, 0x3ff, 4))
        f.patches.append((s + 0x3a4, 'bitstream', f'slice{i}_off', 0xffffffff, 0, 0xffffffff, 4))
        f.w32(s + 0x3a8, sl['data_size'])
        # work unit i (populateAvdWork 0xc7b44): +4 / +8 = unit and slice index, +0xe = 0xf for the first unit
        u = WORK_BASE + i * WORK_STRIDE
        f.w16(u + 4, i); f.w16(u + 8, i); f.w16(u + 0xe, 0xf if i == 0 else 0)
        f.patches.append((u + 0x16, 'bitstream', f'slice{i}_off', 0x3ffffffffff, 32, 0xffffffff, 2))
        f.patches.append((u + 0x18, 'bitstream', f'slice{i}_off', 0xffffffff, 0, 0xffffffff, 4))
        # +0x20 / +0x24 = slice struct +0x14 = first_mb_in_slice: the M3 (avdM3-hibiscus vendor function) divides +0x24 by PicWidthInMbs and emits the
        # start-MB instruction 0x2c000000 | mb_y << 12 | mb_x (eiln's cm3_cmd_exec_mb_vp); the NAL length here started the A3 001 decode at MB (5, 275)
        f.w32(u + 0x1c, f.r32(s + 0x3a8)); f.w32(u + 0x20, sl['first_mb']); f.w32(u + 0x24, sl['first_mb'])
    return f

def kernel_pio(f, slot=0):
    """What CAvdApCommHibiscus::ConfigurePioHdrAvc writes (kext <kext address>)."""
    b = (slot & 0x3f) * 0x188c
    f.w32(0, (b + 0x270fc) | 0x44c0001)
    f.w32(0x454, 0x1df0445); f.w32(0x638, 0x1df0445)
    nsl = struct.unpack_from('<H', f.m, 0x1a)[0]
    for i in range(max(nsl, 1)): f.w32(SLICE_BASE + i * SLICE_STRIDE, ((b + 0x27550) & 0x3fffc) | 0x3b40001)
    nw = struct.unpack_from('<H', f.m, 0x1c)[0]
    for i in range(max(nw, 1)): f.w32(WORK_BASE + i * WORK_STRIDE, ((b + 0x287fc) & 0x3fffc) | 0x240001)
    f.w32(0x81c, 0xdf1c29); f.w32(0x900, 0x131d09)

def apply_patch(field, dva, addend, mask, shift, bf, size):
    """AppleAVDCommandPatcher::patchCommand (kext <kext address>)."""
    ffs = (bf & -bf).bit_length()
    v = (((dva + addend) & mask) >> shift) << (ffs - 1)
    m = bf & (0xffffffff if size == 4 else 0xffff)
    return (field & ~m | v & m) & (0xffffffff if size == 4 else 0xffff)

# ---------------------------------------------------------------- self-check
class BW:
    def __init__(self): self.bits = []
    def u(self, n, v): self.bits += [(v >> (n - 1 - i)) & 1 for i in range(n)]
    def ue(self, v):
        v += 1; n = v.bit_length(); self.u(n - 1, 0); self.u(n, v)
    def se(self, v): self.ue(2 * v - 1 if v > 0 else -2 * v)
    def rbsp(self):
        self.u(1, 1)
        while len(self.bits) % 8: self.bits.append(0)
        raw = bytes(int(''.join(map(str, self.bits[i:i + 8])), 2) for i in range(0, len(self.bits), 8))
        out, z = bytearray(), 0
        for c in raw:
            if z >= 2 and c <= 3: out.append(3); z = 0
            out.append(c); z = z + 1 if c == 0 else 0
        return bytes(out)

def synth(w_mb=80, h_mb=45, qp_delta=-3, cabac=1, first_mb=0, max_refs=1):
    s = BW(); s.u(8, 100); s.u(8, 0); s.u(8, 40); s.ue(0); s.ue(1); s.ue(0); s.ue(0); s.u(1, 0); s.u(1, 0)
    s.ue(0); s.ue(0); s.ue(2); s.ue(max_refs); s.u(1, 0); s.ue(w_mb - 1); s.ue(h_mb - 1); s.u(1, 1); s.u(1, 1)
    s.u(1, 0); s.u(1, 0)
    p = BW(); p.ue(0); p.ue(0); p.u(1, cabac); p.u(1, 0); p.ue(0); p.ue(0); p.ue(0); p.u(1, 0); p.u(2, 0)
    p.se(0); p.se(0); p.se(-2); p.u(1, 1); p.u(1, 0); p.u(1, 0); p.u(1, 1); p.u(1, 0); p.se(-2)
    l = BW(); l.ue(first_mb); l.ue(7); l.ue(0); l.u(4, 0); l.ue(0); l.u(6, 0); l.u(1, 0); l.u(1, 0)
    l.se(qp_delta); l.ue(0); l.se(1); l.se(-1)
    payload = l.rbsp() + b'\x5a' * 300
    sc = b'\x00\x00\x00\x01'
    return sc + b'\x67' + s.rbsp() + sc + b'\x68' + p.rbsp() + sc + b'\x65' + payload

def synth_p(fn, poc_lsb, nref=None, mods=(), mmco=(), btype=False, ref=True):
    """A synthetic P (or B) slice NAL for synth()'s SPS/PPS (log2_max_frame_num 4, POC lsb 6 bits, CABAC): header only, garbage payload."""
    l = BW(); l.ue(0); l.ue(6 if btype else 5); l.ue(0); l.u(4, fn); l.u(6, poc_lsb)
    if btype: l.u(1, 1)                                  # direct_spatial_mv_pred
    l.u(1, 1 if nref else 0)
    if nref:
        l.ue(nref - 1)
        if btype: l.ue(0)
    for lx in ((0, 1) if btype else (0,)):
        l.u(1, 1 if mods and lx == 0 else 0)
        if mods and lx == 0:
            for idc, v in mods: l.ue(idc); l.ue(v - 1 if idc in (0, 1) else v)
            l.ue(3)
    if ref:
        l.u(1, 1 if mmco else 0)
        for a in mmco:
            l.ue(a['op'])
            if a['op'] in (1, 3): l.ue(a['diff'] - 1)
            if a['op'] == 2: l.ue(a['ltpn'])
            if a['op'] in (3, 6): l.ue(a['lt_idx'])
            if a['op'] == 4: l.ue(a['max_plus1'])
        if mmco: l.ue(0)
    l.ue(0); l.se(0); l.ue(1)                           # cabac_init_idc, slice_qp_delta, deblocking off
    return b'\x00\x00\x00\x01' + bytes([0x41 if ref else 0x01]) + l.rbsp() + b'\x5a' * 40

def run(data, mode=2):
    sps = pps = None
    for off, n in nals(data):
        t = n[0] & 0x1f
        if t == 7: sps = parse_sps(rbsp(n))
        elif t == 8: pps = parse_pps(rbsp(n))
        elif t == 5:
            sl = parse_idr_slice(rbsp(n), sps, pps, n[0] >> 5)
            return sps, pps, sl, build(sps, pps, sl, len(n), mode), off
    raise SystemExit('no IDR slice found')

def selftest():
    ok = True
    def check(c, msg):
        nonlocal ok
        print(('PASS ' if c else 'FAIL ') + msg); ok &= bool(c)
    sps, pps, sl, f, off = run(synth())
    check((sps['wmb'], sps['hmb']) == (80, 45), 'SPS 1280x720 parsed')
    check(pps['entropy_coding_mode'] == 1 and pps['transform_8x8_mode'] == 1, 'PPS CABAC + 8x8 parsed')
    check(sl['slice_qp_delta'] == -3 and sl['alpha'] == 1 and sl['beta'] == -1, 'slice header parsed')
    kernel_pio(f, slot=2)
    check(f.r32(0x28) == (44 << 17 | 79 << 1 | 0x10001), 'fp 0x28 MB dims')
    check(f.r32(0x34) & 0xfff00000 == 0x2db00000 and f.r32(0x34) & 0x2000, 'fp 0x34 cmd start + IDR')
    check(f.r32(0x3c) == (719 << 16 | 1279), 'fp 0x3c pixel dims')
    check(f.r32(0x20) == WORK_BASE == 0xd2a08, 'work-unit area offset (kernel puVar8+0x34a82 words)')
    check(SLICE_BASE == 0x246 * 4 and SLICE_STRIDE == 0xef * 4, 'slice records match kernel 0x246 / 0xef words')
    check(WORK_STRIDE == 0xb * 4 and (WORK_BASE + 3000 * WORK_STRIDE) <= FP_SIZE, 'work-unit stride 0xb words, VP1 area fits')
    for hdr_off, stride in ((SLICE_BASE, SLICE_STRIDE), (WORK_BASE, WORK_STRIDE), (0x454, 0x638 - 0x454)):
        h = f.r32(hdr_off)
        check(h & 1 and (h >> 18) + 2 == stride // 4, f'PIO header at {hdr_off:#x}: count+2 == stride words')
    check(f.r32(SLICE_BASE + 0x390) == 0x2d900000 | ((23 * 0x400) & 0x1fc00), 'slice QP word (26-3)')
    check(f.r32(SLICE_BASE + 0x394) == 0x2da00000 | 0x30000 | 1 << 8 | 0xf << 12, 'deblock word')
    dva = 0x2_3456_7880
    for p in f.patches:
        off, buf, add, mask, sh, bf, size = p
        field = f.r32(off) if size == 4 else struct.unpack_from('<H', f.m, off)[0]
        newv = apply_patch(field, dva, 0, mask, sh, bf, size)
        keep = field & ~bf & (0xffffffff if size == 4 else 0xffff)
        if (newv & ~bf & (0xffffffff if size == 4 else 0xffff)) != keep:
            check(False, f'patch at {off:#x} clobbers non-field bits'); break
    lo = apply_patch(0, dva, 0, 0xffffffff, 8, 0xffffff00, 4); hi = apply_patch(0, dva, 0, 0x3ffffffffff, 32, 0x3ff, 4)
    check(((hi << 32) | (lo & 0xffffff00)) == dva & ~0xff, '42-bit DVA split round trip (lo>>8 / hi>>32)')
    check(f.r32(SLICE_BASE + 0x39c) >> 20 == 0x2d8 and apply_patch(f.r32(SLICE_BASE + 0x39c), dva, 0, 0x3ffffffffff, 32, 0x3ff, 4) >> 20 == 0x2d8,
          'slice 0x39c keeps 0x2d8 opcode after the high-DVA patch')
    check(f.r32(0x34) == 0x2db032e0, 'fp 0x34 = 0x2db032e0 (IDR, linear NV12 output mode 2)')
    check(f.r32(0x54) == f.r32(0x3c) and f.r32(0x50) == 0, 'fp 0x50/0x54 picture rectangle')
    check(all(f.r32(0x98 + 4 * i) == 0x100000 for i in range(15)), 'fp 0x98.. FIFO size 1 MiB x 15')
    check(f.m[0x18] == 1 and f.m[0x19] == 1, 'fp 0x18/0x19 = 1/1')
    check(not any(p[0] in (0xf4, 0xf8, 0x2c4, 0x2c8) for p in f.patches), 'fp 0xf4/0xf8 not patched')
    check((f.r32(0x260) >> 6, f.r32(0x264) >> 6) == (1280 >> 6, 1280 >> 6), 'NV12 strides 1280/1280 (getSWRStride)')
    z = sizes(sps)
    check((z['colocated_mv[pic]'], z['hdr_luma[pic]'], z['hdr_chroma[pic]']) == (76 * 80 * 45, 0x10000, 0x4000),
          '720p per-picture sizes: MV 273600, header Y 64 KiB (64x32 tiles pow2), header C 16 KiB')
    s1080 = dict(sps, wmb=120, hmb=68)
    z = sizes(s1080)
    check((z['hdr_luma[pic]'], z['hdr_chroma[pic]'], z['work0'], z['work1']) == (0x20000, 0x8000, 32 * 120, 128 * 120),
          '1080p sizes: header Y 128 KiB, header C 32 KiB, work0/1 32/128 B per MB column')
    check(ref_layout(s1080) == (1920, 1920 * 1088, 1920 * 1088 * 3 // 2), '1080p uncompressed reference layout')
    u = WORK_BASE
    check(f.r32(u + 0x20) == f.r32(u + 0x24) == 0 and f.r32(u + 0x1c) == f.r32(SLICE_BASE + 0x3a8),
          'work unit 0: +0x20/+0x24 = first_mb_in_slice (0), +0x1c = slice data bytes')
    f2 = run(synth(first_mb=37))[3]
    check(f2.r32(u + 0x24) == 37 and f2.r32(u + 0x20) == 37, 'work unit +0x24 follows first_mb_in_slice (37), not the NAL length')
    # ---- A4a: reference words, slice words, lists, DPB
    check(ref_hdr_word(3, 2, 0) == 0x21000002 and ref_hdr_word(1, -2, 0) == 0x0101fffe and ref_hdr_word(1, 2, 1) == 0x01020002,
          'ref header word: (nref-1) << 28 | 1 << 24 | long_term << 17 | POC delta (17 bits)')
    check(ref_hdr_word(2, 0x9000, 0) & 0x1ffff == 0x7fff and ref_hdr_word(2, -0x9000, 0) & 0x1ffff == 0x18000, 'ref header POC delta clamp 0x7fff / 0x18000')
    check(slice_word4(0, {'cabac_init_idc': 1, 'num_ref_idx_l0': 3}) == 0x2d000000 | 1 << 5 | 2 << 11 | 0x10000, 'slice +4 P: cabac_init, l0-1, 0x10000')
    check(slice_word4(1, {'cabac_init_idc': 2, 'num_ref_idx_l0': 2, 'num_ref_idx_l1': 1, 'direct_spatial': 0}, 0x40000) == 0x2d000000 | 2 << 5 | 1 << 11 | 0x8000 | 0x40000,
          'slice +4 B temporal direct: 0x8000, co-located load 0x40000, no slice-type bit')
    rp = lambda **k: RefPic(**dict(dict(lt=False, lt_idx=None, col_intra=False, slot=0, order=0), **k))
    a, b_, c = rp(frame_num=14, poc=28), rp(frame_num=15, poc=30), rp(frame_num=0, poc=32)
    l0, _ = init_ref_lists(0, 34, [a, b_, c], 1, 16)
    check(l0 == [c, b_, a] and (a.fnw, b_.fnw, c.fnw) == (-2, -1, 0), 'P list: PicNum descending across the frame_num wrap')
    p0, p4, p8 = rp(frame_num=0, poc=0), rp(frame_num=1, poc=4), rp(frame_num=2, poc=8)
    l0, l1 = init_ref_lists(1, 6, [p0, p4, p8], 3, 16)
    check(l0 == [p4, p0, p8] and l1 == [p8, p4, p0], 'B lists: L0 POC before descending then after, L1 the reverse')
    l0, l1 = init_ref_lists(1, 6, [p0, p4], 3, 16)
    check(l0 == [p4, p0] and l1 == [p0, p4], 'B lists: L1 == L0 with > 1 entry swaps its first two')
    lt = rp(frame_num=5, poc=10, lt=True, lt_idx=0)
    l0, _ = init_ref_lists(0, 12, [p0, lt, p4], 6, 16)
    check(l0 == [p4, p0, lt], 'P list: long-term after short-term')
    m = modify_list([p8, p4, p0], 3, [(0, 2)], [p0, p4, p8], 3, 16)
    check(m == [p4, p8, p0], 'modification idc 0, abs_diff 2: PicNum 1 moves to the front, the rest keep their order')
    m = modify_list([p8, p4], 3, [(2, 0)], [p4, p8, lt], 3, 16)
    check(m == [lt, p8, p4], 'modification idc 2 (long-term) + list padded to num_ref_idx_active')
    d = synth(w_mb=11, h_mb=9, max_refs=3)
    d += synth_p(1, 2) + synth_p(2, 4) + synth_p(3, 6, nref=3) + synth_p(4, 8, nref=3, mods=[(0, 2)], mmco=[{'op': 1, 'diff': 3}]) + synth_p(5, 10)
    d += synth_p(6, 12, ref=False) + synth_p(6, 14)
    ps = list(Seq(d).pictures())
    check([p['cur_slot'] for p in ps] == [0, 1, 2, 3, 0, 1, 2, 2], 'DPB slots: lowest free slot; the sliding window frees the oldest, MMCO 1 frees picture 1')
    check([[s for s, _, _ in p['refs']] for p in ps[3:6]] == [[0, 1, 2], [1, 2, 3], [2, 3, 0]], 'reference arrays in decoding order after sliding window / MMCO 1')
    check(ps[3]['slices'][0]['refidx_l0'] == [2, 1, 0] and ps[4]['slices'][0]['refidx_l0'] == [1, 2, 0], 'P lists as positions: PicNum order, then the idc-0 modification')
    check(ps[6]['nal_ref_idc'] == 0 and [s for s, _, _ in ps[6]['refs']] == [s for s, _, _ in ps[7]['refs']] == [3, 0, 1] and ps[7]['cur_slot'] == 2,
          'a non-reference picture leaves the DPB unchanged and its slot is reused')
    f3 = build_seq_pic(ps[3])
    check(f3.r32(0x34) == 0x2db012e0 and f3.r32(0x44) & 0x200000 and f3.r32(0x118) == ref_hdr_word(3, 6 - 0, 0) and f3.r32(0x120) == ref_hdr_word(3, 2, 0),
          'P picture: fp 0x34 0x2db012e0, 0x44 bit 21, reference header words with POC deltas')
    check([f3.r32(SLICE_BASE + 8 + 4 * k) for k in range(4)] == [0x2dc00002, 0x2dc00011, 0x2dc00020, 0], 'P slice list-0 words 0x2dc00000 | i << 4 | position')
    pt = {p[0]: p[1] for p in f3.patches}
    check(pt[0x198] == 'ref_pic0' and pt[0x158 + 8] == 'hdr_luma2' and pt[0x218 + 4] == 'ref_pic1' and pt[0x1d8] == 'hdr_chroma0' and pt[0x10c] == 'ref_pic3' and pt[0x104] == 'colocated_mv3',
          'reference / current planes name the per-slot buffers')
    pb = dict(ps[3], refs=[(0, 0, 0), (1, 4, 0)], poc=2, col_intra=[False, False],
              slices=[dict(ps[3]['slices'][0], slice_type=1, num_ref_idx_l0=2, num_ref_idx_l1=1, refidx_l0=[0, 1], refidx_l1=[1], col=1, direct_spatial=0)])
    fb = build_seq_pic(pb)
    check(fb.r32(SLICE_BASE + 4) & 0x48000 == 0x48000 and [fb.r32(SLICE_BASE + 8 + 4 * k) for k in range(3)] == [0x2dc00000, 0x2dc00011, 0x2dc00101],
          'B slice: temporal direct + co-located load bits, list-1 words appended after list 0')
    pt = {p[0]: p[1] for p in fb.patches}
    check(pt.get(SLICE_BASE + 0x398) == 'colocated_mv1' and pt.get(SLICE_BASE + 0x3b8) == 'colocated_mv1', 'B slice +0x398/+0x3b8 = MV store of list-1[0]')
    fb2 = build_seq_pic(dict(pb, col_intra=[False, True]))
    check(fb2.r32(SLICE_BASE + 4) & 0x40010 == 0x10 and SLICE_BASE + 0x398 not in {p[0] for p in fb2.patches}, 'B slice, intra-only list-1[0]: bit 4, no MV store')
    print('fp bytes', len(f.m), 'patches', len(f.patches))
    return ok

def main():
    a = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    a.add_argument('input', nargs='?'); a.add_argument('-o'); a.add_argument('--patches')
    a.add_argument('--selftest', action='store_true'); a.add_argument('--slot', type=int, default=0)
    a.add_argument('--mode', type=int, default=2, choices=(0, 1, 2), help='output mode (ctx+0xa54), 2 = linear NV12')
    o = a.parse_args()
    if o.selftest: sys.exit(0 if selftest() else 1)
    if not o.input: a.error('input required')
    sps, pps, sl, f, off = run(open(o.input, 'rb').read(), o.mode)
    kernel_pio(f, o.slot)
    for k, v in sizes(sps).items(): print(f'  buffer {k}: {v:#x}')
    st, coff, tot = ref_layout(sps); print(f'  ref_pic (uncompressed): stride {st} chroma_off {coff:#x} size {tot:#x}')
    print(f"{sps['wmb']*16}x{sps['hmb']*16} profile {sps['profile_idc']} cabac {pps['entropy_coding_mode']} "
          f"slice NAL at {off:#x} header bits {sl['header_bits']} patches {len(f.patches)}")
    if o.o: open(o.o, 'wb').write(f.m)
    if o.patches:
        with open(o.patches, 'w') as w:
            w.write('fp_off\tbuffer\taddend\tmask\tshift\tbitfield\tsize\n')
            for p in f.patches: w.write('\t'.join(hex(x) if isinstance(x, int) else str(x) for x in p) + '\n')

if __name__ == '__main__':
    main()
