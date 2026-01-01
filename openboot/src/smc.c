/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: The Asahi Linux Contributors */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Portions derived from m1n1, MIT, see openboot/LICENSE.MIT */

#include "assert.h"
#include "dbg/dbg_config.h" /* SMC_INIT_PROBE comes from build/dbg_cfg.h */
#include "malloc.h"
#include "smc.h"
#include "string.h"
#include "types.h"
#include "utils.h"

#define SMC_READ_KEY         0x10
#define SMC_WRITE_KEY        0x11
#define SMC_GET_KEY_BY_INDEX 0x12
#define SMC_GET_KEY_INFO     0x13
#define SMC_INITIALIZE       0x17
#define SMC_NOTIFICATION     0x18
#define SMC_RW_KEY           0x20

#define SMC_MSG_TYPE GENMASK(7, 0)
#define SMC_MSG_ID   GENMASK(15, 12)

#define SMC_WRITE_KEY_SIZE GENMASK(23, 16)
#define SMC_WRITE_KEY_KEY  GENMASK(63, 32)

#define SMC_RESULT_RESULT GENMASK(7, 0)
#define SMC_RESULT_ID     GENMASK(15, 12)
#define SMC_RESULT_SIZE   GENMASK(31, 16)
#define SMC_RESULT_VALUE  GENMASK(63, 32)

#define SMC_NUM_IDS 16

#define SMC_ENDPOINT 0x20

struct smc_dev {
    asc_dev_t *asc;
    rtkit_dev_t *rtkit;

    void *shmem;
    u32 msgid;

    bool outstanding[SMC_NUM_IDS];
    u64 ret[SMC_NUM_IDS];
};

static void smc_handle_msg(smc_dev_t *smc, u64 msg)
{
    if (!smc->shmem)
        smc->shmem = (void *)msg;
    else {
        u8 result = FIELD_GET(SMC_RESULT_RESULT, msg);
        u8 id = FIELD_GET(SMC_RESULT_ID, msg);
        if (result == SMC_NOTIFICATION) {
            printf("SMC: Notification: 0x%08lx\n", FIELD_GET(SMC_RESULT_VALUE, msg));
            return;
        }
        smc->outstanding[id] = false;
        smc->ret[id] = msg;
    }
}

static int smc_work(smc_dev_t *smc)
{
    int ret;
    struct rtkit_message msg;

    while ((ret = rtkit_recv(smc->rtkit, &msg)) == 0)
        ;

    if (ret < 0) {
        printf("SMC: rtkit_recv failed!\n");
        return ret;
    }

    if (msg.ep != SMC_ENDPOINT) {
        printf("SMC: received message for unexpected endpoint 0x%02x\n", msg.ep);
        return 0;
    }

    smc_handle_msg(smc, msg.msg);

    return 0;
}

static bool smc_send(smc_dev_t *smc, u64 message)
{
    struct rtkit_message msg;

    msg.ep = SMC_ENDPOINT;
    msg.msg = message;

    return rtkit_send(smc->rtkit, &msg);
}

static int smc_cmd(smc_dev_t *smc, u64 message)
{
    u8 id = smc->msgid++ & 0xF;
    assert(!smc->outstanding[id]);
    smc->outstanding[id] = true;

    message |= FIELD_PREP(SMC_MSG_ID, id);

    smc_send(smc, message);
    while (smc->outstanding[id])
        smc_work(smc);

    u64 result = smc->ret[id];
    u32 ret = FIELD_GET(SMC_RESULT_RESULT, result);
    if (ret) {
        printf("SMC: smc_cmd[0x%x] failed: %u\n", id, ret);
        return ret;
    }

    return 0;
}

void smc_shutdown(smc_dev_t *smc)
{
    rtkit_quiesce(smc->rtkit);
    rtkit_free(smc->rtkit);
    asc_free(smc->asc);
    free(smc);
}

smc_dev_t *smc_init(void)
{
    smc_dev_t *smc = calloc(1, sizeof(smc_dev_t));
    if (!smc)
        return NULL;

    smc->asc = asc_init("/arm-io/smc");
    if (!smc->asc) {
        printf("SMC: failed to initialize ASC\n");
        goto out_free;
    }

    smc->rtkit = rtkit_init("smc", smc->asc, NULL, NULL, NULL, true);
    if (!smc->rtkit) {
        printf("SMC: failed to initialize RTKit\n");
        goto out_asc;
    }

    if (!rtkit_boot(smc->rtkit)) {
        printf("SMC: failed to boot RTKit\n");
        goto out_rtkit;
    }

    if (!rtkit_start_ep(smc->rtkit, SMC_ENDPOINT)) {
        printf("SMC: failed start SMC endpoint\n");
        goto out_rtkit;
    }

    u64 initialize =
        FIELD_PREP(SMC_MSG_TYPE, SMC_INITIALIZE) | FIELD_PREP(SMC_MSG_ID, smc->msgid++);

    smc_send(smc, initialize);

    while (!smc->shmem) {
        int ret = smc_work(smc);
        if (ret < 0)
            goto out_rtkit;
    }

    return smc;

out_rtkit:
    rtkit_free(smc->rtkit);
out_asc:
    asc_free(smc->asc);
out_free:
    free(smc);
    return NULL;
}

int smc_write_u32(smc_dev_t *smc, u32 key, u32 value)
{
    memcpy(smc->shmem, &value, sizeof(value));
    u64 msg = FIELD_PREP(SMC_MSG_TYPE, SMC_WRITE_KEY);
    msg |= FIELD_PREP(SMC_WRITE_KEY_SIZE, sizeof(value));
    msg |= FIELD_PREP(SMC_WRITE_KEY_KEY, key);

    return smc_cmd(smc, msg);
}

#ifdef SMC_INIT_PROBE
#include "adt.h"
#include "smc_session.h"
#include "smc_xport_mbox.h"
#include "ui_mtp_smc.h"

/* The cpuperf SMC session glue (smc.h; design.md sections 21.3-21.6, plan task BS-4). Shim reason: Windows has no Apple DVFS or
 * SMC driver; exit path: stage 2 (ACPI CPPC with EL2-backed registers), later a native Windows driver.
 * One attempt per boot, on the boot core after input_handover. It adopts the trackpad AFE path's session (nothing sent) or, only
 * in SMC_SESSION_OWN builds and only when the AFE path never started, runs the AFE's own recipe through smc_session.c. The only
 * registers it accesses are six words of the SMC mailbox at SMC_MBOX_PA_T6050: 0x110, 0x114, 0x830, 0x838 (loads) and 0x800,
 * 0x808 (stores); any other offset is refused without an access. No RTKit, no IOP CPU page, no power-state or reset message of
 * its own, no heap: the transport and the session are the static structs below. The INITIALIZE word is formed here, from
 * SMC_INITIALIZE above, and nowhere else in the cpuperf code. */

#define SMC_GLUE_MBOX_OFF 0x8000u /* PROVEN asc.c:53: the mailbox is /arm-io/smc reg[0] + 0x8000 (design.md 21.1 F-S6) */
#define SMC_GLUE_STEP_US 100u     /* udelay between two steps of the own recipe (plan BS-4 step 8) */
#define SMC_GLUE_LOOP_MAX (SMC_SESS_T_WINDOW_US / SMC_GLUE_STEP_US + 1000u) /* hard cap of the step loop: TIMEOUT after it */

static struct smc_mbox_xport g_mx;
static struct smc_session g_ss;
static bool g_opened;       /* smc_session_open ran once in this boot (whatever came of it) */
static u32 g_mbox_refused;  /* register io calls refused for an offset outside the six words */

static u32 glue_rd32(void *ctx, u32 off)
{
    (void)ctx;
    if (off != SMC_MBOX_A2I_CTRL && off != SMC_MBOX_I2A_CTRL) {
        g_mbox_refused++;
        return SMC_MBOX_CTRL_FULL | SMC_MBOX_CTRL_EMPTY; /* read as a dead mailbox by the transport */
    }
    return read32(SMC_MBOX_PA_T6050 + off);
}

static u64 glue_rd64(void *ctx, u32 off)
{
    (void)ctx;
    if (off != SMC_MBOX_I2A_RECV0 && off != SMC_MBOX_I2A_RECV1) {
        g_mbox_refused++;
        return SMC_MBOX_CTRL_FULL | SMC_MBOX_CTRL_EMPTY;
    }
    return read64(SMC_MBOX_PA_T6050 + off);
}

static void glue_wr64(void *ctx, u32 off, u64 v)
{
    (void)ctx;
    if (off != SMC_MBOX_A2I_SEND0 && off != SMC_MBOX_A2I_SEND1) {
        g_mbox_refused++;
        return;
    }
    write64(SMC_MBOX_PA_T6050 + off, v);
}

static void glue_wmb(void *ctx)
{
    (void)ctx;
    dma_wmb();
}

static void glue_rmb(void *ctx)
{
    (void)ctx;
    dma_rmb();
}

static u64 glue_now_us(void *ctx)
{
    (void)ctx;
    return ticks_to_usecs(get_ticks());
}

static const struct smc_mbox_io g_mbox_io = {
    .rd32 = glue_rd32,
    .rd64 = glue_rd64,
    .wr64 = glue_wr64,
    .wmb = glue_wmb,
    .rmb = glue_rmb,
    .now_us = glue_now_us,
    .ctx = NULL,
};

/* An 8-byte ADT integer (little-endian, as the CPU); a missing property or another length fails. */
static bool glue_adt_u64(int node, const char *name, u64 *v)
{
    u32 len = 0;
    const void *p = adt_getprop(adt, node, name, &len);

    if (!p || len != sizeof(*v))
        return false;
    memcpy(v, p, sizeof(*v));
    return true;
}

static const struct smc_xport *glue_end(struct smc_sess_result *r, u8 why, u64 t0)
{
    r->src = g_ss.src;
    r->why = why;
    r->first_id = g_ss.first_id;
    r->dropped = g_ss.dropped;
    r->win = g_ss.win;
    r->elapsed_us = ticks_to_usecs(get_ticks() - t0);
    return why == SMC_SESS_OK && g_ss.st == SMC_SESS_ST_OK ? &g_mx.x : NULL;
}

/* Ends the session state as failed, so smc_session_other_ep and a later step see it closed. */
static void glue_fail(u8 why)
{
    g_ss.st = SMC_SESS_ST_FAIL;
    g_ss.why = why;
}

const struct smc_xport *smc_session_open(struct smc_sess_result *r)
{
    struct smc_sess_result scratch;
    struct smc_afe_snap snap;
    int path[8] = {0};
    u64 t0 = get_ticks(), b = 0, rb = 0, rs = 0;
    bool allow_own = false;
    enum smc_sess_st st;

    if (!r)
        r = &scratch;
    *r = (struct smc_sess_result){0};
    if (g_opened) {
        /* one attempt per boot (design.md 21.6): the first session, or its failure, stays. A live session is handed out again
         * (the menu's `cpuperf start` opened it, the launch's cpuperf_boot asks a second time: run kc-fix3 showed `taken` and
         * no fan engine in Windows); nothing is sent or re-read. */
        if (g_ss.st == SMC_SESS_ST_OK)
            return glue_end(r, SMC_SESS_OK, t0);
        r->why = SMC_SESS_TAKEN;
        r->elapsed_us = ticks_to_usecs(get_ticks() - t0);
        return NULL;
    }
    g_opened = true;
    g_ss = (struct smc_session){0};
    g_ss.st = SMC_SESS_ST_FAIL; /* until smc_sess_begin decides */

    /* (1) the mailbox: /arm-io/smc reg[0] (translated by adt_get_reg, as asc.c:35-45 reads it) + 0x8000 must be the PROVEN
     * mailbox; the register io below uses the constant, so a different ADT refuses instead of moving the accesses */
    if (!adt || adt_path_offset_trace(adt, "/arm-io/smc", path) < 0 || adt_get_reg(adt, path, "reg", 0, &b, NULL) < 0 ||
        b + SMC_GLUE_MBOX_OFF != SMC_MBOX_PA_T6050)
        return glue_end(r, SMC_SESS_MBOX, t0);

    /* (2) the window region: /arm-io/smc/iop-smc-nub region-base and region-size, 8 bytes each (PROVEN ADT text 6087, 6090);
     * smc_sess_begin requires them to equal the AFE constants (design.md 21.4) */
    int nub = adt_path_offset(adt, "/arm-io/smc/iop-smc-nub");
    if (nub < 0 || !glue_adt_u64(nub, "region-base", &rb) || !glue_adt_u64(nub, "region-size", &rs))
        return glue_end(r, SMC_SESS_REGION, t0);

    /* (3) the AFE state, read only (a false peek, out == NULL only, becomes `taken` in smc_sess_begin) */
    bool have = ui_mtp_smc_peek(&snap);

    /* (4) the transport over the register io */
    if (!smc_mbox_xport_init(&g_mx, &g_mbox_io))
        return glue_end(r, SMC_SESS_MBOX, t0);

    /* (5), (6) the source decision; the own recipe only in SMC_SESSION_OWN builds (design.md 21.2 SS-2, U-B25) */
#ifdef SMC_SESSION_OWN
    allow_own = true;
#endif
    st = smc_sess_begin(&g_ss, &g_mx, have ? &snap : NULL, rb, rs, allow_own, FIELD_PREP(SMC_MSG_TYPE, SMC_INITIALIZE));

    /* (7) the one-way claim, only when the session will use the SMC; nothing was posted or read before it. On a launch that is
     * not EL1, input_settle and ui_mtp_launch_cut did not run: a later boot-core tick of the trackpad driver (a launch that
     * returns to the UI) would then find af_start closed and commit the firmware without the AFE pulse; the firmware load and
     * its console line stay (review task-BS-3 L-2). */
    if ((st == SMC_SESS_ST_OK || st == SMC_SESS_ST_PENDING) && !ui_mtp_smc_claim()) {
        glue_fail(SMC_SESS_TAKEN);
        return glue_end(r, SMC_SESS_TAKEN, t0);
    }

    /* (8) the own recipe: one non-blocking step per SMC_GLUE_STEP_US; smc_session.c bounds it at 3 s after the first post, the
     * loop cap bounds it when the clock does not advance */
    for (u32 i = 0; st == SMC_SESS_ST_PENDING; i++) {
        if (i >= SMC_GLUE_LOOP_MAX) {
            glue_fail(SMC_SESS_TIMEOUT);
            st = SMC_SESS_ST_FAIL;
            break;
        }
        udelay(SMC_GLUE_STEP_US);
        st = smc_sess_step(&g_ss);
    }

    /* (9) */
    return glue_end(r, g_ss.why, t0);
}

u32 *smc_session_other_ep(void)
{
    return g_opened && g_ss.st == SMC_SESS_ST_OK ? &g_mx.other_ep : NULL;
}
#endif /* SMC_INIT_PROBE */
