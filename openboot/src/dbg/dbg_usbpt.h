/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* `monitor usbpt`: the text of the USB passthrough counters and, for `regs`, of read-only xHCI registers. Pure over a copy of struct el2_usbpt_stat
 * (the debug core reads the original from the EL2 image) and a read callback; no globals, no MMIO of its own. */

#ifndef DBG_USBPT_H
#define DBG_USBPT_H

#include "el2_usbpt.h"
#include "types.h"

/* The lines `usbpt: ports=...`, one per passed port, `usbpt: fwd_by_vcpu ..` (st->vcpus entries, EL2_USBPT_VCPUS at most; the handler sets vcpus from the mailbox)
 * and `usbpt: foreign=..`. A port is passed when its base is not 0. Writes at most cap bytes with a NUL, the text ends in a newline even when cut;
 * returns the length. */
size_t dbg_usbpt_format(const struct el2_usbpt_stat *st, char *buf, size_t cap);

/* One guarded 32-bit read; nonzero means it faulted. */
typedef int (*dbg_usbpt_rd32)(void *ctx, u64 addr, u32 *val);

/* `usbpt: drd<N> usbcmd=0x.. usbsts=0x.. config=0x.. dcbaap=0x.. erdp0=0x.. portsc1=0x.. ..` for each passed port. Reads only: op = base + CAPLENGTH,
 * USBCMD op+0, USBSTS op+4, DCBAAP op+0x30 (64 bit), CONFIG op+0x38, PORTSC(k) op+0x400+0x10(k-1) for k <= MaxPorts (HCSPARAMS1[31:24], at most 32),
 * ERDP0 = base + RTSOFF(+0x18) + 0x38 (64 bit). A faulting read ends the port's line with `<fault 0x<addr>>`. Same buffer rules. */
size_t dbg_usbpt_format_regs(const struct el2_usbpt_stat *st, dbg_usbpt_rd32 rd, void *ctx, char *buf, size_t cap);

/* `monitor usbpt dart`: per passed port, `usbpt: drd<N> dart<I> <base> tcr=0x../0x.. ttbr=0x../0x.. en=0x.. rec=0x..,..` for the two DART instances (reg[0],
 * reg[1]; TCR 0x1000/0x1004, TTBR 0x1400/0x1404 = sid 0/1, ENABLE_STREAMS 0xc00, rec = the words 0x8004..0x802c, where drd2's reg[0] showed a fault record in boot r6:
 * flags 0x00021241, IOVA lo/hi at 0x8008/0x800c; an instance without a fault shows noise there), and `usbpt: drd<N> dwc3 gsts=0x.. buserr=0x..` (base+0xc118,
 * BUS_ERR_ADDR_VLD is GSTS bit 4; GBUSERRADDR hi:lo base+0xc134:0xc130). Reads only. A faulting read ends the line with `<fault 0x<addr>>`. */
size_t dbg_usbpt_format_dart(const struct el2_usbpt_stat *st, dbg_usbpt_rd32 rd, void *ctx, char *buf, size_t cap);

#endif
