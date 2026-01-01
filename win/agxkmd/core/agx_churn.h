/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Render-context churn telemetry (M2-PREP 43 item "context churn"; DIAG.md part 2). With the D3D11On12 INF ("<>" slots) the shell processes (ShellHost, StartMenuExperienceHost, explorer) create and destroy
 * a DXGK context about 3000 times a second. A device that is made and destroyed in a loop has a reason: what failed is visible from outside as WHO churns, HOW LONG a context lives and WHETHER it ever submitted
 * a job (zero lifetime and zero submits = the device creation failed after the context was made; a longer life with submits = the app ran and then lost its device). This module only counts: per image name
 * (bounded table), creates, destroys, refused creates (no render slot), contexts that never submitted, lifetime min / sum / max and the creates in the last second. Pure: no OS include, no allocation, no
 * locking (the caller serialises; the driver calls it under its context lock). The text goes through the agx_dsink of agx_diag_fmt.h ("GPUDIAG churn ..." lines of agxlog -g). */
#ifndef AGX_CHURN_H
#define AGX_CHURN_H

#include <stddef.h>
#include <stdint.h>
#include "agx_diag_fmt.h"

#define AGX_CHURN_PROCS 8u      /* distinct image names tracked; the rest is counted in "(other)" (the last entry) */
#define AGX_CHURN_NAME 24u      /* characters kept of an image name, including the NUL */
#define AGX_CHURN_RATE 32u      /* create timestamps kept for the last-second rate */
#define AGX_CHURN_STORM 16u     /* creates in the last second at which the driver calls it a storm. 090: was 64, above the AGX_CHURN_RATE stamps the ring keeps, so the storm never fired (the 088
                                 * display boot churned about 20 contexts a second and the table never appeared) */
#define AGX_CHURN_STORM_EVERY_MS 30000u /* 090: a storm is announced (with the table) at most every 30 s: once a second rotated the P-LOG ring */

struct agx_churn_proc {
    char name[AGX_CHURN_NAME];
    uint32_t creates, destroys, refused, no_submit;
    uint64_t life_sum_ms, life_min_ms, life_max_ms;
    uint64_t submits;
};

struct agx_churn {
    struct agx_churn_proc p[AGX_CHURN_PROCS];
    unsigned nproc;
    uint32_t creates, destroys, refused;
    uint64_t first_ms, last_ms;
    uint64_t ring[AGX_CHURN_RATE]; /* the newest create times, ring[(creates - 1) % AGX_CHURN_RATE] is the latest */
    uint64_t storm_logged_ms;
};

void agx_churn_init(struct agx_churn *c);
/* a context was created for the process named `image` (NULL / empty = "(unknown)") at now_ms */
void agx_churn_create(struct agx_churn *c, const char *image, uint64_t now_ms);
/* CreateContext failed for it (no render slot, bad private data) */
void agx_churn_refuse(struct agx_churn *c, const char *image);
/* the context was destroyed after life_ms and submitted `submits` jobs */
void agx_churn_destroy(struct agx_churn *c, const char *image, uint64_t life_ms, uint32_t submits);
/* creates within the last 1000 ms before now_ms (at most AGX_CHURN_RATE, the ring size) */
unsigned agx_churn_rate(const struct agx_churn *c, uint64_t now_ms);
/* 1 when the rate is at least AGX_CHURN_STORM per second AND the storm was not announced in the last AGX_CHURN_STORM_EVERY_MS (then it is marked announced) */
_Bool agx_churn_storm_due(struct agx_churn *c, uint64_t now_ms);
/* "GPUDIAG churn: ..." summary line and one line per image name, busiest first */
void agx_churn_report(const struct agx_churn *c, struct agx_dsink *s, uint64_t now_ms);

#endif
