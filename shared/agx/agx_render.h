// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Render jobs (gate 10): a clear-only pass = one TA job (record type 0, DataMaster 0) plus one 3D job (record type 1, DataMaster 1), each behind its own
 * KSM kick-queue entry. Written from static RE (the analysis notes; kext 363.3.1,
 * firmware RTKit 3514.60.8), since run on hardware through the EL2 monitor: the triangle replays, 3D kick after TA kick, are byte-exact (hardware fact),
 * gate-12 raster sets and the 40 batch-2 render sets pass byte-exact (#1458, batch2-hw-report.md). The compute path (agx_chan.[ch]) is not touched: this module only uses its public builders.
 *
 * Every value the builders write that is not a kext constant is a KNOB (struct agx_rnd_cfg): a named u64 with a default from the best hypothesis and a label:
 *   P = read in a kext static analysis (address in the table text), H = hypothesis from the third-party M4 RE (untrusted), U = unknown, needs a macOS capture.
 * The monitor sets knobs by id (`agxfw render`), the tests build the records from the defaults. The builders are pure (no hardware, no allocation). */
#ifndef AGX_RENDER_H
#define AGX_RENDER_H

#include <stdbool.h>
#include "agx.h"
#include "agx_chan.h"
#include "agx_fwring.h"

#define AGX_TA_REC_BYTES 0x9a0u
#define AGX_3D_REC_BYTES 0x2240u
#define AGX_REC_TA 0u
#define AGX_REC_3D 1u
#define AGX_TA_LIST0_OFF 0x60u   /* 0x700 bytes of 12-byte entries; GPU VA at +0x760, u16 count at +0x768 */
#define AGX_TA_LIST_BYTES 0x700u
#define AGX_3D_LIST_OFF(n) (0xa0u + (n) * 0x720u) /* four slots; VA u64 at slot+0x700, u16 count at slot+0x708 */
#define AGX_RND_TA_ENTRIES 90u   /* entries of the TA list with the defaults (single pass, no optional ones); the kick segment (rec+0x38) is the first 87 */
#define AGX_RND_3D_ENTRIES 92u   /* 3D list 0: 88 up to the kick point (rec+0x80), 90 at rec+0x82/+0x84, 92 in all (rec+0x88) */

/* ---- knobs: X(id, default, label, text) ---- */
/* Address-form defaults (kext-forms-hw-report.md): TA_RFORM 1, PML_F_TA 1, PML_F_TA2 1, PML_F_3D 1, PML_F_PG 3 and the GTP second pointer (R1188) as the
 * full GPU VA are what the macOS kext writes; with them the triangle renders byte-exact on a firmware-initialised GPU (boot word 1614, 818941774, 821038926).
 * LEGACY FORMS FOR THE HALF-INITIALISED GPU (boot word 78, kf-3a: the new defaults FAIL there, Page Invalid requestor 0x6): set `render 0xea01 0`, `0xc801 0`,
 * `0xc901 0`, `0xd501 2` (before `render 3`) and `render 0x2901 <FW VA of RTM + 0x8000>`. Word 78 is not used for render any more; there is no state detection. */
#define AGX_RND_KNOBS(X) \
    /* control */ \
    X(SKIP_TA, 2, 'P', "kick word0 bits 1:0 of the TA entry: 2 = hardware skips the job (the kext's NOP'ed-but-prepared form), 0 = runs (kext)") \
    X(SKIP_3D, 2, 'P', "same for the 3D entry (the kext also uses 1 when desc+0xc6c == 3: meaning U)") \
    X(Q_TA, 1, 'P', "kick queue / stamp index of the TA channel: any free index 0..127 is valid (the kext creates 128 KSM kick queues, createKSMKickQueues kext; the index goes to kick word0 bits 48:42, encodeKickEntry kext; no per-DM number); the compute queue is 0") \
    X(Q_3D, 2, 'P', "kick queue / stamp index of the 3D channel (same rule as Q_TA)") \
    X(CTX, 0, 'P', "GPU context id (record +0xc, regs 0x10200 family)") \
    X(FLUSH, 0, 'U', "flush id (low 6 bits of the ctx/flush registers, R+0x12a0)") \
    X(JOBHI, 0, 'C', "[macOS 27.3: user+0x814 = 0 in all 91 render scenes] high half of the job-id registers (R+0x8a4, a user flag word)") \
    X(DEP_TA, 0, 'U', "1 = the TA kick also waits for the previous 3D job (dependency type 2) from the second run on") \
    X(DEPT_TA, 2, 'P', "dependency type of a barrier parent for TA (kext)") \
    X(DEPT_3D, 1, 'P', "dependency type of the TA parent for the 3D kick: 1 (t3f-15: the triangle full pass PASSES with 1 and FAILS with 3 in the same boot, 3 lets the 3D read the tile map before the TA has written it; the kext value read at kext is 3, its meaning in this field U)") \
    X(KICK148_TA, 0, 'U', "TA kick +0x148 byte bits 1:0 (R+0x1598 & 3)") \
    X(KICK148_3D, 0, 'U', "3D kick +0x148 byte bits 1:0 (const a vendor constant & 3)") \
    X(KICK_X, 0, 'U', "kick word0 bits 60:59 (priority x)") \
    X(GROW, 0, 'U', "event 6 reply: 0 = log only, 1 = devctl 8 with grown = 1, 2 = devctl 8 with grown = 0 (partial render)") \
    /* render target and geometry inputs (halComputeGeometry kext) */ \
    X(RT_W, 64, 'H', "render target width in pixels (RTM+0x40)") \
    X(RT_H, 64, 'H', "render target height in pixels (RTM+0x44)") \
    X(TILE_W, 32, 'U', "tile width, 16 or 32 (RTM+0x90, user AGXRenderTargetInfoRec)") \
    X(TILE_H, 32, 'U', "tile height, 16 or 32 (RTM+0x94)") \
    X(SAMPLES, 1, 'P', "sample count (RTM+0x48): 1, 2, 4 or 8 (halComputeGeometry kext: RTM+0xb8 = samples, RTM+0xf0 |= teAADepthModes[log2] = {0,1,2,3} at kext, RTM+0xf8 / +0xb0 = sample positions GEO_4C | GEO_50 << 4 | GEO_SPOS; the tile counts do not depend on it); the replay fills it from REC+0x848 when it is above 1") \
    X(LAYERS, 1, 'U', "RTM+0x98: multiplies region A, also reg 0x10168 and R+0x11b8") \
    X(PASSES, 1, 'P', "RTM+0x3c = 1: updateRenderTarget kext stores 1 when its bool argument is set, else accel+0x4dc (2 here); processRenderSetup kext passes true unless accel+0x6b8 bit 53 is set (no setter found in the kext) or the user flag is clear; > 1 adds the multi-cluster fields (not built)") \
    X(GEO_4C, 0, 'U', "RTM+0x4c (low part of RTM+0xf8 for 1 sample)") \
    X(GEO_50, 0, 'U', "RTM+0x50 (<< 4 into RTM+0xf8)") \
    X(GEO_AA, 0, 'P', "teAADepthModes[log2(SAMPLES)] = {0,1,2,3} (table kext), OR-ed into RTM+0xf0") \
    X(GEO_108, 0, 'P', "0 = computed RTM+0x108 = {x<<11 | x<<20 | 3x} per 32-bit lane, x = uVar3 (width) and uVar4 (height) of halComputeGeometry; shift vectors {11,20} / {20,11} at kext / e0; non-zero overrides") \
    X(NCORE, 2, 'P', "accel+0x4dc (register 0xd04010: 2 on the M5 Pro, agx_ksm_alloc)") \
    X(ACCEL6B8, 0x800184c0, 'P', "accel+0x6b8 feature bits: configureDevice ORs 0x800184c0 (other writers unread)") \
    X(RTM_C0, 0, 'P', "RTM+0xc0 (R3+0x910, 3D record +0x60): written by no kext function (halComputeGeometry, updateRenderTarget, halSetVdmSegmentCtrlReg read), so 0 from the zero-filled object") \
    X(RTM_C4, 0, 'P', "RTM+0xc4: unwritten, 0") \
    X(RTM_C8, 0, 'P', "RTM+0xc8 (3D reg 0x15130) = float(1.732051 / W) (W = RT width, 0x38ddb3d7 when 0), halComputeGeometry kext; 0 = computed, non-zero overrides") \
    X(RTM_CC, 0, 'P', "RTM+0xcc (3D reg 0x15138) = float(1.732051 / H) (0x38ddb3d7 when H = 0), same function; 0 = computed") \
    X(RTM_D0, 0, 'P', "RTM+0xd0: unwritten, 0") \
    X(RTM_D4, 0, 'P', "RTM+0xd4: unwritten, 0") \
    X(RTM_D8, 1, 'P', "RTM+0xd8 (TA reg 0x1c890) = 1: halSetVdmSegmentCtrlReg kext ORs 1 for a single cluster (RTM+0x3c < 2)") \
    X(RTM_E0, 0, 'P', "RTM+0xe0 (TA reg 0x1c918): halSetVdmSegmentCtrlReg kext writes it only for > 1 cluster; single pass: 0") \
    X(RTM_E8, 64, 'P', "RTM+0xe8 (TA reg 0x1c9a8) = halGetDefaultParameterBufferSizeMin() >> 15, argument 3 of halComputeGeometry: ((2*(accel+0x4ac/N) + (accel+0x4b4 + accel+0x4b0/N)*4 + 0x11) & ~0xf) << 15 = 0x200000 for N 2, 8, 8, 8 (kext) -> 0x40") \
    X(RTM_B0, 0, 'P', "RTM+0xb0 (3D reg 0x10018) = RTM+0x4c | RTM+0x50 << 4 for one sample (same as RTM+0xf8); inputs GEO_4C / GEO_50; 0 = computed") \
    X(RA_OFF, 0, 'P', "offset of region A in the RTM ring resource (RTM+0x2a8) = ring cursor RTM+0x2a0, 0 for the first job (updateRenderTarget kext)") \
    X(RB_OFF, 4096, 'P', "offset of region B (RTM+0x2b0) = RA_OFF + round_up_4k(layers * 0x500-class size); 0x1000 for 64x64; 0 = computed") \
    X(RC_OFF, 4096, 'P', "offset of region C (RTM+0x2b8) = RB_OFF + region B size (0 for one layer, 0x100 else); 0x1000 for 64x64; 0 = computed") \
    X(R1180, 0, 'P', "TA R+0x1180 = reg 0x1c0a0: GPU VA of the GTP buffer (RTM+0x1c0 resource + RTM+0x218) when RTM+0x1d8 != 0 (loadRenderTargetMemoryData kext); RTM+0x1d8 = RTM+0x140 = 0x1000 here, so NOT 0 in macOS (the old reading missed the real updateGtpOnlyBuffers body); set by the GTP knob, a set value overrides") \
    X(R1188, 0, 'P', "TA R+0x1188 (record +0x780): default = the full GPU VA of the GTP buffer (the kext form, kf-1/kf-2: needed by neither boot-1614 pass nor fail); the old FW VA is reachable through this knob") \
    X(R11A8, 0, 'P', "TA R+0x11a8 (record +0x788) = RTM+0x1d8 = GTP size (0x1000 for 64x64); set by the GTP knob") \
    X(R11C8, 0, 'P', "TA R+0x11c8 (stored only for RTM+0x3c > 1, otherwise the zeroed descriptor value 0: TA init kext)") \
    X(R11D0, 0, 'P', "TA R+0x11d0 (stored only for RTM+0x3c > 1, otherwise the zeroed descriptor value 0: TA init kext)") \
    X(R11E8, 0, 'P', "TA R+0x11e8 (stored only for RTM+0x3c > 1, otherwise the zeroed descriptor value 0: TA init kext)") \
    X(R11F0, 0, 'P', "TA R+0x11f0 (stored only for RTM+0x3c > 1, otherwise the zeroed descriptor value 0: TA init kext)") \
    X(R11F8, 0, 'P', "TA R+0x11f8 (stored only for RTM+0x3c > 1, otherwise the zeroed descriptor value 0: TA init kext)") \
    /* parameter manager (TVB) */ \
    X(PM_BLOCKS, 4, 'P', "heap blocks (512 KiB) the driver gives the parameter manager before the first TA: 4 = 2 MiB = halGetDefaultParameterBufferSizeMin (kext, RTM+0xe8 = 0x40 pages, reg 0x1c9a8); processRenderSetup kext grows the PM first when it holds fewer blocks than the pass needs; 1 = the old 512 KiB heap (16 pages, below the minimum)") \
    X(PM_BLOCK_BYTES, 0x80000, 'P', "block size = 512 KiB (kext)") \
    X(PM_EXPOSE, 0, 'U', "blocks listed in the PM page / block lists at the start (0 = all PM_BLOCKS); fewer makes the heap too small on purpose so the firmware asks to grow (event 6)") \
    X(PM_PAGES, 0, 'P', "R+0x1250 / R3+0x938 = hardware-buffer ID of the PM: AGXHardwareBufferIDManager::alloc (kext) result stored by the TA prepare function kext (initial -1); first allocation on a fresh manager = 0 (rec +0x18, regs 0x1c830/0x1c838); the event-6 slot field returns it (<= 0x7e)") \
    X(PM_1D4, 0, 'P', "TA rec +0x1c = PM+0x1d4: no writer in AGXParameterManagement::init kext, so 0") \
    X(PM_ID, 0, 'U', "id word in the firmware PM structs (+0xc)") \
    X(PM_LIMIT, 0, 'U', "limit word of the firmware PM struct (+0x14); default = pages in the list") \
    X(PM_FLAG, 0, 'U', "flag word of the firmware PM struct (+0x1c)") \
    X(PM_SHARE, 1, 'P', "no longer used: 3D +0x28 / +0x30 are the TA S1 / S2 structs (kext, <kext address>), S3 / S4 unused") \
    X(PM_V, 0, 'U', "the descriptor word v of reg 0x1c910 (kext); default = GPU VA of the PM list page") \
    X(TA_PMFLAG, 0, 'U', "TA rec +0x892 (R+0x1174 & 1): gates firmware event 6 (F:0x16828); 1 allows heap growth events") \
    /* TA user words, control stream */ \
    X(STREAM_WORDS, 1, 'C', "[not needed once the macOS stream is replayed] number of words in the zero-primitive VDM stream") \
    X(STREAM_W0, 0xc0000000, 'C', "[macOS 27.3 r_clear: the real stream ends with 0xc0000000 (after 0x20000182); confirmed as the terminator; the whole pass stream is replayed] VDM stream word 0: Stream Terminate (Mesa genxml, M4 RE); what macOS emits for an empty pass is U") \
    X(STREAM_W1, 0, 'C', "[not needed once the macOS stream is replayed] VDM stream word 1") \
    X(STREAM_W2, 0, 'C', "[not needed once the macOS stream is replayed] VDM stream word 2") \
    X(STREAM_W3, 0, 'C', "[not needed once the macOS stream is replayed] VDM stream word 3") \
    X(U0, 0, 'C', "[macOS 27.3 r_clear: 0x18000 = the stream in the low heap (0xb0 bytes: 8 {length<<6, address} pairs to state records, two 0x30-byte commands, 0x20000182, 0xc0000000)] user[0] = VDM stream VA (reg 0x1c880); default = the stream page") \
    X(U2, 0, 'C', "[macOS 27.3 r_clear: 0] user[2] (rec +0x7b6)") \
    X(U3, 0, 'C', "[macOS 27.3 r_clear: 0] user[3] (rec +0x7be)") \
    X(U0C, 0, 'C', "[macOS 27.3 r_clear: 0x68980 = context-switch allocation base + 0x980; default CSW + 0x980] user[0xc]: context-switch/resume state VA (regs 0x10110/0x1c9b0, rec +0x7d6); default = the CSW page") \
    X(U0D, 0, 'C', "[macOS 27.3 r_clear: 0x680c0 = context-switch allocation base + 0xc0 (a VA, not a size); default CSW + 0xc0] user[0xd]: its size/offset (regs 0x10118/0x1c9b8)") \
    X(U14, 0, 'C', "[macOS 27.3 r_clear: 0] user[0x14] (optional reg 0xa0e8, appended when nonzero)") \
    X(U17, 0x3a0012006b0003ull, 'C', "[macOS 27.3 r_clear: four u16 {3, 0x6b, 0x12, 0x3a}] user[0x17] (reg 0x1c050)") \
    X(U18, 1, 'C', "[macOS 27.3 r_clear: 1] user[0x18] u16 (reg 0x1c060)") \
    X(U2D, 0x54b, 'C', "[macOS 27.3 r_clear: 0x54b (r_tri 0x4054b)] user[0x2d] (reg 0xd498)") \
    X(U3E, 0, 'C', "[macOS 27.3 r_clear: 0] user[0x3e] depth/stencil plane (regs 0x1c198, 0x10150 gate)") \
    X(U3F, 0, 'C', "[macOS 27.3 r_clear: 0] user[0x3f] (reg 0x1c1a0)") \
    X(U40, 0, 'C', "[macOS 27.3 r_clear: 0] user[0x40] (reg 0x1c1a8)") \
    X(U41, 0, 'C', "[macOS 27.3 r_clear: 0] user[0x41] (reg 0x1c1b0)") \
    X(U42, 0, 'C', "[macOS 27.3 r_clear: 0] user[0x42] (reg 0x1c1b8)") \
    X(U44, 0, 'C', "[macOS 27.3 r_clear: 0] user[0x44] (reg 0x10150 value)") \
    X(U45, 0, 'C', "[macOS 27.3 r_clear: 0x68000 = base of the context-switch allocation (= U0C - 0x980); default CSW] user[0x45]: 64-aligned VA computed at pass begin, target unknown (reg 0x1c950)") \
    X(U46, 1, 'C', "[macOS 27.3 r_clear: 1] user[0x46] low u32 (<< 50 into reg 0x1c950; the macOS value is 1)") \
    X(U47, 0x1c, 'C', "[macOS 27.3 r_clear: 0x1c] user[0x47] (reg 0x101e0 & 0x7f)") \
    X(U4B, 0, 'C', "[macOS 27.3 r_clear: 0] user[0x4b] (reg 0xa738 flag)") \
    X(U50, 0, 'C', "[macOS 27.3 r_clear: 0 (no scissor / depth-bias array bases in the TA words of a clear pass; the arrays are at rec+0x3b0 / 0x3b8, see agx_rpl_mirror)] user[0x50] array base (reg 0x1a098); default = dummy array page") \
    X(U51, 0, 'C', "[macOS 27.3 r_clear: 0 (no scissor / depth-bias array bases in the TA words of a clear pass; the arrays are at rec+0x3b0 / 0x3b8, see agx_rpl_mirror)] user[0x51] (0x1a0a0)") \
    X(U52, 0, 'C', "[macOS 27.3 r_clear: 0 (no scissor / depth-bias array bases in the TA words of a clear pass; the arrays are at rec+0x3b0 / 0x3b8, see agx_rpl_mirror)] user[0x52] (0x1a068)") \
    X(U53, 0, 'C', "[macOS 27.3 r_clear: 0 (no scissor / depth-bias array bases in the TA words of a clear pass; the arrays are at rec+0x3b0 / 0x3b8, see agx_rpl_mirror)] user[0x53] (0x1a070)") \
    X(U54, 0, 'C', "[macOS 27.3 r_clear: 0 (no scissor / depth-bias array bases in the TA words of a clear pass; the arrays are at rec+0x3b0 / 0x3b8, see agx_rpl_mirror)] user[0x54] (0x1a0c8)") \
    X(U55, 0, 'C', "[macOS 27.3 r_clear: 0 (no scissor / depth-bias array bases in the TA words of a clear pass; the arrays are at rec+0x3b0 / 0x3b8, see agx_rpl_mirror)] user[0x55] (0x1a0d0)") \
    X(U56, 0, 'C', "[macOS 27.3 r_clear: 0] user[0x56] (reg 0x1a148 low 24 bits)") \
    X(TA_101C8, 0, 'U', "R+0x1558/0x1560 composite of reg 0x101c8") \
    X(TA_D470, 0, 'U', "R+0x1568 (reg 0xd470)") \
    X(TA_1A0F0, 0, 'U', "R+0x157c (reg 0x1a0f0 & ~7)") \
    X(TA_1574, 0, 'U', "R+0x1574 >> 3 (placed at bit 24 of reg 0x1a148)") \
    X(TA_10798, 0xff0000, 'P', "reg 0x10798 for R+0x1590 flag clear (kext)") \
    X(TA_A738, 0, 'P', "reg 0xa738 for R+0xfb0 flag clear") \
    X(UMA_SLOT, 0, 'H', "UMA pool slot, s32 sign-extended, regs 0x14308 (TA) / 0x14048 (3D). Default 0 = the compute UMA pool (slot 0, AGX_UMA_BLOCKS 4 MiB blocks): macOS binds a real pool to both (prepareLocked c28978:100-108 / b56688:80-86 runs for every TA / 3D, the id from c327c8:307; processRenderSetup b9102c:1105 only presets -1), sized by the user-block UMA request user[0x28..0x30] (TA min 0x7c8000) / common+0x280..0x2c0. With -1 a TA stream that launches USC kernels hangs silently (clear-fix-report.md cf-1/cf-2); -1 = the old value") \
    /* TA record scalars (offsets of the A1 table) */ \
    X(TA_R48, 0, 'P', "rec +0x48 = R+0x12a0: no store in the kext, zero-filled descriptor") \
    X(TA_R79C, 0, 'P', "rec +0x79c = R+0x1510 = the 3D channel's queue index (processRender kext, *(3D channel)+0x18); recovery F:0xf99c returns it as the dependent 3D kick; set = override of the TA_PAIR value") \
    X(TA_R7A4, 0, 'U', "rec +0x7a4 = R+0x1518 & 1") \
    X(TA_R7A8, 0, 'P', "rec +0x7a8 = R+0x1520 & 0xffffffffff = TS of the paired 3D kick (recovery F:0xf99c, F:0x16828 calls F:0xbf34(+0x79c, +0x7a8 - 1)); set = override of the TA_PAIR value") \
    X(TA_R7B0, 0, 'U', "rec +0x7b0 / +0x7b1 byte (R+0x1520 >> 40)") \
    X(TA_R85E, 0, 'U', "rec +0x85e (also reg 0x1c898 | 1), computed from RTM geometry by the kext") \
    X(TA_R86A, 0, 'C', "[macOS 27.3: bit 0 of the per-pass id word at user+0x810 (91 scenes, 91 different ids: 0x600550f8 in r_clear, even)] rec +0x86a = R+0x8a0 & 1") \
    X(TA_R86E, 0, 'C', "[macOS 27.3: user+0x814 = 0 in all 91 render scenes] rec +0x86e = R+0x8a4") \
    X(TA_R872, 0, 'C', "[macOS 27.3: user+0x818 = 0 in all 91 render scenes] rec +0x872 = R+0x8a8") \
    X(TA_R876, 0xffffffffull, 'C', "[macOS 27.3: user+0x81c = 0xffffffff in all 91 render scenes] rec +0x876 = R+0x8ac") \
    X(TA_R89A, 0, 'U', "rec +0x89a = R+0x1177 & 1") \
    X(TA_R89E, 0, 'U', "rec +0x89e = mode word") \
    X(TA_R8BE, 0, 'U', "rec +0x8be = chan+0x38 (index into the notifier pointer array)") \
    X(TA_R8C2, 0, 'U', "rec +0x8c2 = (R+0x48 != 0), forces a stamp flush") \
    X(TA_R8D6, 0, 'U', "rec +0x8d6 = R+0x1290") \
    X(TA_R8FE, 0, 'U', "rec +0x8fe = min-start-time pointer, null-checked by the firmware") \
    X(TA_R906, 0, 'P', "rec +0x906: read by firmware, no kext writer: 0") \
    X(TA_R92E, 0, 'P', "rec +0x92e = R+0x1428 = FW VA of the 0x88-byte _AGFIUMAPagePoolState of the pass's USC private-memory free list (AGXUSCPrivMemPool::prepareLocked kext stores it through its AGXUMADataRec argument = R+0x1408, [4]; allocated by AGXUSCPrivMemFList::init kext). 0 = none: F:0x1e06c skips it, but F:0x1e8d8 dereferences it without a check on a context-store (kind 2) completion, which every partial render has (the analysis notes (not published)). Unset: filled from UMA_ST") \
    X(TA_R947, 0, 'U', "rec +0x947 = R+0x1298") \
    X(TA_R98F, 0, 'U', "rec +0x98f flags byte") \
    /* 3D user words ("common" record, common+x) and R3 words */ \
    X(C_A0, 0, 'C', "[macOS 27.3 r_clear: 0] common+0xa0 (3D reg 0x15368)") X(C_A8, 0, 'C', "[macOS 27.3 r_clear: 0] common+0xa8 (0x15370)") \
    X(C_C0, 0, 'C', "[macOS 27.3 r_clear: 0] common+0xc0 (0x15378)") X(C_C8, 0, 'C', "[macOS 27.3 r_clear: 0x100_00138400 (VA of the end-of-tile ESL block A; replay only)] common+0xc8 (0x15380)") \
    X(C_D0, 0, 'C', "[macOS 27.3 r_clear: 0] common+0xd0 (0x153b0)") X(C_D8, 0, 'C', "[macOS 27.3 r_clear: 0x100_00138580 (end-of-tile block B; replay only)] common+0xd8 (0x153b8)") \
    X(C_F8, 0, 'C', "[macOS 27.3 r_clear: 0] common+0xf8 (0x15318)") X(C_100, 0, 'C', "[macOS 27.3 r_clear: 0] common+0x100 (0x15348)") X(C_108, 0, 'C', "[macOS 27.3 r_clear: 0] common+0x108 (0x15350)") \
    X(C_110, 0, 'C', "[macOS 27.3 r_clear: 0] common+0x110 (0x15320)") X(C_118, 0, 'C', "[macOS 27.3 r_clear: 0] common+0x118 (0x15328)") X(C_120, 0, 'C', "[macOS 27.3 r_clear: 0] common+0x120 (0x15230)") \
    X(C_128, 0, 'C', "[macOS 27.3 r_clear: 0] common+0x128 (0x15400)") X(C_130, 0, 'C', "[macOS 27.3 r_clear: 0] common+0x130 (0x153c0)") X(C_138, 0, 'C', "[macOS 27.3 r_clear: 0] common+0x138 (0x15410)") \
    X(C_140, 0, 'C', "[macOS 27.3 r_clear: 0] common+0x140 (0x15330)") X(C_148, 0, 'C', "[macOS 27.3 r_clear: 0] common+0x148 (0x15220)") X(C_150, 0, 'C', "[macOS 27.3 r_clear: 0] common+0x150 (0x15420)") \
    X(C_158, 0, 'C', "[macOS 27.3 r_clear: 0] common+0x158 (0x153c8)") X(C_160, 0, 'C', "[macOS 27.3 r_clear: 0] common+0x160 (0x15430)") X(C_168, 0, 'C', "[macOS 27.3 r_clear: 0] common+0x168 (0x15338)") \
    X(C_170, 0, 'C', "[macOS 27.3 r_clear: 0] common+0x170 (0x15238)") X(C_178, 0, 'C', "[macOS 27.3 r_clear: 0] common+0x178 (0x15408)") X(C_180, 0, 'C', "[macOS 27.3 r_clear: 0] common+0x180 (0x153d0)") \
    X(C_188, 0, 'C', "[macOS 27.3 r_clear: 0] common+0x188 (0x15418)") X(C_190, 0, 'C', "[macOS 27.3 r_clear: 0] common+0x190 (0x15340)") X(C_198, 0, 'C', "[macOS 27.3 r_clear: 0] common+0x198 (0x15228)") \
    X(C_1A0, 0, 'C', "[macOS 27.3 r_clear: 0] common+0x1a0 (0x15428)") X(C_1A8, 0, 'C', "[macOS 27.3 r_clear: 0] common+0x1a8 (0x153d8)") X(C_1B0, 0, 'C', "[macOS 27.3 r_clear: 0] common+0x1b0 (0x15438)") \
    X(C_1B8, 0, 'C', "[macOS 27.3 r_clear: 0] common+0x1b8 (0x10050)") X(C_1C0, 0x10c000ull, 'C', "[macOS 27.3 r_clear 0x10c000 (r_tri 0x10c001); the earlier 0x100004000 was the fast-pass constant] common+0x1c0 (0x15020): user driver constant 0x100004000") \
    X(C_1C8, 0, 'C', "[macOS 27.3: {width, height} u32 each (r_clear 64 x 64, r_clear50 50 x 37); default computed from RT_W / RT_H] common+0x1c8 (0x15210): four u16 from ctx+0x88c") X(C_1D0, 0, 'C', "[macOS 27.3 r_clear: 0] common+0x1d0 (0x15048): fast pass 0x100000") \
    X(C_1D8, 0, 'C', "[macOS 27.3 r_clear: 0x100_00250000, a zeroed 0x8000 allocation] common+0x1d8 (0x16460/0x16090): context-switch data VA, 128-aligned") X(C_2A8, 0x104054bull, 'C', "[macOS 27.3 r_clear: 0x104054b] common+0x2a8 (0xd490)") \
    X(C_368, 0, 'C', "[macOS 27.3 r_clear: 0] common+0x368 u32 (0x15300)") X(C_3A0, 0, 'C', "[macOS 27.3 r_clear: 0] common+0x3a0 (0x1a0a8)") X(C_3A8, 0, 'C', "[macOS 27.3 r_clear: 0] common+0x3a8 (0x1a0b0)") \
    X(C_3B0, 0, 'C', "[macOS 27.3 r_clear: 0] common+0x3b0 scissor array VA (0x1a078)") X(C_3B8, 0, 'C', "[macOS 27.3 r_clear: 0] common+0x3b8 depth-bias array VA (0x1a080)") \
    X(C_3C0, 0, 'C', "[macOS 27.3 r_clear: 0] common+0x3c0 (0x1a0d8)") X(C_3C8, 0, 'C', "[macOS 27.3 r_clear: 0] common+0x3c8 (0x1a0e0)") X(C_3D0, 0, 'C', "[macOS 27.3 r_clear: 0] common+0x3d0 (0x1a150 low 24 bits)") \
    X(X_4F0, 0, 'C', "[macOS 27.3 r_clear: 0] R3+0x4f0 = user+0x6c0 (0x15310 & ~0xf): 43-bit VA from the device") \
    X(X_4F8, 0, 'C', "[macOS 27.3 r_clear: 0] R3+0x4f8 = user+0x7e8 (0x15068; nonzero sets 0x100a0 = 1)") X(X_500, 0, 'C', "[macOS 27.3 r_clear: 0] R3+0x500 (0x15070)") X(X_508, 0, 'C', "[macOS 27.3 r_clear: 0] R3+0x508 (0x16058)") \
    X(X_7DC, 0, 'C', "[macOS 27.3 r_clear: rec+0x63c (high dword of the u64 copied to R3+0x7d8) = 0; r_tri 0x300] R3+0x7dc (0x15308)") \
    X(K3_10008, 0xa000, 'H', "3D reg 0x10008 = tile-size bits (0x2000 | 0x8000 for 32x32) | log2(SAMPLES) (kext, value in x4: the static analysis lost it)") \
    X(K3_10790, 0x200000ff0200ull, 'P', "3D reg 0x10790 with R3+0xb80 = R3+0x838 = 0 (kext)") \
    X(K3_10038, 0, 'U', "3D reg 0x10038: packed R3+0x8c8.. flags and sample bits (1 sample: 0 assumed)") \
    X(K3_16138, 0x10c08860ull, 'H', "3D reg 0x16138 (truncated in the report; compute 0x1a458 and TA 0x1c8f8 are 0x10c08860)") \
    X(K3_AC8, 0, 'U', "R3+0xac8 & 0x7f (reg 0x101e8)") \
    X(K3_160A8, 0x20, 'U', "3D reg 0x160a8 first value (accel+0x1154c/0x11544 or 0x20)") \
    X(K3_16068, 0x36011, 'U', "3D reg 0x16068 first value (0x76011 / 0x36011 | flags)") \
    X(K3_828, 0, 'U', "R3+0x828 (reg 0xa5a8 MAX_COUNT: nonzero -> v << 32 | 0x400020; the user block derives clamp(rec+0x560 / 3, 0x60, 0x200), UMA)") \
    X(TA_PTC, 0, 'U', "R+0x1480 (TA reg 0xa5a0 MAX_COUNT: nonzero -> v << 32 | 0x400020, 0 = 0x60; the user block derives clamp(rec+0x150 / 3, 0x60, 0x200), UMA)") \
    X(UMA_FIXED, 0, 'U', "1 = the user block does not derive K3_828 / TA_PTC: both registers keep the old constant 0x60; 2.. = both forced to that value, clamped 0x60..0x200 (registry UmaReserveFixed, A/B of UMA)") \
    X(K3_B48, 0, 'U', "R3+0xb48 (reg 0x101c0)") X(K3_B50, 0, 'U', "R3+0xb50 (<< 16 into 0x101c0)") \
    X(K3_B58, 0, 'U', "R3+0xb58 (reg 0xd468)") X(K3_B6C, 0, 'U', "R3+0xb6c (reg 0x1a0f8 & ~7)") X(K3_B64, 0, 'U', "R3+0xb64 >> 3 (placed at bit 24 of 0x1a150)") \
    /* 3D record scalars */ \
    X(R3_RANGES, 0, 'U', "3D lists 1-3 (SPM / partial-render phases): number of entries to write, 0 = none (contents unread)") \
    X(R3_MIRROR, 0, 'U', "3D record +0x1d20..+0x2000 mirror of user words: 0 = left zero (role unknown)") \
    X(R3_2170, 0, 'U', "3D rec +0x2170 = R3+0x150") \
    X(R3_21E1, 0, 'U', "3D rec +0x21e1 = R3+0x158 (ctx | generation); default = ctx") \
    X(R3_2209, 0, 'U', "3D rec +0x2209 = R3+0xc68") \
    X(R3_220D, 1, 'U', "3D rec +0x220d = R3+0xc6c (3 = kick bit 1:0 = 1)") \
    X(R3_222E, 0, 'U', "3D rec +0x222e flags byte") \
    X(R3_CHAN38, 0, 'U', "3D rec +0x2158 = chan+0x38") \
    X(R3_2110, 0, 'U', "3D rec +0x2100..+0x2110 flag words (R3+0x8cf, 0x8c4, 0x8a0.. all 0)") \
    /* clear / render target content (stage C) */ \
    X(CLEAR_RGBA, 0x44332211, 'C', "[macOS 27.3: the colour sits as 4 floats at +0x170 of the attachment descriptor and as packed RGBA8 at +0x88 of the descriptor pool; load action Clear, store action Store in every captured scene] clear colour bytes r,g,b,a for the readback check (R=0x11 G=0x22 B=0x33 A=0x44); WHERE the hardware reads the colour is U (attachment word, BGO args, or reg)") \
    X(RT_SENTINEL, 0xdeadbeef, 'P', "the render target is pre-filled with this word; the check counts words that changed") \
    X(RT_VA, 0, 'P', "render target GPU VA; default = the RT buffer") \
    X(REPLAY, 0, 'C', "0 = off, 1 = the captured macOS pass (tools/agxcap/gen_replay.py container, agx_render_replay.h) is staged at its captured GPU VAs, 2 = rebased; set by `agxfw render 9`; every user-block knob then comes from the captured block") \
    X(PM_S2W, 1, 'P', "S2+8 = FW VA of a u32 the firmware reads into S2+0x10 and then zeroes at every TA start (F:0xcef0..0xcf10, the rhw-a0c crash: x19 = S2, x8 = S2+8 = 0); the kext puts the GPU VA (S2+0) and the FW VA (S2+8) of one 4-byte slot there (kext). 0 = leave 0 (the old crash), 1 = FW VA of the word at S2+0 (PML+0), 2 = FW VA of the PMS counter word (+0x300)") \
    X(TA_PAIR, 1, 'P', "1 = TA rec +0x79c / +0x7a8 name the 3D kick of the same pass (Q_3D, its TS): the firmware's recovery (F:0xfc98:845-865 -> F:0xf99c) walks to that kick and reads its entry +0x10; 0 left them 0 = queue 0 slot 0, an empty entry: render-2 recovery crash F:0xf9b8 (x1 = queue 0 entry 0, FAR 0). Stage A has no 3D kick: its recovery still finds an empty entry") \
    X(PBD, 1, 'P', "1 = before every TA kick write the PB descriptor of hardware-buffer ID PM_PAGES into the PB descriptor table (agx_chan.h AGX_KSM_B_PBD) the way halLoadPBDesc kext does (called by loadPBDesc kext from the TA prepare kext): page list address S1+0x28 and page count S1+0x34; 0 = leave the table zero") \
    X(PM_VAFORM, 0, 'P', "address handed to the kext-style 40-bit encoders (S1+0x28 page list for the PB descriptor, S2+0 for reg 0x1c910): the encoder stores (bit 42 ? 0 : 0x7000000000) + a in 39 bits, the hardware adds 0x1000000000 back (ta0-2b: 1c910 = 6204090001, descriptor list 6204091000, the TA completes; ta0-2: form 1 gave 7204090001 and gPM_0 read 8204090000), so 0 = raw GPU VA is right; 1 = GPU VA - 0x7000000000 (wrong, kept for comparison), 2 = FW VA (ta0-2c: faults in the FW half)") \
    X(PM_FWBL, 1, 'P', "1 = S1+0x44 / +0x4c point at a firmware block list and its {head, write} cursor pair in PMS (resetHWParamBufferState kext: S1+0x44 = PM+0xc0, S1+0x4c = PM+0xc8; the firmware's grow / rebuild / out-of-memory paths F:0x20dc4, F:0x2098c, F:0x16828 dereference both) and S1+0x38 = 384 blocks of ring (PM+0x148 default); 0 = the old zeros") \
    X(PB_BIND, 1, 'P', "1 = record 0xf of the TA queue binds the PB state: +0x6e = S1 FW VA, +0x76 = PB_TAG, +0x7e = HW-buffer ID PM_PAGES, +0x82 = Q_3D (AGXTAChannelSKSM::submitBuffer kext); F0:0x1248c case 0xf stores it in the per-ID slot table DAT_70560 (0x50 bytes per ID) that the recovery walk F0:0xfc98 reads for every ID bit of DAT_72d20 (ta0-2b: slot 0 empty, x0 = 0, FAR 0x14 at F0:0x11108). Taken at `agxfw render 3` (setup)") \
    X(PB_TAG, 0, 'U', "+0x76 of the binding: the kext's *(HW buffer object + 0x68) (an owner tag; F0 compares it with the slot's +8 and asserts \"PBState must be unbind\" on a rebind to another S1 / context with the SAME tag). 0 = auto (CHAIN3, default): a fresh CNTVCT-based tag per new binding of an ID (new S1 or context), strictly increasing, never 0 / 1, kept for a re-bind with the same S1 and context; non-zero = that fixed value for every bind (the pre-CHAIN3 behaviour was 1)") \
    X(GTP, 1, 'P', "1 = the per-render-target GTP buffer: RTM+0x140 = NCORE * LAYERS * (ex * ey << 3) = 0x1000 bytes for 64x64 (halComputeGeometry kext), allocated by updateGtpOnlyBuffers (body vendor function; static analysis's 4-byte stub at 0x...c11094 is not the function), GPU VA -> R+0x1180 = reg 0x1c0a0, FW VA -> R+0x1188 = TA rec +0x780, size -> R+0x11a8 = TA rec +0x788 (loadRenderTargetMemoryData kext); placed at RTM + 0x8000. 0 = the old zeros (TE0 fault at va 0x500 = 0 + an offset inside it, ta0-2b / ta0-3)") \
    X(PML_F_TA, 1, 'H', "form of reg 0x1ca30 (TA, S2+0x28 & ~0x3f): 0 = raw GPU VA, 1 = 40-bit encoded (agx_rnd_hw40: raw - 0x1000000000), 2 = 0. Raw passed the TA in stage B (ta0-2b)") \
    X(PML_F_TA2, 1, 'H', "form of reg 0x16c38 (TA, same source): as PML_F_TA. With all three encoded the dPM (requestor 0xa1) read the encoded value raw (ta0-2e)") \
    X(PML_F_3D, 1, 'H', "form of reg 0x1ca28 (3D, *(R3+0x950)+0x28 & ~0xf): default 1 = encoded: with all three raw, stage C faulted gPM_0 (requestor 0xe0) at raw + 0x1000000000 (ta0-2d), the decode of an encoded field; the 3D is the job stage B does not run") \
    /* clear-nothing-report.md (2026-11-20) */ \
    X(RPL_TAG, 1, 'C', "replayed render target prefill: 1 = the storage (RT_W*RT_H*4 bytes) gets RT_SENTINEL, the tag plane behind it 0x7f for one byte per 128 storage bytes and 0 after (the macOS pre-pass state of r_clear: d000 RT +0x4000..+0x407f = 0x7f, the rest 0; post-pass tags 0x03, 128 colour words), 0 = sentinel over the whole segment (old: tag bytes 0xef/0xbe/0xad/0xde)") \
    X(RPL_KEEP, 1, 'P', "1 = a knob set by hand before `render 9` keeps its value (the replay fills only the knobs not set: hand > replay > default), 0 = the replay overwrites every user-block knob (old order)") \
    X(REC_AFTER, 1, 'H', "1 = after a render that raised a firmware type-4 event the monitor acks the firmware's self-stop (agxfw recover level 2) before it returns; 0 = left for the next job (old: the first kern after a render times out once, #1121)") \
    X(MEMSCAN, 1, 'P', "1 = hash every render buffer and replay segment in 256-byte chunks before the kick and print the changed ranges after the run (what the GPU / firmware wrote), 0 = off") \
    /* render-recipe-report.md (2026-11-20): the built clear, `agxfw render 10 <mode>` */ \
    X(CLR_RGBA, 0x44332211, 'C', "built clear: clear colour, packed RGBA8 R | G << 8 | B << 16 | A << 24 (D0+0x88; the attachment descriptors get k / 255 as floats); 0x44332211 = the r2 scenes") \
    X(CLR_PASSID, 0, 'C', "built clear: user block +0x810 (a per-pass id, another value in every captured scene); 0 = the value of the linked container") \
    X(CLR_EOT, 1, 'C', "built clear: 1 = the user block names the two end-of-tile programs (+0x398 / +0x3a8 / +0x710 / +0x720) as macOS does, 0 = none (they load zero descriptors in every fast clear)") \
    X(CLR_F247, 2, 'H', "built clear: user block byte +0x247: 2 = 1 up to 16 tiles of 32x32 else 0 (C: 1 in every scene up to 100x100, 0 from 255x255; the threshold between is not captured), 0 / 1 = forced") \
    X(CLR_SIZE, 0, 'C', "built clear: target size (H << 16 | W); 0 = the linked container's (64x64). Must fit its render-target segment (64x64: 0x8000 bytes = 64x64 storage + tags)") \
    X(CLR_STREAM, 0, 'P', "built clear, bisect of a TA that never starts (hwqueue-5 cn-2/cn-3: replays hang with 0 chunks changed): 0 = the macOS VDM stream, 1 = only its 8 state pairs + terminator, 2 = the terminator only (what the completing built path runs)") \
    X(PML_F_PG, 3, 'H', "form of the u32 page numbers in the PM page list (PML+0x1000) and the firmware block list: 0 = raw VA >> 15, 1 = (40-bit encoded VA, agx_rnd_hw40) >> 15, 2 = raw and the PM blocks mapped a second time at +0x1000000000, 3 = encoded and the PM blocks mapped a second time at -0x1000000000 (taken at render 3; 2 and 3 also map the RTM at +0x1000000000). trf-1 raw: gPM_0 read page + 0x1000000000; trf-2 encoded: VCE0 wrote the encoded VA itself") \
    X(K3_FORM, 1, 'P', "3D list words 0x160a8 / 0x16068 / 0x10038 when their K3_ knob is not set by hand (generateRegisterListFor3D kext): 1 = kext form of a pass with R3+0x8cb = 0 (segment byte +0x281 bit 0): 0x160a8 = (accel+0x1154c & <kext address>) << 2 | accel+0x11544 >> 27 & 0x1ffffff860 | (accel+0x1154c >> 32) << 7 = 0 (no writer of either word in the static analysis: I), 0x16068 = 0x36011 | (tile bits >> 12) << 38 | 0x200 << 28 | (RTM+0x114 & 0x3ff) << 42 | (RTM+0x114 >> 12 & 0x3ff) << 52 (| 1 << 32 with layers, | 0x400000000 with R3+0x4f8), 0x10038 = 0x280 | (layers > 1); 2 = the R3+0x8cb = 1 pair (0x160a8 = 0x20, 0x16068 = 0x76011 | same bits); 0 = the old constants (0x20 with 0x36011: a pair the kext never writes)") \
    X(R3_LCOPY, 0, 'H', "1 = 3D lists 1-3 each get a copy of the list-0 kick segment and non-zero list words in the kick entry (+0x158/+0x160/+0x168); macOS always builds the four lists (kext) and the firmware selects list 1/2/3 on partial renders (F:0x18628) and 3 at the final pass (F:0x1896c); ours leave them empty") \
    X(T4_WAIT, 50, 'P', "ms the render keeps polling after both stamps for a firmware type-4 event, so the read-out shows whether the restart comes before or after the 3D stamp; 0 = stop at the stamps") \
    X(K3_RANGE, 0, 'U', "1 = the 3D list, 2 = the TA and 3D lists also write 0x10048 = min(U818 lo, 0x3fff) | min(U818 hi, 0x3fff) << 16 and 0x15078 = (lo == 0 ? 0x10 : 0) | (hi >= 0x3fff ? 0x20 : 0), as the kext does when accel+0x12f80 -> +0x54 bit 0 (K:0xbdb114:845-870, K:0xbd9160:660-680; the flag's value on this chip is U)") \
    X(U818, 0, 'C', "user block +0x818 (R3+0x8a8 / +0x8ac, K:0xb9102c:1356): {u32 lo, u32 hi}; r2_t0 {0, 0xffffffff}") \
    X(K3_XR0, 0, 'H', "extra 3D list-0 kick-segment entry 0: register number with the flag in bit 0 (0 = none), value K3_XV0 (probes such as 0x15109 = ISP scissor base)") X(K3_XV0, 0, 'H', "value of K3_XR0") \
    X(K3_XR1, 0, 'H', "extra entry 1 register") X(K3_XV1, 0, 'H', "extra entry 1 value") X(K3_XR2, 0, 'H', "extra entry 2 register") X(K3_XV2, 0, 'H', "extra entry 2 value") \
    X(K3_XR3, 0, 'H', "extra entry 3 register") X(K3_XV3, 0, 'H', "extra entry 3 value") \
    X(TA_XR0, 0, 'H', "extra TA list kick-segment entry 0: register number with the flag in bit 0 (0 = none), value TA_XV0 (e.g. 0x1c920 = R+0x1208 & ~0x3f, the kext writes it only with clusters)") X(TA_XV0, 0, 'H', "value of TA_XR0") \
    X(TA_XR1, 0, 'H', "extra TA entry 1 register") X(TA_XV1, 0, 'H', "extra TA entry 1 value") \
    X(RTM_BYTES, 0x400000, 'H', "size of the RTM buffer (regions A/B/C, then the GTP at agx_rnd_rtm_layout's offset: +0x8000 when the regions end below it, else the end of region C rounded up to 0x4000; more room for the cluster buffers of RTM+0x3c > 1: updateRenderTarget kext sets RTM+0x3c = accel+0x4dc = 2 on this chip unless the pass forces one cluster). Default 0x400000 (m2-023: 4096 x 4096 needs more than 0x40000 and a refused job is a bugcheck 0x119; the buffer is 4 MiB, the maximum; was 0x40000, 0x10000 before: a 3840x2160 target needs 0x38000, a 1920x1080 one 0x14000); taken at render 3, the GPU MMU is grow-only so a bigger buffer later means a new boot. A job whose layout does not fit is refused before the kick (render 6: \"RTM buffer too small\")") \
    X(RPL_ALIAS, 1, 'P', "default 1 since b2-38b-mesh-alias (r_mesh: the USC (UL1C0) reads the VDM state table at 0x1000000280 = VA 0x280 + 2^36, an ESL pair 0x1000000300); 1 = every replay segment is mapped a second time at its VA + 0x1000000000 (t3f-8: with two clusters gPM_1 (0xe1) reads the VDM stream at 0x18000 + 0x1000000000, the units add the 0x1ca00 base to user VAs); taken at render 9") \
    X(KEEP_SCENE, 0, 'H', "1 = the next prepare leaves the RTM (tile map), the PM structs / page list and the PB descriptor as the last run left them (a valid 3D-only stage after a TA-only stage; without it every prepare zeroes them)") \
    X(TA_RFORM, 1, 'H', "form of the TA region / TPC registers 0x1c038 0x1c9c8 (A), 0x1c078 0x1c9d8 (B), 0x1c030 0x1c9c0 (C), 0x1c0a0 (GTP): 0 = the GPU VA (the 3D form), 1 = GPU VA - 0x1000000000: the kext gives the TA getGPUVirtualAddressForUserProcess = VA - GART range base (AGXSecureMemoryMap kext, TA loader K:0xc27658 uses vt+0x160) and the 3D getGPUVirtualAddress (vt+0x158, K:0xb55a2c); the firmware rebuilds TE addresses as low 39 bits + a base from 0x1ca00 (F:0x17a80:126-137)") \
    X(FBC_UNCOMP, 0, 'H', "uncompressed render target (fb-compress-report.md section 6; agx_fbc_rt.h): bit 0 = every descriptor that names the target gets its compression marks cleared (texture and PBE store state w0 bit 61, w1 bit 63) and its tag-plane word zeroed, bit 1 (with bit 0) = keep the tag-plane word, bit 2 = pre-fill the target with plain Morton pixels of CLR_RGBA and a zero tag plane. Replay: applied when the container is staged; built clear (render 10): the attachment descriptors take the form") \
    X(GEO_SPOS, 0, 'C', "RTM+0xf8 / +0xb0 bits 63:8 with more than one sample: positions of samples 1..7, one byte x | y << 4 each in 1/16 px (halComputeGeometry kext, shift vectors kext/840/7f0..820); the replay fills it from the user RT info REC+0x854..0x888") \
    /* partial-render-report.md (2026-11-20): 3D lists 1-3 as write3DRCEBufferSPMPhase kext builds them; user words from processRenderSetup K:0xb9102c:1370-1410 */ \
    X(R3_SPM, 1, 'P', "1 = 3D lists 1 (first partial pass), 2 (later partial passes), 3 (final pass after partials) built as K:0xbe7304 does, and the kick entry names all four lists (VA always, counts); 2 = the same with 0x10038 bit 16 forced in every list (experiment); 0 = old (empty lists, list words 0); 3 = as 1, but the lists stay populated when TA_PMFLAG is set (default 1 empties them then, the kext's memoryless rule: the task notes)") \
    X(UB_6E8, 0, 'C', "user +0x6e8 (R3+0x668): background word of lists 2/3 (0x15368)") X(UB_6F0, 0, 'C', "user +0x6f0 (R3+0x670): background args of lists 2/3 (0x15370): the load program") \
    X(UB_708, 0, 'C', "user +0x708 (R3+0x7b0): partial end-of-tile word (0x15378 / 0x153b0, lists 1/2)") X(UB_710, 0, 'C', "user +0x710 (R3+0x7b8): partial end-of-tile args (0x15380 / 0x153b8)") \
    X(UB_7A8, 0, 'C', "user +0x7a8 (R3+0x6a8): depth plane for partial passes (0x15330 / 0x15328)") X(UB_7B0, 0, 'C', "user +0x7b0 (R3+0x728): depth tag plane (0x153c8 / 0x153c0)") \
    X(UB_7B8, 0, 'C', "user +0x7b8 (R3+0x6c0): stencil plane (0x15340 / 0x15338)") X(UB_7C0, 0, 'C', "user +0x7c0 (R3+0x750): stencil tag plane (0x153d8 / 0x153d0)") \
    X(UB_7C8, 0, 'C', "user +0x7c8 (R3+0x6d8): 0x15220 in lists 1/2") X(UB_7D0, 0, 'C', "user +0x7d0 (R3+0x6f0): 0x15228 in lists 1/2") \
    X(UB_7D8, 0, 'C', "user +0x7d8 u32: byte 0 bit 0 = R3+0x8c6 (list 1 0x10038 bit 16 without a depth copy), byte 1 bit 0 = R3+0x8c7 (list 3 0x10038 bit 16)") \
    X(C_F0, 0, 'C', "common+0xf0 (R3+0x510): list 3 writes it to 0x16060 when non-zero") \
    /* render-open3-report.md (2026-11-20): object (+ mesh) shader payload buffer, AGXTAChannel::bindAndRetainMeshRenderingBuffers kext */ \
    X(UB_248, 0, 'C', "user +0x248 u32: bit 0 = the pass has an object shader (parseAndValidate K:0xc10d30:173 copies it to seg+0x282, processRenderSetup K:0xb9102c:1265 to R+0x15f0); set: TA list gets reg 0x1ca48 after 0x10798 (K:0xbe94a8:747-756); 1 only in r3_mesh_object") \
    X(OPB_BYTES, 0x100000, 'P', "object payload buffer bytes, allocated at `render 3`: getObjectPayloadBufferSize kext = num_mgpus * ((num_gps << 17) / num_mgpus) = 2 * 0x80000 (ioreg num_gps 8, num_mgpus 2); the kext allocates it per TA channel (AGXTAChannel::init K:0xc25f90, newKernelResource)") \
    X(OPB_KB, 0x200, 'P', "reg 0x1ca48 bits 63:48 = TA channel +0x1d8 = ((num_gps << 17) / num_mgpus) >> 10 = 0x200 (per-mGPU slice in KiB, same function)") \
    X(OPB_F, 0, 'H', "form of the reg 0x1ca48 address: 0 = the buffer's GPU VA (kext: resource VA + offset, & ~0x3ff), 1 = VA - 0x1000000000 (the 'for user process' form, as TA_RFORM 1); the buffer is also mapped at VA + 0x1000000000 so a unit that adds 2^36 finds it") \
    /* the analysis notes (not published) (2026-11-20): what a partial render needs beyond lists 1-3 */ \
    X(UMA_ST, 1, 'H', "UMA pool firmware state for the records: bit 0 = TA rec +0x92e, bit 1 = 3D rec +0x21c8 point at a minimal _AGFIUMAPagePoolState in the PMS page (AGX_RND_PM_UMAST / _UMAST3: +8 id = UMA_SLOT, +0x6c = FW VA of a counter word that never equals +0x74, +0x7c = 0, so F:0x1e06c only counts the completion and F:0x1e8d8 returns). 0 = both 0 as before: the firmware takes a data abort at F:0x1e8e0 (FAR 0x7c) on the TA context-store completion of a partial render (fp-p2, fs-1-1, fr-c-1). Needs UMA_SLOT >= 0. Bit 2 (4) = SECRF off: without it the stand-ins (not the UMA_BIND state) carry +0x64 = 1, 'flush pending', so the kind-2 completion of a fault recovery never sets pool id 0 in the firmware's flush bitmap (the scanner would dereference the never-registered T[0].obj = NULL: FIRMWARE CRASHED pc 0x1d1a0 far 0x64; RE-ANSWER-SECRF.md). RECPOOL shows 'pend 1'") \
    X(R3_21C8, 0, 'P', "3D rec +0x21c8 = R3 UMA pool FW state (same struct as TA_R92E, the 3D pool's own). Unset: filled from UMA_ST bit 1") \
    X(UMA_BIND, 0, 'H', "UMABIND (the research notes Q4): 1 = one real pool state (Q4 values, in the PMS page at AGX_RND_PM_UMAST, shared) in the TA rec +0x92e slot; both config records carry +0x36 = its FW VA, +0x3e = 1, +0x46 = 0, and the KMD advances the counter word per kick; 0 = the stand-ins as before. Set from the KMD (registry UmaBind)") \
    X(UMA_PLIST, 0, 'H', "UMABIND: GPU VA of the pool's page list (state +0x14); set by the KMD with UMA_BIND") \
    X(UMA_BLIST, 0, 'H', "UMABIND: GPU VA of the pool's block list (state +0x30); set by the KMD with UMA_BIND") \
    X(PM_SS, 1, 'P', "PM scene state buffer (S2+0x28, regs 0x1ca30 / 0x16c38 / 0x1ca28): 0 = the page list itself (the old guess: the hardware then writes its 8-byte scene records over page-list entries 0..3, the 'ring records' of open3c), 1 = its own zeroed 0x100 bytes at PML + AGX_RND_PML_SS, as AGXParameterManagementVirtual::setupSceneState kext gives every PM slot (a separate kernel resource, 8-byte header + 8-byte entries, 64-byte aligned)") \
    /* the analysis notes (not published) round 2 (2026-11-20): the second partial pass of one render */ \
    X(TA_2CL, 0, 'H', "two-cluster TA as macOS runs it on this chip (RTM+0x3c = accel+0x4dc = 2, processRenderSetup kext; the kext's cluster buffers halComputeGeometry kext, updateGtpOnlyBuffers, loadRenderTargetMemoryData kext). Bit 0: unset knobs get R11C8 = RTM+0x10000 (per-cluster region A, reg 0x1c040 / 0x1c9d0), R11E8 = RTM+0x20000 (0xc80 bytes, reg 0x1c948), R11F0 = RTM+0x21000 (0xb80, reg 0x1c888), R11F8 = RTM+0x22000 (per-cluster PM scene state, regs 0x16c40 / 0x1ca40), TA_XR0 / TA_XV0 = reg 0x1c920 -> RTM+0x23000 (0x80), RTM_D8 = 0x200440, RTM_E0 = 4 (the fr-c-1 set, #1413 / #1651), and the RTM buffer is at least 0x40000 bytes (taken at render 3). Bit 1: also ACCEL6B8 bit 21 (configureDevice sets it for 2 mGPUs), which clears bit 63 of reg 0x1c030") \
    X(PMB_FILL, 0, 'H', "diagnostic: non-zero = every prepare fills the PM blocks with this byte (they are zero only after `render 3`; a recycled page is never zero). Tells whether a partial 3D pass finds the end of a tile list by itself or only because fresh pages read as zero") \
    /* the analysis notes (not published): the kick entry's last parent (the queue's own previous TS). encodeDependencyList kext gives it the stage's DependencyType0 \
     * (3 for a 3D kick, 2 for TA: kext stp w9 = 3, w8 = desc+0x444) when the command's AGXSPipelineDependencyType (desc+0x444) is 1, else 1 */ \
    X(DEPT_3D_OWN, 1, 'H', "dependency type of the 3D kick's own-queue parent (previous 3D TS): 1 = plain (the value so far), 3 = the kext's value for a command with pipeline dependency type 1 (R3+0x444 == 1)") \
    X(DEPT_TA_OWN, 1, 'H', "dependency type of the TA kick's own-queue parent (previous TA TS): 1 = plain (the value so far), 2 = the kext's value for a command with pipeline dependency type 1 (R+0x444 == 1)")

enum agx_rnd_knob {
#define X(id, dflt, lab, txt) AGX_RK_##id,
    AGX_RND_KNOBS(X)
#undef X
    AGX_RK_NKNOB,
    /* derived values (computed by agx_rnd_resolve from the knobs and the layout; a knob set on one of these overrides it) */
    AGX_RK_D_RA = AGX_RK_NKNOB, AGX_RK_D_RB, AGX_RK_D_RC,
    AGX_RK_D_G18, AGX_RK_D_G28, AGX_RK_D_GF0, AGX_RK_D_GF8, AGX_RK_D_G100, AGX_RK_D_G104, AGX_RK_D_G108, AGX_RK_D_G108L, AGX_RK_D_G108H, AGX_RK_D_G110, AGX_RK_D_G118, AGX_RK_D_GB8, AGX_RK_D_GBC,
    AGX_RK_D_T10140, AGX_RK_D_T1C030, AGX_RK_D_T1C950, AGX_RK_D_T10150, AGX_RK_D_T10120, AGX_RK_D_T10168, AGX_RK_D_TA5A0, AGX_RK_D_T1C8F8,
    AGX_RK_D_JOBID, AGX_RK_D_JOBREG, AGX_RK_D_CTXREG, AGX_RK_D_PMLIST, AGX_RK_D_PMDESC, AGX_RK_D_PMN, AGX_RK_D_HWM,
    AGX_RK_D_NOTE_TA, AGX_RK_D_NOTE_3D, AGX_RK_D_PM_S1, AGX_RK_D_PM_S2, AGX_RK_D_PM_S3, AGX_RK_D_PM_S4, AGX_RK_D_PM_B8, AGX_RK_D_STAMP_A_TA, AGX_RK_D_STAMP_B_TA,
    AGX_RK_D_STAMP_A_3D, AGX_RK_D_STAMP_B_3D, AGX_RK_D_VAL_TA, AGX_RK_D_VAL_3D, AGX_RK_D_TS_TA, AGX_RK_D_TS_3D, AGX_RK_D_COUNT_TA, AGX_RK_D_COUNT_3D,
    AGX_RK_D_T3_10790, AGX_RK_D_T3_A5A8, AGX_RK_D_X4F8NZ, AGX_RK_D_PMLIST_TA, AGX_RK_D_PMLIST_TA2, AGX_RK_D_PMLIST_3D, AGX_RK_D_TRA, AGX_RK_D_TRB, AGX_RK_D_OPB,
    AGX_RK_COUNT
};

/* Buffers (driver-allocated unless noted). Every one is mapped for the firmware (band FW9) and for the GPU (range 6 of context 0). */
enum agx_rnd_buf {
    AGX_RB_KQ_TA,   /* kick queue of the TA channel, 0x20000 */
    AGX_RB_KQ_3D,   /* kick queue of the 3D channel */
    AGX_RB_CH_TA,   /* channel state P (+0), header H (+0x80), record-pointer array (+0x100), record 0xf (+0x200): the REC page layout of agx_ksm */
    AGX_RB_CH_3D,
    AGX_RB_TA,      /* TA record 0x9a0 at +0, notifier (+0x1100), threshold word (+0x1200), time-stamp queue (+0x1240) */
    AGX_RB_3D,      /* 3D record 0x2240 at +0, notifier (+0x2300), threshold word (+0x2400), time-stamp queue (+0x2440) */
    AGX_RB_PMS,     /* firmware-visible parameter-manager structs: S1 +0, S2 +0x100, S3 +0x200, counter +0x300 (unused), stats +0x400, B8 +0x500, S4 +0x600 */
    AGX_RB_PML,     /* parameter manager page list (descriptor + page list) and block list */
    AGX_RB_PMB,     /* parameter-buffer heap blocks (TVB) */
    AGX_RB_RTM,     /* render-target memory: regions A, B, C (tile / tiler structures, written by the hardware), zero-filled */
    AGX_RB_STREAM,  /* TA VDM control stream */
    AGX_RB_CSW,     /* context-switch / resume state (user[0xc], common+0x1d8), zero */
    AGX_RB_ARR,     /* dummy scissor / depth-bias / PPP arrays, zero */
    AGX_RB_RT,      /* the render target: 64x64 RGBA8 = 0x4000 bytes, sentinel-filled */
    AGX_RB_USER,    /* user-side pages for replayed capture blobs (attachment descriptors, BGO / EOT programs and arguments) */
    AGX_RB_OPB,     /* object shader payload buffer (reg 0x1ca48, OPB_BYTES), zeroed, also mapped at +0x1000000000 */
    AGX_RB_COUNT
};

#define AGX_RND_STREAM_VA_OFF 0u
#define AGX_RND_TA_NOTE 0x1100u
#define AGX_RND_TA_THR  0x1200u
#define AGX_RND_TA_TSQ  0x1240u
#define AGX_RND_3D_NOTE 0x2300u
#define AGX_RND_3D_THR  0x2400u
#define AGX_RND_3D_TSQ  0x2440u
#define AGX_RND_PM_S1 0x000u
#define AGX_RND_PM_S2 0x100u
#define AGX_RND_PM_S3 0x200u
#define AGX_RND_PM_CNT 0x300u
#define AGX_RND_PM_STAT 0x400u
#define AGX_RND_PM_B8 0x500u
#define AGX_RND_PM_S4 0x600u
#define AGX_RND_PM_CUR 0x700u   /* PM_FWBL: {u32 head, u32 write} block cursor pair (S1+0x4c points here) */
#define AGX_RND_PM_FWBL 0x800u  /* PM_FWBL: firmware block list, 8 bytes per block, u32 page number (VA >> 15) of the block start (S1+0x44) */
#define AGX_RND_PM_UMAST 0x1800u  /* UMA_ST bit 0: the TA record's _AGFIUMAPagePoolState (0x88 bytes), its counter word at +0x100 */
#define AGX_RND_PM_UMAST3 0x1a00u /* UMA_ST bit 1: the 3D record's, counter word at +0x100 */
#define AGX_RND_PM_UMACNT 0x100u
#define AGX_RND_PML_SS 0x400u     /* PM_SS 1: PM scene state inside the PML buffer (page list stays at +0x1000) */
#define AGX_RND_PM_RING 384u    /* PM_FWBL: S1+0x38 ring size (blocks) */
#define AGX_RND_GTP_OFF 0x8000u /* GTP: the buffer inside RTM, at least this offset (regions A / B / C of every target up to 1920x1080 end below it); agx_rnd_rtm_layout places it after the regions when they end higher */
#define AGX_RND_R6_BASE (AGX_KSM_GPU_R6_BASE + 0x4000000ull) /* 64 MiB into range 6: past every agx_ksm buffer */
/* replay mode 2: the 0x100_xxxx (data heap) segments move here. clear-nothing-report.md: the VDM6 stream field holds VA bits 41:6 in a split whose bits 37:34 are seen
 * only as 0, and the SH4 descriptor field 44 bits, so the target stays in the captured 2^40 window (0x100_2000_0000: below the gen-layout window 0x100_4000_0000) */
/* a multi instance (agx_rnd.guat set) lays its range-6 buffers out like the single instance (same order, sizes and alignment) but in a window of its own, mapped in context 0 AND, for most
 * buffers, in its user context at the SAME VA, so a VA written into a record / kick entry / register list is valid in whichever context reads it. Window k = AGX_RND_S6_BASE + k * STRIDE:
 * 512 MiB into range 6 (past the single instance's window at 64 MiB and every agx_ksm buffer, below the far UMA pool at 1 GiB), 64 MiB per slot (2 slots used; 8 fit). Which buffers go to
 * context 0 (hardware: the kick state machine, requestor 0xdb gKSM_DSFR, reads the kick entries there, f9-5; the render command engine, requestor 0xd8, reads the register lists of the TA / 3D
 * record buffers there, n2-1 / n3-1 / n4-1) and which stay in the user context only is decided by the two masks has the evidence per buffer */
#define AGX_RND_S6_BASE (AGX_KSM_GPU_R6_BASE + 0x20000000ull)
#define AGX_RND_S6_STRIDE 0x4000000ull
/* slots 0..7 below the far UMA pool (512 MiB .. 1 GiB into range 6); slots 8..19 above it: the pool is 32 blocks of 4 MiB = 128 MiB from AGX_KSM_UMAB_FAR_VA (1 GiB), its page list and block list
 * follow at most 1 MiB later, so 1.25 GiB is clear of it and 12 more windows of 64 MiB end exactly at 2 GiB, the end of the driver-owned span of range 6 (agx_gpuva.c RESERVED_SPAN,
 * agx_m2_reservations): no VA contract with the UMD changes. 20 windows of 64 MiB; pool-001 adds 11 of 32 MiB below (AGX_RND_S6_BASE3). */
#define AGX_RND_S6_BASE2 (AGX_KSM_GPU_R6_BASE + 0x50000000ull)
#define AGX_RND_S6_LOW_SLOTS 8u
#define AGX_RND_S6_MID_SLOTS 20u /* slots 0..19: the 64 MiB windows above */
/* pool-001: slots 20..30 in 32 MiB windows from 160 MiB to 512 MiB into range 6 (past the single instance's window at 64 MiB, whose 64 MiB end at 128 MiB, and below slot 0's window): a light slot
 * (AGX_GPU_POLICY_LIGHT_*: 8 MiB heap, about 14.5 MiB with its buffers and their alignment) fits with room to spare; a full-heap slot is always slot 0. Still inside the driver-owned 2 GiB
 * (no VA contract with the UMD changes). 31 slots: the HW-buffer ID of slot k is k + 1 and the firmware's in-use set of HW-buffer IDs (DAT_72d20) is read as a bit set whose width is INFERRED
 * (CONTEXTS.md section 1), so the IDs stay below 32: slot 31 would need ID 32. */
#define AGX_RND_S6_BASE3 (AGX_KSM_GPU_R6_BASE + 0xa000000ull)
#define AGX_RND_S6_STRIDE3 0x2000000ull
#define AGX_RND_S6_SLOTS 31u
/* the range-6 window of slot k (k < AGX_RND_S6_SLOTS) */
static inline uint64_t agx_rnd_s6_window(unsigned k)
{
    if (k < AGX_RND_S6_LOW_SLOTS)
        return AGX_RND_S6_BASE + (uint64_t)k * AGX_RND_S6_STRIDE;
    if (k < AGX_RND_S6_MID_SLOTS)
        return AGX_RND_S6_BASE2 + (uint64_t)(k - AGX_RND_S6_LOW_SLOTS) * AGX_RND_S6_STRIDE;
    return AGX_RND_S6_BASE3 + (uint64_t)(k - AGX_RND_S6_MID_SLOTS) * AGX_RND_S6_STRIDE3;
}
/* the size of the window that starts at win6 (a value agx_rnd_s6_window returned; the instance's buffers must end inside it) */
static inline uint64_t agx_rnd_s6_window_bytes(uint64_t win6)
{
    return win6 >= AGX_RND_S6_BASE3 && win6 < AGX_RND_S6_BASE ? AGX_RND_S6_STRIDE3 : AGX_RND_S6_STRIDE;
}
#define AGX_RND_C0_ONLY ((1u << AGX_RB_KQ_TA) | (1u << AGX_RB_KQ_3D)) /* context 0 only (the compute queue is mapped the same way and works) */
#define AGX_RND_C0_BOTH ((1u << AGX_RB_CH_TA) | (1u << AGX_RB_CH_3D) | (1u << AGX_RB_TA) | (1u << AGX_RB_3D) | (1u << AGX_RB_PMS) | (1u << AGX_RB_PML) | (1u << AGX_RB_PMB) | (1u << AGX_RB_RTM) | (1u << AGX_RB_CSW))
/* SECS0 (SECPLAN section 8): the mapping policy word "RenderUserOff". Bit i (AGX_RB_*) set = render buffer i is NOT mapped in the user context of its slot (it stays in context 0, at its VA).
 * Only the nine AGX_RND_C0_BOTH buffers can be switched (the kick queues are context-0 only already, every other buffer exists in the user context only). Default 0 = today's masks
 * (c0_only = AGX_RND_C0_ONLY). The effective set of a slot is agx_rnd_policy_c0_only(policy). */
/* SECDEF: PML, PMB and RTM are never switchable: the GPU reads / writes them through the user context (SECTRIALS on 199: removing PML or PMB hangs every render job, removing RTM wedged the firmware).
 * They are outside the valid set, so no registry value or g->render_user_off can remove them (agx_params_read logs the refused bits). */
#define AGX_RND_USER_OFF_KEEP ((1u << AGX_RB_PML) | (1u << AGX_RB_PMB) | (1u << AGX_RB_RTM))
#define AGX_RND_USER_OFF_VALID (AGX_RND_C0_BOTH & ~AGX_RND_USER_OFF_KEEP)
/* SECDEF: the code default of RenderUserOff = the set proven on hardware (S3HW 0x7c, SECTRIALS CSW): a registry value overrides it, 0 = the package-199 masks */
#define AGX_RND_USER_OFF_DEFAULT ((1u << AGX_RB_CH_TA) | (1u << AGX_RB_CH_3D) | (1u << AGX_RB_TA) | (1u << AGX_RB_3D) | (1u << AGX_RB_PMS) | (1u << AGX_RB_CSW))
#define AGX_RND_PG_ALIAS 0x1000000000ull /* PML_F_PG 2: offset of the second PM-block mapping */
#define AGX_RND_RPL_HI 0x10020000000ull

struct agx_rnd_cfg {
    uint64_t v[AGX_RK_COUNT];
    uint8_t set[AGX_RK_COUNT];
};
struct agx_rnd_lay { /* where the buffers are; filled by agx_rnd_alloc, or by a test */
    uint64_t gpu[AGX_RB_COUNT], fw[AGX_RB_COUNT];
    uint64_t stamp_fw;  /* FW VA of the stamp page of agx_ksm (word A of index i at +4i, B at +0x2000 + 4i) */
    uint64_t hwm_gpu;   /* GPU VA of the HW-metrics buffer of agx_ksm (0 = none) */
    uint64_t ts_ta, ts_3d; /* kick-queue TS of the two entries */
    uint32_t val_ta, val_3d; /* stamp values */
    uint32_t count_ta, count_3d; /* record counters (+4) */
    uint64_t job; /* job id */
};

/* the analysis notes (not published): did GFX1's power-on init sequence (F1:0x9c7c) reach the gated core registers? Inputs are live reads of 0x10108 (line 444 / 458
 * writes 0x40001), 0x15110 (:502, 0x40001), 0x10158 (:778 / :818, 0x1000) and 0x10028 (:1073 / :1099, bits 8, 9, 28, 29 cleared). 0x40000 / 0 / bits set are the
 * reset values every boot word without power block +0xa4 shows (fy-3). Returns AGX_RND_INIT_*. */
enum { AGX_RND_INIT_GATED = 0, AGX_RND_INIT_RESET = 1, AGX_RND_INIT_FULL = 2, AGX_RND_INIT_MIXED = 3 };
unsigned agx_rnd_init_state(uint64_t r10108, uint64_t r15110, uint64_t r10158, uint64_t r10028);
const char *agx_rnd_init_state_name(unsigned st);

const char *agx_rnd_knob_name(unsigned id);
char agx_rnd_knob_label(unsigned id);
const char *agx_rnd_knob_text(unsigned id);
uint64_t agx_rnd_knob_default(unsigned id); /* the table default (derived ids: 0) */
void agx_rnd_cfg_reset(struct agx_rnd_cfg *c);
/* set knob id (AGX_RK_*) to v; AGX_EINVAL for id >= AGX_RK_COUNT */
agx_status agx_rnd_cfg_set(struct agx_rnd_cfg *c, unsigned id, uint64_t v);
/* ---- heap-growth service as the DEFAULT of the EL2 monitor. Pure policy, no hardware, no allocation; the Windows driver does not call it, so its
 * knob defaults (the table above) are unchanged. The four knobs of the group are PM_BLOCKS (0x30: heap blocks, here the MAXIMUM the pool holds), PM_EXPOSE (0x32: blocks
 * listed at the start of every job), TA_PMFLAG (0x3a: TA +0x892, the gate of the firmware's event 6) and GROW (0x0d: the reply to event 6). The plan is made before agx_rnd_alloc
 * (the heap is allocated once) and again before every job (then the allocated heap is the maximum). A knob of the group set by the operator wins: the policy then touches none of
 * the four (the old experiment command lines behave as they did). */
#define AGX_RND_GROW_EXPOSE 4u              /* blocks listed at the start of a job: the minimum heap of the kext (2 MiB), the same as the old default, so a plain set sees no difference */
#define AGX_RND_GROW_CAP 128u               /* largest maximum chosen by default: 64 MiB, the largest heap proven on hardware (set 79 with PM_BLOCKS 0x80) */
#define AGX_RND_GROW_MIN 8u                 /* below this maximum the service is not switched on (set 78 needs 7 blocks) */
#define AGX_RND_GROW_RESERVE_MB 48u         /* pool kept for everything else after boot: render 3's other buffers and the largest replay staging seen in a regression boot (46.1 MiB) */
#define AGX_RND_GROW_WIN_SLACK 0x200000ull  /* window of a multi instance: alignment slack of its buffers */
#define AGX_RND_GROW_LOG_FIRST 3u           /* requests per job whose EVENT 6 / devctl 8 lines are printed; the rest are counted */
enum { AGX_GROW_LIM_NONE, AGX_GROW_LIM_CAP, AGX_GROW_LIM_POOL, AGX_GROW_LIM_WINDOW, AGX_GROW_LIM_LIST, AGX_GROW_LIM_ALLOC };
enum { AGX_GROW_HAND_BLOCKS = 1, AGX_GROW_HAND_EXPOSE = 2, AGX_GROW_HAND_GATE = 4, AGX_GROW_HAND_REPLY = 8 };
struct agx_rnd_grow_in {
    const struct agx_rnd_cfg *cfg;
    const uint8_t *autos;        /* struct agx_rnd.autos (NULL = none) */
    _Bool allocated;             /* the heap exists: its size is the maximum */
    uint64_t pmb_bytes;          /* the allocated heap in bytes (allocated only) */
    _Bool pool_known;
    uint64_t pool_free;          /* bytes left in the pool before this instance's buffers */
    uint64_t reserve;            /* bytes the policy leaves for everything else (AGX_RND_GROW_RESERVE_MB) */
    unsigned share;              /* instances that still have to take a heap from this pool, this one included (>= 1) */
    uint64_t window;             /* bytes of this instance's range-6 window (0 = none) */
};
struct agx_rnd_grow_plan {
    unsigned on;                 /* the policy switches the service on */
    unsigned hand;               /* AGX_GROW_HAND_*: group knobs the operator set (the policy then leaves all four) */
    unsigned expose, blocks, gate, reply; /* what apply sets (on) */
    unsigned limit;              /* AGX_GROW_LIM_*: what bounded blocks */
    unsigned by_cap, by_pool, by_window, by_list; /* each bound in blocks (0xffffffff = no bound) */
    uint64_t block_bytes, others;/* PM_BLOCK_BYTES; the bytes of the other 14 buffers */
};
void agx_rnd_grow_plan(const struct agx_rnd_grow_in *in, struct agx_rnd_grow_plan *p);
/* apply: on: set the four knobs (blocks only while not allocated) and mark them in autos; not on: drop every value the policy put there (PM_BLOCKS too: an allocated heap then lists the old 4 blocks and the rest stays unused) */
void agx_rnd_grow_apply(struct agx_rnd_cfg *c, uint8_t autos[AGX_RK_COUNT], const struct agx_rnd_grow_plan *p, _Bool allocated);
/* the operator sets / resets a knob by hand: it stops being the policy's */
void agx_rnd_grow_hand(uint8_t autos[AGX_RK_COUNT], unsigned id);

/* Resolve every value: val[id] = the knob if set, else its default; derived values and layout-dependent defaults are computed from the knobs and lay.
 * AGX_EINVAL on a geometry the formulas do not cover (samples != 1, tile not 16/32, PASSES != 1) unless the derived ids are set by hand. */
agx_status agx_rnd_resolve(const struct agx_rnd_cfg *c, const struct agx_rnd_lay *lay, uint64_t val[AGX_RK_COUNT]);
/* bytes of a buffer (depends on the PM and render-target knobs) */
uint32_t agx_rnd_buf_bytes(const struct agx_rnd_cfg *c, unsigned b);

/* Geometry of one render target: halComputeGeometry kext for one sample / one pass (the formulas, P; their inputs are knobs). */
struct agx_rnd_geom {
    uint64_t a_bytes, b_bytes, c_bytes; /* RTM+0x10, +0x30, +0x260: the three regions */
    uint32_t r18, r28, r100, r104, r110, r114, r118, rb8, rbc;
    uint64_t rf0, rf8, r108;
    uint32_t rc8, rcc; /* float bits of 1.732051 / W and / H (RTM+0xc8 / +0xcc) */
};
agx_status agx_rnd_geom(const uint64_t *val, struct agx_rnd_geom *g);

/* Where everything of one target sits in the RTM buffer (a parallel work stream-fixes, defect 3; val = resolved values, i.e. after the RB_OFF / RC_OFF / R11A8 derivation of agx_rnd_resolve):
 *   regions A / B / C end at regions_end = max(RA_OFF + a_bytes, RB_OFF + b_bytes, RC_OFF + c_bytes);
 *   the GTP buffer (RTM + R+0x11a8 bytes, written by the tiler) starts at gtp_off = max(AGX_RND_GTP_OFF, regions_end rounded up to 0x4000); with TA_2CL bit 0 and a GTP that would end
 *   above 0x10000 it starts after the cluster buffers (RTM+0x10000..+0x23080) at 0x24000 or higher;
 *   need = the bytes of RTM the job touches = max(gtp_off + gtp_bytes, regions_end, 0x24000 with TA_2CL), rounded up to the 0x4000 page.
 * Every target whose regions end at or below 0x8000 (up to 1920x1080 with one layer: they end at 0x4200) keeps today's gtp_off = 0x8000. gtp_bytes = 0 without the GTP knob. */
struct agx_rnd_rtm_lay {
    uint64_t regions_end, gtp_off, gtp_bytes, need;
};
agx_status agx_rnd_rtm_layout(const uint64_t *val, struct agx_rnd_rtm_lay *l);
/* PERF.md item 1 (agx_dev.rtm_zero_need, registry RtmZeroNeed): how many bytes from the start of the RTM buffer (buf_bytes) agx_rnd_prepare zeroes and cleans. off (or no valid layout, or a
 * history that is not this buffer's) = the whole buffer, as always. on = max(need, hw) rounded up to a 16 KiB page and capped at buf_bytes: need = the layout of this job (agx_rnd_rtm_layout; what
 * the tiler writes and the 3D reads), hw = the largest layout an earlier job of this buffer used since the last zeroing (what may be non-zero). With the old 0x10000 / 0x40000 buffers every proven job
 * zeroed at least its need: the same bytes are zero here. */
uint64_t agx_rnd_rtm_zero_span(uint64_t buf_bytes, _Bool on, _Bool lay_ok, uint64_t need, _Bool hw_ok, uint64_t hw);

/* Builders: records, register lists and kick entries, all from resolved values. rec_gpu = the GPU VA of the record's page (lists are read through it). */
agx_status agx_ksm_ta_reglist(const uint64_t *val, uint64_t rec_gpu, void *rec);
agx_status agx_ksm_ta_record(const uint64_t *val, uint64_t rec_gpu, void *rec);       /* header + fields + reglist */
agx_status agx_ksm_3d_reglist(const uint64_t *val, uint64_t rec_gpu, void *rec);
agx_status agx_ksm_3d_record(const uint64_t *val, uint64_t rec_gpu, void *rec);
/* the 0x200-byte kick entries (ts, parents); rec_fwva / p_fwva: FW VAs of the record and of the channel state P; list words from the record */
agx_status agx_ksm_ta_kick(const uint64_t *val, uint64_t rec_gpu, uint64_t rec_fwva, uint64_t p_fwva, uint64_t ts, uint64_t prev_ts, uint64_t prev3d_ts, const void *rec, void *slot200);
agx_status agx_ksm_3d_kick(const uint64_t *val, uint64_t rec_gpu, uint64_t rec_fwva, uint64_t p_fwva, uint64_t ts, uint64_t prev_ts, uint64_t ta_ts, const void *rec, void *slot200);
/* The TA control stream (STREAM_WORDS words at the start of the page, zero after) */
void agx_rnd_stream(const uint64_t *val, void *page, size_t bytes);
/* Fill the parameter-manager firmware structs (page PMS), the PM page / block lists (page PML) and the PM descriptor; lay needed for the VAs */
agx_status agx_rnd_pm_fill(const uint64_t *val, const struct agx_rnd_lay *lay, void *pms, void *pml, uint32_t pml_bytes);
/* PM_VAFORM: the address the kext-style 40-bit encoders get for a buffer at GPU VA gpu / FW VA fw */
uint64_t agx_rnd_pm_addr(const uint64_t *val, uint64_t gpu, uint64_t fw);
/* the 40-bit hardware form of a: bit 39 = bit 42 of a, bits 38:0 = ((bit 42 ? 0 : 0x7000000000) + a) & 0x7fffffffff (reg 0x1c910 without its flag, descriptor words 0/1) */
uint64_t agx_rnd_hw40(uint64_t a);
/* halLoadPBDesc kext: update the 16-byte PB descriptor e[4] (in place, old bits kept as the kext keeps them) from the page list address a (S1+0x28),
 * the page count (S1+0x34) and the descriptor ring state ring[4] = {head, tail, wrap, valid} (HWPB+0x34; 0 on a fresh manager); agx_rnd_pbd_va decodes the address back
 * (40-bit hardware form, agx_rnd_hw40) */
void agx_rnd_pbd_entry(uint64_t a, uint32_t count, const uint32_t ring[4], uint32_t e[4]);
uint64_t agx_rnd_pbd_va(const uint32_t e[4]);
/* the VA the hardware reads for an encoded 40-bit field f (bit 39 clear): f + 0x1000000000 in 40 bits (a carry into bit 39 = the kernel half), the inverse of agx_rnd_hw40 for low-half VAs
 * (ta0-2b / ta0-2: 0x6204091000 -> 0x7204091000, 0x7204090000 -> 0x8204090000); bit 39 set (kernel half) is returned as it is */
uint64_t agx_rnd_hw_va(uint64_t f);
/* the value of the nth entry (from 0) for register reg in the TA list (is3d 0) or 3D list 0 (is3d 1) of a built record; 1 found, 0 not */
int agx_rnd_list_value(const void *rec, unsigned is3d, uint32_t reg, unsigned nth, uint64_t *v);
/* the TA / 3D list registers that carry an address (ta-zero-report.md step 1): reg, nth write, short name */
struct agx_rnd_ptrreg { uint32_t reg; uint8_t nth, is3d; const char *name; };
const struct agx_rnd_ptrreg *agx_rnd_ptr_regs(unsigned *n);
/* Notifier + threshold word + time-stamp queue of one job in its record page at note_off (ta/3d) */
/* List the blocks from_blocks .. to_blocks - 1 of the heap in the page / block lists (answer to a growth request). AGX_EINVAL on a bad range. */
agx_status agx_rnd_pm_expose(const uint64_t *val, const struct agx_rnd_lay *lay, void *pml, uint32_t pml_bytes, unsigned from_blocks, unsigned to_blocks);
/* PM_FWBL: after agx_rnd_pm_expose(.., to_blocks) move the firmware block cursor (S1+0x4c target +4) so F:0x20dc4 consumes the new blocks (devctl 8 path) */
void agx_rnd_pm_advance(void *pms, unsigned to_blocks);
void agx_rnd_notifier(void *page, uint32_t note_off, uint64_t page_fw, uint32_t id);
/* Read-back verdict of the render target: words that are still the sentinel, words equal to the clear colour, others; first[] = first 4 words */
struct agx_rnd_rt_res { uint32_t words, sentinel, clear, other, first[4]; };
void agx_rnd_rt_check(const void *rt, uint32_t bytes, uint32_t sentinel, uint32_t clear, struct agx_rnd_rt_res *r);
/* Tag plane of a compressed render target (clear-nothing-report.md): bytes equal to 0x7f (uncompressed), 0x03 (the solid-clear tag of r_clear), 0, other */
struct agx_rnd_tag_res { uint32_t bytes, t7f, t03, zero, other; uint8_t first[8]; };
void agx_rnd_tag_check(const void *tag, uint32_t bytes, struct agx_rnd_tag_res *r);
/* The replayed render target segment before a run (RPL_TAG): storage = sentinel, tag plane = macOS pre-pass state; tag 0 = sentinel over all seg_bytes */
void agx_rnd_rt_prefill(void *seg, uint32_t seg_bytes, uint32_t storage_bytes, uint32_t sentinel, unsigned tag);
/* Memory-change scan (MEMSCAN): FNV-1a hash per AGX_RND_SNAP_CHUNK bytes. agx_rnd_snap fills h[agx_rnd_snap_n(bytes)]; agx_rnd_snap_diff compares the memory
 * now against h and returns the number of changed chunks, writing up to max merged ranges {offset, length} (bytes) to rng and their count to *nrng */
#define AGX_RND_SNAP_CHUNK 256u
static inline uint32_t agx_rnd_snap_n(uint32_t bytes) { return (bytes + AGX_RND_SNAP_CHUNK - 1) / AGX_RND_SNAP_CHUNK; }
void agx_rnd_snap(const void *p, uint32_t bytes, uint32_t *h);
uint32_t agx_rnd_snap_diff(const void *p, uint32_t bytes, const uint32_t *h, uint32_t (*rng)[2], unsigned max, unsigned *nrng);
/* Region headers the TA wrote (RTM regions A / B, tri-3d-empty-report.md): packed 5-byte little-endian entries, each a 40-bit tile-list pointer | flags
 * (trf-3: 0x7204108002 = PM block page + 0x8000 | 2). Writes the first max entries to e and returns how many of the bytes / 5 entries are non-zero. */
unsigned agx_rnd_rgn_decode(const void *p, size_t bytes, uint64_t *e, unsigned max);
/* A kick-entry list word (+0x150 + 8n, encodeKickEntry kext): bits 37:0 = list VA >> 5, bits 49:43 = entry count */
static inline uint64_t agx_rnd_lw_va(uint64_t w) { return (w & 0x3fffffffffull) << 5; }
static inline unsigned agx_rnd_lw_count(uint64_t w) { return (unsigned)(w >> 43) & 0x7f; }
/* Firmware event 6 (heap growth request), layout PROVEN: drainFirmwareEventRing kext case 6 reads dwords {6, ctx (0xffffffff or < FW context count), slot = HW-buffer ID (<= 0x7e), counter, subpipe (<= 0x3f), u64 at +0x14} */
struct agx_rnd_grow { uint32_t ctx, slot, counter, subpipe; uint64_t halt; };
void agx_rnd_grow_decode(const uint32_t e[AGX_FWRING_DWORDS], struct agx_rnd_grow *g);
/* devctl 8 payload {grown, slot, ctx, counter, subpipe, halt u64} into the 60-byte payload; layout PROVEN: allocateMemoryEvent kext builds {u32 8, u32 growImmediately() result, u64 {slot, ctx}, u64 {counter, subpipe}, u64 halt, 0x20 zero bytes} */
void agx_rnd_grow_reply(const struct agx_rnd_grow *g, uint32_t grown, uint8_t payload[60]);

/* TSV of every field of the four tables (TA record, TA list, 3D record, 3D list): section, offset or register, flag, source expression, label, default value.
 * Row i of agx_rnd_row_count(); val from agx_rnd_resolve. Used by the host test to write the analysis notes and to count the labels. */
unsigned agx_rnd_row_count(void);
int agx_rnd_row(unsigned i, const uint64_t *val, char *out, size_t cap);
char agx_rnd_row_label(unsigned i);

/* the pre-pass images: zero over off..off+len of the stage, then each run {off, len, byte}; or, when img is set, the len bytes of img (a target whose macOS
 * pre-pass contents are no runs over zero: a Load / prefilled target, AGXEXP02 descriptor flag 1) (pure; host-tested) */
struct agx_rnd_pre { uint32_t off, len, nrun; uint32_t run[4][3]; const uint8_t *img; };
void agx_rnd_pre_apply(void *stage, uint32_t stage_bytes, const struct agx_rnd_pre *p, unsigned n);
/* replay of a captured macOS pass (agx_render_replay.h): staging memory holding the captured segments, each mapped at its planned GPU VA */
#define AGX_RPL_MAXSEG 40u
#define AGX_RPL_MAXPRE 8u
/* The staging arena of mode 1 (captured VAs): one buffer for the whole boot in which the stage offset of a page is a function of its captured VA alone
 * (three VA windows laid back to back, AGX_RPL_ARENA_WINS; agx_rpl_arena_off / agx_rpl_arena_va). A page keeps its translation for the whole boot, so a second
 * DIFFERENT container can be staged in the same boot under Ruling D-11 (the UAT is grow-only while the firmware is live): pages already mapped get the new bytes,
 * pages the new container adds are mapped, nothing is unmapped and no valid leaf is replaced. Pages of an earlier container that the new one does not name stay
 * mapped and are zeroed. The 130 gate-12 / batch-2 / batch-3 containers lie in 0..0x74000, 0x350000..0x358000 (b3_clrdsLC, b3_stincst) and
 * 2^40..2^40 + 0x518000 (219 distinct pages in all). */
#define AGX_RPL_ARENA_WINS {{0, 0x80000u}, {0x340000ull, 0x40000u}, {1ull << 40, 0x580000u}} /* {first VA, bytes}, in stage order */
#define AGX_RPL_ARENA_HI_OFF 0xc0000u /* the stage offset of VA 2^40 */
#define AGX_RPL_ARENA_BYTES 0x640000u
#define AGX_RPL_ARENA_PAGES (AGX_RPL_ARENA_BYTES / 0x4000u)
struct agx_vmap;
struct agx_rnd_rpl {
    _Bool on;
    _Bool ext_pre_ok;            /* M2 (agx_gpu_submit_render_proc): cfg_pre holds the instance's pristine knobs; kept across submissions */
    const struct agx_vmap *pvm;  /* DWMSEG.md: during a process submission (agx_gpu_submit_render_proc) the process's extent list, which the range checks ask (agx_vmap_covers_gpu); nseg is 0 then. NULL otherwise */
    unsigned nseg;
    void *stage;
    uint64_t stage_pa;
    uint32_t stage_bytes;
    uint64_t dst[AGX_RPL_MAXSEG];
    uint32_t size[AGX_RPL_MAXSEG];
    uint64_t src[AGX_RPL_MAXSEG]; /* captured GPU VA of each segment (read-outs find a captured address in the stage) */
    uint32_t off[AGX_RPL_MAXSEG]; /* offset of each segment in stage */
    uint8_t rec[0x9d0];          /* the relocated user block */
    uint32_t rt_off, rt_bytes;   /* the render target segment inside stage (rt_bytes 0: none) */
    uint64_t rt_gpu;
    uint8_t alias[AGX_RPL_MAXSEG]; /* RPL_ALIAS: segment i also mapped at dst[i] + 0x1000000000 */
    /* gate 12 (AGXEXP02, openboot agx_rplfile.h): the macOS pre-pass image of every compared target, written over the target after the RT_SENTINEL / RPL_TAG
     * prefill, at load and before every run (agx_rnd_prepare); npre 0 = none (the old single-target prefill alone) */
    struct agx_rnd_pre pre[AGX_RPL_MAXPRE];
    unsigned npre;
    /* the staging arena (AGX_RPL_ARENA_*): arena = the loaded replay is staged in it (stage == arena_va); arena_va / arena_pa and the two page bitmaps (mapped at the
     * captured VA / also at + AGX_RND_PG_ALIAS) outlive an unload and are released only by agx_rnd_free */
    _Bool arena;
    void *arena_va;
    uint64_t arena_pa;
    uint8_t amap[AGX_RPL_ARENA_PAGES / 8], aalias[AGX_RPL_ARENA_PAGES / 8];
    /* the knobs before the load and as the load left them: an unload puts back every knob the load changed and nobody changed since (a second container must not
     * inherit the user-block knobs of the first) */
    struct agx_rnd_cfg cfg_pre, cfg_post;
    /* the own-buffer replay of this boot (mode 2, or a container outside the arena windows), kept after it is retired: its mappings can never be removed while the
     * firmware is live (Ruling D-11), so a later set is checked against them: staged in the arena beside them when no VA overlaps (design a), or restaged in place when
     * every segment lies inside one of these extents (design b). have = the buffer and its mappings exist; stage / bytes: the buffer; dst / size / off / alias: the
     * extents as the first own-buffer load mapped them (a later in-place restage never changes them) */
    struct {
        _Bool have;
        void *stage;
        uint64_t stage_pa;
        uint32_t bytes;
        unsigned nseg;
        uint64_t dst[AGX_RPL_MAXSEG];
        uint32_t size[AGX_RPL_MAXSEG], off[AGX_RPL_MAXSEG];
        uint8_t alias[AGX_RPL_MAXSEG];
    } own;
};

/* ---- CHAIN stage 1 (RE-ANSWER-PERFPIPE.md section 2, registry ChainPasses, default 0): per-pass slots of one render instance ----
 * A chained blob kicks its passes one after the other WITHOUT waiting for the previous pass (the kext's way: one kick-ring entry per pass, ordered on the GPU side by the parent fields), so every pass
 * needs buffers the CPU does not overwrite while the previous pass still runs. A slot is that set of buffers: the ones a job rewrites at every prepare (TA record page, 3D record page, the PM
 * structs, the PM page list, the render-target memory, the TA stream, the context-switch state). Shared by all slots: the parameter-buffer heap blocks (PMB: the passes run one after another on
 * the GPU, TA(n+1) waits for 3D(n)), OPB, ARR, RT, USER, the two kick rings (KQ_*) and the two channel pages (CH_*): one queue pair per instance, as the kext has one TA and one 3D channel per command queue.
 * Slot 0 is the instance's own buffer set (struct agx_rnd.b[]): an instance with chain.n == 1 is exactly what it was before. While slot s is the SELECTED one (agx_rnd_slot_select) struct agx_rnd.b[] and
 * .lay hold slot s's seven buffers in the AGX_RND_SLOT_BUFS places and everything agx_rnd_prepare / agx_rnd_kick / the event-6 reply read or write goes to slot s; chain.s[cur] is then stale.
 * HW-buffer IDs: slot 0 keeps the instance's PM_PAGES (1 + slot of the context), the extra slots 1..n-1 take chain.id_extra0 + s - 1 (agx_gpu_rctx_create_policy: AGX_RND_CHAIN_ID0 + 7 * context slot), all <= 0x7e. */
#define AGX_RND_CHAIN_SLOTS 8u      /* == AGX_SUBMIT_MAX_PASSES: one slot per pass of a blob */
#define AGX_RND_CHAIN_LATE_RTM_KIB 512u /* DWMCHAIN: the RTM of an extra slot of a late instance (ChainLate) when ChainRtmCap is 0: RTMCAP's measured need of a 4K pass is about 304 KiB, a 1080p one under 100 KiB; a pass that needs more runs serially (chain_eligible) */
#define AGX_RND_CHAIN_ID0 32u       /* first HW-buffer ID of the extra slots (the contexts' own IDs are 1 + slot < 32); OPEN(the firmware's in-use ID set DAT_72d20 is read as a bit set of INFERRED width, CONTEXTS.md section 1) */
#define AGX_RND_CHAIN_ID_MAX 0x7eu  /* the event-6 slot field (<= 0x7e) */
#define AGX_RND_CHAIN_FW_STRIDE 0x100000ull /* DWMCHAIN2: FW VA bytes of one extra slot in the fixed range (a slot with the 512 KiB RTM cap takes about 656 KiB) */
#define AGX_RND_CHAIN_FW_INST_BYTES ((AGX_RND_CHAIN_SLOTS - 1u) * AGX_RND_CHAIN_FW_STRIDE)
#define AGX_RND_SLOT_NBUF 7u
#define AGX_RND_SLOT_CFG_OFF 0x400u /* record 0xf of extra slot s (s >= 1) in the TA / 3D channel page: AGX_RND_SLOT_CFG_OFF + 0x100 * (s - 1), behind the NOP record (agx_chan.h AGX_KSM_PG_NOP 0x300) */
/* the buffer ids a slot owns, index = place in struct agx_rnd_slot.b */
unsigned agx_rnd_slot_buf(unsigned i);
struct agx_rnd_slot {
    struct agx_ksm_buf b[AGX_RND_SLOT_NBUF];
    uint64_t rtm_hw;           /* struct agx_rnd.rtm_hw / rtm_hw_va / exposed of this slot (swapped with the buffers) */
    void *rtm_hw_va;
    uint32_t exposed;
    uint64_t rtm_pz_need;      /* RTMCAP (RtmZeroPass 0): the layout need the RTM of this slot was last zeroed for; valid while rtm_pz_va is the buffer's va (swapped with the buffers) */
    void *rtm_pz_va;
    uint32_t hwid;             /* its HW-buffer ID (PM_PAGES) */
    uint32_t val_ta, val_3d;   /* the stamp values of the last kick of this slot (0 = never kicked) */
};
struct agx_rnd_chain {
    unsigned want;             /* set by the creator before agx_rnd_alloc: slots wanted (0 / 1 = none) */
    uint64_t rtm_cap;          /* RTMCAP (registry ChainRtmCap, KiB; 0 = off = today): the RTM of an EXTRA slot is min(the instance's, this) bytes, 16 KiB rounded, set by the creator before agx_rnd_alloc (Q5 of RE-ANSWER-NATIVEPERF: 4.2 MiB copy vs about 48 KiB needed) */
    unsigned n;                /* slots allocated and mapped (1 = chaining not available for this instance) */
    unsigned cur;              /* the slot that struct agx_rnd.b[] / .lay hold now */
    uint32_t busy;             /* bit s: slot s was kicked and its 3D stamp has not been seen yet (agx_rnd_chain_kicked / _idle): agx_rnd_prepare_slot refuses it (slot lifetime, RE-ANSWER-PERFPIPE.md stage 1 step 7) */
    uint32_t id_extra0;        /* HW-buffer ID of slot 1 (slot s: id_extra0 + s - 1) */
    uint64_t fw_resv, fw_resv_bytes; /* the FW9 reservation of the extra slots' firmware-side maps */
    struct agx_rnd_slot s[AGX_RND_CHAIN_SLOTS];
    uint8_t late_tried;        /* DWMCHAIN: agx_rnd_chain_late was run for this instance (one try: a refusal is not repeated at every hand-out) */
    uint8_t unbound;           /* DWMCHAIN: the extra slots are allocated and mapped but record 0xf of their HW-buffer IDs was not pushed yet (agx_rnd_chain_bind): not usable, the hand-out binds them before the instance is ready */
};

/* ---- hardware side (EL2 monitor `agxfw render`, openboot/src/agx_fwboot.c; Windows driver later) ---- */
struct agx_rnd {
    struct agx_ksm_buf b[AGX_RB_COUNT];
    struct agx_rnd_cfg cfg;
    struct agx_rnd_lay lay;
    _Bool allocated, queues, hw[2];
    /* agx-p1: the instance's one firmware-VA reservation in band FW9 (agx_mm_reserve; every buffer's fwva lies inside it, in buffer order, 16 KiB rounded) and the buffers agx_rnd_alloc has finished
     * (bit i = buffer i allocated and mapped, aliases included). A create that failed part way keeps both, so the next agx_rnd_alloc of the same instance resumes instead of leaking the slot. 0 = none
     * (an adopted instance: its buffers' extents are the descriptor's). */
    uint64_t fw_resv, fw_resv_bytes;
    uint32_t done_mask;
    uint64_t pmb_alias; /* PML_F_PG 2: GPU VA of the second mapping of the PM blocks (PMB + 0x1000000000), 0 = none */
    uint64_t rtm_alias; /* PML_F_PG 2: GPU VA of the second mapping of the region headers (RTM + 0x1000000000), 0 = none */
    uint64_t pml_alias; /* PML_F_PG 2/3: GPU VA of the second mapping of the PM page list (PML + 0x1000000000; partial render reads reg 0x1ca28 there), 0 = none */
    uint64_t opb_alias; /* GPU VA of the second mapping of the object payload buffer (OPB + 0x1000000000), 0 = none */
    uint64_t ts[2];        /* next kick-queue TS of queue TA / 3D (from 1) */
    uint32_t count[2];     /* records sent */
    uint32_t val_ta, val_3d; /* stamp values of the last render */
    uint64_t last_ta_ts, last_3d_ts;
    _Bool have_prev3d;
    uint32_t dep_ta_type;  /* the DEPT_TA of the last DEP_TA kick (a change is logged again) */
    uint32_t dep_ta_kicks; /* CHAIN stage 0a: TA kicks that carried the previous 3D TS as a parent (DEP_TA); the first three are logged with the entry words */
    uint32_t exposed;      /* blocks listed in the PM lists after growth answers (0 = as the knobs say) */
    /* heap-growth service of the monitor (agx_rnd_grow_plan): which of the four group knobs hold a value the POLICY put there (not the operator), and the counters of the job
     * that ran last (reset by the monitor at every job start; the type-6 service counts, the monitor prints). */
    uint8_t autos[AGX_RK_COUNT];
    uint32_t gj_req, gj_ok, gj_denied, gj_unanswered, gj_muted;
    _Bool replaced_any, replaced_ctx0; /* run4: leaves of an earlier driver instance were replaced in this allocation */
    uint64_t win6;         /* with guat set: start of this instance's range-6 window (AGX_RND_S6_BASE + slot * STRIDE); 0 = the old placement (every buffer in guat at AGX_RND_R6_BASE). Set before agx_rnd_alloc */
    uint32_t c0_mask, c0_only; /* buffers mapped in context 0 (mm->uat) at their b[].gpu (and their aliases), and those of them NOT mapped in guat; set by agx_rnd_alloc (0 = single instance: everything in RUAT) */
    uint32_t user_off;     /* SECS0: the RenderUserOff policy this instance follows (set by the creator / adopt before agx_rnd_alloc / agx_rnd_reconcile; 0 = default) */
    struct agx_uat *guat;  /* address space of the GPU-side maps (buffers, replay arena, aliases) of this instance: a user context's tables; NULL = context 0 (mm->uat), as always before */
    unsigned prepared;     /* agx_rnd_prepare done for which (1 / 2), 0 = nothing to kick */
    uint32_t kick_q[2];    /* PERF.md section 9: the queues (TA, 3D) agx_rnd_kick wrote the last doorbells to (last_ta_ts / last_3d_ts are their entries' TS) */
    _Bool kick_once;       /* PERF.md section 9 (KickOnce): agx_rnd_kick writes both doorbells (TA, 3D) and then sends ONE mailbox wake word; 0 = one wake word per queue (as before). Set by the caller before the kick */
    unsigned keep_rt;      /* `agxfw render 19` keep mode (speed experiments): agx_rnd_prepare skips what scales with the target size (the RT sentinel fill, the replay target prefill, the pre-pass images);
                            * records, lists, PM structs, kick entries and the RTM zeroing are rebuilt as always. Set and cleared by the caller around one prepare; 0 = normal */
    struct agx_rnd_rtm_lay rtm_lay; /* the RTM layout of the last prepare (also when it was refused: rtm_lay.need > b[AGX_RB_RTM].bytes) */
    /* PERF.md item 1: the bytes from the start of the RTM buffer that may be non-zero (the largest need of the jobs since the last zeroing), valid while rtm_hw_va is the buffer's va (0 = unknown: the
     * next prepare zeroes the whole buffer). Only kept when agx_dev.rtm_zero_need is set */
    uint64_t rtm_hw;
    void *rtm_hw_va;
    uint64_t rtm_pz_need; /* RTMCAP, RtmZeroPass 0: the need the selected slot's RTM was last zeroed for (valid while rtm_pz_va is the buffer's va; agx_rnd_rtm_dirty clears it) */
    void *rtm_pz_va;
    uint64_t rtm_pz_skips; /* passes whose RTM zeroing was skipped (RtmZeroPass 0), for the log / tests */
    /* job_n = the last job number the submit path used for this instance (stamps 0x5a5a1000 + 2n). The partial-render latch and the recovery counter are DEVICE state, not instance state
     * (struct agx_gpu: partial_latched, partial_rec_n): the recovery is device-wide, so a latch set by one submitter's job holds for every other submitter's instance */
    uint32_t job_n;
    _Bool grow_fallback;   /* the submit path (agx_gpu_submit.c): a job of this instance had a heap growth request REFUSED (no block left); its re-run (res.grow_rerun) and its following submissions run with GROW 0 and TA_PMFLAG 0 (partial renders + level-1 recovery, the hardware-proven slow path: the task notes Part A, dn-17r) */
    struct agx_rnd_chain chain; /* CHAIN stage 1: the per-pass slots (chain.n 1 = none) */
    struct agx_rnd_rpl rpl;
};
/* Replay (REPLAY knob): place the segments of the captured pass (container img, agx_render_replay.h) in a staging buffer, relocate, map each segment at its VA
 * (mode 1 = captured VAs, mode 2 = low heap from 32 MiB, the rest from AGX_RND_RPL_HI), set the user-block knobs from the relocated block (RPL_KEEP: not the hand-set ones), point RT_VA at the
 * replayed render target (sentinel-filled each run), and arm the 3D mirror words. Needs agx_rnd_alloc. AGX_EINVAL: bad container / too many segments / a segment not
 * 16 KiB aligned; AGX_ENOMEM; the mapping status when agx_uat_map refuses a VA (already mapped, outside the 43-bit VA).
 * A mode 1 container inside the arena windows (AGX_RPL_ARENA_*) is staged in the arena: a later call in the same boot unloads it and stages the new container in place.
 * Mode 2, or a container outside the windows, is staged in its own buffer as before: ONE own buffer per boot, and it is never unmapped while the firmware is live.
 * A later container after it (G3: set 337, then 336) is staged in the arena beside the idle own-buffer mappings when none of its VAs (nor its alias VAs) overlaps them
 * (design a), or restaged in place into the own buffer, bytes rewritten and the rest zeroed, when every segment lies inside one extent the own buffer maps (design b);
 * otherwise it is refused, naming the overlapping / uncovered range. Neither path maps or unmaps anything already mapped. An own-buffer container after an arena
 * container is refused as before (unless design b applies: an own buffer already exists). */
agx_status agx_rnd_replay(agx_dev *dev, struct agx_mm *mm, struct agx_rnd *r, const void *img, size_t len, unsigned mode);
/* SECS0: the c0_only mask the policy word gives a multi-instance slot (always contains AGX_RND_C0_ONLY; bits outside AGX_RND_USER_OFF_VALID are ignored) */
uint32_t agx_rnd_policy_c0_only(uint32_t user_off);
/* SECS0: bring the user-context mapping of an allocated multi-instance slot (r->guat set, r->c0_mask != 0) in line with r->user_off: a buffer (and its alias) the policy now keeps out
 * of the user context is unmapped from r->guat, one it adds back is mapped; r->c0_only is stored; if anything changed the context `ctx` is invalidated (register + CPU TLBI by ASID).
 * Returns the number of buffers whose mapping changed, or -1 with a map error (r->c0_only then still names what is mapped). *old_only (may be NULL) = c0_only before. */
int agx_rnd_reconcile(agx_dev *dev, struct agx_mm *mm, struct agx_rnd *r, unsigned ctx, uint32_t *old_only);
/* SECS0: one agxlog line "agx: render slot N ctx C: ..." with both masks and the user-context VA of every buffer (and alias); `old_only` = c0_only before the reconcile (or ~0u = none) */
void agx_rnd_log_masks(agx_dev *dev, const struct agx_rnd *r, unsigned slot, unsigned ctx, const char *why, uint32_t old_only);
/* allocate and map every buffer (zeroed; RT sentinel-filled), fill lay. needs agx_ksm_alloc done with gpu_r6 */
agx_status agx_rnd_alloc(agx_dev *dev, struct agx_mm *mm, struct agx_ksm *k, struct agx_rnd *r);
/* gate 12: install the pre-pass images (stage offsets) of the compared targets, apply them now and before every run; AGX_EINVAL without a replay or out of the stage */
agx_status agx_rnd_rpl_pre_set(agx_dev *dev, struct agx_rnd *r, const struct agx_rnd_pre *p, unsigned n);
/* unload: arena replay: nothing is unmapped, the arena stays; own-buffer replay: unmapped and freed, AGX_EUNRESOLVED with nothing changed while the firmware is live
 * (the unmap would be refused and the freed buffer would stay mapped). Either way the knobs the load changed go back (see cfg_pre). */
agx_status agx_rnd_replay_off(agx_dev *dev, struct agx_mm *mm, struct agx_rnd *r);
void agx_rnd_free(agx_dev *dev, struct agx_mm *mm, struct agx_rnd *r);
/* Park an instance of a USER context for reuse by a later owner (agx_gpu_rctx_destroy, K1 of the fourth driver-night list). Call it only AFTER the context's TTBAT record was removed and the
 * CPU TLBI by ASID ran (nothing walks the tables any more). In the user context's tables (never the context 0 ones, which are grow-only while the firmware is live): every replay mapping is
 * unmapped (the own-buffer extents and their aliases, every arena page and alias; the own-buffer memory is freed, the arena memory is KEPT), and the memory a later owner could read is zeroed and
 * cleaned: the arena, STREAM, CSW, ARR, RT, USER, OPB, PMB (tile data of the last job) and RTM. What stays untouched on purpose: the kick queues, the channel pages (the firmware's channel state),
 * the TA / 3D records, PMS and PML (rewritten by agx_rnd_prepare before every job, no pixel data). The replay state is reset (rpl.on 0, knobs the load changed put back), exposed / prepared / keep_rt /
 * grow_fallback cleared; the buffers, aliases, window, queue pair, stamp counters (ts, job_n) and channels are kept. AGX_EINVAL: not allocated / no user context (r->guat NULL);
 * AGX_EUNRESOLVED: that context's tables are fw_live (nothing is unmapped, nothing zeroed). */
agx_status agx_rnd_park(agx_dev *dev, struct agx_mm *mm, struct agx_rnd *r);
/* channel state, record 0xf, DataMaster ring entry and kick for the two queues (the Stage A of the compute path for q = Q_TA / Q_3D); call once, then poll agx_rnd_chan_done */
agx_status agx_rnd_chan_setup(agx_dev *dev, struct agx_chans *chans, struct agx_ksm *k, struct agx_rnd *r);
bool agx_rnd_chan_done(const struct agx_chans *chans, const struct agx_rnd *r);
/* AGX_RND_REBIND (default 0; openboot/Makefile, tests/agx_el2_host/Makefile): the repeat-the-once-only-setup experiments of `agxfw render 21`. Nothing below exists without it.
 * Each is a REPEAT of a step this file already does (or a rewrite of our own DRAM), never a new kind of message or register write. */
#ifndef AGX_RND_REBIND
#define AGX_RND_REBIND 0
#endif
#if AGX_RND_REBIND
/* op 1: push record 0xf of the TA channel (the PB bind record) once more, exactly as agx_rnd_chan_setup does (same record builder, same DM ring, same kick), WITHOUT agx_chan_dm_state_init
 * (the channel state P / H words are kept) and without touching r->queues. AGX_EINVAL before agx_rnd_chan_setup. Poll agx_rnd_chan_done afterwards. */
agx_status agx_rnd_pb_repush(agx_dev *dev, struct agx_chans *chans, struct agx_rnd *r);
/* op 3: the time-stamp queue objects (0x20 bytes at AGX_RND_TA_TSQ of the TA record page and AGX_RND_3D_TSQ of the 3D one) back to the state they have right after agx_rnd_chan_setup (zero, +8 = own
 * firmware VA), DRAM only; ts / count / last_*_ts / have_prev3d back to their values after agx_rnd_alloc + chan_setup (ts 1, count 0). The kick-queue entries and the stamp words are not touched. */
agx_status agx_rnd_tsq_reset(agx_dev *dev, struct agx_rnd *r);
/* op 4: forget that the doorbell words / enable bits were written (r->hw[]); the next agx_rnd_prepare repeats agx_rnd_hw_config (the same register writes as the first job) */
void agx_rnd_hw_forget(struct agx_rnd *r);
#endif
/* doorbell words and enable bits of both queues (once) */
agx_status agx_rnd_hw_config(agx_dev *dev, struct agx_rnd *r);
/* build and kick: which = 1 TA only, 2 TA + 3D (3D alone is not offered: it would wait for a TA that never ran) */
agx_status agx_rnd_send(agx_dev *dev, struct agx_ksm *k, struct agx_rnd *r, unsigned which, uint32_t value);
/* the two halves of agx_rnd_send: prepare builds every buffer, record, kick entry and the PB descriptor (nothing kicked); kick rings the doorbells and advances the TS
 * (a read-out can sit between them) */
/* 3D list <phase> (1 = first partial pass, 2 = later partial passes, 3 = final pass after partials) as kext builds it; x10038 = the list-0 value of
 * reg 0x10038; returns the entry count (12-byte entries) */
size_t agx_rnd_spm_list(const uint64_t *val, uint64_t x10038, unsigned phase, void *list, size_t cap);
agx_status agx_rnd_prepare(agx_dev *dev, struct agx_ksm *k, struct agx_rnd *r, unsigned which, uint32_t value);
/* CHAIN stage 1. agx_rnd_chain_alloc: n (2..AGX_RND_CHAIN_SLOTS) slots, slot 0 = the instance's buffers, n - 1 new sets mapped like the instance's own (FW9 reservation of their own, GPU VAs behind the
 * instance's last buffer, inside its window; the same context-0 / user-context policy and the PML / RTM aliases); id_extra0 = the HW-buffer ID of slot 1 (slot s: id_extra0 + s - 1, all <= AGX_RND_CHAIN_ID_MAX).
 * AGX_OK with chain.n == n; on a refusal (window, IDs, memory) AGX_OK is NOT returned and chain.n stays 1 (the instance runs as before); AGX_EINVAL for a bad argument / an instance that is not allocated.
 * agx_rnd_alloc calls it when chain.want >= 2 and treats a refusal as "no chaining" (logged), never as a failed allocation. */
agx_status agx_rnd_chain_alloc(agx_dev *dev, struct agx_mm *mm, struct agx_ksm *k, struct agx_rnd *r, unsigned n, uint32_t id_extra0);
/* how many slots an instance of context slot `inst` can have under `want`: slot 0 plus as many extras as keep their IDs <= AGX_RND_CHAIN_ID_MAX (1 = none) */
unsigned agx_rnd_chain_slots_for(unsigned inst, unsigned want);
uint32_t agx_rnd_chain_id_extra0(unsigned inst);
/* DWMCHAIN: the slots of an instance that was made without them (adopted at the attach, created while ChainPasses was off or refused): sets chain.want / id_extra0 / rtm_cap and runs agx_rnd_chain_alloc once (chain.late_tried).
 * Meant for an instance whose context is PARKED (the user-context tables are free to change; the unpark invalidates). Stale leaves of an earlier driver instance at those VAs are replaced and context 0 is invalidated here.
 * AGX_OK = chain.n >= 2 now; anything else = the instance stays serial (logged by agx_rnd_chain_alloc); AGX_EAGAIN = already tried / not applicable. */
/* DWMCHAIN: record 0xf of every extra slot of an instance whose queues are already registered (what agx_rnd_chan_setup does at create for slots made then): pushes the DM-ring entries and kicks; the caller polls
 * agx_rnd_chan_done (agx_gpu_render_chain_bind) and clears chain.unbound on success. AGX_EINVAL: no queues / no slots. */
agx_status agx_rnd_chain_bind(agx_dev *dev, struct agx_chans *chans, const struct agx_ksm *k, struct agx_rnd *r);
agx_status agx_rnd_chain_late(agx_dev *dev, struct agx_mm *mm, struct agx_ksm *k, struct agx_rnd *r, unsigned inst, unsigned want, uint64_t rtm_cap);
/* the HW-buffer ID of slot s (needs chain.n >= 2 for s >= 1; slot 0 = the instance's PM_PAGES knob) */
uint64_t agx_rnd_chain_fw_base(uint32_t id_extra0); /* DWMCHAIN2: the fixed FW9 range start of that instance's slots (same S1 for the same HW-buffer ID in every driver image of a boot), 0 = not a pool instance's ID range */
uint32_t agx_rnd_chain_hwid(const struct agx_rnd *r, unsigned s);
/* slot index of a HW-buffer ID (the event-6 slot field), -1 = none of this instance's */
int agx_rnd_chain_slot_of(const struct agx_rnd *r, uint32_t hwid);
/* make slot s the one struct agx_rnd.b[] / .lay / rtm_hw / exposed hold. Only the buffers move; the HW-buffer ID knob is set by agx_rnd_prepare_slot. s >= chain.n is ignored */
void agx_rnd_slot_select(struct agx_rnd *r, unsigned s);
/* RTMCAP. The RTM bytes an extra slot gets: the instance's `inst`, or with a cap (bytes, 0 = none) min(inst, cap) rounded up to 16 KiB (never above inst). */
uint64_t agx_rnd_slot_rtm_bytes(uint64_t inst, uint64_t cap);
/* The RTM layout need (bytes) of the pass whose knobs r->cfg holds now, computed as agx_rnd_prepare does (agx_rnd_resolve + agx_rnd_rtm_layout); AGX_OK and *need on success. pass_check's refusal of a pass
 * whose need exceeds the RTM of its slot (review nit 1 of CHAIN stage 1) runs on it. */
agx_status agx_rnd_rtm_need(const struct agx_rnd *r, uint64_t *need);
/* RtmZeroPass 0 may skip the zeroing of a slot's RTM only for a pass of the SAME need as its last zeroing: the zeroing decision, as a function (host-testable). The per-pass zeroing is not needed by the hardware
 * (RE-ANSWER-NATIVEPERF-Q5Q9 1.3: the kext never zeroes a window), but it IS kept for the first use of a slot, a different need, and after anything that is not a clean pass (agx_rnd_rtm_dirty). */
_Bool agx_rnd_rtm_zero_skip(_Bool pass_off, _Bool keep_scene, _Bool lay_ok, void *pz_va, uint64_t pz_need, void *buf_va, uint64_t need);
/* forget what the RTMs of every slot of the instance were zeroed for: the next prepare of each zeroes (recovery, partial render, a fault, a hang, a refused growth, a context handoff). */
void agx_rnd_rtm_dirty(struct agx_rnd *r);
/* the recovery completed every kick of the instance: agx_rnd_chain_idle(~0) plus agx_rnd_rtm_dirty */
void agx_rnd_recovered(struct agx_rnd *r);
/* the buffer `buf` (AGX_RB_*, one of the seven of a slot) of slot s without selecting it; NULL for a shared buffer or a bad slot */
const struct agx_ksm_buf *agx_rnd_slot_buf_of(const struct agx_rnd *r, unsigned s, unsigned buf);
/* prepare for pass `slot` of a chain: the slot's buffers, its HW-buffer ID in PM_PAGES (PM_ID when it is set), the same prepare as above. The slot stays SELECTED (agx_rnd_kick writes into its PM state); the caller
 * selects slot 0 again when the chain is over. AGX_EAGAIN: the slot is busy (kicked, its 3D stamp not seen). chain.n < 2: slot 0 only, agx_rnd_prepare. */
agx_status agx_rnd_prepare_slot(agx_dev *dev, struct agx_ksm *k, struct agx_rnd *r, unsigned which, uint32_t value, unsigned slot);
/* bookkeeping around the kick: slot s now carries val_ta / val_3d (the values agx_rnd_kick stored) and is busy; agx_rnd_chain_idle: its 3D stamp was seen / a completed recovery ended every kick
 * (mask of the slots to free, 0xffffffff = all). */
void agx_rnd_chain_kicked(struct agx_rnd *r, unsigned s);
void agx_rnd_chain_idle(struct agx_rnd *r, uint32_t mask);
agx_status agx_rnd_kick(agx_dev *dev, struct agx_rnd *r, unsigned which, uint32_t value);
bool agx_rnd_done(const struct agx_ksm *k, const struct agx_rnd *r, unsigned which);
/* FWREC2.md Q1: the parameter-buffer release before a recovery ack. The firmware's recovery skip of a 3D kick (F:0xf99c, type 1) marks the PB state the 3D record names
 * (+0x28 = S1, bound to the TA queue by record 0xf, F:0x1248c case 0xf: DAT_70560[S1+0xc], TA queue bit in DAT_70578, 3D queue bit in DAT_70588) with S1+0x1c = 1; the end of the
 * recovery's phase 1 (F:0xfc98:11363-11407) pauses the PB's TA queues for reason 5 (F:0xb6c4(5, ..)); phase 2, which runs right after the host's ack (F:0x26448 event 0x2000000),
 * resumes them (F:0x206b0 -> F:0x148dc(5, ..)) only when S1+0x14 (TA passes done, F:0xbfd8 TA completion +1) == S1+0x00 (3D consumption, F:0xbfd8 3D completion += 3D rec +0x2209);
 * otherwise only a later 3D completion on that PB resumes them, and the paused TA queue has none: the next job never runs. Sets S1+0x00 := S1+0x14 (the state
 * AGXHWParamBufferManager::resetHWParamBufferState kext leaves: both 0) when they differ, cleans S1. Returns 1 when it wrote, 0 otherwise (also for NULL / not allocated).
 * ta_out / d3_out (may be NULL): the two words as read. */
int agx_rnd_pb_release(agx_dev *dev, struct agx_rnd *r, uint32_t *ta_out, uint32_t *d3_out);
/* the stage pointer of a captured replay VA (NULL: no segment holds it) */
void *agx_rnd_rpl_at(const struct agx_rnd *r, uint64_t captured_va, uint32_t bytes);

#endif
