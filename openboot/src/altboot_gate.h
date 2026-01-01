/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The verdicts of the `altboot` command (docs/boot-macos.md, phase 2), apart from the hardware so that a host
 * test can run them (tests/dbg_host/test_gate.c). bootmac.c gathers the facts from the flash and the ADT, asks
 * here whether the write may go ahead, and prints the reason of any STOP. Pure C, no hardware, no libc, and
 * nothing here sends a byte to the flash.
 */

#ifndef ALTBOOT_GATE_H
#define ALTBOOT_GATE_H

#include <stdbool.h>
#include <stdint.h>
#include "nvram_build.h"
#include "nvram_parse.h"

enum ab_verdict {
    AB_GO = 0,
    AB_STOP_JEDEC,    /* the flash is not the part the write was worked out for */
    AB_STOP_CUR,      /* the active bank is not the one the ADT says iBoot used */
    AB_STOP_ACTIVE,   /* the active bank has a parse error, a bad CRC or no boot-volume */
    AB_STOP_TARGET,   /* the target is not the next bank in the ring, or it is the active or a newer bank */
    AB_STOP_VERIFY    /* after the write: the flash does not show the new bank with the new value */
};

/* What is known before the write. banks[0..count) are the probes of every bank, active the index of the highest
 * generation (-1 if none), target the index nvram_pick_target() gave (-1 if none). */
struct ab_pre {
    uint32_t jedec;
    int active;
    uint32_t cur_bank;     /* /chosen nvram-current-bank, ~0u when absent */
    int parse_err;         /* nvram_summarize() of the active bank */
    uint32_t crc_bad;
    bool boot_volume;      /* the active bank has a boot-volume */
    int target;
    const struct nvram_bank *banks;
    uint32_t count;
    int written_bank;      /* the bank and generation this boot wrote: -1 and 0 when it wrote none (generation 0 never is a write) */
    uint32_t written_gen;
};

/* AB_GO, or the first reason to stop. The target is re-checked here on its own, not only by nvram_pick_target():
 * it must be (active + 1) mod count, not the active bank, and blank/invalid or of a lower generation. The active bank
 * is the one the ADT names, or the one this boot wrote and nobody has written since (a second write in one boot: the ADT
 * cannot know the bank of the first). */
int ab_pre_check(const struct ab_pre *p);

/* What the flash shows after the write. */
struct ab_post {
    int active, target;
    uint32_t gen, new_gen;  /* generation of the bank now active, the one planned */
    int parse_err;
    uint32_t crc_bad;
    bool alt_ok;            /* every variable of the commit reads back as planned (alt-boot-volume: the macOS value) */
    bool boot_ok;           /* boot-volume reads back as it was */
    bool others_same;       /* every present record not in the commit reads back byte for byte */
};

int ab_post_check(const struct ab_post *p); /* AB_GO or AB_STOP_VERIFY */

/* The not-ours check. ab_vars_ours: 1..NVB_VARS_MAX variables, every one of the GUID OB_NV_GUID with a name "ob-" + something
 * (a delete too): what the settings writer may be given. ab_vars_ok: what the commit may write: ours and only when ob_ok (the
 * settings gate, OB_SETTINGS_WRITE), or altboot's one alt-boot-volume of the System GUID with a value, on its own. Never an Apple
 * variable otherwise. */
bool ab_vars_ours(const struct nvb_var *vars, uint32_t n);
bool ab_vars_ok(const struct nvb_var *vars, uint32_t n, bool ob_ok);

const char *ab_verdict_text(int verdict);
/* The text of an NVB_E_ code of nvram_build_set(); "?" for a code that has none. */
const char *ab_build_text(int nvb_rc);

#endif
