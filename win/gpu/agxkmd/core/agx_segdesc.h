// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* m1e: the one memory segment of QUERYSEGMENTOUT4 (QAI 11) and the checks dxgkrnl / dxgmms2 26100.9444 apply to it (static RE, DXGKRNL-START.md section 8 item 6 and section 9). Pure logic, no OS.
 * The numbers are the values dxgmms2 vendor function (segment validator), vendor function (QAI 11 caller), VidMmInitDmaPool (a5b20) and vendor function (segment builder) test; the second column of every check
 * is the WdLog line number dxgkrnl records when it fails, so a WDLOG capture names the check. */
#ifndef AGX_SEGDESC_H
#define AGX_SEGDESC_H

#include <stdint.h>

/* DXGK_SEGMENTFLAGS bits (d3dkmddi.h) */
#define AGX_SEGF_APERTURE (1u << 0)
#define AGX_SEGF_AGP (1u << 1)
#define AGX_SEGF_CPUVISIBLE (1u << 2)
#define AGX_SEGF_CACHECOHERENT (1u << 4)
#define AGX_SEGF_PRESERVED_STANDBY (1u << 7)
#define AGX_SEGF_PRESERVED_HIBERNATE (1u << 8)
#define AGX_SEGF_PARTIAL_HIBERNATE (1u << 9)
#define AGX_SEGF_USE64KBPAGES (1u << 11)
#define AGX_SEGF_CPUHOSTAPERTURE (1u << 13)
#define AGX_SEGF_LOCALBUDGET (1u << 19)

/* dxgkrnl check ids (WdLogGlobalForLineNumber) */
#define AGX_SEGCHK_COUNT_ZERO 0x288u   /* vendor function: NbSegment == 0 */
#define AGX_SEGCHK_COUNT_MAX 0x290u    /* NbSegment > 0x20 */
#define AGX_SEGCHK_UEFI_RANGES 0xbfu   /* NumUEFIFrameBufferRanges > 1 */
#define AGX_SEGCHK_UEFI_TWO 0xcbu      /* two segments with UEFI ranges */
#define AGX_SEGCHK_SIZE_ALIGN 0xdbu    /* 8-byte field at entry +0x10 (Size) not 4 KiB aligned */
#define AGX_SEGCHK_FLAGS 0xebu         /* flags >= 0x400000, or bit1, or (bit7 clear and bit8/9), or bit8 and bit9 */
#define AGX_SEGCHK_HOSTAPERTURE 0xf3u  /* bit13 with bit0 or bit2 */
#define AGX_SEGCHK_PAGING_ID 0xfdu     /* count < PagingBufferSegmentId */
#define AGX_SEGCHK_DMAPOOL 0x838u      /* VidMmInitDmaPool: a bit of the DMA segment set names a segment that is not an aperture, or is outside the segment mask */

struct agx_segdesc {
    uint32_t flags;      /* DXGK_SEGMENTFLAGS.Value */
    uint64_t base;       /* BaseAddress, GPU logical */
    uint64_t size;       /* Size */
    uint64_t commit;     /* CommitLimit (documented for aperture segments only) */
    uint64_t cpu_pa;     /* CpuTranslatedAddress (valid when CpuVisible and not CpuHostAperture) */
    uint32_t num_uefi;   /* NumUEFIFrameBufferRanges */
};

/* The one local memory segment: 64 KB pages, local budget group, CpuVisible only when `backed` (a contiguous block exists and cpu_pa is its physical base). Not an aperture, no host aperture. */
void agx_segdesc_make(struct agx_segdesc *d, int backed, uint64_t base, uint64_t bytes, uint64_t cpu_pa);

/* The checks of vendor function + vendor function on `count` descriptors and the PagingBufferSegmentId. Returns 0 or the first failing check id. */
unsigned agx_segdesc_validate(const struct agx_segdesc *d, unsigned count, unsigned paging_seg_id);

/* VidMmInitDmaPool: `set` is a segment set (bit n = segment id n + 1); 0 = system memory (no segment involved). Returns 0 or AGX_SEGCHK_DMAPOOL. */
unsigned agx_segdesc_dmaset_check(const struct agx_segdesc *d, unsigned count, uint32_t set);

#endif
