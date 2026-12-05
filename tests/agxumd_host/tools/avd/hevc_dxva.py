#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""hevc_dxva.py <stream.hevc> <out.frames> [--frames N]

The host oracle of the HEVC translator (win/gpu/agxumd/agxumd_avd_hevc.[ch]): decodes an Annex-B HEVC stream with hevc_fp.Seq (POC, RPS, DPB, slots) and writes, per picture in decoding
order, what a D3D11 / D3D12 HEVC caller (Chromium, ffmpeg dxva2) hands the video DDI, plus what hevc_fp.build_pic makes of that picture. hevc_fp.py is used unchanged; everything
DXVA-specific is wrapped here.

Container: "HEVD", u32 frame count, then per frame ten blobs (u32 length + bytes):
  pp       DXVA_PicParams_HEVC (232 bytes, dxva.h pack 1): CurrPic / RefPicList = surface indices (the DPB pictures in DPB order, AssociatedFlag = long-term), PicOrderCntValList,
           RefPicSetStCurrBefore / After / LtCurr = indices into RefPicList (0xff padded), IrapPicFlag / IdrPicFlag / IntraPicFlag, wNumBitsForShortTermRPSInSlice = the slice's st_bits,
           ucNumDeltaPocsOfRefRpsIdx re-derived from the slice header, SPS / PPS fields from hevc_fp's parsed parameter sets
  sl       DXVA_Slice_HEVC_Short[n] (10 bytes each, location / bytes include the start code)
  bs       the bitstream buffer: even pictures 00 00 00 01 + NAL contiguous; odd pictures as Chromium's D3D12 layout (first slice at 128, 00 00 01 + NAL, each next slice 16-aligned,
           zero padding, trailing zeros after the last slice)
  head     hevc_fp's fp [0, SLICE_BASE + n * SLICE_STRIDE) (the PIO header words stay 0: the KMD writes them)
  wu       hevc_fp's fp [WORK_BASE, + n * WORK_STRIDE)
  rhead    head after hevc_fp.apply_patch of every patch row with the fake addresses below
  rwu      the same for the work units
  map      128 x (slot u8, irap u8): the caller's knowledge of each DXVA surface index (slot 0xff = unknown)
  sizes    15 x u32: hevc_fp.sizes (w124 w128 w12c w13c w144 mv hdr_luma hdr_chroma), ref_layout (stride, chroma off, total), out_layout (stride y, stride c, chroma off, total)
  tsv      one row per patch: fp_off, buffer name, addend name, mask, shift, bitfield, size
  meta     text: 'n <slices>'
Fake addresses of the resolved check: va(buffer kind, idx) = (kind * 16 + idx + 1) * 0x100400100, kind = the avd_hevc_buf enum order; addends: ref_luma_off 0, ref_chroma_off =
ref_layout chroma offset, out_luma_off 0, out_chroma_off = out_layout chroma offset, slice<i>_off = offset of slice i's slice_segment_data in the bitstream buffer."""
import argparse, os, re, struct, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import hevc_fp as H

PP_FMT = '<HHHBBBBBBBBBBBBbBHHIIbbBB19H21HBbbBi15BB15i8B8B8BHHI'
assert struct.calcsize(PP_FMT) == 232
KINDS = ['vp_fifo', 'w124', 'w128', 'w12c', 'w13c', 'w144', 'mv', 'hdr_luma', 'hdr_chroma', 'ref_pic', 'out', 'bitstream']
NSURF = 24


def fake_va(name):
    if name in KINDS: return (KINDS.index(name) * 16 + 1) * 0x100400100
    base = name.rstrip('0123456789')
    return (KINDS.index(base) * 16 + int(name[len(base):]) + 1) * 0x100400100


def num_delta_pocs(h, sps):
    """ucNumDeltaPocsOfRefRpsIdx: NumDeltaPocs of the RPS an inter-predicted slice RPS refers to (0 when the RPS is not coded in the slice or not predicted)"""
    if not h.get('st_bits'): return 0
    r, _ = H.rbsp_map(h['nal'])
    b = H.Bits(r)
    b.u(1)
    if H.NAL_BLA_W_LP <= h['nal_type'] <= 23: b.u(1)
    b.ue()
    if not h['first']: raise SystemExit('first slice of a picture is not the first segment')
    for _ in range(h['pps']['extra_bits']): b.u(1)
    b.ue()
    if h['pps']['output_flag_present']: b.u(1)
    b.u(sps['log2_max_poc_lsb'])
    if b.u(1): return 0
    n = len(sps['st_rps'])
    if n == 0 or not b.u(1): return 0
    delta_idx = b.ue() + 1
    ref = sps['st_rps'][n - delta_idx]
    return len(ref['neg']) + len(ref['pos'])


def pp_bytes(p, s, ents, surf, cur_surf):
    sps, pps, sl = p['sps'], p['pps'], p['slices']
    bits = lambda *fv: sum((v & ((1 << n) - 1)) << lo for lo, n, v in fv)
    fmt = bits((0, 2, sps['chroma_format_idc']), (2, 1, sps['separate_colour_plane']), (3, 3, sps['bit_depth_luma_minus8']), (6, 3, sps['bit_depth_chroma_minus8']),
               (9, 4, sps['log2_max_poc_lsb'] - 4))
    coding = bits((0, 1, sps['scaling_list_enabled']), (1, 1, sps['amp']), (2, 1, sps['sao']), (3, 1, sps['pcm']), (4, 4, sps['pcm_bd_luma_m1']), (8, 4, sps['pcm_bd_chroma_m1']),
                  (12, 2, sps['log2_min_pcm_m3']), (14, 2, sps['log2_diff_pcm']), (16, 1, sps['pcm_lf_disabled']), (17, 1, sps['long_term_refs']), (18, 1, sps['tmvp']),
                  (19, 1, sps['strong_intra']), (20, 1, pps['dependent_slices']), (21, 1, pps['output_flag_present']), (22, 3, pps['extra_bits']), (25, 1, pps['sdh']),
                  (26, 1, pps['cabac_init_present']))
    idr = p['nal_type'] in (H.NAL_IDR_W_RADL, H.NAL_IDR_N_LP)
    setting = bits((0, 1, pps['cip']), (1, 1, pps['transform_skip']), (2, 1, pps['cu_qp_delta']), (3, 1, pps['slice_chroma_qp_offsets']), (4, 1, pps['weighted_pred']),
                   (5, 1, pps['weighted_bipred']), (6, 1, pps['transquant_bypass']), (7, 1, pps['tiles']), (8, 1, pps['wpp']), (9, 1, 1), (10, 1, pps['lf_across_tiles']),
                   (11, 1, pps['lf_across_slices']), (12, 1, pps['dbf_override_enabled']), (13, 1, pps['dbf_disabled']), (14, 1, pps['lists_mod']),
                   (15, 1, pps['slice_hdr_ext']), (16, 1, 1 if p['irap'] else 0), (17, 1, 1 if idr else 0), (18, 1, 1 if all(h['slice_type'] == H.I_SLICE for h in sl) else 0))
    # wNumBitsForShortTermRPSInSlice: the coded size of the explicit RPS (identical in every slice that codes one)
    st_bits = {h['st_bits'] for h in sl if not h['dependent'] and h['st_bits']}
    if len(st_bits) > 1: raise SystemExit('slices of one picture code different explicit RPS sizes: not expressible in DXVA')
    st_bits = st_bits.pop() if st_bits else 0
    ndp = 0
    for h in sl:
        if not h['dependent'] and h['st_bits']: ndp = num_delta_pocs(h, sps) if h['first'] else ndp
    rfl, pocl = [0xff] * 15, [0] * 15
    for i, x in enumerate(ents):
        rfl[i] = surf[id(x)] | (0x80 if x.lt else 0)
        pocl[i] = x.poc
    rps = s._rps(sl[0], p['poc'])
    def idx(lst):
        o = [ents.index(x) for x in lst]
        return o + [0xff] * (8 - len(o))
    args = [sps['width'] >> sps['min_cb_log2'], sps['height'] >> sps['min_cb_log2'], fmt, cur_surf, sps['max_dec_pic_buffering'][-1] - 1,
            sps['log2_min_cb_m3'], sps['log2_diff_cb'], sps['log2_min_tb_m2'], sps['log2_diff_tb'], sps['max_th_inter'], sps['max_th_intra'],
            len(sps['st_rps']), len(sps['lt_sps']), pps['num_ref_l0_def'] - 1, pps['num_ref_l1_def'] - 1, pps['init_qp_m26'], ndp, st_bits, 0, coding, setting,
            pps['cb_qp_offset'], pps['cr_qp_offset'], 0, 0] + [0] * 19 + [0] * 21 + \
           [pps['diff_cu_qp_delta_depth'] if pps['cu_qp_delta'] else 0, pps['beta'], pps['tc'], pps['log2_pml_m2'], p['poc']] + rfl + [0] + pocl + \
           idx(rps[0]) + idx(rps[1]) + idx(rps[2]) + [0, 0, p['idx']]
    return struct.pack(PP_FMT, *args)


def layout(p, odd):
    nals = [h['nal'] for h in p['slices']]
    if not odd:
        bs, locs, offs = bytearray(), [], []
        for n in nals:
            locs.append((len(bs), 4 + len(n))); bs += b'\x00\x00\x00\x01'; offs.append(len(bs)); bs += n
        return bytes(bs), locs, offs
    bs, locs, offs = bytearray(b'\x00' * 128), [], []
    for i, n in enumerate(nals):
        if i: bs += b'\x00' * ((-len(bs)) % 16)
        locs.append((len(bs), 3 + len(n))); bs += b'\x00\x00\x01'; offs.append(len(bs)); bs += n
    bs += b'\x00' * 5
    return bytes(bs), locs, offs


def main():
    a = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    a.add_argument('stream'); a.add_argument('out'); a.add_argument('--frames', type=int, default=0)
    o = a.parse_args()
    data = open(o.stream, 'rb').read()
    s = H.Seq(data)
    surf, last = {}, NSURF - 1
    out = bytearray(b'HEVD\0\0\0\0')
    nfr = nrows = 0
    for p in s.pictures():
        ents = [x for x in s.dpb if x is not p['pic']]
        if len(ents) > 15: raise SystemExit('DPB of %d pictures: not expressible in RefPicList[15]' % len(ents))
        held = {surf[id(x)] for x in ents}
        c = (last + 1) % NSURF
        while c in held: c = (c + 1) % NSURF
        surf[id(p['pic'])] = last = c
        f = H.build_pic(p)
        n = len(p['slices'])
        head_end, wu_end = H.SLICE_BASE + n * H.SLICE_STRIDE, H.WORK_BASE + n * H.WORK_STRIDE
        if any(f.m[head_end:H.WORK_BASE]) or any(f.m[wu_end:]): raise SystemExit('pic %d: hevc_fp wrote outside the copied sections' % p['idx'])
        bs, locs, offs = layout(p, p['idx'] & 1)
        sl = b''.join(struct.pack('<IIH', l, b, 0) for l, b in locs)
        # expected patch rows + the resolved fp
        ys, cs = H.swr_stride(p['sps']['width'])
        st_, coff, _ = H.ref_layout(p['sps'])
        names = dict(ref_luma_off=0, ref_chroma_off=coff, out_luma_off=0, out_chroma_off=ys * p['sps']['height'])
        for i, h in enumerate(p['slices']): names['slice%d_off' % i] = offs[i] + h['data_start']
        g = bytearray(f.m)
        rows = []
        for off, buf, add, mask, shift, bf, size in f.patches:
            if isinstance(add, str): an = add; addv = names[add]
            else: an = '0'; addv = add; assert add == 0
            rows.append('0x%x\t%s\t%s\t0x%x\t%d\t0x%x\t%d' % (off, buf, an, mask, shift, bf, size))
            fld = struct.unpack_from('<I' if size == 4 else '<H', g, off)[0]
            struct.pack_into('<I' if size == 4 else '<H', g, off, H.apply_patch(fld, fake_va(buf), addv, mask, shift, bf, size))
        smap = bytearray(b'\xff\x00' * 128)
        for x in ents: smap[2 * surf[id(x)]:2 * surf[id(x)] + 2] = bytes((x.slot, 1 if x.irap() else 0))
        smap[2 * c:2 * c + 2] = bytes((p['cur_slot'], 1 if p['irap'] else 0))
        sz = H.sizes(p['sps'])
        ol = H.out_layout(p['sps'])
        sizes = struct.pack('<15I', sz['w124'], sz['w128'], sz['w12c'], sz['w13c'], sz['w144'], sz['mv[pic]'], sz['hdr_luma[pic]'], sz['hdr_chroma[pic]'],
                            st_, coff, H.ref_layout(p['sps'])[2], ol[0], H.swr_stride(p['sps']['width'])[1], ol[1], ol[2])
        for blob in (pp_bytes(p, s, ents, surf, c), sl, bs, bytes(f.m[:head_end]), bytes(f.m[H.WORK_BASE:wu_end]), bytes(g[:head_end]), bytes(g[H.WORK_BASE:wu_end]),
                     bytes(smap), sizes, ('\n'.join(rows) + '\n').encode(), ('n %d\n' % n).encode()):
            out += struct.pack('<I', len(blob)) + blob
        nfr += 1; nrows += len(rows)
        if o.frames and nfr >= o.frames: break
    out[4:8] = struct.pack('<I', nfr)
    open(o.out, 'wb').write(bytes(out))
    print('%s: %d pictures, %d patch rows' % (os.path.basename(o.stream), nfr, nrows))


if __name__ == '__main__':
    main()
