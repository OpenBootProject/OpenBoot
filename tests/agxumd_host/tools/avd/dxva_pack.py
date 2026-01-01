#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""dxva_pack.py <stream> <outdir> [--frames N] [--a4job DIR] [--synth NAME]

The host oracle of AVD-WDDM.md B2: decodes an Annex-B H.264 stream with h264_fp.Seq (POC, marking, DPB slots) and writes, per picture in decoding order,
what Chromium's D3D11H264Accelerator / D3D12 decoder hand the D3D12 video DDI, plus what h264_fp.build_pic makes of that picture:

  fNNN/pp.bin       DXVA_PicParams_H264 (1040 bytes, dxva.h pack 1), filled as Chromium fills it: CurrPic / RefFrameList = surface indices
                    (the RefFrameList entries in surface order, not in decoding order), FieldOrderCnt top = bottom = POC, FrameNumList = FrameNum or
                    LongTermFrameIdx, UsedForReferenceFlags 3 per frame, the SPS / PPS fields
  fNNN/qm.bin       DXVA_Qmatrix_H264, flat 16
  fNNN/sl.bin       DXVA_Slice_H264_Short[n]
  fNNN/bs.bin       the bitstream buffer: even pictures as h264_fp.pic_bitstream (00 00 00 01 + NAL, contiguous), odd pictures as Chromium's D3D12 tier-2
                    layout (first slice at 128, 00 00 01 + NAL, each next slice 16-aligned, zero padding)
  fNNN/frame.txt    'out <surface>', 'nsurf <n>', 'slots <K>', 'slot <h264_fp DPB slot>', 'dim W H'
  fNNN/fp.bin       h264_fp's fp sections: [0, 0x918 + n * 0x3bc) then [0xd2a08, + n * 0x2c) (everything else of the fp is checked to be zero here)
  fNNN/patches.tsv  h264_fp's patches in order: fp_off buffer addend(numeric) mask shift bitfield size

--a4job DIR: before writing, checks h264_fp + kernel_pio(slot 0) + fp[4] = 1 against DIR/fNNN/fp.bin (the hardware-proven A4-002 jobs) byte for byte
             and prints 'A4 <dir>: k/k fp.bin identical'; any difference is an error.
--synth NAME: the stream comes from h264_fp's synthetic generators (garbage slice data: fp only): 'mods' (MMCO 1, list modification, sliding window),
             'cavlc' (CAVLC I/P with non-byte-aligned slice data), 'slices' (one picture of 3 slices, first_mb 0/37/74)."""
import argparse, os, struct, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import h264_fp as H

PP_FMT = '<HHBBHBBHI16B2i32ibbbBbBBB16HIHHBBBBBBBBBBBBH810s'
assert struct.calcsize(PP_FMT) == 1040


def synth(name):
    if name == 'mods':
        d = H.synth(w_mb=11, h_mb=9, max_refs=3)
        d += H.synth_p(1, 2) + H.synth_p(2, 4) + H.synth_p(3, 6, nref=3) + H.synth_p(4, 8, nref=3, mods=[(0, 2)], mmco=[{'op': 1, 'diff': 3}]) + H.synth_p(5, 10)
        d += H.synth_p(6, 12, ref=False) + H.synth_p(6, 14) + H.synth_p(7, 16, nref=2, mods=[(0, 1)])
        return d
    if name == 'cavlc':
        # CAVLC (pps entropy 0): the slice data starts inside a byte (bit offset in slice +0x39c)
        d = H.synth(w_mb=20, h_mb=12, cabac=0, qp_delta=2, max_refs=2)
        return d + H.synth_p(1, 2) + H.synth_p(2, 4, nref=2) + H.synth_p(3, 6, ref=False)
    if name == 'slices':
        a = H.synth(w_mb=37, h_mb=3, max_refs=1)
        # two more IDR slices of the same picture (first_mb 37 and 74), as separate NALs after the first one
        b = H.synth(w_mb=37, h_mb=3, first_mb=37, max_refs=1)
        c = H.synth(w_mb=37, h_mb=3, first_mb=74, max_refs=1)
        nal = lambda s: s[s.rfind(b'\x00\x00\x00\x01\x65'):]
        return a + nal(b) + nal(c)
    raise SystemExit('unknown synthetic stream ' + name)


def pp_bytes(p, surf_of, out_surf):
    sps, pps = p['sps'], p['pps']
    intra = all(h['slice_type'] == 2 for h in p['slices'])
    bits = (1 << 4) | ((1 if p['nal_ref_idc'] else 0) << 6) | (pps['weighted_pred'] << 8) | (pps['weighted_bipred_idc'] << 9) | (1 << 11) | (1 << 12) | \
           (pps['transform_8x8_mode'] << 13) | ((1 if intra else 0) << 15)
    dpb = sorted(p['dpb'], key=lambda e: surf_of[e[5]])          # RefFrameList in surface order
    rfl, foc, fnl, used = [0xff] * 16, [0] * 32, [0] * 16, 0
    for i, (slot, poc, lt, fn, lt_idx, order) in enumerate(dpb):
        rfl[i] = surf_of[order] | (lt << 7)
        foc[2 * i] = foc[2 * i + 1] = poc
        fnl[i] = lt_idx if lt else fn
        used |= 3 << (2 * i)
    args = [sps['wmb'] - 1, sps['hmb'] - 1, out_surf, sps['max_num_ref_frames'], bits, sps['bit_depth_luma_minus8'], sps['bit_depth_chroma_minus8'], 0,
            p['order'] + 1] + rfl + [p['poc'], p['poc']] + foc + [0, pps['chroma_qp_index_offset'], pps['second_chroma_qp_index_offset'], 1,
            pps['pic_init_qp_minus26'], pps['num_ref_idx_l0_default'] - 1, pps['num_ref_idx_l1_default'] - 1, 0] + fnl + \
           [used, 0, p['frame_num'], sps['log2_max_frame_num'] - 4, sps['poc_type'], sps.get('log2_max_poc_lsb', 4) - 4, 0, sps['direct_8x8_inference'],
            pps['entropy_coding_mode'], pps['bottom_field_pic_order'], 0, 0, pps['deblocking_filter_control_present'], pps['redundant_pic_cnt_present'], 0, 0,
            b'\x00' * 810]
    return struct.pack(PP_FMT, *args)


def bitstream(p, chromium):
    if not chromium:
        return H.pic_bitstream(p)
    bs, offs, slc = bytearray(b'\x00' * 128), {}, []
    for i, h in enumerate(p['slices']):
        if i:
            bs += b'\x00' * ((-len(bs)) % 16)
        slc.append(len(bs))
        bs += b'\x00\x00\x01'
        offs['slice%d_off' % i] = len(bs) + h['data_start']
        bs += h['nal']
    return bytes(bs), offs, slc


def main():
    a = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    a.add_argument('stream'); a.add_argument('outdir'); a.add_argument('--frames', type=int, default=0); a.add_argument('--a4job'); a.add_argument('--synth')
    o = a.parse_args()
    data = synth(o.synth) if o.synth else open(o.stream, 'rb').read()
    pics = list(H.Seq(data).pictures())
    if o.frames: pics = pics[:o.frames]
    K = pics[0]['nslots']
    nsurf = K + 3
    os.makedirs(o.outdir, exist_ok=True)
    surf_of, last, a4_same = {}, nsurf - 1, 0
    for p in pics:
        held = {surf_of[e[5]] for e in p['dpb']}
        s = (last + 1) % nsurf
        while s in held: s = (s + 1) % nsurf
        surf_of[p['order']] = last = s
        f = H.build_seq_pic(p, 2)
        n = len(p['slices'])
        head_end, wu_end = H.SLICE_BASE + n * H.SLICE_STRIDE, H.WORK_BASE + n * H.WORK_STRIDE
        if any(f.m[head_end:H.WORK_BASE]) or any(f.m[wu_end:]):
            raise SystemExit('frame %d: h264_fp wrote outside the copied sections' % p['order'])
        if o.a4job:
            g = H.build_seq_pic(p, 2); H.kernel_pio(g, 0); g.w32(4, 1)
            ref = open(os.path.join(o.a4job, 'f%03d' % p['order'], 'fp.bin'), 'rb').read()
            if bytes(g.m) != ref: raise SystemExit('A4 %s frame %d: fp.bin differs' % (o.a4job, p['order']))
            a4_same += 1
        chromium = p['order'] & 1
        if chromium:
            bs, offs, starts = bitstream(p, True)
        else:
            bs, offs = bitstream(p, False)
            starts, pos = [], 0
            for h in p['slices']:
                starts.append(pos); pos += 4 + len(h['nal'])
        sl = b''.join(struct.pack('<IIH', st, 3 + (0 if chromium else 1) + len(h['nal']), 0) for st, h in zip(starts, p['slices']))
        jd = os.path.join(o.outdir, 'f%03d' % p['order'])
        os.makedirs(jd, exist_ok=True)
        open(os.path.join(jd, 'pp.bin'), 'wb').write(pp_bytes(p, surf_of, s))
        open(os.path.join(jd, 'qm.bin'), 'wb').write(b'\x10' * 224)
        open(os.path.join(jd, 'sl.bin'), 'wb').write(sl)
        open(os.path.join(jd, 'bs.bin'), 'wb').write(bs)
        open(os.path.join(jd, 'fp.bin'), 'wb').write(bytes(f.m[:head_end]) + bytes(f.m[H.WORK_BASE:wu_end]))
        ys, cs = H.swr_stride(p['sps']['wmb'] * 16, 0, 0, 2, 2)
        st_, coff, _ = H.ref_layout(p['sps'])
        names = dict(offs, ref_luma_off=0, ref_chroma_off=coff, out_luma_off=0, out_chroma_off=ys * ((p['sps']['hmb'] * 16 + 31) & ~31))
        with open(os.path.join(jd, 'patches.tsv'), 'w') as w:
            for off, buf, add, mask, shift, bf, size in f.patches:
                add = names[add] if isinstance(add, str) else add
                w.write('0x%x\t%s\t0x%x\t0x%x\t%d\t0x%x\t%d\n' % (off, buf, add, mask, shift, bf, size))
        ref_md5 = '-'
        if o.a4job:   # the PyAV reference of the A4 job (cropped NV12 md5) for vdec12's per-frame verdict
            ref_md5 = open(os.path.join(o.a4job, 'f%03d' % p['order'], 'ref.md5')).read().split()[0]
        open(os.path.join(jd, 'frame.txt'), 'w').write('out %d\nnsurf %d\nslots %d\nslot %d\ndim %d %d\ntypes %s\nref_md5 %s\n' % (
            s, nsurf, K, p['cur_slot'], p['sps']['wmb'] * 16, p['sps']['hmb'] * 16, p['types'], ref_md5))
    open(os.path.join(o.outdir, 'frames.txt'), 'w').write('%d\n' % len(pics))
    print('%s: %d pictures, %d slots, %d surfaces%s' % (o.synth or os.path.basename(o.stream), len(pics), K, nsurf,
                                                         (', A4 %s: %d/%d fp.bin identical' % (os.path.basename(o.a4job), a4_same, len(pics))) if o.a4job else ''))


if __name__ == '__main__':
    main()
