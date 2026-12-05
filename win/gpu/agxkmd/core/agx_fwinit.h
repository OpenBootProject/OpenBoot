// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Firmware image row selection, the 25-qword host init block, its sub-region allocation and the
 * host-supplied PIO region table of the AGX G17X firmware.
 *
 * Every Apple fact below is cited as "observation <path>:<line> [label]" with paths relative to
 * <kb> = the observed behaviour,
 * G17X = the observed behaviour, registers.tsv = index/registers.tsv.
 * The research notes that collected them
 * (fwinit.md) and kb-agx-firmware.md (firmware.md). */
#ifndef AGX_FWINIT_H
#define AGX_FWINIT_H

#include "agx.h"
#include "agx_uat.h"
#include "agx_pwrblk.h"
#include "agx_pwrblk2.h"

/* ---- 1. firmware image row -------------------------------------------------------------- */

/* One accepted (chip id, sub-variant) pair of the G17X firmware kext and the FTAB tag of the
 * image iBoot loads for that chip. chip_id = config+0x20 as decoded from CHIP_INFO_0 (GPU offset
 * 0xd04000) bits 23:16 when bits 31:24 == 0x0b; subvariant = config+0x24 from bits 15:8.
 * [PROVEN]; registers.tsv:3964, :3965. */
typedef struct agx_fw_row {
    const char *name;      /* g17s / g17c / g17d [INFERRED name].  M5 Pro: chip class 0x18 (g17s)
                            * INFERRED medium-high; sub-variant UNRESOLVED (hw-queue HWQ-A1), row UNRESOLVED (HWQ-A2) */
    uint32_t chip_id;      /* 0x18 / 0x19 / 0x1a [PROVEN] */
    uint32_t subvariant;   /* accepted sub-variant [PROVEN] */
    const char *image_tag; /* FTAB tag a010 / a000 / a020          [tag->chip INFERRED] */
} agx_fw_row;

/* chip ids readChipInfo can produce. [PROVEN] */
#define AGX_FW_CHIP_UNKNOWN 0x00 /* kAGXGPUCoreName[0] UnknownCore: config+0x20 was never written  */
#define AGX_FW_CHIP_G17G 0x17
#define AGX_FW_CHIP_G17S 0x18
#define AGX_FW_CHIP_G17C 0x19
#define AGX_FW_CHIP_G17D 0x1a

/* sub-variants (kAGXGPURevName index). [PROVEN] */
#define AGX_FW_SUB_A0 1
#define AGX_FW_SUB_A1 2
#define AGX_FW_SUB_B0 3
#define AGX_FW_SUB_B1 4
#define AGX_FW_SUB_C0 5 /* decoded by readChipInfo, rejected by the firmware kext  */

/* The row the G17X firmware kext accepts for (chip_id, subvariant).
 *   AGX_OK          *out = the row.
 *   AGX_EUNRESOLVED chip_id is AGX_FW_CHIP_UNKNOWN (CHIP_INFO_0 not yet read: M5 Pro chip class
 *                   0x18 (g17s) INFERRED medium-high (RU 1.3, ioreg gpu_var "S"), sub-variant
 *                   UNRESOLVED (hw-queue HWQ-A1), iBoot FTAB row UNRESOLVED (HWQ-A2);
 *                  /:592/:796 via fwinit.md §1.3) or
 *                   AGX_FW_CHIP_G17G (its bundle AGXFirmwareKextG17GRTBuddy is not in the observation,
 *                  ).
 *   AGX_EINVAL      any other pair: the kext panics "Unimplemented" for it . */
agx_status agx_fwinit_select_row(uint32_t chip_id, uint32_t subvariant, const agx_fw_row **out);

/* ---- 2. the 25-qword host init block ------------------- */

/* The firmware copies qwords 0..24 (0xc8 bytes). [PROVEN] */
#define AGX_INIT_QWORDS 25

/* slot indices; qword index = byte offset / 8. [PROVEN store sites, 22.3] */
#define AGX_INIT_Q_MAGIC 0         /* constant 0x0c8e0339872804c0            */
#define AGX_INIT_Q_RECORD_AREA 1   /* GPU VA of the record area (convertGPUVAToFWVA is the identity)  */
#define AGX_INIT_Q_SHARED_STATE 3  /* GPU VA of the per-role 0x4c0 state block; the ring table lives inside it (agx_chan.h)  */
#define AGX_INIT_Q_TUNING 4        /* GPU VA of the 0x1ca0 config/tuning block, same in both roles  */
#define AGX_INIT_Q_HOSTMAP_ROLE 5  /* high dword 1 = host-mapped FW allocs, low dword = role (the firmware never tests it)  */
#define AGX_INIT_Q_GART_FIRST 6    /* 13 qwords, see agx_fwinit_gart_build   */
#define AGX_INIT_Q_GART_LAST 18
#define AGX_INIT_Q_FLAGS 21        /* GPU VA of the per-role 0x20-byte flag region  */
#define AGX_INIT_Q_REGION_E730 22  /* role 0 only: GPU VA of the 0xe730 region; role 1 stores 0  */
#define AGX_INIT_Q_REGION_780 23   /* role 1 only: GPU VA of the 0x780 region  */
#define AGX_INIT_Q_REGION_A8 24    /* role 1 only: GPU VA of the 0xa8 region   */
#define AGX_INIT_GART_QWORDS (AGX_INIT_Q_GART_LAST - AGX_INIT_Q_GART_FIRST + 1)

/* Qwords 2, 19 and 20 are never written by the kext and have zero consumers in either firmware image
 * (dead/reserved fields) [PROVEN negative].  The kext relies on the
 * IOBuffer being zero-filled by the VM layer; a port zeroes the block
 * explicitly, and agx_fwinit_build stores 0 in every qword it has no value for (22.3, 22.11 item 6). */

#define AGX_INIT_MAGIC 0x0c8e0339872804c0ULL /* [PROVEN] */
#define AGX_INIT_MAGIC_3514_60 0x0c8e4339872804c0ULL /* read from the live gfx-asc image on the M5 Pro, hw run gpu-real-m1f [HW] */
/* qword 5: role 0 = 0x0000000100000000 (constant at <kext address>), role 1 = 0x0000000100000001.
 * [PROVEN value]; the low dword is never tested by the firmware [PROVEN] */
#define AGX_INIT_HOSTMAP_FLAG (1ULL << 32)

/* Inputs of the role-0 0x4c0 state block fields whose value the kext takes from accelerator objects (initFirmwareSharedData
 * 0x8b942ac and initFirmwareData 0x8ba6f80 [PROVEN store list]).  The observation gives the accelerator field
 * but not what fills it, so the glue has no source for any of them today: 0 = not supplied, the store writes 0. */
typedef struct agx_fwinit_state_in {
    /* +0x2d0 u64 = convertGPUVAToFWVA(accel+0x15590) (identity), stored only if accel+0x114bc != 0 (the DSID path);
     * pass 0 when the path is off.  */
    uint64_t dsid_fwva;
    /* +0x2d8, +0x2e0, +0x2e8, +0x2f0 u64 = vt+0x158(GPU VA) of accel[0x266e]+0x58 object, its +0x50 sub-object, then the same pair
     * for accel[0x266f]; 0 if the object is absent.  */
    uint64_t obj_fwva[4];
    /* +0x304 u32 = *(u32*)accel+0x11584, the GVDM mode setGVDMMode stores.
     * */
    uint32_t gvdm_mode;
} agx_fwinit_state_in;

/* Inputs of the 0x1ca0 config block fields initPowerAndPerformanceData and the ASC tail of setupConfig copy from accelerator
 * fields; same convention, 0 = not supplied. */
typedef struct agx_fwinit_cfg_in {
    uint32_t accel_6b0; /* +0x30 u32 = accel+0x6b0 & 1; +0x34 u32 = bit 1 (VR 2 S3, <kext address>-0x6858 [PROVEN]) */
    uint8_t accel_6b9;  /* accel byte +0x6b9; +0x38 u32 = bit 2 (VR 2 S3, same range [PROVEN]) */
    uint32_t accel_6e0; /* +0x2c u32 = accel+0x6e0 */
    int32_t accel_6dc;  /* +0x98 and +0xb0 i32 = accel+0x6dc, both stored only if nonzero (width from the i32 source, INFERRED) */
    uint64_t accel_115f8[3]; /* +0x9a0, +0x9a8, +0x9b0 u64 = accel+0x115f8, +0x11600, +0x11608 */
} agx_fwinit_cfg_in;

/* The region table of the 0x2850 block (table 1 entry 0, the block state +0x000 points at). Evidence: unknowns-verdict-r1.md (VR) 2 S1 and
 * 3 V-1/V-2, design.md "Amendment: unknowns round 1" A.3 [PROVEN]. AGXFirmware::initFirmwareData
 * <kext address> writes 60 entries at +0x640 + 0x28*i from the descriptors P_i = accel + 0x760 + 0x438*i:
 *   +0x00 u64 base           = P_i+0x08
 *   +0x08 u64 fwva           = the FW VA of the host's GPU mapping of the region (convertGPUVAToFWVA(vt+0x158(this+0x1a70[i]) + this+0x1c50[i]));
 *                              0 when base == 0, length == 0 or flags bit 0, and always 0 for i == 41 (<kext address>)
 *   +0x10 u32 count * length = P_i+0x04 * P_i+0x208 (u32 product)
 *   +0x14 u32 length         = P_i+0x208
 *   +0x18 u64 aux            = P_i+0x210
 *   +0x20 u32 flags & 2      (P_i+0x00 & 2)
 * The g17s firmware reads only entry 17 (+0x8e8..+0x90b; fw FUN_21470:227-233, instructions 0xfffffc0000021c58-0x21c90 [PROVEN]) and takes
 * its +0x08 (0x2850 +0x8f0) as the base of its register window; FUN_f2e8, the first call of its scheduler loop, writes through that base when
 * 0x2850 +0x2728 == 0 (fw f2e8:118-140 [PROVEN static analysis]), which is the macOS value (design round 2 A.1). Region 17 on the M5 is the PIO
 * region "RGX Regs" {flags 2, count 1, length 0x21500, base 0x2300000000, aux 0} (design round 2 A.1 [PROVEN]); its fwva is the runtime VA
 * of the host's range-10 mapping of that window, and the leaf of that mapping is open (design U-13 runtime fwva, U-15): the glue supplies no
 * region today, so agx_fwinit_regwin_check stops an armed ladder before the firmware can run (plan AU1-3). */
#define AGX_FWINIT_BLK0_REGION_TABLE  0x640u /* VR S1, agx <kext address> [PROVEN] */
#define AGX_FWINIT_BLK0_REGION_STRIDE 0x28u  /* VR S1 [PROVEN] */
#define AGX_FWINIT_BLK0_REGIONS       60u    /* lVar19 = 0x3c, VR S1 [PROVEN] */
#define AGX_FWINIT_BLK0_REGWIN        17u    /* +0x8e8; +0x8f0 = the firmware register window, VR V-1 [PROVEN]; U-13 */
#define AGX_FWINIT_BLK0_REGION_NOVA   41u    /* +0x08 always 0 (<kext address>), VR S1 [PROVEN] */

/* Region 17 of the M5 = PIO type 0x11 "RGX Regs" (configureDevice:433, :437), PIO table row 0 at <kext address> = {0x11, 0, 0x21500, 0},
 * flags 2, count 1, base = getGPUPhysicalAddress = the sgx reg[0] PA = AGX_GFX_WIN_BASE (VR2 Q1 and R2-T1 [PROVEN]; plan AU2-5). The firmware VA
 * is a glue choice in its range-10 mapping (UNRESOLVED value; the glue still supplies no region, so the fw-regwin stop is unchanged). */
#define AGX_FWINIT_REGWIN_TYPE    0x11u    /* PIO region type "RGX Regs" [PROVEN] */
#define AGX_FWINIT_REGWIN_LEN     0x21500u /* [PROVEN PIO row 0] */
#define AGX_FWINIT_REGWIN_FLAGS   2u       /* bit 1 = map flag 1 -> createFWGPUMapping(md, 1, 10) [PROVEN] */
#define AGX_FWINIT_BLK0_GATE_2728 0x2728u  /* 0x2850 +0x2728, written 0 as macOS does (readChipInfo <kext address>) [PROVEN VR2 Q1] */

/* One region-table entry as the caller supplies it (the kext's descriptor P_i and its mapping). present == 0: the entry is written as 0. */
typedef struct agx_fwinit_region {
    _Bool present;
    uint32_t flags, count, length;
    uint64_t base, fwva, aux;
} agx_fwinit_region;

/* KSM one-time setup of the 0x2850 block, RTKit 3514.60.8 offsets (already the shifted ones: NOT passed through agx_fwinit_blk0_off).
 * Kext AGXFirmware::initFirmwareData kext, populateKSMCompletionQueue kext; firmware readers
 * F:0xfffffc0000021444:91-94 (static RE 2026-11-17, WORK-SUBMISSION-RE.md section 3 [PROVEN static, never run on hardware]):
 *   +0x2730 u32 1 (host adds kicks by MMIO)  +0x2734 u64 1 (initial KSM TS)  +0x273c u32 0x100 (kick-queue entries)
 *   +0x2740 + 0x20*i (i = 0..3) {u64 GPU VA, u64 FW VA, u32 0x800 entries, u32 0x40 entry size, u32 i, u32 0} completion queue i
 *   +0x27e0 u64 FW VA of the 0x2000-byte KSM shared state (its firmware reader was not located).
 * Written only when present is set and only for AGX_INIT_MAGIC_3514_60 (any other magic: AGX_EUNRESOLVED, nothing written); absent, the
 * block is byte-identical to the one without KSM. */
#define AGX_FWINIT_KSM_CQS 4u
#define AGX_FWINIT_KSM_HOSTKICK 0x2730u
#define AGX_FWINIT_KSM_TS0 0x2734u
#define AGX_FWINIT_KSM_QENTRIES 0x273cu
#define AGX_FWINIT_KSM_CQ 0x2740u
#define AGX_FWINIT_KSM_SHARED 0x27e0u
#define AGX_FWINIT_KSM_QOS 0x27d8u
typedef struct agx_fwinit_ksm_in {
    _Bool present;
    uint64_t cq_gpu[AGX_FWINIT_KSM_CQS], cq_fwva[AGX_FWINIT_KSM_CQS];
    uint64_t shared_fwva;
    /* +0x27d8: FW VA of the kext's AGXQOSManager buffer (kext, *(accel+0x520)+0x28). Role 0 reads the u64 counters
     * at +0xe00 / +0xe08 of it once the GPU is really powered (F0:0x9b40; run gpu-real-m3f6: data abort, base 0, FAR 0xe00) and does
     * nothing while they are 0. A zero page; 0 leaves the field unwritten. */
    uint64_t qos_fwva;
    /* the UMA page-pool descriptor table (agx_chan.h AGX_KSM_B_UMA): GPU VA -> +0x2e8 of both state blocks, FW VA -> +0x2f0 of role 0's; 0 keeps the
     * agx_fwinit_state_in obj_fwva[2] / [3] inputs */
    uint64_t uma_gpu, uma_fwva;
    /* the parameter-buffer descriptor table (agx_chan.h AGX_KSM_B_PBD): GPU VA -> +0x2d8 of both state blocks (GFX1: register 0x10218), FW VA -> +0x2e0 of role 0's;
     * 0 keeps the agx_fwinit_state_in obj_fwva[0] / [1] inputs */
    uint64_t pbd_gpu, pbd_fwva;
} agx_fwinit_ksm_in;

/* Everything agx_fwinit_build needs.  All *_fwva are FW VAs == GPU VAs (convertGPUVAToFWVA is the
 * identity [PROVEN]). */
typedef struct agx_fwinit_params {
    unsigned role;             /* 0 = GFX, 1 = GFX1                        [PROVEN] */
    uint64_t record_area_fwva; /* qword 1 */
    uint64_t shared_state_fwva;/* qword 3 */
    uint64_t tuning_fwva;      /* qword 4 */
    uint64_t gart[AGX_INIT_GART_QWORDS]; /* qwords 6..18, see agx_fwinit_gart_build */
    uint64_t flags_fwva;       /* qword 21 */
    uint64_t region_e730_fwva; /* qword 22, role 0 only; role 1 stores 0 */
    uint64_t region_780_fwva;  /* qword 23, role 1 only; ignored for role 0 */
    uint64_t region_a8_fwva;   /* qword 24, role 1 only; ignored for role 0 */
    /* inputs of agx_fwinit_init_data's state and config block writes (section 3); set by the caller, never by agx_fwinit_alloc */
    agx_fwinit_state_in state;
    agx_fwinit_cfg_in cfg;
    /* the 0x2850 block's region table; all absent unless the caller fills them (agx_fwinit_alloc keeps them) */
    agx_fwinit_region regions[AGX_FWINIT_BLK0_REGIONS];
    /* Plan AU4-4 (U-13b): where agx_fwinit_alloc places the firmware-visible buffers, set by the caller, kept by agx_fwinit_alloc. Range-8
     * resources (T2, CFG, RECORD, BLOCK) go back to back from va8_base, range-9 resources (T1, E4) from va9_base; 0 = the band base
     * (AGX_MM_FW8_BASE, AGX_MM_FW9_BASE, agx_mm.h). Kext gart ranges per resource PROVEN (struct agx_fwres_kext); the placement inside a range
     * is driver policy [INFERRED]. */
    uint64_t va8_base, va9_base;
    /* Plan AU4-4 (U-13c): the shared L2 page (gfx-shared-l2-region-base, the _DSM row AGX_RG_SHARED_L2; M5 ADT 0x10bfff24000), its row size
     * (A8-SWITCH, AU4-4 review L-2: must be 0x4000, the size the SPTM requires, design round-4 A.2 [PROVEN]) and the maintainer's permission to fill
     * zero entries of it. Read by the bring-up "shared-l2" pre-check (agx_bringup_shl2_precheck) before agx_power_on. shl2_write_ok is an
     * maintainer decision after HWQ-A25 (2): false by default; the glue sets it only from the registry value AgxHwqA25Shl2Write through
     * agx_switch_shl2_write_ok (agx_bringup.h, A8-SWITCH), which is absent by default. */
    uint64_t shl2_pa;
    uint64_t shl2_size;
    _Bool shl2_write_ok;
    /* qword 0 of the init block: 0 = AGX_INIT_MAGIC (the value of the analysed image, RTKit 3514.0.15). The firmware compares it and
     * stops with "Host and FW Interface is mismatched" otherwise; a firmware of another build carries another value (hardware run
     * gpu-real-m1d/m1f: the resident RTKit 3514.60.8 image builds AGX_INIT_MAGIC_3514_60 at 0xfffffc0000021494), so the host that
     * knows which image is resident supplies it. */
    uint64_t init_magic;
    /* the KSM fields above (agx_ksm_alloc fills it through the ladder's b->ksm); zero = absent */
    agx_fwinit_ksm_in ksm;
    /* The role-1 firmware (GFX1, armfw1_g17x) is not running. The role-0 firmware's power-up step (3514.60.8 text 0x2411c, entered
     * before its first DataMaster ring walk) reads the word e730+0xe720 points at (e780+0x774): non-zero = send type 1 to GFX1 and
     * WAIT for its 0x1a/0x1b reply (hardware run gpu-real-m3a-5: the ring entry was never consumed, no crash); zero together with a
     * non-zero config +0x38 = send type 2 and go on without waiting [PROVEN branches, static 2026-11-17; the effect on hardware is
     * what the run decides]. Set: e780+0x774 is written 0 and config +0x38 is written 1. Clear (default): the macOS values. Ignored
     * when fw1_present is set. */
    _Bool fw1_absent;
    /* The role-1 firmware is booted too (GFX1-BRINGUP-DESIGN.md, kext 363.3.1). Set before agx_fwinit_alloc (agx_bringup_run sets it from
     * b->fw1). Set: the tables are packed with the 363.3.1 sizes of table 1 entry 4 (the 0x12728-byte GFX1 power block, AGX_FWINIT_T1_HW)
     * and table 2 entry 14 (the 0x790-byte role-1 region), the role-1 init block (fw->block1) is allocated and built, the role-1 state block
     * (table 1 entry 23) gets the fields the kext writes, and the e730 / role-1 region cross-links use the 363.3.1 offsets (+0x784/+0x788)
     * with the macOS values (fw1_absent is ignored). Clear (default): every buffer is byte-identical to the one-firmware build. */
    _Bool fw1_present;
    /* With fw1_present: the 0x2850 block's u32 +0xfc0 = 1. The kext writes it from a probe-config bit (kext, bit 1 of the
     * byte at <kext address>; its value on this Mac is not read out, UNRESOLVED). GFX1's power-on body F1:0xf950 with +0xfc0 == 0 only
     * records "on" (hw+0x38 = 1) and writes no perf state: run gpu-real-m3f5, the role-0 handshake completes and no power register moves.
     * Clear (default): the word stays 0. */
    _Bool fw1_pwrctl;
    /* With fw1_present: the u32 at +0xa8 of GFX1's power block (table 1 entry 4) = the AFR perf state GFX1's power-on F1:0xf950 requests (param_3). The kext
     * copies it from hw+0x5c (F1:0x1e8a0) or sets it with role-1 devctl 0x24 {pstate}; 0 = request state 0 (what every run so far did: [G+0xd06160] read 0).
     * the analysis notes. Default 0. */
    uint32_t hw_afr;
    /* With fw1_present: the u32 at +0xa4 of GFX1's power block = the perf state GFX1's power-on F1:0xf950 goes to (param_2 of F1:0x232e0). The kext
     * writes 1 (agx_pwrblk2.h row 0xa4). With 0 and PB+0x38 == 0 the power-on is a no-op (F1:0x232e0:24 returns when target == current), the init
     * sequence F1:0x9c7c then runs against a core that is still off and its writes to the gated registers are lost: the "half-initialised" state of
     * every boot word without the extended controller words (the analysis notes (not published)). Default 0 = byte-identical. */
    uint32_t hw_on_state;
    /* role-1 state block +0x300 u32 (kext: accel+0x1151c, kext, a HAL value not read out). GFX1's power-on init writes (v * 4 + 0x40) into three
     * 10-bit fields of register 0x14898 (F1:0x9c7c:770-792). The register's reset value 0x205014050 has 0x50 in all three = v 4; with our 0 an applied
     * init leaves 0x204010040 (gb-1). Default 0 = byte-identical; 4 keeps the reset fields (the analysis notes (not published) round 2, H). */
    uint32_t blk0_300;
    /* GPU 3+ groups hang round: core-configuration words of the 0x2850 block that the kext copies
     * from the accelerator's chip info and that this driver left 0. Knob bits (AGX_FWINIT_CORECFG_*), default 0 = every buffer byte-identical to before:
     *   COUNT: +0x10dc u32 = ncores (kext, accel+0x4a8; read by F1:0x21214 / F0:0x1f62c) and +0x268c u32 = ncores (kext,
     *          accel+0x4a8 or the popcount of the core mask; read by F1:0x28dc4, F1:0x2fdf0).
     *   MASK:  +0x267c u64 = core_mask[0], +0x2684 u64 = core_mask[1] (kext, written when the accelerator's enabled-core mask accel+0x478/+0x480 is
     *          nonzero). GFX1's power-on (F1:0x2a4e8, param 8) and its sample step (F1:0x2bb74) then copy it into the core-enable registers G+0xe01500 / +0xe01504 / +0xe01508
     *          at every power-up; with 0 they leave those registers alone [P]. Whether macOS has a nonzero accel+0x478 is not read out [U].
     *   CRE:   +0x26c0 u32 = 1, +0x26c4 u32 = 0: the context restore engine on (kext, accel+0x6b8 bit 37, its value on this Mac U; F1:0x26b60 -> the
     *          enable word F1:0x9c7c tests, "CRE disabled by boot arg" when 0). With CRE off the firmware's register writes (e.g. G+0x1a820, the per-mGPU core count
     *          F1:0x20ec0 programs once at init) are not recorded for replay after a power gate [P for the branch, I for the effect]. Riskiest bit: last. */
    uint32_t core_cfg;
    uint32_t ncores;       /* COUNT: cores of the GPU (M5 Pro: 20, ioreg num_cores) */
    uint64_t core_mask[2]; /* MASK: the 128-bit enabled-core mask, mGPU m at bits [m * per, m * per + per) (ioreg core_mask_list (1023, 1023) -> 0xfffff, 0) */
    uint32_t perf_n;            /* gate 9: number of perf states (<= 16) whose MHz go into the 0x2850 block (+0x10e4 / +0x1924); 0 = not written */
    /* gate 9b: fill the power block (table 1 entry 4) and the 0x2850 block's +0x10e0 the way the kext does (agx_pwrblk.h); needs pwr.max_state != 0.
     * Clear (default): both blocks are byte-identical to the build without this field. */
    _Bool pwr_fill;
    agx_pwrblk_in pwr;
    /* gate 9c: with pwr_fill, also the extended part of the power block (agx_pwrblk2.h: controller words, quantum +0x12310, 0x7fff cap fill); needs pwr_sample_ms and the
     * chip id the bring-up decoded. Refused (nothing written) unless chip 0x18, 8 ms, 0x30d40 AIC clocks. Clear (default): byte-identical to the build without this field. */
    _Bool pwr_fill2;
    uint32_t pwr_sample_ms;
    /* DVFS step bits (agx_dvfs.h, dvfs-auto-report.md). dvfs_caps: with pwr_fill, the config block's perf-state cap +0x9c = max_state * 100,
     * limiter enables +0x7f0/+0x7f4 = 1 and power-interface target +0x90 = max_state * 100 (kext kext L2744-2746; +0x90 H).
     * dvfs_fixed: the 0x2850 block's +0xfc8 = 1 (GFX1 keeps the fixed-state branch of F1:0x1446c even with a quantum). Clear (default):
     * byte-identical to the build without these fields. */
    _Bool dvfs_caps;
    _Bool dvfs_fixed;
    /* dvfs_nolimit: with pwr_fill, PB caps +0x4618/+0x23d4/+0xb04 = max_state * 100 (agx_dvfs_fill_nolimit, H values). dvfs_floor != 0: with
     * pwr_fill, PB +0x22cc = +0x22d0 = clamp(dvfs_floor) * 100 (request 9 floor, agx_dvfs_fill_floor). Clear: byte-identical. */
    _Bool dvfs_nolimit;
    uint32_t dvfs_floor;
    /* dvfs_lim1_off: with dvfs_caps, config +0x7f4 = 0 (agx_dvfs_fill_afr_lim_off): the AFR-domain limiter of F1:0x1a8a4 would read
     * F1 0x1030ec[PB+0x78 - 1] with PB+0x78 = 0 while Table D8 is not filled (quantum-freeze-report.md). Clear: byte-identical. */
    _Bool dvfs_lim1_off;
    /* dvfs_fixcaps: with pwr_fill, the fixed-cap words of the avg-power, fast-die (both dies) and PPM models = max_state * 100
     * (agx_dvfs_fill_fixcaps, quantum-freeze-report.md). Clear: byte-identical. */
    _Bool dvfs_fixcaps;
    /* pwr_idle_off: the GPU idle power-off per job the macOS way (agx_dvfs_fill_idle_off, gpu-power-report.md): config +0x30 = 1, +0x9c0 =
     * idle_off_ms, +0x9c4 = fender_off_ms, +0x9c8 = early_wake_ms. Needs fw1_pwrctl (0x2850 +0xfc0: role 0 sends the per-job type 3 only
     * then). Clear (default): byte-identical to the build without these fields. */
    _Bool pwr_idle_off;
    uint32_t idle_off_ms, fender_off_ms, early_wake_ms;
    /* dvfs_perf_pct: with perf_n and pwr_fill, the 0x2850 block's perf-percent table +0x1a24 from perf_mhz (agx_dvfs_fill_perf_pct,
     * power-tails-report.md). dvfs_util: with init_magic 3514.60.8, 0x2850 +0x27e8 = 1, GFX1 asks role 0 for the utilisation every window
     * (agx_dvfs.h AGX_DVFS_BLK0_UTIL_EN). Clear (default): byte-identical to the build without these fields. */
    _Bool dvfs_perf_pct;
    _Bool dvfs_util;
    uint32_t perf_mhz[16], perf_mhz1[16]; /* perf-states Hz / 1000000 of bin 0 and bin 1 (the kext: accel+0x1d140 / 1000000, +0x1d988 / 1000000) */
} agx_fwinit_params;
#define AGX_FWINIT_CORECFG_COUNT 1u
#define AGX_FWINIT_CORECFG_MASK  2u
#define AGX_FWINIT_CORECFG_CRE   4u
#define AGX_FWINIT_BLK0_NCORES   0x10dcu
#define AGX_FWINIT_BLK0_NCORES2  0x268cu
#define AGX_FWINIT_BLK0_COREMASK 0x267cu /* u64 mask[0], +8 = mask[1] (the kext stores +0x2684 = accel+0x480) */
#define AGX_FWINIT_BLK0_CRE      0x26c0u /* u32 enable, +4 = u32 0 when enabled */
/* ncores and the flat core mask of mgpus mGPUs with per cores each, all enabled (the layout F1:0x20ec0 counts: mGPU m owns bits m*10.. on the M5 Pro).
 * AGX_EINVAL on NULL, 0 cores or more than 128. Pure. */
agx_status agx_fwinit_core_cfg(uint32_t mgpus, uint32_t per, uint32_t *ncores, uint64_t mask[2]);
#define AGX_FWINIT_HW_AFR 0xa8u
#define AGX_FWINIT_HW_ON_STATE 0xa4u /* power block +0xa4: perf state of GFX1's power-on (F1:0xf950 param_2) */
#define AGX_FWINIT_BLK0_FW_PWRCTL 0xfc0u

/* Fill block[] for p->role: every qword is assigned, 0 where the kext writes nothing; AGX_EINVAL for
 * role >= 2 ("Invalid FW role").  Role 1 is built here as pure data only: this driver does
 * not boot it. */
agx_status agx_fwinit_build(const agx_fwinit_params *p, uint64_t block[AGX_INIT_QWORDS]);

/* The 13 GART qwords of init-block qwords 6..18 (SharedGartTableBacking::initGartInfo object
 * +0x18..+0x78 [PROVEN values, 22.4]).  The shared GART uses 4 KiB pages
 * (page size 0x1000, shift 0xc), independent of the 16 KiB UAT granule.
 * page_shift_global = *(u32*)0x7f4b288 & 0x1f, 14 on any boot the kext survives;
 * it sets the u16 fields 1 << page_shift_global and that >> 3.
 *
 * All 13 qwords are settled.  Qwords 9, 13 and 17 carry the high dword of the level mask u64 at object
 * +0x2c/+0x4c/+0x6c (*(u64*)<kext address> = 0x3ffffffc000) as their low dword: 0x3ff.  The observation page had printed
 * 0x3f and 0x3 (a dropped `ff`); the re-check mcp-20261109-021448-agxkmd-gart-mask-recheck (run-640bb6a4b5d2427c)
 * corrected the 13-row table at to q9 0x3ff, q13 0xfe000000000003ff, q17 0x01ffc000000003ff.
 * Returns AGX_OK; AGX_EINVAL for page_shift_global above 15 (u16 fields).  How the firmware consumes the qwords
 * (the page-table walker) is not in the observation corpus; that is not a value open item. */
agx_status agx_fwinit_gart_build(uint8_t page_shift_global, uint64_t gart[AGX_INIT_GART_QWORDS]);

/* ---- 3. firmware data allocation ------------------------------- */

/* One triplet of AGXFirmware::allocFirmwareData: {CPU-object slot, GPU-out slot, size}.  The two slots are
 * offsets into the kext's firmware object, kept only to identify the entry against the observation table; this driver
 * has no such object.  Offsets pack at 64 bytes in table order. */
typedef struct agx_fwinit_entry {
    uint16_t cpu_slot;
    uint16_t gpu_slot;
    uint32_t size; /* entry 7 is 0: accelerator vt+0xf88 = getSizeOfFWBRNTable */
} agx_fwinit_entry;

#define AGX_FWINIT_T1_ENTRIES 25 /* count constant 0x19 at 0x8b7edf4 [PROVEN] */
#define AGX_FWINIT_T2_ENTRIES 38 /* count constant 0x26 at 0x8b7f1e4 [PROVEN] */
#define AGX_FWINIT_T1_FWBRN 7    /* the FWBRN table, size 0 on T6050/G17X: no slot, entry 8 follows at the same offset
 */
/* table entries the init block points at; role 0 first, role-1 partners after */
#define AGX_FWINIT_T1_STATE_ROLE0 21   /* 0x4c0  -> qword 3, role 0   */
#define AGX_FWINIT_T1_STATE_ROLE1 23   /* 0x4c0  -> qword 3, role 1   */
#define AGX_FWINIT_T2_FLAGS_ROLE0 15   /* 0x20   -> qword 21, role 0  */
#define AGX_FWINIT_T2_FLAGS_ROLE1 25   /* 0x20   -> qword 21, role 1  */
#define AGX_FWINIT_T2_E730 13          /* 0xe730 -> qword 22, role 0  */
#define AGX_FWINIT_T2_780 14           /* 0x780  -> qword 23, role 1  */
#define AGX_FWINIT_T2_A8 36            /* 0xa8   -> qword 24, role 1  */
/* state block +0x200 (blk0 for role 0, blk1 for role 1) = the GPU-out slot of these two 0x79800-byte entries, NOT of the 0x20 flag regions
 * (entries 15 / 25): initFirmwareSharedData 0x8b942ac stores blk0+0x200 = *(fw+0xaa0), blk1+0x200 = *(fw+0xbd0), and fw+0xaa0 / fw+0xbd0 are
 * the GPU-out slots of entries 22 / 32 (the 0x20 blocks' are fw+0xab0 / fw+0xbe0). [PROVEN bytes], correcting 24.3's "(the 0x20
 * partner blocks)". Role 1 is not booted, so only role 0's is written. */
#define AGX_FWINIT_T2_STATE200_ROLE0 22
#define AGX_FWINIT_T2_STATE200_ROLE1 32

/* ---- the role-1 firmware (GFX1, armfw1_g17x on gfx1-asc), kext 363.3.1 (K: = kext VA; analyses agxg17x-kext/analysis) ----
 * allocFirmwareData kext builds the same two tables as the analysed kext with the CPU/GPU slots moved by 8 and two sizes
 * changed (rodata <kext address>..0x7153240 [PROVEN bytes]): table 1 entry 4 {0x2e8, 0x330} is 0x12728 bytes (was 0x126b0) and table 2
 * entry 14 {0xcc0, 0xcd0} is 0x790 bytes (was 0x780). Entry 4 is GFX1's power block ("hw", names kext), entry 14 the
 * role-1 region of init qword 23; the role-1 cross-link words +0x784 (u32) / +0x788 (u64) need the 0x790 size. Used only with
 * params.fw1_present (the role-0-only packing stays the analysed one). Sharing [PROVEN, kext and kext]:
 * both roles' init blocks point at the same 0x2850 block (table 1 entry 0, via state +0), config block (qword 4 = fw+0x388), record area
 * and GART qwords; role 1 has its own state block (table 1 entry 23), flag region (table 2 entry 25), role-1 region (entry 14) and 0xa8
 * region (entry 36). */
/* FWREC.md: table 1 entry 6 (0x800 bytes, GPU VA at state +0x274) = the per-KSM-queue "last submitted HW timestamp" table, 128 entries of 16 bytes
 * {+0 u32 valid, +4 pad, +8 u64 TS of the last kick entry submitted}. Writer: the host only, AGXArmFirmware::updateLastSubmittedHWTimestamp kext
 * (fw vt+0x200), which AGXAccelerator::restartWorkQueue kext calls for all 128 queues between the 0x86 stop and the ack. Reader: the firmware only,
 * the recovery walk F:0xfc98 (F:0x10620..0x1065c) when the recovery was host-requested: pending kicks = ((TS - first uncompleted TS) & (2^40 - 1)) + 1. */
#define AGX_FWINIT_T1_LSUB 6
/* F6V3.md Q1: table 1 entry 5 (0x68 bytes, GPU VA at state +0x26c) = the recovery block: +4 host-recovery flag (F:0x253a0), +0x20.. the pipe blame F:0x9938 writes for an MMU fault
 * ({valid, queue word, .., +0x10 1, +0x14 pipe, +0x18 count}), +0x40 the fault source word, +0x48 the restart kind (3 = MMU fault); +0x20..+0x50 are cleared when the recovery ends (F:0x6780) */
#define AGX_FWINIT_T1_REC 5
#define AGX_FWINIT_REC_BYTES 0x68u
#define AGX_FWINIT_LSUB_QUEUES 128u
#define AGX_FWINIT_LSUB_ENTRY 16u
#define AGX_FWINIT_T1_HW 4
#define AGX_FWINIT_T1_HW_BYTES_FW1 0x12728u  /* kext local_3c8 = rodata 0x71531a0 [PROVEN] */
#define AGX_FWINIT_T2_780_BYTES_FW1 0x790u   /* rodata 0x71531f0 [PROVEN] */
/* The table entry's size in bytes for this build: the 363.3.1 values above with fw1, the table's otherwise. */
uint32_t agx_fwinit_t1_bytes(unsigned entry, _Bool fw1);
uint32_t agx_fwinit_t2_bytes(unsigned entry, _Bool fw1);
/* Power handshake words (kext [PROVEN]): role-1 region +0x784 u32 = 1, +0x788 u64 = FW VA of e730+0xe71c, and
 * e730+0xe720 = FW VA of role-1 region +0x784. The one-firmware build keeps the analysed kext's +0x774/+0x778. */
#define AGX_FWINIT_R1_SEM_FW1   0x784u
#define AGX_FWINIT_R1_PEER_FW1  0x788u
#define AGX_FWINIT_R1_SEM_OLD   0x774u
#define AGX_FWINIT_R1_PEER_OLD  0x778u
/* The role-1 state block ("blk1", table 1 entry 23) fields that agx_fwinit_init_data writes with fw1_present. GFX1 reads +0, +0x1b0, +0x26c,
 * +0x2e0, +0x2f0 and +0x481 (the analysis notes). Writers: initFirmwareSharedData kext (+0, +8, +0x10, +0x200,
 * +0x250, +0x481), AGXArmFirmware::initFirmwareData kext (+0x2d8, +0x2e8, +0x2f8, +0x300), AGXFirmware::initFirmwareData
 * kext (+0x1a0..+0x1f8, the role-1 ring slots: agx_chan_ringtab_from_fw1 / agx_chan_auxtab_from_fw1). +0x26c, +0x2e0
 * and +0x2f0 have no kext writer for role 1 (only role 0's are written), so they stay 0 as on macOS [PROVEN negative over the analyses]. */
#define AGX_FWINIT_BLK1_HW 0x481u /* u64 FW VA of the power block (table 1 entry 4), unaligned */

/* Table 1 (resource out at fw+0x350) and table 2 (fw+0x588), each ONE allocateSharedData call with
 * flags 0x23: one resource, entries packed at 64 bytes in this order, total page-rounded
 *. */
extern const agx_fwinit_entry agx_fwinit_t1[AGX_FWINIT_T1_ENTRIES];
extern const agx_fwinit_entry agx_fwinit_t2[AGX_FWINIT_T2_ENTRIES];
/* The two singles: the config/tuning block {+0x378 -> +0x380, 0x1ca0, flags 0x22} feeding qword 4, and
 * {+0xf80 -> +0xf78 (slots reversed), 0xe4, flags 0x23} [PROVEN] */
extern const agx_fwinit_entry agx_fwinit_cfg;
extern const agx_fwinit_entry agx_fwinit_e4;

#define AGX_FWINIT_SUB_ALIGN 0x40 /* [PROVEN] */
#define AGX_FWINIT_PAGE_SHIFT 14
#define AGX_FWINIT_PAGE 0x4000    /* GPU page 16 KiB  via kb-agx-mmu.md:105 [PROVEN] */
#define AGX_FWINIT_BLOCK_BYTES 0x4000 /* role block and record area: 1 << max(S=14, G=14), flags 0x13 [PROVEN S, INFERRED G] */
#define AGX_FWINIT_RECORD_BYTES 0x18  /* one record of the record area; prepareFirmwareForBoot writes the first, zeroed [PROVEN] */

/* The buffers this driver allocates, one agx_alloc_coherent each. The kext makes four shared-data resources
 * (tables 1 and 2, the config single, the 0xe4 single) and three IOBuffers (role 0 block, role 1 block, record
 * area); the role-1 block is not allocated (role 1 is not booted).  The tables still
 * carry the role-1 partner entries, so the packing is the kext's. */
enum agx_fwinit_res {
    AGX_FWRES_T1,
    AGX_FWRES_T2,
    AGX_FWRES_CFG,
    AGX_FWRES_E4,
    AGX_FWRES_RECORD,
    AGX_FWRES_BLOCK, /* the role-0 init block */
    AGX_FWRES_COUNT
};

/* AU4-3 (U-15a, R-VR3-1): the kext class of each firmware resource, from VR4 Q3/Q4 and design round-4 A.3.  options = the createFWGPUMapping /
 * makeFWMapping / allocFirmwareData options word [PROVEN bytes: allocFirmwareData kext code lines 491, 627, 642, 654; ba83a8 stores
 * <kext address> (record) and <kext address> (block), createFWGPUMapping(buf, 0, 8)]; flags = agx_uat_kext_flags(options, va, 0x14, 3)
 * [PROVEN by the VR3 replay]; gart_range = the kext gart range (8 or 9) [PROVEN]; cls = the leaf class with exactly those flags.  The VAs are not
 * changed by AU4-3 (AU4-4 moves them).  RTKit endpoint buffers (flags 0x3 or 0x1) are UNRESOLVED (HWQ-A18 add. 6 item 3 (unk-Q3-r4)) and not in this table. */
struct agx_fwres_kext {
    enum agx_uat_class cls;
    uint32_t flags;
    uint64_t options;
    uint8_t gart_range;
};

typedef struct agx_fwinit_buf {
    void *va;
    uint64_t pa;
    uint64_t fwva;
    size_t bytes;
} agx_fwinit_buf;

/* the table of struct agx_fwres_kext; AGX_EINVAL for out == NULL or r >= AGX_FWRES_COUNT (out untouched). Pure. */
agx_status agx_fwinit_res_kext(enum agx_fwinit_res r, struct agx_fwres_kext *out);

struct agx_fwinit {
    /* inputs (the VA bases are params.va8_base / va9_base, plan AU4-4) */
    unsigned role;
    uint64_t gart[AGX_INIT_GART_QWORDS];
    /* outputs */
    agx_fwinit_buf res[AGX_FWRES_COUNT];
    uint32_t t1_off[AGX_FWINIT_T1_ENTRIES]; /* byte offset of each entry inside its resource */
    uint32_t t2_off[AGX_FWINIT_T2_ENTRIES];
    uint32_t record_cursor; /* prepareFirmwareForBoot: next free byte of the record area */
    agx_fwinit_params params;
    /* params.fw1_present only: the role-1 init block (the kext's second IOBuffer, kext, *(fw+0x1a08)), 0x4000 bytes in
     * range 8 right after the role-0 block, the same kext class (agx_fwinit_res_kext(AGX_FWRES_BLOCK)). Not part of res[]: absent, it is
     * all zero and nothing maps it. */
    agx_fwinit_buf block1;
    /* detach / attach (agx_attach.h): NULL for a boot. When set, agx_fwinit_alloc allocates nothing: every buffer is the surviving memory of an earlier instance at
     * adopt_pa[res] (AGX_FWRES_COUNT entries, then the role-1 block), taken through agx_os.adopt_coherent and NOT zeroed, with the same firmware VAs and offsets a boot computes. */
    const uint64_t *adopt_pa;
};

/* Step 1 of the boot order: allocate every buffer through dev->os, zero it
 * explicitly (the shared-data tables are bzero'd by the kext [PROVEN]; the IOBuffers rely on VM
 * zero-fill [INFERRED], so a port zeroes them), assign the firmware VAs and fill fw->params from the entry offsets.  The block
 * is not written yet.  VAs (plan AU4-4, design round-4 C.1): each resource goes to its kext gart range (agx_fwinit_res_kext gart_range), in
 * enum order and back to back inside the range: range 8 (T2, CFG, RECORD, BLOCK) from params.va8_base (0 = AGX_MM_FW8_BASE) up to
 * AGX_MM_FW8_MAP_BASE, range 9 (T1, E4) from params.va9_base (0 = AGX_MM_FW9_BASE) up to AGX_MM_FW9_MAP_BASE (A8-MM: agx_mm_map's first fit owns
 * the rest of range 8 and the middle of range 9, the RTKit buffers own range 9 from AGX_MM_FW9_RTKIT_BASE).  Every VA lies in the firmware CPU's slot 2, so every VA written into the blocks does too.
 *   AGX_EUNRESOLVED  role != 0 (not booted); nothing allocated.
 *   AGX_EINVAL       a base is not 16 KiB aligned, lies outside its range, or a resource would leave its range; nothing allocated.
 *   AGX_ENOMEM       an allocation failed (everything freed again). */
agx_status agx_fwinit_alloc(agx_dev *dev, struct agx_fwinit *fw);
/* Step 3: build the role-0 block from fw->params into the block buffer
 * and clean it.  Call after the buffers are UAT-mapped (step 2, prepareFirmwareData: the caller's map).
 * Also writes every field of the role-0 0x4c0 state block (table 1 entry 21) and of the 0x1ca0 config block that observation
 * or the VR rounds give a value for, and cleans both buffers:
 *   state: +0x000/+0x008/+0x010 = GPU VA of table 1 entries 0/7/8; +0x200 = GPU VA of table 2 entry 22 (AGX_FWINIT_T2_STATE200_ROLE0); +0x254..+0x274 =
 *     GPU VA of table 1 entries 1, 2, 3, 5, 6 (stride 8, INFERRED); +0x2d0..+0x304 from fw->params.state; +0x3e0 = 0xff.
 *     Writer: initFirmwareSharedData (the pointers, :2180-2189) and initFirmwareData (:2190-2201).
 *   config: +0x2c, +0x30, +0x98, +0xb0, +0x9a0..+0x9b0 from fw->params.cfg; +0x34/+0x38 from params.cfg (accel+0x6b0 bit 1, accel byte +0x6b9 bit 2);
 *     +0x40 = 120 (VR r1 S3); +0x9cc, +0xa0, +0xa08..+0xa28 = 0.
 *   table 2 (init words): e730 +0x8, +0xe714, +0xe71c, +0xe720; the 0x780 region; +0x4 = 1 in both flag regions (role 0 and role 1); table 2 is cleaned after them.
 * Fields the observation gives no value or width for stay zero (the UNRESOLVED list in 2026-11-09-fold-bringup-stops.md).  The ring
 * table at state +0x1a0..+0x1c8 (agx_chan_ringtab_write) is not touched.
 *   0x2850 block (table 1 entry 0): all 60 region-table entries at +0x640 + 0x28*i from fw->params.regions with the layout above (an absent
 *     entry is written as 0). Before the table the block is zero-filled and the PROVEN constants of design round 1 A.4 are written (plan AU1-4,
 *     blk0_const[] in agx_fwinit.c: +0x0000 = 0x6f00000000, +0x0008 = 0xffc00000, +0x0010/+0x0018 = 0x1000000000, +0x0020 = 0x2ffffff8000, +0x0028 =
 *     0xfffffc2181400000, ... +0x2818 = 1); every accelerator- or object-sourced field stays 0. Table 1 is cleaned after it. */
agx_status agx_fwinit_init_data(agx_dev *dev, struct agx_fwinit *fw);
/* Region 17 of the M5 with base = gpu_win_base and the caller's fwva; AGX_EINVAL for out == NULL, base == 0 or fwva == 0. Pure. */
/* where a 0x2850-block field named by its 3514.0.15 offset sits in the image with interface magic init_magic (0 = the default image) */
uint32_t agx_fwinit_blk0_off(uint64_t init_magic, uint32_t off);
agx_status agx_fwinit_region17(uint64_t gpu_win_base, uint64_t fwva, agx_fwinit_region *out);
/* The fw-regwin gate (plan AU1-3, U-13). AGX_OK only if the value the layout rule writes at 0x2850 +0x8f0 is nonzero: region 17 present,
 * base != 0, length != 0, flags bit 0 clear and fwva != 0. Otherwise AGX_EUNRESOLVED: the firmware would write through FW VA 0 + 0x21008..
 * right after the ready word (VR V-1); the caller logs "agx_fwinit: firmware register window, 0x2850 +0x8f0 = region 17, UNRESOLVED (U-13)"
 * (this function has no os). AGX_EINVAL for NULL or before agx_fwinit_alloc. Pure: reads fw->params only, writes nothing. It does not check
 * that fwva is mapped, nor its leaf class (U-15): whoever supplies region 17 owns that mapping. */
agx_status agx_fwinit_regwin_check(const struct agx_fwinit *fw);
/* The same rule on the params alone (final-review-2 N-2 option a): needs no allocation, so agx_bringup_run evaluates it before
 * agx_power_on and an armed run that cannot start the firmware writes nothing at all. AGX_OK / AGX_EUNRESOLVED exactly as
 * agx_fwinit_regwin_check after the allocation (which calls it); AGX_EINVAL for NULL. Pure: reads p->regions[17] only, writes nothing. */
agx_status agx_fwinit_regwin_precheck(const agx_fwinit_params *p);
#define AGX_FWINIT_REGWIN_UNRESOLVED_LOG "agx_fwinit: firmware register window, 0x2850 +0x8f0 = region 17, UNRESOLVED (U-13)\n"
/* Step 4: cursor = 0, write the first zeroed 0x18-byte record at
 * offset 0, cursor = 0x18, clean the record area.  The kext's accelerator vt+0xa90(1) call (name PROVEN:
 * AGXAccelerator::populateInitSequenceFirmware; meaning UNRESOLVED) is not made. */
agx_status agx_fwinit_prepare_boot(agx_dev *dev, struct agx_fwinit *fw);
void agx_fwinit_free(agx_dev *dev, struct agx_fwinit *fw);
/* The role-0 0x20-byte flag region (table 2 entry 15, fw+0xaa8, init qword 21) as a CPU pointer, or NULL before
 * agx_fwinit_alloc.  agx_power's power-off poll reads the u32 at +0x10. */
const void *agx_fwinit_flag_region(const struct agx_fwinit *fw);
/* GPU VA of the role block: the init word's address A */
uint64_t agx_fwinit_block_gpu_va(const struct agx_fwinit *fw);
/* GPU VA of the role-1 init block (0 without params.fw1_present) */
uint64_t agx_fwinit_block1_gpu_va(const struct agx_fwinit *fw);

/* ---- 4. host-supplied PIO regions ------------------------------------- */

/* AGFPIOGFXHALRelativeOffsetTableG17X, 20 entries, with form A/B already resolved: base/size are
 * GPU-window offsets; inert and unused entries have size 0.  Region type names are UNRESOLVED
 * (no kAGFIPIORegion* symbol in the binary). [PROVEN] */
typedef struct agx_fw_pio_region {
    uint32_t type;
    uint32_t base;
    uint32_t size;
} agx_fw_pio_region;

#define AGX_FW_PIO_REGIONS 20 /* [PROVEN] */
extern const agx_fw_pio_region agx_fw_pio_regions[AGX_FW_PIO_REGIONS];

/* Region-table entries GFX1 dereferences during its boot and init event that the PIO relative table does not supply (the analysis notes
 * cross-checked against agx_fw_pio_regions: types 0, 11, 20, 23, 24; F1 = armfw1 text offset, readers F1:0x2bb74 event 0 (0, 11, 23, 24),
 * F1:0x216a4 (20, up to +0x70014)). Descriptor writers: the X accelerator's configureDevice kext and the base one
 * kext (descriptor i at accel+0x768+0x438*i: flags +0, count +4, bases +8.., length +0x208). Entry i of the 0x2850 table gets
 * {base[0], fwva, count * length, length, aux 0, flags 2}; the n instances are mapped back to back from fwva (instance j at fwva + j * length,
 * INFERRED from the firmware's +length offsets, F1:0x2bb74 region 24 and F1:0x216a4 region 20). gpu_rel: base[] is an offset in the GPU
 * window (the kext's vt+0xb50(0) + offset), else a PA. Not supplied: types 15 (AON PTD, only behind a non-zero power-block pointer the host
 * leaves 0) and 53 (TMB AFR DCPMS, power-on path only, behind a non-zero power state). */
#define AGX_FW1_REGION_MAX_N 2u
typedef struct agx_fw1_region {
    uint32_t type, n;
    uint64_t base[AGX_FW1_REGION_MAX_N];
    _Bool gpu_rel;
    uint32_t length;
} agx_fw1_region;
#define AGX_FW1_REGIONS 17u
extern const agx_fw1_region agx_fw1_regions[AGX_FW1_REGIONS];

/* The 0xe730 region MemDesc ring pointers (plan AU3-2, VR3 Q2 [PROVEN], AGXArmFirmware::init bac0e0:52-63; the firmware also reads +0x4ad0,
 * fw 253c4:54). Writes +0x4ac0 = ring_fwva, +0x4ac8 = ring_fwva + 0x40 (AGX_MEMDESC_ENT_OFF), zeroes +0x4ad0 (u64), +0x4ae0 and +0x4af0 (u32);
 * ring_fwva == 0 writes 0 to both pointers. Pure; not called from bring-up (the ring consumer is UNRESOLVED, U-1c). */
#define AGX_FWINIT_E730_MEMDESC_HDR 0x4ac0u
#define AGX_FWINIT_E730_MEMDESC_ENT 0x4ac8u
void agx_fwinit_e730_memdesc(void *e730, uint64_t ring_fwva);

/* ---- 0x2850 Table D (plan AU3-6, VR3 Q4 [PROVEN asm of the ASC override <kext address>-0xba6f7c; fw 21470:181, 1d154:8], F-10a-D) ----
 * No writer on the macOS path: +0x1038, +0x2674 and +0x280c (the last two for accel+0x1d980 <= 16). armfw never dereferences +0x30 or +0x10cc, and
 * +0xfa8 is only tested for zero (0 = skip). The driver keeps all six at 0: agx_fwinit_init_data zero-fills the block and writes none of them. */
#define AGX_FWINIT_BLK0_TD_D1     0x1038u /* no writer [PROVEN] */
#define AGX_FWINIT_BLK0_TD_D7A    0x2674u /* no writer for accel+0x1d980 <= 16 [PROVEN] */
#define AGX_FWINIT_BLK0_TD_D7B    0x280cu /* same [PROVEN] */
#define AGX_FWINIT_BLK0_PTR_30    0x30u   /* no armfw reader [PROVEN scans] */
#define AGX_FWINIT_BLK0_PTR_10CC  0x10ccu /* copied to a vendor constant, no armfw reader [PROVEN scans] */
#define AGX_FWINIT_BLK0_PTR_FA8   0xfa8u  /* zero-tested by vendor function [PROVEN] */

/* Explicit inputs of the PROVEN Table D fills (every one is an accelerator field the glue does not read yet: HWQ-A24). */
struct agx_fwinit_tabled_in {
    uint32_t n1, n2;            /* accel+0x1d138, accel+0x1e310; each <= 16 */
    uint32_t g4e0, g4fe;        /* accel+0x4e0 (any nonzero = set), accel+0x4fe bit 0 */
    uint32_t f1c;               /* D8 +0x1cb0 */
    uint32_t n_1e314;           /* accel+0x1e314, row words per i of D8 (<= 2, the row stride is 8) */
    uint32_t cur;               /* accel+0x12c1c / 100 */
    const uint32_t *src_1c870;  /* 32 u32, always needed */
    const uint32_t *t_1d140;    /* n1 u32 */
    const uint32_t *src_1e318;  /* n2 u32 (with g4fe) */
    const uint32_t *src_1e358, *src_1e3d8; /* 2 * n2 u32 each (with g4fe and n_1e314 != 0) */
};
/* Writes only the PROVEN groups: D6 (0x1ae4..0x1b63 zeroed, then src_1c870[k] at +4k), D4 fourth (0x1a24 + 4i zeroed, i < n1; percentages for
 * cur <= i < n1 - 1 as `100.0f * (float)((uint64_t)T[i] - T[cur]) / (float)((uint64_t)T[n1 - 1] - T[cur])` (64-bit subtraction as the kext, ba4a44/ba4a90), last = 0x42c80000), D5 NaN 0x7fc00000 at 0x1a64 + 4i
 * (n2 != 0, g4e0 == 0), D8/D5b (g4fe: 0x1cac..0x1df3 zeroed; +0x1cac = n2 - 1 (unconditional, 0xffffffff when n2 == 0), +0x1cb0 = f1c, +0x1cb4 + 4i = src_1e318[i] / 1000000, rows
 * +0x1cf4 / +0x1d74). AGX_EINVAL (nothing written): NULL blk/in, n1 or n2 > 16, n_1e314 > 2, cur >= n1 with n1 != 0, a needed source NULL.
 * AGX_EUNRESOLVED (nothing written): n2 != 0 and g4e0 != 0, the D5 formula for g4e0 != 0 is INFERRED. The INFERRED D4 third
 * (populateLinearPowerTransferTable) is not written. Not called by the armed glue (inputs: HWQ-A24). Needs FP, like the kext. */
agx_status agx_fwinit_blk0_tabled(void *blk, const struct agx_fwinit_tabled_in *in);

/* ---- interface magic of the resident firmware image -------------------------------------------------------------------------- */

/* Scan AArch64 code words (the __TEXT of the gfx-asc image) for the interface magic the firmware compares qword 0 of the init block
 * against. The image builds it as four 64-bit instructions into one register: movz hw=0 then movk hw=1,2,3 (the three in any order),
 * sf=1, same Rd, consecutive words. A run counts when the assembled value V has (V & 0xffff) == 0x04c0, ((V >> 16) & 0xffff) == 0x8728
 * and (V >> 48) == 0x0c8e (the bits 47:32 differ between firmware builds: 0x0339 in 3514.0.15, 0x4339 in 3514.60.8).
 *   AGX_OK           exactly one distinct V in the whole text; *magic = V.
 *   AGX_EUNRESOLVED  no such run.
 *   AGX_EINVAL       two different values, or text == NULL / words == 0 / magic == NULL (*magic untouched).
 * Pure. */
agx_status agx_fwinit_magic_scan(const uint32_t *text, size_t words, uint64_t *magic);

/* AGX_OK only for AGX_INIT_MAGIC and AGX_INIT_MAGIC_3514_60 (the two images analysed so far), AGX_EUNRESOLVED for any other value. Pure. */
agx_status agx_fwinit_magic_known(uint64_t magic);

#endif
