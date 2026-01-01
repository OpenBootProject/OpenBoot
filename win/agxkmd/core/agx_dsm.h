// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The _DSM region table on the adapter's own ACPI node (gap G-4, design 8.3 as amended by design 14 item 5): the byte image
 * the glue hands DxgkCbEvalAcpiMethod, the parse of the two replies, and the fetch sequence. Portable C: the glue supplies the evaluator.
 *
 * Facts (recon-gap-G-4.md = G-4; EWDK 10.0.28000.0 headers read on build-vm, file:line below are in that tree):
 *   input  ACPI_EVAL_INPUT_BUFFER_COMPLEX_V1 { u32 Signature 'CieA' = 0x43696541, u32 MethodNameAsUlong, u32 Size, u32 ArgumentCount,
 *          Argument[] }                                  shared\acpiioct.h:146-155, :471 [PROVEN]
 *   output ACPI_EVAL_OUTPUT_BUFFER_V1 { u32 Signature 'BoeA' = 0x426f6541, u32 Length, u32 Count, Argument[] }   :157-163, :472 [PROVEN]
 *   entry  { u16 Type, u16 DataLength, data }, next entry at 4 + max(4, DataLength)                              :258-266 [PROVEN]
 *   types  INTEGER 0 (a 32-bit ULONG), STRING 1, BUFFER 2, PACKAGE 3                                             :517-521 [PROVEN]
 *   Size   = bytes of the Argument array (not the whole buffer); Length = bytes of the whole output buffer, header included (Learn, G-4 6)
 *   name   (ULONG)('MSD_') = 0x4d53445f                     [INFERRED: the dispmprt.h:138 convention for ACPI_METHOD_HARDWARE_ID]
 *   call   DxgkCbEvalAcpiMethod(DeviceHandle, DISPLAY_ADAPTER_HW_ID (video.h:950), ...), PASSIVE_LEVEL (dispmprt.h:1818-1829) [PROVEN]
 * Design values (not Apple facts): the UUID, revision 1, function 0 = Buffer(1) {0x03}, function 1 = one BUFFER of 144 bytes.
 * UNRESOLVED (G-4 section 10): the PACKAGE descriptor layout of input Arg3 (U-G4-1, U-G4-5: the 4-argument form with an empty PACKAGE entry
 * is tried first, then the 3-argument form), the lead-link rule for a render-only GPU0 (U-G4-4), the NTSTATUS for a missing _DSM (U-G4-7),
 * whether Length counts the buffer or the used bytes (U-G4-2; a Length at least as large as the entry and at most the buffer is accepted).
 * Every one of them ends in "regions absent": bring-up continues (Ruling D-10). Nothing here touches hardware. */
#ifndef AGX_DSM_H
#define AGX_DSM_H

#include <stddef.h>
#include "agx.h"

/* design 8.3 order */
enum agx_region {
    AGX_RG_HANDOFF,
    AGX_RG_SHARED,
    AGX_RG_SHARED_L2,
    AGX_RG_GPU_REGION,
    AGX_RG_DATA,
    AGX_RG_DATA_SHARED_RO,
    AGX_RG_DATA_SHARED_RW,
    AGX_RG_GFX1_DATA,
    AGX_RG_RTKIT_PRIVATE_VM, /* a VA, never a DRAM reservation */
    AGX_REGIONS
};

struct agx_regions {
    uint64_t base[AGX_REGIONS], size[AGX_REGIONS];
    _Bool present; /* a well-formed 144-byte table was parsed; false means every base and size is 0 */
    /* _DSM function 2 (task H, AGX_GUEST FD only): the gfx1 shared-ro pair (gfx1-data-shared-ro: 0x10002670000 + 0x8000 on the M5 Pro ADT), which does not fit function 1's fixed 144
     * bytes. gfx1_ro_present is true only when function 0 advertised function 2 AND its reply was well formed AND the pair is a real region (both words nonzero, 16 KiB aligned, no wrap);
     * otherwise both words are 0. A pair of two zeros is the FD's "none" (flag clear in the handoff record), not an error. Nothing in the core reads this pair yet (INVENTORY gap 12):
     * the Windows driver never maps gfx1-data-shared-ro; the pair is here so that the code that needs it has a validated place to read it from. */
    uint64_t gfx1_ro_base, gfx1_ro_size;
    _Bool gfx1_ro_present;
    /* _DSM function 3 (SMC_TELEM images only): the {base, size} of the SMC telemetry window that EL2 serves (core/agx_smct.h). telem_present only when function 0 advertised bit 3, the reply was well formed and
     * the pair is a 4 KiB aligned, non-wrapping, nonzero base with size 0x1000; otherwise both words are 0. */
    uint64_t telem_base, telem_size;
    _Bool telem_present;
};

/* the GUID memory image = the bytes ASL ToUUID("b954166a-9211-4cdc-9067-cbfb6ba80248") produces (design 14 item 5; the local precedent is
 * Ssdt.c mDsmMethod); [INFERRED, G-4 section 5, U-G4-6 open] */
extern const uint8_t agx_dsm_uuid[16];
#define AGX_DSM_REVISION 1u /* design value */
#define AGX_DSM_FN_QUERY 0u
#define AGX_DSM_FN_REGIONS 1u
#define AGX_DSM_FN_GFX1_RO 2u             /* task H: one BUFFER of 16 bytes {u64 base, u64 size}; advertised by bit 2 of function 0 (0x07), only by an AGX_GUEST FD */
#define AGX_DSM_QUERY_BIT_GFX1_RO 4u      /* function 0 bitfield bit 2 */
#define AGX_DSM_OUT_GFX1_RO_BYTES 32u     /* 12 header + 4 entry head + 16 data */
#define AGX_DSM_GFX1_RO_DATA_BYTES 16u
#define AGX_DSM_GFX1_RO_ALIGN 0x4000u     /* the reservation page of the EL2 planner (agx_reserve.h AGX_RSV_PAGE) */
#define AGX_DSM_FN_TELEM 3u               /* SMC_TELEM: one BUFFER of 16 bytes {u64 base, u64 size}; advertised by bit 3 of function 0 (0x0b / 0x0f) */
#define AGX_DSM_QUERY_BIT_TELEM 8u        /* function 0 bitfield bit 3 */
#define AGX_DSM_OUT_TELEM_BYTES 32u       /* 12 header + 4 entry head + 16 data */
#define AGX_DSM_TELEM_DATA_BYTES 16u
#define AGX_DSM_TELEM_SIZE 0x1000u
#define AGX_DSM_OUT_QUERY_BYTES 24u    /* 12 header + 4 entry head + 8 bitfield bytes (G-4 section 6) */
#define AGX_DSM_OUT_REGIONS_BYTES 160u /* 12 header + 4 entry head + 144 data */
#define AGX_DSM_REGIONS_DATA_BYTES 144u /* 9 x {u64 base, u64 size}, little-endian */
#define AGX_DSM_IN_BYTES_4ARGS 60u
#define AGX_DSM_IN_BYTES_3ARGS 52u

/* Write the input image for `function`: UUID BUFFER, INTEGER revision, INTEGER function and, for nargs == 4, an empty PACKAGE entry (Type 3,
 * DataLength 0, 4 bytes of zero padding). Returns the bytes written: 60 (Size 44) or 52 (Size 36); 0, with nothing written, when buf is NULL,
 * cap is smaller than the image or nargs is not 3 or 4. */
size_t agx_dsm_build_input(uint8_t *buf, size_t cap, uint32_t function, unsigned nargs);

/* Function 0 reply: Signature, Length in [entry end, len], Count 1, one INTEGER (DataLength 4) or one BUFFER of 1..8 bytes (little-endian
 * bitfield). *mask (may be NULL) is set whenever the reply is well formed. AGX_OK needs bits 0 (some function other than 0) and 1 (function
 * 1); AGX_EINVAL otherwise, for a malformed reply and for a well-formed one that lacks a bit. */
agx_status agx_dsm_parse_query(const uint8_t *out, size_t len, uint64_t *mask);

/* Function 1 reply, exact: Signature, 12 + 4 + 144 <= Length <= len, Count 1, Type BUFFER, DataLength 144. AGX_OK fills r and sets present;
 * AGX_EINVAL zeroes r (present false). len is the size of the buffer the evaluator was given. */
agx_status agx_dsm_parse_regions(const uint8_t *out, size_t len, struct agx_regions *r);

/* Function 2 reply (task H), exact like function 1: Signature, 12 + 4 + 16 <= Length <= len, Count 1, Type BUFFER, DataLength 16, little-endian {base, size}. Validation of the pair, like
 * the EL2 planner's own rules for a region: both words 0 = "none" (AGX_OK, gfx1_ro_present false); otherwise base and size nonzero, both multiples of AGX_DSM_GFX1_RO_ALIGN and
 * base + size not wrapping past 2^64 (AGX_OK, present true). Anything else (malformed envelope, a half pair, a misaligned or wrapping pair) is AGX_EINVAL and clears the gfx1_ro
 * fields. Touches ONLY the gfx1_ro fields of r. AGX_EINVAL for a NULL argument. */
agx_status agx_dsm_parse_gfx1_ro(const uint8_t *out, size_t len, struct agx_regions *r);

/* Function 3 reply (SMC_TELEM), exact like function 2: Signature, 12 + 4 + 16 <= Length <= len, Count 1, Type BUFFER, DataLength 16, little-endian {base, size}. Both words 0 = "none" (AGX_OK, telem_present
 * false); otherwise base nonzero and 4 KiB aligned, size exactly AGX_DSM_TELEM_SIZE, base + size not wrapping (AGX_OK, present true). Anything else is AGX_EINVAL and clears the telem fields. Touches ONLY the telem
 * fields of r. AGX_EINVAL for a NULL argument. */
agx_status agx_dsm_parse_telem(const uint8_t *out, size_t len, struct agx_regions *r);

/* The glue's evaluator: DxgkCbEvalAcpiMethod(DeviceHandle, DISPLAY_ADAPTER_HW_ID, in, insz, out, outsz) at PASSIVE_LEVEL. Returns the
 * NTSTATUS (negative = failure; the core never needs the value except for the log). `out` is zeroed by the caller. */
typedef int32_t (*agx_dsm_eval_fn)(void *ctx, uint8_t *in, uint32_t insz, uint8_t *out, uint32_t outsz);

/* Function 0, then function 1, through `eval`. Function 0 is tried in the 4-argument form and, if the call returns a failure status, in the
 * 3-argument form; function 1 uses the form that worked. Per call the log gets "agx: dsm fn=<f> args=<n> status=0x<s>", then (outsz >= 16, any status) "agx: dsm fn=<f> args=<n> sig=0x<sig> len=<L> cnt=<C> t0=<T> l0=<DL>", then on success the function 0 bitfield bytes ("fn=0 bits b<i>=<v>") or the nine function 1 pairs ("fn=1 r<i> base 0x.. size 0x.."); a rejection line names the first failed check (short, sig, type, datalength, length, count, bits). Function 1 is
 * evaluated only when function 0's reply is well formed and advertises it. Any failure leaves r absent (present false, all zero) and returns
 * the first failing status (AGX_EIO a failed call, AGX_EINVAL a bad reply); AGX_OK = present. A failed call is not retried with a larger
 * buffer (STATUS_BUFFER_OVERFLOW is "absent", G-4 section 7 allows one resize; not needed while the reply size is fixed). AGX_EINVAL for a
 * NULL argument. PASSIVE_LEVEL (the evaluator needs it).
 * Task H: when function 0 advertises bit 2 (AGX_DSM_QUERY_BIT_GFX1_RO) and function 1 was accepted, function 2 is evaluated once more (same argument form) and parsed with
 * agx_dsm_parse_gfx1_ro; its log lines are "agx: dsm fn=2 ..." and "agx: dsm fn=2 gfx1-ro base 0x.. size 0x.." (or "agx: dsm gfx1-ro reply rejected (<why>)"). A failure of function 2 (call status,
 * reply, pair) never changes the return value or the function 1 table: the gfx1_ro fields stay 0. Without bit 2 (an older FD) function 2 is not evaluated: the call sequence, the logs
 * and the result are exactly the ones of the code before this change.
 * SMC_TELEM: when function 0 advertises bit 3 (AGX_DSM_QUERY_BIT_TELEM) and function 1 was accepted, function 3 is evaluated once more (after function 2 when that ran) and parsed with agx_dsm_parse_telem; its log
 * lines are "agx: dsm fn=3 ...". A failure of function 3 never changes the return value, the function 1 table or the gfx1_ro fields. Without bit 3 the call sequence is exactly the old one. */
agx_status agx_dsm_fetch(agx_os *os, agx_dsm_eval_fn eval, void *ctx, struct agx_regions *r);

#endif
