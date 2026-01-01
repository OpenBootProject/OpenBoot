/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The handover of the machine to a new image (`sideload image`) runs through a fixed list of stages after its reply is sent. A fault in one of them used to end
 * in "Unhandled exception, rebooting" and a reset the maintainer could not read (hardware run sl-c18: a red bar, then the machine reboots). Now each stage announces
 * itself on the console before it runs (`sideload: stage N <name>`), the number is kept, and a fault during the handover draws a large panel (stage, ESR decoded,
 * FAR, ELR, SPSR, SCTLR, registers) and halts for good. Pure, so the panel text and the flush spans are host-tested (tests/dbg_host/test_sideload_fault.c);
 * sideload_main.c draws.
 */

#ifndef SIDELOAD_FAULT_H
#define SIDELOAD_FAULT_H

#include "types.h"

enum {
    SL_ST_NONE = 0, /* not in a handover */
    SL_ST_QUIESCE,  /* the debug core drains and halts its USB link */
    SL_ST_PARK_STAGE, /* the park routine into the debug core's slot of the DBG region */
    SL_ST_PARK_GO,  /* go: the debug core parks, the main core waits for its magic */
    SL_ST_FLUSH,    /* clean and invalidate the old image span by virtual address */
    SL_ST_XHCI,     /* halt the host xHCI controllers */
    SL_ST_MTP,      /* the MTP shutdown handshake, DART-mtp off */
    SL_ST_RECORD,   /* the handover record into the boot-args page */
    SL_ST_NEXT,     /* the next stage's preparation: nvme and exception shutdown */
    SL_ST_DISPLAY,  /* display shutdown */
    SL_ST_FB,       /* framebuffer shutdown */
    SL_ST_MMU,      /* MMU shutdown (caches off, set/way clean) */
    SL_ST_JUMP,     /* the relocation stub copies the image and enters it */
    SL_ST_COUNT
};

/* The stage's one-line name, "?" past the list. */
const char *sl_stage_name(u32 stage);

/* The spans of [base, end) that remain when the hole [hole, hole + hole_size) is cut out of it (the guard page below the main stack is unmapped, memory.c
 * mmu_add_default_mappings: a cache operation by virtual address on it is a translation fault). out gets 0, 1 or 2 spans; the count is returned. A hole outside
 * the range leaves it whole, a hole covering it leaves nothing. */
struct sl_span {
    u64 base, size;
};
u32 sl_flush_spans(u64 base, u64 end, u64 hole, u64 hole_size, struct sl_span out[2]);

/* What the panel is built from. */
struct sl_fault {
    u32 stage;
    u64 esr, far, elr, spsr, sctlr;
    u64 sp, lr;
    u64 x[4];
    u64 image_base, image_size; /* the running image: addresses inside it print as image+offset */
};

#define SL_FAULT_LINES    8
#define SL_FAULT_LINE_LEN 120

/* The panel's lines (at most max, each under SL_FAULT_LINE_LEN): the title, the stage reached, the ESR decoded (the exception class and, for an abort, the fault
 * status, the cache-maintenance and write bits), FAR, ELR, SPSR and SCTLR with the MMU state, x0-x3, LR and SP. Returns the number of lines. */
u32 sl_fault_lines(const struct sl_fault *f, char lines[][SL_FAULT_LINE_LEN], u32 max);

/* The ESR's decoding into buf (n bytes): "data abort (current EL): translation fault, level 3, write, cache maintenance". */
void sl_esr_text(u64 esr, char *buf, u32 n);

#endif
