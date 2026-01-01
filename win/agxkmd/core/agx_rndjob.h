/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The render job of agxsys from files (task H, sheet C3 / C4): a bridge container of the user-mode side (agxumd: ub_tri0 .. ub_tri7, AGXRPL01 with the submission flag and the ABI v2 blob after the
 * segment bodies, tests/agxumd_host `make bridge`) and the expected picture carried next to it (<name>.exp AGXEXP02 with the pixels-only flag, <name>.rgba AGXRGB01, <name>.mask AGXMSK01, <name>.crc),
 * run through the driver's own path and judged as the monitor judges it (`agxfw render 12`: the pixel verdict of the colour target). Plain C over the shared core, no OS include: the glue reads the
 * files (PASSIVE_LEVEL) and calls agx_rj_run; tests/agxkmd_host drives the same functions (group rndjob).
 *
 * Source of the picture job, as the monitor does it for the bridge (`render 11 <id>` load, `render 9 1` stage, `render 20 0` submit, `render 12` verdict): the container is staged in the device's own
 * context (agx_gpu_render_stage mode 1), the target's macOS pre-pass image is installed (runs / full image of the .exp descriptor), the container's ABI blob goes through agx_gpu_submit_render (validated on a
 * copy, DVFS guard, growth service and refused-growth re-run, partial-render recovery and latch of the core), and the staged colour target is decoded and compared with the .rgba under the .mask.
 * The driver's heap policy (96 blocks listed, growth on) is agx_gpu_light_render_prepare's.
 * Every refusal is a reason string and AGX_EINVAL before anything is allocated or sent: no magic, size, crc, no submission flag, bounds, a .exp that is not AGXEXP02 / pixels-only / with a colour
 * target, a picture that does not match the target's size, a mask that does not match the picture. The container may hold captured bytes (the generator's template): it lives next to the artifacts, never
 * in the tree, and the driver reads it at run time. */
#ifndef AGX_RNDJOB_H
#define AGX_RNDJOB_H

#include <stddef.h>
#include <stdint.h>
#include "agx.h"
#include "agx_gpu.h"
#include "agx_gpu_submit.h"
#include "agx_render.h"

#define AGX_RJ_MAX_FILE 0x800000u /* the glue refuses larger files before it reads them */
#define AGX_RJ_EXP_RUNS 4u

/* the pre-pass image of one target of the .exp (every descriptor, not only the colour one: the monitor installs them all in `render 9`, a depth buffer starts from its macOS pre-pass contents too) */
struct agx_rj_pre {
    uint64_t gpu;
    uint32_t len, nrun;
    uint32_t run[AGX_RJ_EXP_RUNS][3];
    const uint8_t *img; /* descriptor flag 1: the full image, else NULL */
};
#define AGX_RJ_MAXT 8u

/* what the .exp says about the compared colour target (descriptor 0x80 bytes at 0x40 + 0x80 * i; header AGXEXP02: version 2 @8, target count @0xc, total @0x10, crc32 of 0x40..total @0x14, flags @0x18) */
struct agx_rj_target {
    uint64_t gpu;     /* captured GPU VA of the target in the container */
    uint32_t len, w, h, fmt, samples;
    uint32_t nrun;
    uint32_t run[AGX_RJ_EXP_RUNS][3]; /* the pre-pass image: zero except these {offset, length, byte} runs */
    const uint8_t *pre; /* descriptor flag 1: the full pre-pass image (len bytes) inside the .exp, else NULL */
    unsigned index;   /* descriptor index of the colour target */
    char name[17];
    struct agx_rj_pre all[AGX_RJ_MAXT]; /* every descriptor's pre-pass image, in descriptor order */
    unsigned nall;
};

struct agx_rj_files {
    const void *rpl;  size_t rpl_len;
    const void *exp;  size_t exp_len;
    const void *rgba; size_t rgba_len;
    const void *mask; size_t mask_len;   /* optional: NULL = every pixel exact */
    uint32_t crc;     /* the .crc sidecar value */
    _Bool have_crc;
};

struct agx_rj_verdict {
    uint32_t w, h;
    uint32_t n[4], bad[4]; /* pixels of mask class 0..3 and the failing ones (agx_fbv_mres) */
    uint32_t first_x, first_y, first_got, first_exp;
    _Bool pass;
    _Bool has_mask;
};

enum agx_rj_stage {
    AGX_RJ_CHECK = 0,   /* the files were refused (res->why) */
    AGX_RJ_PREPARE,     /* the device was not ready / latched / the DVFS guard refused / the queues failed */
    AGX_RJ_STAGE,       /* the container could not be staged */
    AGX_RJ_SUBMIT,      /* the submission ended without success (res->sub.why) */
    AGX_RJ_JUDGE,       /* the picture could not be judged (decoder refusal, target not in the stage) */
    AGX_RJ_DONE         /* the job ran and the verdict is in res->v */
};

struct agx_rj_res {
    enum agx_rj_stage stage;
    const char *why;                 /* a refusal reason of CHECK / JUDGE, else NULL */
    agx_status st;                   /* the status of the failing step (AGX_OK when DONE) */
    uint32_t crc;                    /* the container's crc32 as computed */
    uint32_t abi_off, abi_len;
    struct agx_rj_target tgt;
    struct agx_gpu_submit_res sub;
    struct agx_rj_verdict v;
};

/* ---- pure pieces (no device) ---- */
/* 8 hex digits at the start of txt (the .crc sidecar, "10a6cd13\n"); AGX_OK or AGX_EINVAL */
agx_status agx_rj_parse_crc(const char *txt, size_t n, uint32_t *crc);
/* the container: NULL when good, else the reason ("size", "crc", "magic", "not-submission", "abi-bounds"). *got = the computed crc32; *off / *alen = the ABI blob when good */
const char *agx_rj_check_rpl(const void *rpl, size_t len, uint32_t want_crc, uint32_t *got, uint32_t *off, uint32_t *alen);
/* the .exp: NULL when good, else the reason ("size", "magic", "version", "bounds", "crc", "byte-compare-only", "no-colour-target"). Fills *t with the colour target ("color0" else "colorN"), whose
 * pre-pass runs / image are bounds-checked. */
const char *agx_rj_exp_open(const void *exp, size_t len, struct agx_rj_target *t);
/* the picture and the mask against the target: NULL when good, else the reason ("rgba", "rgba-size", "mask", "target-size") */
const char *agx_rj_check_picture(const struct agx_rj_target *t, const void *rgba, size_t rgba_len, const void *mask, size_t mask_len);
/* the pixel verdict of a decoded-in-place target: rt = the t->len bytes of the colour target in the staged replay. AGX_OK with *v filled (v->pass says it), AGX_ENOMEM (no scratch), AGX_EINVAL
 * (format / size / decoder refusal: why in *why). The picture and mask must have passed agx_rj_check_picture. */
agx_status agx_rj_pixel_verdict(agx_os *os, const struct agx_rj_target *t, const uint8_t *rt, const void *rgba, size_t rgba_len, const void *mask, size_t mask_len, struct agx_rj_verdict *v,
                                const char **why);
/* one P-LOG line "agxsys: render pixel verdict ..." */
void agx_rj_log_verdict(agx_os *os, const struct agx_rj_verdict *v);

/* ---- the job ---- */
#ifndef AGX_RENDER_OFF
/* Check, prepare, stage, pre-pass image, submit, judge; every failure path returns at once with res->stage / why / st and the core's own latch (g->partial_latched) as it left it: a hang is bounded by `ms`
 * per job (agx_gpu_submit_render's 1-ms wait loop), after it the core has latched and later submissions are refused, so nothing here can loop. PASSIVE_LEVEL. AGX_OK = ran and judged (v.pass is the
 * verdict); else the failing step's status. Logs the P-LOG lines ("agxsys: render ..."). */
agx_status agx_rj_run(struct agx_gpu *g, const struct agx_rj_files *f, uint32_t ms, struct agx_rj_res *res);
#endif

#endif
