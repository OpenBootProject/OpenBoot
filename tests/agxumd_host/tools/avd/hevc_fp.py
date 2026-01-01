#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""HEVC (H.265) Main / Main Still 8-bit 4:2:0 frame-params generator for the Hibiscus AVD (M5 Pro, codec word 0).

Same model as h264_fp.py (AVD.md 2.1): the host fills a frame-params block (fp) plus a DVA patch list; the kernel (here: the KMD)
writes the PIO headers (ConfigurePioHdrHevc), applies the patches and sends the 24-word M3 command (PrepareM3DecodeCommandHevc).
Field sources (REHEVC.md has the line-by-line notes):
  plugin AppleVideoDecoder 26A434 arm64e: CAHDecHibiscusHevc vtable 0x17fca8, slot 3 0xe8788 (fp reset), slot 4 0xe8830 -> 0xb1058
  (per-slice record), slot 7 0xe88d4 (SPS words), slot 8 0xe8bb8 (picture block, patches), slot 12 0xec380 (work units),
  slot 18 0xed454 / slot 20 0xed8b4 (buffer sizes); CAVDHevcDecoder parsers parseSPS 0xfa614, parsePPS 0xfdbe0, slice ref array 0xde690.
  kext AppleAVD: ConfigurePioHdrHevc <kext address>, PrepareM3DecodeCommandHevc <kext address>, validateHevcFields <kext address>.
Supported: Main / Main Still, 8-bit 4:2:0, CTB 16/32/64, I/P/B, multiple slice segments (incl. dependent), WPP (entropy_coding_sync, one
work unit per slice segment as the plugin does with one VP lane), long-term refs, weighted prediction, list modification, SAO, PCM,
deblocking control. Refused: tiles, scaling lists, range / SCC / multilayer extensions, > 8 references in a picture's active lists,
field / frame-packing semantics are ignored (decoded as frames), pictures before the first IRAP, RASL after CRA/BLA start.

usage:  hevc_fp.py <in.hevc>            per picture: POC, type, slot, refs, fp/patch summary
        hevc_fp.py --selftest
"""
import argparse, struct, sys

FP_SIZE = 0x66abc                          # slot 3: bzero(fp, 0x66abc); validateHevcFields bound
SLICE_BASE, SLICE_STRIDE = 0xc3c, 0x170    # ConfigurePioHdrHevc puVar15[0x30f + 0x5c i]
SLICES_MAX = 600                           # validateHevcFields: numSlices < 0x259
WORK_BASE, WORK_STRIDE = 0x36abc, 0x30     # work units, 0x1000 per VP lane
WORK_LANE = 0x1000
FIFO_COUNT, FIFO_SIZE = 15, 0x100000       # as AVC (getVPInstrFifoRequirement)
REFS_MAX = 8                               # picture-level reference array dec+0xf90 (8 entries)
SLOTS = 16                                 # per-picture buffer sets (allocWorkBuf_SPS loops 0x10)
M32 = 0xffffffff

NAL_TRAIL_N, NAL_RASL_R, NAL_BLA_W_LP, NAL_IDR_W_RADL, NAL_IDR_N_LP, NAL_CRA = 0, 9, 16, 19, 20, 21
NAL_VPS, NAL_SPS, NAL_PPS, NAL_AUD, NAL_EOS, NAL_EOB, NAL_FD, NAL_SEI_P, NAL_SEI_S = 32, 33, 34, 35, 36, 37, 38, 39, 40
B_SLICE, P_SLICE, I_SLICE = 0, 1, 2

class Refuse(Exception):
    pass

def need(cond, why):
    if not cond: raise Refuse(why)

# ---------------------------------------------------------------- bitstream
class Bits:
    def __init__(self, rbsp): self.b, self.p = rbsp, 0
    def u(self, n):
        v = 0
        for _ in range(n):
            need(self.p < 8 * len(self.b), 'bitstream overrun')
            v = (v << 1) | ((self.b[self.p >> 3] >> (7 - (self.p & 7))) & 1); self.p += 1
        return v
    def ue(self):
        z = 0
        while self.u(1) == 0:
            z += 1; need(z < 32, 'bad exp-golomb')
        return (1 << z) - 1 + self.u(z)
    def se(self):
        k = self.ue(); return (k + 1) // 2 if k & 1 else -(k // 2)
    def more_rbsp_data(self):
        n = 8 * len(self.b)
        last = n - 1
        while last >= 0 and not (self.b[last >> 3] >> (7 - (last & 7))) & 1: last -= 1
        return self.p < last

def nals(data):
    """Annex-B split: [(offset of the NAL header byte, NAL bytes without trailing zeros)]"""
    i, starts, out = 0, [], []
    while True:
        j = data.find(b'\x00\x00\x01', i)
        if j < 0: break
        starts.append(j + 3); i = j + 3
    for k, s in enumerate(starts):
        e = starts[k + 1] - 3 if k + 1 < len(starts) else len(data)
        while e > s and data[e - 1] == 0: e -= 1
        out.append((s, data[s:e]))
    return out

def rbsp_map(nal, skip=2):
    """RBSP of a NAL after its 2-byte header, plus the NAL index of every RBSP byte (emulation-prevention bytes removed)"""
    out, idx, z = bytearray(), [], 0
    for k in range(skip, len(nal)):
        c = nal[k]
        if z >= 2 and c == 3: z = 0; continue
        out.append(c); idx.append(k); z = z + 1 if c == 0 else 0
    return bytes(out), idx

def nal_type(nal): return (nal[0] >> 1) & 0x3f
def nal_tid(nal): return (nal[1] & 7) - 1

# ---------------------------------------------------------------- parameter sets (H.265 7.3.2)
def profile_tier_level(b, present, max_sub):
    if present:
        b.u(2); b.u(1); prof = b.u(5); b.u(32); b.u(4); b.u(43); b.u(1)
    else:
        prof = None
    b.u(8)                                     # general_level_idc
    sub_p, sub_l = [], []
    for _ in range(max_sub):
        sub_p.append(b.u(1)); sub_l.append(b.u(1))
    if max_sub > 0:
        for _ in range(max_sub, 8): b.u(2)
    for i in range(max_sub):
        if sub_p[i]: b.u(2); b.u(1); b.u(5); b.u(32); b.u(4); b.u(43); b.u(1)
        if sub_l[i]: b.u(8)
    return prof

def st_ref_pic_set(b, idx, num, sets):
    """st_ref_pic_set(stRpsIdx) with inter-RPS prediction (7.3.7, 7.4.8). Returns dict neg/pos: lists of (delta_poc, used)."""
    pred = b.u(1) if idx != 0 else 0
    if pred:
        delta_idx = b.ue() + 1 if idx == num else 1
        sign = b.u(1); absd = b.ue() + 1
        drps = (1 - 2 * sign) * absd
        ref = sets[idx - delta_idx]
        n = len(ref['neg']) + len(ref['pos'])
        used, use_delta = [], []
        for j in range(n + 1):
            u = b.u(1); d = 1
            if not u: d = b.u(1)
            used.append(u); use_delta.append(d)
        # (7-61) / (7-62)
        rneg = [d for d, _ in ref['neg']]; rpos = [d for d, _ in ref['pos']]
        neg, pos = [], []
        for j in range(len(rpos) - 1, -1, -1):
            dp = rpos[j] + drps
            if dp < 0 and use_delta[len(rneg) + j]: neg.append((dp, used[len(rneg) + j]))
        if drps < 0 and use_delta[n]: neg.append((drps, used[n]))
        for j in range(len(rneg)):
            dp = rneg[j] + drps
            if dp < 0 and use_delta[j]: neg.append((dp, used[j]))
        for j in range(len(rneg) - 1, -1, -1):
            dp = rneg[j] + drps
            if dp > 0 and use_delta[j]: pos.append((dp, used[j]))
        if drps > 0 and use_delta[n]: pos.append((drps, used[n]))
        for j in range(len(rpos)):
            dp = rpos[j] + drps
            if dp > 0 and use_delta[len(rneg) + j]: pos.append((dp, used[len(rneg) + j]))
        return {'neg': neg, 'pos': pos}
    nn, np_ = b.ue(), b.ue()
    need(nn <= 16 and np_ <= 16, 'st_ref_pic_set too large')
    neg, pos, p = [], [], 0
    for _ in range(nn):
        p -= b.ue() + 1; neg.append((p, b.u(1)))
    p = 0
    for _ in range(np_):
        p += b.ue() + 1; pos.append((p, b.u(1)))
    return {'neg': neg, 'pos': pos}

def hrd_parameters(b, common, max_sub):
    nal = vcl = sub_pic = 0
    if common:
        nal = b.u(1); vcl = b.u(1)
        if nal or vcl:
            sub_pic = b.u(1)
            if sub_pic: b.u(8); b.u(5); b.u(1); b.u(5)
            b.u(4); b.u(4)
            if sub_pic: b.u(4)
            b.u(5); b.u(5); b.u(5)
    for _ in range(max_sub + 1):
        fixed_gen = b.u(1); fixed_within = 1
        if not fixed_gen: fixed_within = b.u(1)
        low_delay = 0
        if fixed_within: b.ue()
        else: low_delay = b.u(1)
        cpb_cnt = 1
        if not low_delay: cpb_cnt = b.ue() + 1
        for present in (nal, vcl):
            if present:
                for _ in range(cpb_cnt):
                    b.ue(); b.ue()
                    if sub_pic: b.ue(); b.ue()
                    b.u(1)

def vui(b, max_sub):
    if b.u(1):
        if b.u(8) == 255: b.u(16); b.u(16)
    if b.u(1): b.u(1)
    if b.u(1):
        b.u(3); b.u(1)
        if b.u(1): b.u(8); b.u(8); b.u(8)
    if b.u(1): b.ue(); b.ue()
    b.u(1); b.u(1); b.u(1)
    if b.u(1): b.ue(); b.ue(); b.ue(); b.ue()     # default_display_window
    if b.u(1):
        b.u(32); b.u(32)
        if b.u(1): b.ue()
        if b.u(1): hrd_parameters(b, 1, max_sub)
    if b.u(1):
        b.u(1); b.u(1); b.u(1); b.ue(); b.ue(); b.ue(); b.ue(); b.ue()

def parse_sps(r):
    b = Bits(r); s = {}
    b.u(4); max_sub = b.u(3); b.u(1)
    s['profile'] = profile_tier_level(b, 1, max_sub)
    s['id'] = b.ue()
    s['chroma_format_idc'] = b.ue()
    s['separate_colour_plane'] = b.u(1) if s['chroma_format_idc'] == 3 else 0
    s['width'], s['height'] = b.ue(), b.ue()
    s['conf'] = (0, 0, 0, 0)
    if b.u(1): s['conf'] = (b.ue(), b.ue(), b.ue(), b.ue())   # left right top bottom (chroma units)
    s['bit_depth_luma_minus8'], s['bit_depth_chroma_minus8'] = b.ue(), b.ue()
    s['log2_max_poc_lsb'] = b.ue() + 4
    sub_order = b.u(1)
    s['max_dec_pic_buffering'] = []
    for i in range(0 if sub_order else max_sub, max_sub + 1):
        s['max_dec_pic_buffering'].append(b.ue() + 1); b.ue(); b.ue()
    s['log2_min_cb_m3'] = b.ue(); s['log2_diff_cb'] = b.ue()
    s['log2_min_tb_m2'] = b.ue(); s['log2_diff_tb'] = b.ue()
    s['max_th_inter'] = b.ue(); s['max_th_intra'] = b.ue()
    s['scaling_list_enabled'] = b.u(1)
    need(not s['scaling_list_enabled'], 'scaling lists not supported (sps)')
    s['amp'] = b.u(1); s['sao'] = b.u(1)
    s['pcm'] = b.u(1)
    s['pcm_bd_luma_m1'] = s['pcm_bd_chroma_m1'] = s['log2_min_pcm_m3'] = s['log2_diff_pcm'] = s['pcm_lf_disabled'] = 0
    if s['pcm']:
        s['pcm_bd_luma_m1'] = b.u(4); s['pcm_bd_chroma_m1'] = b.u(4)
        s['log2_min_pcm_m3'] = b.ue(); s['log2_diff_pcm'] = b.ue(); s['pcm_lf_disabled'] = b.u(1)
    n = b.ue(); need(n <= 64, 'too many st_ref_pic_sets')
    s['st_rps'] = []
    for i in range(n): s['st_rps'].append(st_ref_pic_set(b, i, n, s['st_rps']))
    s['long_term_refs'] = b.u(1); s['lt_sps'] = []
    if s['long_term_refs']:
        for _ in range(b.ue()): s['lt_sps'].append((b.u(s['log2_max_poc_lsb']), b.u(1)))
    s['tmvp'] = b.u(1); s['strong_intra'] = b.u(1)
    if b.u(1): vui(b, max_sub)
    if b.u(1):                                     # sps_extension_present_flag
        rng, ml, ext3d, scc, ext4 = b.u(1), b.u(1), b.u(1), b.u(1), b.u(4)
        need(not (rng or ml or ext3d or scc or ext4), 'SPS extensions (range / multilayer / 3D / SCC) not supported')
    need(s['chroma_format_idc'] == 1, 'only 4:2:0 supported')
    need(s['bit_depth_luma_minus8'] == 0 and s['bit_depth_chroma_minus8'] == 0, 'only 8-bit supported (Main10 needs P010 output: later)')
    s['min_cb_log2'] = s['log2_min_cb_m3'] + 3
    s['ctb_log2'] = s['min_cb_log2'] + s['log2_diff_cb']
    need(4 <= s['ctb_log2'] <= 6, 'CTB size must be 16, 32 or 64')
    ctb = 1 << s['ctb_log2']
    s['ctb'] = ctb
    s['wc'] = (s['width'] + ctb - 1) >> s['ctb_log2']
    s['hc'] = (s['height'] + ctb - 1) >> s['ctb_log2']
    need(s['width'] >= 16 and s['height'] >= 16 and s['width'] <= 8192 and s['height'] <= 4352, 'picture size out of range')
    return s

def parse_pps(r, spss):
    b = Bits(r); p = {}
    p['id'] = b.ue(); p['sps_id'] = b.ue()
    need(p['sps_id'] in spss, 'PPS refers to an unknown SPS')
    p['dependent_slices'] = b.u(1); p['output_flag_present'] = b.u(1); p['extra_bits'] = b.u(3)
    p['sdh'] = b.u(1); p['cabac_init_present'] = b.u(1)
    p['num_ref_l0_def'] = b.ue() + 1; p['num_ref_l1_def'] = b.ue() + 1
    p['init_qp_m26'] = b.se()
    p['cip'] = b.u(1); p['transform_skip'] = b.u(1)
    p['cu_qp_delta'] = b.u(1); p['diff_cu_qp_delta_depth'] = b.ue() if p['cu_qp_delta'] else 0
    p['cb_qp_offset'] = b.se(); p['cr_qp_offset'] = b.se()
    p['slice_chroma_qp_offsets'] = b.u(1)
    p['weighted_pred'] = b.u(1); p['weighted_bipred'] = b.u(1)
    p['transquant_bypass'] = b.u(1)
    p['tiles'] = b.u(1); p['wpp'] = b.u(1)
    need(not p['tiles'], 'tiles not supported yet (the plugin builds one work unit per tile; not ported)')
    p['lf_across_tiles'] = 1
    p['lf_across_slices'] = b.u(1)
    p['dbf_control'] = b.u(1)
    p['dbf_override_enabled'] = p['dbf_disabled'] = p['beta'] = p['tc'] = 0
    if p['dbf_control']:
        p['dbf_override_enabled'] = b.u(1); p['dbf_disabled'] = b.u(1)
        if not p['dbf_disabled']: p['beta'] = b.se(); p['tc'] = b.se()
    p['scaling_list'] = b.u(1)
    need(not p['scaling_list'], 'scaling lists not supported (pps)')
    p['lists_mod'] = b.u(1)
    p['log2_pml_m2'] = b.ue()
    p['slice_hdr_ext'] = b.u(1)
    if b.u(1):
        rng, ml, ext3d, scc, ext4 = b.u(1), b.u(1), b.u(1), b.u(1), b.u(4)
        need(not (rng or ml or ext3d or scc or ext4), 'PPS extensions not supported')
    return p

# ---------------------------------------------------------------- slice header (7.3.6)
def pred_weight_table(b, h, sps):
    h['luma_log2'] = b.ue()
    h['chroma_log2'] = h['luma_log2'] + b.se()
    def one(lx, n, refs):
        lf = [b.u(1) if not (refs[i][1] == h['_poc']) else 0 for i in range(n)]
        cf = [b.u(1) if not (refs[i][1] == h['_poc']) else 0 for i in range(n)]
        out = []
        for i in range(n):
            lw = lo = None; cw = None
            if lf[i]: lw = b.se(); lo = b.se()
            if cf[i]:
                cw = []
                for _ in range(2): cw.append((b.se(), b.se()))
            out.append((lw, lo, cw))
        return out
    h['wt_l0'] = one(0, h['num_ref_l0'], h['_list0'])
    h['wt_l1'] = one(1, h['num_ref_l1'], h['_list1']) if h['slice_type'] == B_SLICE else []

def parse_slice(nal, spss, ppss, st):
    """st: decoder state for the POC / RPS fields that the parse itself needs (NumPicTotalCurr for the list-entry widths is derived here).
    Returns the header dict incl. 'data_start' (escaped byte offset in the NAL of slice_segment_data) and 'data_size'."""
    r, idx = rbsp_map(nal)
    b = Bits(r); h = {}
    t = nal_type(nal); h['nal_type'] = t; h['tid'] = nal_tid(nal)
    h['first'] = b.u(1)
    if NAL_BLA_W_LP <= t <= 23: b.u(1)
    h['pps_id'] = b.ue(); need(h['pps_id'] in ppss, 'slice refers to an unknown PPS')
    pps = ppss[h['pps_id']]; sps = spss[pps['sps_id']]
    h['pps'], h['sps'] = pps, sps
    h['dependent'] = 0; h['address'] = 0
    if not h['first']:
        if pps['dependent_slices']: h['dependent'] = b.u(1)
        n = sps['wc'] * sps['hc']
        h['address'] = b.u((n - 1).bit_length())
    if h['dependent']:
        need(st.get('last_indep') is not None, 'dependent slice segment without an independent one')
        base = st['last_indep']
        for k, v in base.items():
            if k not in ('first', 'dependent', 'address', 'data_start', 'data_size', 'nal', 'entry'): h[k] = v
        h['dependent'] = 1
    else:
        for _ in range(pps['extra_bits']): b.u(1)
        h['slice_type'] = b.ue(); need(h['slice_type'] <= 2, 'bad slice_type')
        h['output'] = b.u(1) if pps['output_flag_present'] else 1
        need(not sps['separate_colour_plane'], 'separate colour planes')
        h['poc_lsb'] = 0; h['st'] = {'neg': [], 'pos': []}; h['lt'] = []; h['tmvp'] = 0
        h['st_bits'] = 0
        if t not in (NAL_IDR_W_RADL, NAL_IDR_N_LP):
            h['poc_lsb'] = b.u(sps['log2_max_poc_lsb'])
            if not b.u(1):                         # short_term_ref_pic_set_sps_flag
                p0 = b.p
                h['st'] = st_ref_pic_set(b, len(sps['st_rps']), len(sps['st_rps']), sps['st_rps'])
                h['st_bits'] = b.p - p0            # DXVA wNumBitsForShortTermRPSInSlice: bits of st_ref_pic_set() coded in the slice
                h['st_idx'] = None
            else:
                n = len(sps['st_rps'])
                k = b.u((n - 1).bit_length()) if n > 1 else 0
                h['st'] = sps['st_rps'][k]; h['st_idx'] = k
            if sps['long_term_refs']:
                nsps = b.ue() if sps['lt_sps'] else 0
                npic = b.ue()
                prev_msb = 0
                for i in range(nsps + npic):
                    if i < nsps:
                        k = b.u((len(sps['lt_sps']) - 1).bit_length()) if len(sps['lt_sps']) > 1 else 0
                        lsb, used = sps['lt_sps'][k]
                    else:
                        lsb = b.u(sps['log2_max_poc_lsb']); used = b.u(1)
                    msb_present = b.u(1); msb = None
                    if msb_present:
                        d = b.ue()
                        msb = d if (i == 0 or i == nsps) else d + prev_msb
                        prev_msb = msb
                    elif i == 0 or i == nsps:
                        prev_msb = 0
                    h['lt'].append((lsb, used, msb))
            if sps['tmvp']: h['tmvp'] = b.u(1)
        h['sao_luma'] = h['sao_chroma'] = 0
        if sps['sao']:
            h['sao_luma'] = b.u(1); h['sao_chroma'] = b.u(1)
        h['num_ref_l0'] = h['num_ref_l1'] = 0
        h['mod_l0'] = h['mod_l1'] = None
        h['mvd_l1_zero'] = h['cabac_init'] = 0; h['col_l0'] = 1; h['col_ref'] = 0
        h['luma_log2'] = h['chroma_log2'] = 0; h['wt_l0'] = h['wt_l1'] = []
        h['max_merge'] = 5
        # the RPS of this picture (needed for NumPicTotalCurr and the weight table's same-picture test)
        poc = st['poc_of'](h)
        h['_poc'] = poc
        if h['slice_type'] != I_SLICE:
            h['num_ref_l0'] = pps['num_ref_l0_def']
            if h['slice_type'] == B_SLICE: h['num_ref_l1'] = pps['num_ref_l1_def']
            if b.u(1):
                h['num_ref_l0'] = b.ue() + 1
                if h['slice_type'] == B_SLICE: h['num_ref_l1'] = b.ue() + 1
            need(h['num_ref_l0'] <= 15 and h['num_ref_l1'] <= 15, 'num_ref_idx too large')
            ntot = sum(u for _, u in h['st']['neg']) + sum(u for _, u in h['st']['pos']) + sum(u for _, u, _ in h['lt'])
            h['ntot'] = ntot
            need(ntot > 0, 'P/B slice without current references')
            if pps['lists_mod'] and ntot > 1:
                w = (ntot - 1).bit_length()
                if b.u(1): h['mod_l0'] = [b.u(w) for _ in range(h['num_ref_l0'])]
                if h['slice_type'] == B_SLICE and b.u(1): h['mod_l1'] = [b.u(w) for _ in range(h['num_ref_l1'])]
            if h['slice_type'] == B_SLICE: h['mvd_l1_zero'] = b.u(1)
            if pps['cabac_init_present']: h['cabac_init'] = b.u(1)
            if h['tmvp']:
                if h['slice_type'] == B_SLICE: h['col_l0'] = b.u(1)
                if (h['col_l0'] and h['num_ref_l0'] > 1) or (not h['col_l0'] and h['num_ref_l1'] > 1): h['col_ref'] = b.ue()
            h['_list0'], h['_list1'] = st['lists_of'](h)
            if (pps['weighted_pred'] and h['slice_type'] == P_SLICE) or (pps['weighted_bipred'] and h['slice_type'] == B_SLICE):
                pred_weight_table(b, h, sps)
            h['max_merge'] = 5 - b.ue()
        h['qp_delta'] = b.se()
        h['cb_qp'] = h['cr_qp'] = 0
        if pps['slice_chroma_qp_offsets']: h['cb_qp'] = b.se(); h['cr_qp'] = b.se()
        h['dbf_override'] = 0
        h['dbf_disabled'], h['beta'], h['tc'] = pps['dbf_disabled'], pps['beta'], pps['tc']
        if pps['dbf_override_enabled']: h['dbf_override'] = b.u(1)
        if h['dbf_override']:
            h['dbf_disabled'] = b.u(1)
            if not h['dbf_disabled']: h['beta'] = b.se(); h['tc'] = b.se()
        h['lf_across_slices'] = pps['lf_across_slices']
        if pps['lf_across_slices'] and (h['sao_luma'] or h['sao_chroma'] or not h['dbf_disabled']):
            h['lf_across_slices'] = b.u(1)
    h['entry'] = []
    if pps['tiles'] or pps['wpp']:
        n = b.ue()
        if n:
            ln = b.ue() + 1
            h['entry'] = [b.u(ln) + 1 for _ in range(n)]
    if pps['slice_hdr_ext']:
        for _ in range(b.ue()): b.u(8)
    # byte_alignment(): alignment_bit_equal_to_one f(1) + zero bits
    need(b.u(1) == 1, 'slice header byte_alignment bit')
    while b.p & 7: need(b.u(1) == 0, 'slice header alignment zero bits')
    rb = b.p >> 3
    need(rb < len(r), 'slice without data')
    h['data_start'] = idx[rb]                     # escaped offset of slice_segment_data() in the NAL (incl. the 2-byte header)
    h['data_size'] = len(nal) - h['data_start']
    h['nal'] = nal
    return h

# ---------------------------------------------------------------- decoding process: POC, RPS, DPB, lists
class Pic:
    def __init__(self, poc, slot, nal_type, idx):
        self.poc, self.slot, self.nal_type, self.idx = poc, slot, nal_type, idx
        self.lt = False; self.ref = True

    def irap(self): return NAL_BLA_W_LP <= self.nal_type <= 23

class Seq:
    """Decode-order walk over an Annex-B stream: yields one dict per picture (see build_pic) with the parsed slices and the DPB facts."""
    def __init__(self, data):
        self.data = data
        self.vps, self.sps, self.pps = {}, {}, {}
        self.dpb = []                              # Pic objects still marked as reference
        self.prev_tid0 = None                      # (poc) of prevTid0Pic
        self.first = True
        self.no_rasl = False
        self.count = 0

    def _poc(self, h):
        sps = self.sps[self.pps[h['pps_id']]['sps_id']]
        t = h['nal_type']; lsb = h['poc_lsb']; maxl = 1 << sps['log2_max_poc_lsb']
        irap = NAL_BLA_W_LP <= t <= 23
        if irap and (t in (NAL_IDR_W_RADL, NAL_IDR_N_LP) or NAL_BLA_W_LP <= t <= 18 or self.first or self.eos):
            msb = 0
        else:
            prev = self.prev_tid0
            plsb, pmsb = prev & (maxl - 1), prev - (prev & (maxl - 1))
            if lsb < plsb and plsb - lsb >= maxl // 2: msb = pmsb + maxl
            elif lsb > plsb and lsb - plsb > maxl // 2: msb = pmsb - maxl
            else: msb = pmsb
        if NAL_BLA_W_LP <= t <= 18: msb = 0
        return msb + lsb

    def _rps(self, h, poc):
        """8.3.2: the five RPS lists as Pic objects (StCurrBefore, StCurrAfter, LtCurr, Foll) for the current picture."""
        sps = h['sps']; maxl = 1 << sps['log2_max_poc_lsb']
        if h['nal_type'] in (NAL_IDR_W_RADL, NAL_IDR_N_LP):
            return [], [], [], [], []
        def find(p, lsb_only=False):
            for x in self.dpb:
                if (x.poc & (maxl - 1) if lsb_only else x.poc) == p: return x
            return None
        bef = [poc + d for d, u in h['st']['neg'] if u]; aft = [poc + d for d, u in h['st']['pos'] if u]
        foll = [poc + d for d, u in h['st']['neg'] if not u] + [poc + d for d, u in h['st']['pos'] if not u]
        ltc, ltf = [], []
        for lsb, used, msb in h['lt']:
            if msb is None: v = (lsb, True)
            else: v = (poc - msb * maxl - (poc & (maxl - 1)) + lsb, False)
            (ltc if used else ltf).append(v)
        sb = [find(p) for p in bef]; sa = [find(p) for p in aft]
        lc = [find(p, lo) for p, lo in ltc]; fo = [find(p) for p in foll]; lf = [find(p, lo) for p, lo in ltf]
        need(all(x is not None for x in sb + sa + lc), 'missing reference picture (stream does not start at an IRAP, or RASL after a CRA start)')
        return sb, sa, lc, [x for x in fo if x is not None], [x for x in lf if x is not None]

    def _lists(self, h, rps):
        sb, sa, lc = rps[0], rps[1], rps[2]
        cur = sb + sa + lc
        need(len(cur) > 0, 'no current references for a P/B slice')
        out = []
        for lx in (0, 1):
            if lx == 1 and h['slice_type'] != B_SLICE: out.append([]); break
            n = h['num_ref_l%d' % lx]
            order = (sa + sb + lc) if lx else (sb + sa + lc)
            temp = []
            while len(temp) < max(n, len(cur)):
                for x in order:
                    if len(temp) >= max(n, len(cur)): break
                    temp.append(x)
            mod = h['mod_l%d' % lx]
            lst = [temp[mod[i]] if mod else temp[i] for i in range(n)]
            out.append(lst)
        if len(out) == 1: out.append([])
        return [[(x, x.poc) for x in l] for l in out]

    def pictures(self):
        units = nals(self.data)
        k = 0
        self.eos = False
        while k < len(units):
            off, nal = units[k]
            t = nal_type(nal)
            if t == NAL_VPS: k += 1; continue
            if t == NAL_SPS:
                s = parse_sps(rbsp_map(nal)[0]); self.sps[s['id']] = s; k += 1; continue
            if t == NAL_PPS:
                p = parse_pps(rbsp_map(nal)[0], self.sps); self.pps[p['id']] = p; k += 1; continue
            if t in (NAL_EOS,): self.eos = True; k += 1; continue
            if t > 31 or (10 <= t <= 15) or (22 <= t <= 31):
                k += 1; continue
            # one picture: this slice segment plus the following non-first ones
            seg = [(off, nal)]; k += 1
            while k < len(units):
                o2, n2 = units[k]; t2 = nal_type(n2)
                if t2 <= 31 and not (n2[2] >> 7):
                    seg.append((o2, n2)); k += 1; continue
                if t2 in (NAL_SEI_S, NAL_FD) or (41 <= t2 <= 47):
                    k += 1; continue
                break
            yield self._picture(seg)

    def _picture(self, seg):
        nal0 = seg[0][1]
        t = nal_type(nal0)
        need((nal0[2] >> 7) == 1, 'picture does not start with first_slice_segment_in_pic_flag')
        irap = NAL_BLA_W_LP <= t <= 23
        if self.first: need(irap, 'stream must start with an IRAP picture')
        if irap: self.no_rasl = t in (NAL_IDR_W_RADL, NAL_IDR_N_LP) or NAL_BLA_W_LP <= t <= 18 or self.first or self.eos
        if t in (8, 9): need(not self.no_rasl, 'RASL picture associated with a CRA/BLA that starts decoding: not decodable')
        state = {'last_indep': None}
        cur = {}
        def poc_of(h):
            if 'poc' not in cur: cur['poc'] = self._poc(h)
            return cur['poc']
        def lists_of(h):
            if 'rps' not in cur: cur['rps'] = self._rps(h, cur['poc'])
            return self._lists(h, cur['rps'])
        state['poc_of'], state['lists_of'] = poc_of, lists_of
        slices = []
        for off, nal in seg:
            h = parse_slice(nal, self.sps, self.pps, state)
            if not h['dependent']:
                state['last_indep'] = h
                if h['slice_type'] != I_SLICE: h['list0'], h['list1'] = h['_list0'], h['_list1']
                else: h['list0'] = h['list1'] = []
            slices.append(h)
        sps = slices[0]['sps']
        poc = cur.get('poc')
        if poc is None: poc = poc_of(slices[0])
        rps = cur.get('rps') or self._rps(slices[0], poc)
        # 8.3.2: everything not in the RPS is no longer a reference; LtCurr / LtFoll entries become long-term
        keep = set(id(x) for l in rps for x in l)
        for x in rps[2] + rps[4]: x.lt = True
        self.dpb = [x for x in self.dpb if id(x) in keep]
        need(len(slices) <= SLICES_MAX, 'too many slice segments')
        busy = set(x.slot for x in self.dpb)
        slot = next((s for s in range(SLOTS) if s not in busy), None)
        need(slot is not None, 'more than %d pictures held by the DPB' % SLOTS)
        pic = Pic(poc, slot, t, self.count)
        pic_dict = {'idx': self.count, 'poc': poc, 'nal_type': t, 'irap': irap, 'cur_slot': slot, 'sps': sps,
                    'pps': slices[0]['pps'], 'slices': slices, 'pic': pic}
        self.dpb.append(pic)
        # prevTid0Pic: TemporalId 0 and not RASL / RADL / sub-layer non-reference (8.3.1)
        if slices[0]['tid'] == 0 and t not in (6, 7, 8, 9) and not (t <= 14 and t % 2 == 0):
            self.prev_tid0 = poc
        self.first = False; self.eos = False
        self.count += 1
        return pic_dict

# ---------------------------------------------------------------- buffers
def clog2(n): return 0 if n <= 1 else (n - 1).bit_length()
def a64(v): return (v + 0x3f) & ~0x3f

def swr_stride(width):
    """vendor function (8-bit, mode != 1): luma align64(W), chroma align64(2W / SubWidthC) = align64(W) for 4:2:0"""
    return a64(width), a64(2 * width // 2)

def sizes(sps):
    """Byte sizes (slot 18 0xed454 allocWorkBuf_SPS, slot 20 0xed8b4), no tiles, 8-bit 4:2:0. 0 = not allocated (no patch)."""
    W, H = sps['width'], sps['height']
    ctb = sps['ctb']
    bd = 8
    w16 = (W + 15) >> 4
    hdr_y = ((0x20 << (clog2((W + 31) // 32) + clog2((H + 31) // 32))) + 0x7f) & ~0x7f
    wc = W; hc = (H + 1) >> 1
    hdr_c = ((8 << (clog2((wc + 31) // 32) + clog2((hc + 15) // 16))) + 0x7f) & ~0x7f
    return {
        'vp_fifo[15]': FIFO_SIZE,
        'w124': w16 * (0x20 * bd >> 3),                         # fp 0x124 (param+0x2e10)
        'w128': w16 * (((0x80 * bd >> 3) + 7) & ~7),            # fp 0x128 (+0x2ec0), + ncols_m1 terms with tiles
        'w12c': w16 * 0x24,                                     # fp 0x12c (+0x2f70)
        'w13c': w16 * 0x14,                                     # fp 0x13c (+0x2260)
        'w144': (0x20 + 0x20 * ((W >> 3) >> 1) + 0x7f) & ~0x7f,  # fp 0x144 (+0x3230), chroma
        'mv[pic]': (ctb & ~0xf) * (ctb >> 4) * sps['wc'] * sps['hc'],   # fp 0x140 / slice +0x150 (+0x2310 + slot)
        'hdr_luma[pic]': hdr_y,                                 # fp 0x150 / 0x180 + 4r (+0x210 + slot)
        'hdr_chroma[pic]': hdr_c,                               # fp 0x158 / 0x1c0 + 4r (+0xd10 + slot)
    }

def ref_layout(sps):
    """Reference picture store: the AVC '420v' pool geometry on 64-aligned dimensions, doubled (the hardware writes its own
    layout into it, AVD.md A4a; B2 R5 margin). Returns (luma stride, chroma plane offset, total size). [I medium]"""
    W, H = (sps['width'] + 63) & ~63, (sps['height'] + 63) & ~63
    Hp = max((H + 31) & ~31, 2 * (((H // 2) + 15) & ~15))
    st = (W + 63) & ~63; y = (st * Hp + 0xff) & ~0xff
    return st, y, 2 * (y + ((st * (Hp // 2) + 0xff) & ~0xff))

def out_layout(sps):
    """Linear NV12 output: stride swr_stride(width), chroma plane at stride * height."""
    ys, cs = swr_stride(sps['width'])
    return ys, ys * sps['height'], ys * sps['height'] + cs * ((sps['height'] + 1) // 2)

# ---------------------------------------------------------------- fp build
class FP:
    def __init__(self): self.m = bytearray(FP_SIZE); self.patches = []
    def w32(self, off, v): struct.pack_into('<I', self.m, off, v & M32)
    def r32(self, off): return struct.unpack_from('<I', self.m, off)[0]
    def w16(self, off, v): struct.pack_into('<H', self.m, off, v & 0xffff)
    def r16(self, off): return struct.unpack_from('<H', self.m, off)[0]
    def dva(self, lo, hi, buf, addend=0, shift=8, hibits=0x3ff, hisize=4):
        """42-bit DVA split as the plugin's vendor function pairs: low word DVA[shift..31], high word DVA[32..41]"""
        self.patches.append((lo, buf, addend, M32, shift, (M32 << shift) & M32, 4))
        if hi is not None:
            self.patches.append((hi, buf, addend, 0x3ffffffffff, 32, hibits, hisize))

def poc_delta_word(d):
    """fp 0x160 + 4r bits 0..16: current POC - reference POC; > 0x8000 -> 0x8000, < -0x8000 -> 0x18000 (0xe8bb8)"""
    if d > 0x8000: return 0x8000
    if d < -0x8000: return 0x18000
    return d & 0x1ffff

def sps_words(sps):
    """slot 7 (0xe88d4): fp 0x34 .. 0x40"""
    w34 = (((sps['height'] << 13) + 0x1fff0000) & 0x1fff0000) | ((((sps['width'] >> 3) - 1)) & 0x1fff)
    w38 = (sps['amp'] & 1) | (sps['max_th_intra'] & 7) << 1 | (sps['max_th_inter'] & 7) << 4
    w38 |= ((sps['log2_min_tb_m2'] + sps['log2_diff_tb']) & 3) << 7 | (sps['log2_min_tb_m2'] & 3) << 9
    w38 |= ((sps['log2_min_cb_m3'] + sps['log2_diff_cb']) & 3) << 11 | (sps['log2_min_cb_m3'] & 3) << 13
    w38 |= (sps['bit_depth_chroma_minus8'] & 0xf) << 15 | (sps['bit_depth_luma_minus8'] & 0xf) << 19
    w38 |= (sps['separate_colour_plane'] & 1) << 23 | (sps['chroma_format_idc'] & 3) << 24
    w3c = 0
    if sps['pcm']:
        x = (sps['log2_min_pcm_m3'] + sps['log2_diff_pcm']) & 3 | (sps['log2_min_pcm_m3'] & 3) << 2
        w3c = x | (sps['pcm_bd_chroma_m1'] & 0xf) << 4 | (sps['pcm_bd_luma_m1'] & 0xf) << 8 | 0x1000
    w40 = 8 | (sps['strong_intra'] & 1) << 9                  # no range extension: bit 3 = !intra_smoothing_disabled
    return w34, w38, w3c, w40

def pps_word68(sps, pps, irap):
    ctbm3 = sps['ctb_log2'] - 3
    x = (ctbm3 & 3) << 3 | (pps['log2_pml_m2'] & 7) << 9 | (pps['wpp'] & 1) << 12 | (pps['tiles'] & 1) << 13
    x |= (pps['transquant_bypass'] & 1) << 14
    x |= ((ctbm3 - (pps['diff_cu_qp_delta_depth'] if pps['cu_qp_delta'] else 0)) & 3) << 15
    x |= (pps['cu_qp_delta'] & 1) << 17 | (pps['transform_skip'] & 1) << 18 | (pps['cip'] & 1) << 19 | (pps['sdh'] & 1) << 20
    if not irap and sps['tmvp']: x |= 0x200000
    return x

def slice_word4(h, sps, pps, col_loaded):
    """slice record +0x04 (0xb1058)"""
    st = h['slice_type']
    x = 0
    if st != I_SLICE: x |= ((10 - 2 * (5 - h['max_merge'])) & 0xe)
    if st == B_SLICE and h['tmvp'] and not h['col_l0']: x |= 0x10
    if st != I_SLICE and pps['cabac_init_present']: x |= (h['cabac_init'] & 1) << 5
    if st == B_SLICE and not h['mvd_l1_zero']: x |= 0x40
    if h['num_ref_l1']: x |= ((h['num_ref_l1'] - 1) & 0xf) << 7
    if h['num_ref_l0']: x |= ((h['num_ref_l0'] - 1) & 0xf) << 11
    if st != I_SLICE and sps['tmvp']: x |= (h['tmvp'] & 1) << 15
    x |= (st & 3) << 16
    if col_loaded: x |= 0x40000
    return x & 0x77ffff | 0x2d000000

def weight_words(h, pps):
    """slice +0x80 count, +0x84 denominators, +0x88 / +0xe8 weights / offsets (0xb1058; 8-bit: offsets as coded)"""
    st = h['slice_type']
    flag = pps['weighted_pred'] if st == P_SLICE else (pps['weighted_bipred'] if st == B_SLICE else 0)
    if not flag: return 0, 0x2dd00000, [], []
    d = 0x2dd00000 | 0x40 | (h['luma_log2'] & 7) << 3 | (h['chroma_log2'] & 7)
    lw0, cw0 = 1 << (h['luma_log2'] & 7), 1 << (h['chroma_log2'] & 7)
    ws, os_ = [], []
    for lx, (lb, cb) in ((0, (0x2de04000, 0x2de08000)), (1, (0x2de06000, 0x2de0a000))):
        if lx == 1 and st != B_SLICE: break
        for i, (lw, lo, cw) in enumerate(h['wt_l%d' % lx]):
            if lw is not None:
                ws.append(lb | (i & 0xf) << 9 | ((lw + lw0) & 0x1ff)); os_.append(0x2df00000 | (lo & 0xffff))
            if cw is not None:
                for c in (0, 1):
                    dw, doff = cw[c]
                    w = dw + cw0
                    # ChromaOffset (7-56): Clip3(-128, 127, (128 + delta - ((128 * ChromaWeight) >> ChromaLog2WeightDenom)))
                    o = max(-128, min(127, 128 + doff - ((128 * w) >> (h['chroma_log2'] & 7))))
                    ws.append(cb | (i & 0xf) << 9 | c << 14 | (w & 0x1ff)); os_.append(0x2df00000 | (o & 0xffff))
    need(len(ws) <= 24, 'more than 24 weight entries')
    return len(ws), d, ws, os_

def build_pic(p, out_mode=2):
    """The fp of one picture (dict from Seq.pictures()). Patches name buffers: vp_fifo<i>, w124/w128/w12c/w13c/w144, mv<s>, hdr_luma<s>,
    hdr_chroma<s>, ref_pic<s> (addends 'ref_luma_off' / 'ref_chroma_off'), out (addends 'out_luma_off' / 'out_chroma_off'), bitstream
    (addend 'slice<i>_off' = byte offset of slice i's slice_segment_data in pic_bitstream()). Returns FP with .refs (slot per reference
    position) and .col (slot of the colocated MV store or None)."""
    sps, pps, slices = p['sps'], p['pps'], p['slices']
    f = FP(); W, H = sps['width'], sps['height']
    cur = p['cur_slot']
    n = len(slices)
    need(1 <= n <= SLICES_MAX, 'slice count')
    # picture-level reference array (0xde690): per slice, list 0 then list 1 entries not yet present, in order
    arr = []
    for h in slices:
        if h['dependent'] or h['slice_type'] == I_SLICE: continue
        for lst in (h['list0'], h['list1']):
            for x, _ in lst:
                if not any(x is y for y in arr): arr.append(x)
    need(len(arr) <= REFS_MAX, 'more than 8 distinct references in one picture')
    nref = len(arr)
    # slot 3 (0xe8788)
    f.w32(0x10, 0); f.m[0x18] = 1; f.m[0x19] = 1; f.w16(0x1a, n)
    # lanes (one VP lane: slot 12 with tiles = WPP-split = 0)
    f.w16(0x1c, n); f.w32(0x24, WORK_BASE)
    # slot 7
    w34, w38, w3c, w40 = sps_words(sps)
    f.w32(0x34, w34); f.w32(0x38, w38); f.w32(0x3c, w3c); f.w32(0x40, w40)
    # slot 8 (0xe8bb8)
    irap = p['irap']
    cmd = 0x2db00000 | 0x40 | 0x2a0
    if out_mode: cmd |= 0x1000
    if out_mode == 1: cmd |= 0x400
    if irap or nref == 0: cmd |= 0x2000
    f.w32(0x58, cmd)
    f.w32(0x5c, 0)
    f.w32(0x60, (((W - 1) & 0xffff) | H << 16) - 0x10000)
    f.w32(0x64, 0)
    f.w32(0x68, pps_word68(sps, pps, irap))
    f.w32(0x6c, (pps['cr_qp_offset'] & 0x1f) | (pps['cb_qp_offset'] & 0x1f) << 5)
    f.w32(0x9c, 0); f.w32(0xa0, ((H - 1) << 16) | ((W - 1) & 0xffff))
    f.w32(0xa4, 0x300030)
    for i in range(FIFO_COUNT):
        f.dva(0xa8 + 4 * i, 0x210 + 4 * i, f'vp_fifo{i}')
        f.w32(0xe4 + 4 * i, (FIFO_SIZE >> 9) << 9)
    sz = sizes(sps)
    for off, hi, name in ((0x124, 0x250, 'w124'), (0x128, 0x254, 'w128'), (0x12c, 0x258, 'w12c'), (0x13c, 0x268, 'w13c')):
        f.dva(off, hi, name)
    f.dva(0x140, 0x26c, f'mv{cur}')
    if sz['w144']: f.dva(0x144, 0x270, 'w144')
    # current picture: separate header stores + reference store planes (a58 == 0 branch), DVA >> 7
    f.dva(0x150, 0x27c, f'hdr_luma{cur}', 0, 7); f.dva(0x154, 0x280, f'ref_pic{cur}', 'ref_luma_off', 7)
    f.dva(0x158, 0x284, f'hdr_chroma{cur}', 0, 7); f.dva(0x15c, 0x288, f'ref_pic{cur}', 'ref_chroma_off', 7)
    for r, x in enumerate(arr):
        f.w32(0x160 + 4 * r, ((nref - 1) & 0xf) << 28 | 0x1000000 | (0x20000 if x.lt else 0) | poc_delta_word(p['poc'] - x.poc))
        f.dva(0x180 + 4 * r, 0x28c + 4 * r, f'hdr_luma{x.slot}', 0, 7)
        f.dva(0x1a0 + 4 * r, 0x2ac + 4 * r, f'ref_pic{x.slot}', 'ref_luma_off', 7)
        f.dva(0x1c0 + 4 * r, 0x2cc + 4 * r, f'hdr_chroma{x.slot}', 0, 7)
        f.dva(0x1e0 + 4 * r, 0x2ec + 4 * r, f'ref_pic{x.slot}', 'ref_chroma_off', 7)
    if out_mode:
        f.dva(0x200, 0x30c, 'out', 'out_luma_off', 6); f.dva(0x204, 0x310, 'out', 'out_chroma_off', 6)
        ys, cs = swr_stride(W)
        f.w32(0x208, ((ys >> 6) & 0xfff) << 6); f.w32(0x20c, ((cs >> 6) & 0x1fff) << 6)
    # tile layout (no tiles): 1 x 1, column / row boundaries in CTBs
    f.w32(0x314, 0x10001); f.w16(0x318, 0); f.w16(0x31a, sps['wc']); f.w16(0x342, 0); f.w16(0x344, sps['hc'])
    f.w32(0x374, 0)                                     # no DRM
    # slice records (0xb1058)
    col_done = False; col_slot = None
    for i, h in enumerate(slices):
        s = SLICE_BASE + i * SLICE_STRIDE
        st = h['slice_type']
        col = None
        if st != I_SLICE and h['tmvp']:
            lst = h['list0'] if h['col_l0'] else h['list1']
            need(h['col_ref'] < len(lst), 'collocated_ref_idx out of range')
            cp = lst[h['col_ref']][0]
            if not cp.irap(): col = cp
        load = col is not None and not col_done
        f.w32(s + 0x04, slice_word4(h, sps, pps, load))
        if load:
            col_done = True; col_slot = col.slot
            f.dva(s + 0x150, s + 0x16c, f'mv{col.slot}', 0, 8)
        if st != I_SLICE:
            k = 0
            for lx, base in ((0, 0x2dc00000), (1, 0x2dc00100)):
                if lx == 1 and st != B_SLICE: break
                for j, (x, _) in enumerate(h['list%d' % lx]):
                    pos = next(q for q, y in enumerate(arr) if y is x)
                    f.w32(s + 8 + 4 * k, base | (j << 4 & 0xf0) | (pos & 0xf)); k += 1
            need(k <= 30, 'too many reference list entries')
        cnt, d, ws, os_ = weight_words(h, pps)
        f.w32(s + 0x80, cnt); f.w32(s + 0x84, d)
        for j, (w, o) in enumerate(zip(ws, os_)): f.w32(s + 0x88 + 4 * j, w); f.w32(s + 0xe8 + 4 * j, o)
        cr = ((h['cr_qp'] if pps['slice_chroma_qp_offsets'] else 0) + pps['cr_qp_offset']) & 0x1f
        cb = ((h['cb_qp'] if pps['slice_chroma_qp_offsets'] else 0) + pps['cb_qp_offset']) & 0x1f
        qp = (pps['init_qp_m26'] + h['qp_delta'] + 26) & 0x7f
        f.w32(s + 0x148, 0x2d900000 | cr | cb << 5 | qp << 10)
        x = 0
        if sps['sao']: x |= (h['sao_chroma'] & 1) << 6 | (h['sao_luma'] & 1) << 7   # slice +0x1aa / +0x1a9 (eiln: same)
        x |= (h['tc'] & 0xf) << 8 | (h['beta'] & 0xf) << 12
        if not h['dbf_disabled']: x |= 0x10000
        x |= (h['lf_across_slices'] & 1) << 17
        x |= 0x40000 if not pps['tiles'] else (pps['lf_across_tiles'] & 1) << 18
        if sps['pcm'] and not sps['pcm_lf_disabled']: x |= 0x80000
        f.w32(s + 0x14c, 0x2da00000 | x)
        f.patches.append((s + 0x154, 'bitstream', f'slice{i}_off', 0x3ffffffffff, 32, 0x3ff, 4))
        f.patches.append((s + 0x158, 'bitstream', f'slice{i}_off', M32, 0, M32, 4))
        f.w32(s + 0x15c, h['data_size'])
        a = h['address']
        f.w32(s + 0x160, 0x1000000 | ((a // sps['wc']) & 0xfff) << 12 | (a % sps['wc']) & 0xfff)
        f.w32(s + 0x164, 0); f.w32(s + 0x168, 0)
    # work units (0xec380, one lane, one unit per slice segment)
    end_ctb = sps['wc'] * sps['hc'] - 1
    indep = 0
    for j, h in enumerate(slices):
        u = WORK_BASE + j * WORK_STRIDE
        if not h['dependent']: indep = h['address']
        fl = 0x10f if j == 0 else (2 if h['dependent'] else 0x102)
        f.w16(u + 4, j); f.w16(u + 6, 0); f.w16(u + 8, j); f.w16(u + 0xa, h['address'] // sps['wc']); f.w16(u + 0xc, 0)
        f.w16(u + 0xe, fl)
        if j + 1 < n:
            f.w16(u + 0x10, 2 if slices[j + 1]['dependent'] else 0x102); f.w16(u + 0x12, 4)
        else:
            f.w32(u + 0x10, 0xe000f)
        f.patches.append((u + 0x16, 'bitstream', f'slice{j}_off', 0x3ffffffffff, 32, M32, 2))
        f.patches.append((u + 0x18, 'bitstream', f'slice{j}_off', M32, 0, M32, 4))
        f.w32(u + 0x1c, h['data_size'])
        f.w32(u + 0x20, h['address']); f.w32(u + 0x24, indep)
        f.w32(u + 0x2c, end_ctb)
    f.refs = [x.slot for x in arr]
    f.ref_pocs = [x.poc for x in arr]
    f.col = col_slot
    f.nslices = n
    return f

def pic_bitstream(p):
    """The bitstream buffer of one picture: 00 00 01 + NAL per slice segment; {'slice<i>_off': offset of slice_segment_data}."""
    bs, offs = bytearray(), {}
    for i, h in enumerate(p['slices']):
        bs += b'\x00\x00\x01'
        offs['slice%d_off' % i] = len(bs) + h['data_start']
        bs += h['nal']
    return bytes(bs), offs

def head_size(nslices): return (SLICE_BASE + nslices * SLICE_STRIDE + 7) & ~7

# ---------------------------------------------------------------- kernel side
def kernel_pio(f, slot=0):
    """CAvdApCommHibiscus::ConfigurePioHdrHevc (kext <kext address>)"""
    b = (slot & 0x3f) * 0x188c
    cnt = [f.r16(0x1c + 2 * i) for i in range(4)]
    nl = sum(1 for c in cnt if c); first = next(i for i, c in enumerate(cnt) if c)
    f.w32(0, ((b + 0x270fc) & 0x3fffc) | 0x3700001)
    f.w32(0x378, 0x3df0445); f.w32(0x75c, 0x3df0445)
    rec = ((b + 0x27474) & 0x3fffc) | 0x1680001
    for i in range(max(f.r16(0x1a), 1)): f.w32(SLICE_BASE + i * SLICE_STRIDE, rec)
    per = WORK_LANE // nl
    wu = ((b + 0x27ba4) & 0x3fffc) | 0x280001
    for lane in range(first, first + nl):
        for j in range(cnt[lane]): f.w32(WORK_BASE + WORK_STRIDE * (per * (lane - first) + j), wu)
    for lane in (0, 1):
        for j in range(cnt[lane]): f.w32(f.r32(0x24 + 4 * lane) + WORK_STRIDE * j, f.r32(WORK_BASE))
    f.w32(0xb40, 0xdf1c29); f.w32(0xc24, 0x131d09)

def validate(f):
    """validateHevcFields (kext <kext address>) + the codec word; None = ok"""
    if f.r32(4) != 0: return 'codec word fp[4] must be 0 (HEVC)'
    if f.r16(0x1a) >= 0x259: return 'numSlices'
    cnt = [f.r16(0x1c + 2 * i) for i in range(4)]
    for i in range(4):
        o = f.r32(0x24 + 4 * i)
        if o + cnt[i] * 0x30 > 0x66abc or (cnt[i] and o < 0x36abc): return 'workOffset %d' % i
        if cnt[i] > 0x1000: return 'numWorks %d' % i
    nl = sum(1 for c in cnt if c)
    if nl == 0: return 'no numWorks'
    first = next(i for i, c in enumerate(cnt) if c)
    for i in range(first, first + nl):
        if cnt[i] > 0x1000 // nl: return 'numWorks per VP'
    if nl > 1 and f.r32(0x24 + 4 * (min(first, 2) + 1)) < f.r32(0x24 + 4 * first): return 'workOffset order'
    return None

def m3_command(f, fp_dva, seq, client=0):
    """24-word decode command: AVDDecodeOneFrame words 0..2 + PrepareM3DecodeCommandHevc (kext <kext address>), record base R = word 0"""
    w = [0] * 24
    slot = (seq & 0x3f) * 0x188c
    cnt = [f.r16(0x1c + 2 * i) for i in range(4)]
    nl = sum(1 for c in cnt if c); first = next(i for i, c in enumerate(cnt) if c)
    wo_off = f.r32(0x24 + 4 * first); wo = fp_dva + wo_off
    x = f.r32(0x374)
    w[0] = client << 22 | (f.r32(4) & 0xf) << 10 | 1
    w[1] = (((fp_dva >> 26) & 0xffc0) | (seq & 0x3f)) << 16
    w[2] = fp_dva & M32
    w[4] = (f.m[0x18] & 1) | (f.m[0x19] & 1) << 1 | (x & 0x7f) << 2 | f.r16(0x1a) << 16
    w[5] = cnt[0] | cnt[1] << 16
    w[6] = cnt[2] | cnt[3] << 16
    w[7] = slot + 0x109712c
    w[8] = (fp_dva + 0x378) & M32
    w[9] = slot + 0x1097150
    w[10] = (fp_dva + 0x75c) & M32
    w[11] = (fp_dva + 0xc3c) & M32
    w[12] = wo & M32
    w[13] = (f.r32(0x24 + 4 * (first + 1)) - wo_off) & M32 if nl >= 2 else 0
    w[14] = slot + 0x10971a0
    w[15] = slot + 0x109740c
    w[16] = slot + 0x1097468
    w[17] = (fp_dva + 0xb40) & M32
    w[18] = (fp_dva + 0xc24) & M32
    v = ((fp_dva + 0x378) >> 22 & 0xffc00) | ((fp_dva + 0x75c) & 0x3ff00000000) | (((fp_dva + 0xc3c) << 10) & 0xffc0000000000) | ((wo >> 32) & 0x3ff) << 52
    w[19] = v & M32; w[20] = v >> 32
    v = (((fp_dva + 0xc24) << 10) & 0xffc0000000000) | ((fp_dva + 0xb40) & 0x3ff00000000)
    w[21] = v & M32; w[22] = v >> 32
    return w

def apply_patch(field, dva, addend, mask, shift, bf, size):
    """AppleAVDCommandPatcher::patchCommand (kext <kext address>)"""
    ffs = (bf & -bf).bit_length()
    v = (((dva + addend) & mask) >> shift) << (ffs - 1)
    m = bf & (M32 if size == 4 else 0xffff)
    return (field & ~m | v & m) & (M32 if size == 4 else 0xffff)

def decode(data, limit=None):
    """[(picture dict, FP)] in decoding order"""
    out = []
    for p in Seq(data).pictures():
        out.append((p, build_pic(p)))
        if limit and len(out) >= limit: break
    return out

# ---------------------------------------------------------------- self-check
def selftest():
    ok = [0]
    def chk(c, what):
        if not c: raise SystemExit('FAIL ' + what)
        ok[0] += 1
    # patch arithmetic (42-bit split, 2-byte work-unit high word)
    chk(apply_patch(0, 0x3f9_12345680, 0, M32, 8, 0xffffff00, 4) == 0x12345600, 'lo8')
    chk(apply_patch(0, 0x3f9_12345680, 0, 0x3ffffffffff, 32, 0x3ff, 4) == 0x3f9, 'hi')
    chk(apply_patch(0xdead, 0x3f9_12345680, 4, 0x3ffffffffff, 32, M32, 2) == 0x3f9, 'hi16')
    chk(poc_delta_word(-1) == 0x1ffff and poc_delta_word(0x9000) == 0x8000 and poc_delta_word(-0x9000) == 0x18000, 'poc delta clamp')
    # sps words for a 320x240 CTB64 stream
    sps = {'width': 320, 'height': 240, 'amp': 1, 'max_th_intra': 1, 'max_th_inter': 1, 'log2_min_tb_m2': 0, 'log2_diff_tb': 3,
           'log2_min_cb_m3': 0, 'log2_diff_cb': 3, 'bit_depth_chroma_minus8': 0, 'bit_depth_luma_minus8': 0, 'separate_colour_plane': 0,
           'chroma_format_idc': 1, 'pcm': 0, 'strong_intra': 1}
    w34, w38, w3c, w40 = sps_words(sps)
    chk(w34 == (29 << 16 | 39), 'fp 0x34')
    chk(w38 == (1 | 1 << 1 | 1 << 4 | 3 << 7 | 0 << 9 | 3 << 11 | 1 << 24), 'fp 0x38')
    chk(w3c == 0 and w40 == 0x208, 'fp 0x3c / 0x40')
    # kernel PIO + command on a 3-slice fp
    f = FP(); f.w16(0x1a, 3); f.w16(0x1c, 3); f.w32(0x24, WORK_BASE); f.m[0x18] = f.m[0x19] = 1
    kernel_pio(f, 5)
    b = 5 * 0x188c
    chk(f.r32(0) == ((b + 0x270fc) & 0x3fffc) | 0x3700001, 'pio 0')
    chk(f.r32(SLICE_BASE + 2 * SLICE_STRIDE) == ((b + 0x27474) & 0x3fffc) | 0x1680001, 'pio slice 2')
    chk(f.r32(WORK_BASE + 2 * WORK_STRIDE) == ((b + 0x27ba4) & 0x3fffc) | 0x280001, 'pio wu 2')
    chk(validate(f) is None, 'validate ok')
    g = FP(); g.w16(0x1a, 1); chk(validate(g) == 'no numWorks', 'validate refuses no work')
    w = m3_command(f, 0x1_2345_6000, 5)
    chk(w[0] == 1 and w[2] == 0x23456000 and w[4] == 0x30003 and w[5] == 3 and w[12] == 0x23456000 + WORK_BASE, 'cmd words')
    chk(w[19] == ((0x1_2345_6000 + 0x378) >> 32) << 10 and w[20] == (1 | 1 << 10 | 1 << 20) and w[22] == (1 | 1 << 10), 'cmd high words')
    # bitstream round trip with real streams when given
    print('selftest: %d PASS' % ok[0])

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('stream', nargs='?')
    ap.add_argument('--selftest', action='store_true')
    ap.add_argument('--frames', type=int)
    a = ap.parse_args()
    if a.selftest: return selftest()
    data = open(a.stream, 'rb').read()
    for p, f in decode(data, a.frames):
        types = ''.join('BPI'[h['slice_type']] for h in p['slices'])
        print('pic %3d poc %4d nal %2d slot %2d slices %s refs %s pocs %s col %s patches %d' % (
            p['idx'], p['poc'], p['nal_type'], p['cur_slot'], types, f.refs, f.ref_pocs, f.col, len(f.patches)))

if __name__ == '__main__':
    main()
