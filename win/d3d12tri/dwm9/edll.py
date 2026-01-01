# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# edll.py IN.ll OUT.ll EDIT : one-element edit of dwm's pass-9 pixel module text (P9HANG.md round 6), applied to the fixll.py output; instruction lines are not renumbered: an edited
# value keeps its defining line (dead, removed by the compiler), only its uses are replaced by a constant.
#   nc : no cb[0] load: the coordinate scale cb[0].yz (%8, %9 = 2, 1 in dwm's words) becomes the literals 2.0 / 1.0000001 (float 0x3f800001: 1.0 exactly would let the compiler fold
#        (in1.y - 0.5) * 1 - (in1.y - 0.5) to 0 and drop a varying); 8 device loads left, as p9_kx8, all 6 varying components kept
#   nv : no TEXCOORD1 (dwm's in1 = the quad corner): %3 / %4 become 0.75 (in1.xy unused: 4 interpolated components, the VS exports 4)
#   lit: every cbufferLoadLegacy value (cb[0].yz and the 8 taps, cb[2..9]) becomes the literal float of p9_dwm's 256-byte constant buffer (scenes_def.h p9_mix, pair 1): no device load is left, the
#        loads and the CBV handle stay as dead text. cb[0].z (1.0) is 0x3f800001 as in nc, so that (in1.y - 0.5) * 1 - (in1.y - 0.5) is not folded to 0
#   ref: no edit (round-trip control: must compile to dwm9_ps' code byte for byte)
import sys
s = open(sys.argv[1]).read(); e = sys.argv[3]
def sub(old, new):
    global s
    n = s.count(old)
    if n != 1: sys.exit('edll: %r occurs %d times' % (old, n))
    s = s.replace(old, new)
if e == 'nc':
    sub('float %5, float %8, float %10)', 'float %5, float 2.000000e+00, float %10)')
    sub('float %6, float %9, float %11)', 'float %6, float 0x3FF0000020000000, float %11)')
elif e == 'nv':
    sub('%5 = fadd float %3, -5.000000e-01', '%5 = fadd float 7.500000e-01, -5.000000e-01')
    sub('%6 = fadd float %4, -5.000000e-01', '%6 = fadd float 7.500000e-01, -5.000000e-01')
elif e == 'lit':
    import re, struct
    f32 = lambda w: struct.unpack('<f', struct.pack('<I', w))[0]
    cb = [0] * 64
    for k, w in enumerate([8, 0x40000000, 0x3f800000, 0, 0xe474c927, 0xca, 0xe474d285, 0xca, 0x3f29ef85, 0, 0x3dc52a77, 0]): cb[k] = w
    for i, (x, z) in enumerate([(2.49, 0.085), (4.48, 0.072), (6.47, 0.058), (8.46, 0.044), (10.45, 0.031), (12.44, 0.020), (14.43, 0.012)]):
        cb[12 + 4 * i] = struct.unpack('<I', struct.pack('<f', x))[0]; cb[14 + 4 * i] = struct.unpack('<I', struct.pack('<f', z))[0]
    def lit(x):     # LLVM text: a double with the float's exact value (the form the module already uses, 0x3FF0000020000000)
        return '0x%016X' % struct.unpack('<Q', struct.pack('<d', f32(x) if isinstance(x, int) else x))[0]
    cbf = [f32(w) for w in cb]
    cbf[2] = f32(0x3f800001)
    loads = dict((m.group(1), int(m.group(2))) for m in re.finditer(r'^  (%\d+) = call %dx\.types\.CBufRet\.f32 @dx\.op\.cbufferLoadLegacy\.f32\(i32 59, %dx\.types\.Handle %1, i32 (\d+)\)', s, re.M))
    n = [0]
    def rep(m):
        n[0] += 1
        return '  %s = fadd float %s, 0.000000e+00' % (m.group(1), lit(cbf[loads[m.group(2)] * 4 + int(m.group(3))]))
    s = re.sub(r'^  (%\d+) = extractvalue %dx\.types\.CBufRet\.f32 (%\d+), (\d)$', lambda m: rep(m) if m.group(2) in loads else m.group(0), s, flags=re.M)
    print('edll: %d cb reads from %d loads made literal' % (n[0], len(loads)))
elif e != 'ref':
    sys.exit('edll: unknown edit ' + e)
open(sys.argv[2], 'w').write(s)
print('edll: %s -> %s' % (e, sys.argv[2]))
