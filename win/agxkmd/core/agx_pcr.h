// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The persistent crumb ring (PCR): a bounded text ring that outlives the adapter, the failed start and the driver image (installed-Windows debugging without reboots).
 *
 * Unlike the 80-record agx_logbuf page it never drops the newest line: it wraps (the oldest line goes), keeps one global sequence number that never restarts, and a new driver instance ADOPTS the ring of the
 * earlier one (kernel: read back from the crumb file at DriverEntry; the ring of a still loaded image is simply kept) so the sequence continues and the instance counter goes up.
 *
 * Buffer layout (little endian, AGX_PCR_BYTES = 192 KiB, one flat non-paged block; the same bytes are the on-disk image \SystemRoot\Temp\agxkmd-crumbs.bin):
 *   +0x00 u64 magic AGX_PCR_MAGIC        +0x08 u32 next_seq (the seq the next line gets)   +0x0c u32 nslots
 *   +0x10 u32 inst (driver instance number, 1 = first)   +0x14 u32 rec_size (160)   +0x18 u64 reserved
 *   +0x20 slot[nslots]: slot = seq % nslots, record: +0 u32 seq, +4 u32 ms (since this instance's DriverEntry), +8 u16 inst, +10 u16 len, +12 u32 reserved, +16 char text[144] (NUL terminated)
 * The record's seq is written LAST, so a reader takes a slot as good only when its seq is the one it expects (a torn or overwritten slot is skipped). Appends are serialized by the caller (the kernel holds a spin lock);
 * readers need no lock (the kernel copies the ring under the lock, agxlog reads a copy). Pure C, no libc beyond memcpy / memset. */
#ifndef AGX_PCR_H
#define AGX_PCR_H

#include <stddef.h>
#include <stdint.h>

#define AGX_PCR_MAGIC 0x4147585043520001ull /* "AGXPCR\0\1" */
#define AGX_PCR_BYTES 0x30000u
#define AGX_PCR_HDR   32u
#define AGX_PCR_REC   160u
#define AGX_PCR_TEXT  144u /* text bytes of a record including the NUL: lines are cut at 143 */

struct agx_pcr {
    uint8_t *buf;
    uint32_t bytes;
    uint32_t nslots;
};

/* Arm on `buf` (bytes >= AGX_PCR_HDR + AGX_PCR_REC): a valid ring (magic, rec_size, slot count for this size, next_seq plausible) is kept and its inst goes up by one, anything else is cleared (inst 1, seq 0).
 * Returns 1 when the earlier lines were kept, 0 when cleared (or bytes too small: then the ring stays unarmed, buf NULL). */
int agx_pcr_adopt(struct agx_pcr *r, void *buf, uint32_t bytes);
/* One line (a trailing '\n' stripped, cut to AGX_PCR_TEXT - 1, control characters other than tab become '?'), time stamp ms. Returns the seq it got, or 0xffffffff when the ring is unarmed. */
uint32_t agx_pcr_append(struct agx_pcr *r, const char *text, size_t len, uint32_t ms);
/* header reads of a ring image (also for a copy / a file); 0 when the image is not a ring */
int agx_pcr_valid(const void *buf, uint32_t bytes);
uint32_t agx_pcr_next_seq(const void *buf);
uint32_t agx_pcr_oldest_seq(const void *buf, uint32_t bytes); /* the first seq still in the ring */
uint32_t agx_pcr_inst(const void *buf);
/* Text of the lines with seq >= from_seq (clamped up to the oldest), each "<seq> i<inst> <sec>.<ms3> <text>\n", whole lines only, at most cap - 1 bytes plus a NUL. *next gets the seq to ask for next (the one after
 * the last line written, or next_seq when everything was written). Returns the byte count. A torn slot is skipped. The image must be valid, else 0. */
size_t agx_pcr_format(const void *buf, uint32_t bytes, uint32_t from_seq, char *out, size_t cap, uint32_t *next);

#endif
