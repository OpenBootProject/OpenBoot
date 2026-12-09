// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* DISPLAY.md 12 (084): the full-path flip machine (agx_fflip.h). Pure: no OS call, no global. */
#include "agx_fflip.h"
#include "../../agxumd/agx_submit_abi.h"

static void ff_zero(void *p, uint64_t n)
{
    uint8_t *b = (uint8_t *)p;

    while (n--)
        *b++ = 0;
}

agx_status agx_fflip_eligible(const struct agx_fflip_frame *f, uint32_t w, uint32_t h, uint64_t *map_bytes, const char **why)
{
    uint64_t mb;

    *map_bytes = 0;
    *why = "";
    if (!f->desc_ok) {
        *why = "no description of the allocation";
        return AGX_EINVAL;
    }
    if (f->desc.layout != AGX_LAYOUT_LINEAR) {
        *why = "compressed (the GPU renders compressed targets only: linear render targets are gate L1 / Q11)";
        return AGX_EINVAL;
    }
    if (f->desc.format != AGX_FMT_BGRA8_UNORM && f->desc.format != AGX_FMT_BGRX8_UNORM && f->desc.format != AGX_FMT_BGRA8_SRGB) {
        *why = "not B, G, R, A in memory (the swap takes format 2 only)";
        return AGX_EINVAL;
    }
    if (f->desc.width != w || f->desc.height != h) {
        *why = "not the whole panel (v1 swaps are 1:1 full panel)";
        return AGX_EINVAL;
    }
    mb = agx_dflip_surface_bytes(w, h, f->desc.pitch_bytes);
    if (mb == 0) {
        *why = "pitch not 64-aligned, below w x 4, or above 32 MiB";
        return AGX_EINVAL;
    }
    if (mb > f->bytes) {
        *why = "the mapped range would run past the allocation";
        return AGX_EINVAL;
    }
    if (!f->pa_ok) {
        *why = "not inside segment 1 (no physical address)";
        return AGX_EINVAL;
    }
    if (f->pa & (AGX_DFLIP_PAGE - 1)) {
        *why = "physical address not 16 KiB aligned";
        return AGX_EINVAL;
    }
    *map_bytes = mb;
    return AGX_OK;
}

/* every call of the service goes through here: x1 = op | display << 16 (display 0: the bare op, as v1) */
static int64_t ff_callx(struct agx_fflip *m, uint32_t op, const uint64_t a[5], uint64_t r[6])
{
    return m->ops.call(m->ops.ctx, agx_dflip_x1(op, m->disp), a, r);
}

static int64_t ff_call(struct agx_fflip *m, uint32_t op, uint64_t a0, uint64_t a1, uint64_t r[6])
{
    uint64_t a[5] = {a0, a1, 0, 0, 0};

    return ff_callx(m, op, a, r);
}

static void ff_gate(struct agx_fflip *m, _Bool gone_reg, uint32_t caps)
{
    uint64_t r[6];
    int64_t x0;

    m->gate_us = agx_dflip_gate_us(m->hz, 100u);
    if (m->disp == 0 && !(caps & AGX_DFLIP_CAP_LATCH))
        return;
    /* 077: one period from the commit (flips leave when the last one is displayed, not on the grid: 079's submit gate assumes posts at ticks). 079: gone with CAP_GONE.
     * A display >= 1 has the latch gate always and no GONE (R-D7), so its x3 bits are 0. */
    x0 = ff_call(m, AGX_DFLIP_OP_GATE, m->gate_us, m->disp == 0 && gone_reg && (caps & AGX_DFLIP_CAP_GONE) ? 2u : 0u, r);
    if (x0 == 0) {
        m->gate_us = (uint32_t)r[0];
        m->gone = m->disp == 0 && ((r[0] >> 33) & 1u) ? 1 : 0;
        m->el2_latch = m->gate_us != 0 || m->gone;
        if (!m->el2_latch)
            m->gate_us = agx_dflip_gate_us(m->hz, 100u);
    }
}

agx_status agx_fflip_init(struct agx_fflip *m, const struct agx_fflip_ops *ops, uint32_t w, uint32_t h, uint32_t reg_hz, _Bool gone_reg, _Bool fence_on, _Bool clean_each,
                          const char **why)
{
    return agx_fflip_init_disp(m, ops, 0, w, h, reg_hz, gone_reg, fence_on, clean_each, why);
}

agx_status agx_fflip_init_disp(struct agx_fflip *m, const struct agx_fflip_ops *ops, uint32_t disp, uint32_t w, uint32_t h, uint32_t reg_hz, _Bool gone_reg, _Bool fence_on,
                               _Bool clean_each, const char **why)
{
    struct agx_dflip_probe p;
    struct agx_dflip_xprobe xp;
    uint64_t r[6];
    int64_t x0;
    const char *dummy;

    if (!why)
        why = &dummy;
    ff_zero(m, sizeof *m);
    m->ops = *ops;
    m->disp = disp;
    m->w = w;
    m->h = h;
    m->hz = reg_hz == 120u ? 120u : 60u;
    m->panel = AGX_DFLIP_SLOT_BOOT;
    m->shown_slot = AGX_DFLIP_SLOT_BOOT;
    m->fence_on = fence_on;
    m->clean_each = clean_each;
    m->boot_ok = 1;
    m->lat.min_us = m->rep.min_us = 0xffffffffu;
    if (disp > AGX_DFLIP_DISP_EXT_N) {
        *why = "no such display";
        return AGX_EINVAL;
    }
    x0 = ff_call(m, AGX_DFLIP_OP_PROBE, 0, 0, r);
    if (disp == 0) {
        if (agx_dflip_probe_parse(x0, r, w, h, &p, why) != AGX_OK)
            return AGX_EINVAL;
        m->caps = p.caps;
        m->hz = agx_dflip_refresh(&p, reg_hz);
        m->nslots = p.slots < AGX_FFLIP_SLOTS ? p.slots : AGX_FFLIP_SLOTS;
        (void)ff_call(m, AGX_DFLIP_OP_IRQ, 0, 0, r); /* the full path polls STATUS from its ticks; the GPU ISR does not take SPI 148 */
        ff_gate(m, gone_reg, p.caps);
    } else {
        /* an external display: its PROBE must show a live session with the mode SET, the slot window free (FLIP) and the home surface mapped (HOME); the screen is the
         * mode EL2 set and nothing else. IRQ is INVALID on a dcpext (events come through DISPLAY_EV and STATUS polling). */
        if (agx_dflip_xprobe_decode(x0, r, &xp) != AGX_OK) {
            *why = agx_dflip_err_name(x0);
            return AGX_EINVAL;
        }
        if (xp.dead || !xp.linked || !xp.modeset) {
            *why = "the display is not LINKED with a mode set";
            return AGX_EINVAL;
        }
        if (xp.w != w || xp.h != h) {
            *why = "the display is not the mode asked for";
            return AGX_EINVAL;
        }
        if (!xp.flip) {
            *why = "no flip on this display (slot window not free)";
            return AGX_EINVAL;
        }
        if (!xp.home) {
            *why = "the home surface is not mapped";
            return AGX_EINVAL;
        }
        if (xp.home_slot != AGX_DFLIP_HOME_SLOT || xp.nslots < 2) {
            *why = "unknown slot plan";
            return AGX_EINVAL;
        }
        p = (struct agx_dflip_probe){0};
        p.hz = xp.hz;
        m->caps = AGX_DFLIP_CAP_SHOW;
        m->hz = agx_dflip_refresh(&p, reg_hz);
        m->nslots = xp.home_slot < AGX_FFLIP_SLOTS ? xp.home_slot : AGX_FFLIP_SLOTS; /* slots 0..6 are the primaries; the home slot is the guest's copy buffer, never one of ours */
        ff_gate(m, 0, m->caps);
        *why = "-";
    }
    m->live = 1;
    return AGX_OK;
}

enum agx_fflip_route agx_fflip_frame_in(struct agx_fflip *m, const struct agx_fflip_frame *f, uint64_t now_us)
{
    const char *why;
    uint64_t mb = 0;

    if (m->pend)
        m->n_coalesced++;
    m->pf = *f;
    m->pend = 1;
    m->pend_us = now_us;
    m->n_frames++;
    m->pf_route = (uint8_t)((m->live && agx_fflip_eligible(f, m->w, m->h, &mb, &why) == AGX_OK) ? AGX_FFLIP_ROUTE_SLOT : AGX_FFLIP_ROUTE_BOOT);
    m->pf_map = mb;
    return (enum agx_fflip_route)m->pf_route;
}

static void ff_status(struct agx_fflip *m, const struct agx_dflip_status *s)
{
    if (agx_dflip_seq_ge(s->seq_done, m->seq_done))
        m->seq_done = s->seq_done;
    m->panel = (uint8_t)s->shown;
    m->ev |= s->events;
}

int64_t agx_fflip_poll(struct agx_fflip *m)
{
    struct agx_dflip_status s;
    uint64_t r[6];
    int64_t x0 = ff_call(m, AGX_DFLIP_OP_STATUS, AGX_DFLIP_EV_ALL, 0, r);

    m->n_status++;
    if (x0 == 0) {
        agx_dflip_status_decode(r, &s);
        ff_status(m, &s);
        if (s.state == AGX_DFLIP_ST_DEAD)
            m->ev |= AGX_DFLIP_EV_DEAD;
        m->off_err = s.err;
    }
    return x0;
}

/* the end of 2B for this start. A flip in flight becomes a boot flip (its address is reported, the 2A copy draws it); the boot framebuffer is asked for unless the service died. */
static void ff_off(struct agx_fflip *m, const char *why, int64_t x0, uint64_t now_us, struct agx_fflip_out *o)
{
    uint64_t r[6], a[5];

    if (!m->live)
        return;
    m->live = 0;
    m->off_why = why;
    m->off_x0 = x0;
    o->went_off = 1;
    if (m->infl) {
        m->shown_addr = m->inf.addr;
        m->shown_pid = m->inf.pid;
        m->shown_frame = m->inf;
        m->shown_valid = 1;
        m->shown_slot = AGX_DFLIP_SLOT_BOOT;
        m->unreported = 1;
        o->copy = 1;
        o->copy_frame = m->inf;
        m->infl = m->infl_done = 0;
    } else if (m->shown_valid && m->shown_slot != AGX_DFLIP_SLOT_BOOT) {
        m->shown_slot = AGX_DFLIP_SLOT_BOOT; /* the primary on screen is copied into the boot framebuffer once */
        o->copy = 1;
        o->copy_frame = m->shown_frame;
    }
    if (m->pend)
        m->pf_route = AGX_FFLIP_ROUTE_BOOT;
    m->boot_ok = m->panel == AGX_DFLIP_SLOT_BOOT;
    if (!m->boot_ok && !(m->ev & AGX_DFLIP_EV_DEAD)) {
        agx_dflip_show_args(AGX_DFLIP_SLOT_BOOT, m->w, m->h, 0, a);
        (void)ff_callx(m, AGX_DFLIP_OP_SHOW, a, r);
        m->boot_tries = 1;
        m->t_boot_us = now_us;
    }
}

static int ff_find(const struct agx_fflip *m, uint64_t pa, uint64_t bytes)
{
    for (uint32_t i = 0; i < m->nslots; i++)
        if (m->slot[i].used && !m->stale[i] && m->slot[i].pa == pa && m->slot[i].bytes == bytes)
            return (int)i;
    return -1;
}

/* the slot for a new primary: a free one, else the least recently shown one that is neither on the panel nor dxgkrnl's shown primary */
static int ff_victim(const struct agx_fflip *m)
{
    int best = -1;

    for (uint32_t i = 0; i < m->nslots; i++) {
        if (!m->slot[i].used)
            return (int)i;
        if (i == m->panel || i == m->shown_slot || m->stale[i])
            continue;
        if (best < 0 || m->slot[i].lru < m->slot[best].lru)
            best = (int)i;
    }
    return best;
}

/* MAP (or reuse) the slot of the pending primary; -1 = route it to the boot framebuffer this time; FF_RETRY = a MAP job is running at EL2 (E_BUSY): the route and the pending
 * flip stay, the same MAP is called again at the next run. A display >= 1 does its MAP in the monitor's tick: the answer is BUSY until the leaves are written, then the IOVA to
 * the same arguments. While a MAP is waiting no other MAP or UNMAP is sent (EL2 answers BUSY to a different one). */
#define FF_SLOT_RETRY (-2) /* ff_slot_for: not a slot, not a boot route: wait */
#define FF_MAP_RETRY ((int64_t)1) /* ff_map: no service code is positive */

/* the MAP of slot s for [pa, pa + bytes): 0 = mapped (recorded), FF_MAP_RETRY = busy (counted, repoll), else the x0 (refused) */
static int64_t ff_map(struct agx_fflip *m, uint32_t s, uint64_t pa, uint64_t bytes, uint64_t now_us, struct agx_fflip_out *o)
{
    uint64_t r[6], a[5];
    int64_t x0;

    agx_dflip_map_args((uint8_t)s, pa, bytes, a);
    x0 = ff_callx(m, AGX_DFLIP_OP_MAP, a, r);
    if (x0 == AGX_DFLIP_E_BUSY) {
        m->n_map_busy++;
        if (!m->map_wait) {
            m->map_wait = 1;
            m->mw_slot = (uint8_t)s;
            m->mw_pa = pa;
            m->mw_bytes = bytes;
            m->mw_us = now_us;
        }
        if (now_us - m->mw_us >= AGX_FFLIP_MAP_BUSY_MAX_US) {
            /* a failure bound, not a delay: EL2's job has its own ceiling, this one only keeps the guest from asking for ever */
            m->map_wait = 0;
            m->n_map_timeout++;
            m->n_map_refused++;
            o->mapped = 1;
            o->map_slot = (uint8_t)s;
            o->map_x0 = x0;
            return x0;
        }
        o->repoll = 1;
        return FF_MAP_RETRY;
    }
    m->map_wait = 0;
    o->mapped = 1;
    o->map_slot = (uint8_t)s;
    o->map_x0 = x0;
    if (x0 != 0) {
        m->n_map_refused++;
        return x0;
    }
    m->n_maps++;
    m->slot[s].used = 1;
    m->slot[s].pa = pa;
    m->slot[s].bytes = bytes;
    if (m->ops.before_show)
        m->ops.before_show(m->ops.ctx, pa, bytes, 1u);
    return 0;
}

static int ff_slot_for(struct agx_fflip *m, uint64_t now_us, struct agx_fflip_out *o)
{
    uint64_t r[6];
    int s;
    int64_t x0;

    if (m->map_wait) {
        /* the MAP that was busy goes on first, with its own arguments (the pending flip may have been replaced meanwhile: its mapping stays as a cached slot) */
        x0 = ff_map(m, m->mw_slot, m->mw_pa, m->mw_bytes, now_us, o);
        if (x0 == FF_MAP_RETRY)
            return FF_SLOT_RETRY;
        if (x0 != 0) {
            if (x0 == AGX_DFLIP_E_NO_SESSION) {
                (void)agx_fflip_poll(m);
                ff_off(m, "the service is dead (MAP: no session)", x0, now_us, o);
            }
            return -1;
        }
    }
    s = ff_find(m, m->pf.pa, m->pf_map);
    if (s >= 0)
        return s;
    s = ff_victim(m);
    if (s < 0)
        return -1;
    if (m->slot[s].used) {
        x0 = ff_call(m, AGX_DFLIP_OP_UNMAP, (uint64_t)s, 0, r);
        if (x0 != 0)
            return -1;
        m->slot[s].used = 0;
        m->n_unmaps++;
        m->n_evict++;
    }
    x0 = ff_map(m, (uint32_t)s, m->pf.pa, m->pf_map, now_us, o);
    if (x0 == FF_MAP_RETRY)
        return FF_SLOT_RETRY;
    if (x0 != 0) {
        if (x0 == AGX_DFLIP_E_NO_SESSION) {
            /* EL2's DEAD is final for the boot and can come while nothing is in flight, where no STATUS sees it: end 2B here, with its last_err for the off line */
            (void)agx_fflip_poll(m);
            ff_off(m, "the service is dead (MAP: no session)", x0, now_us, o);
        }
        return -1;
    }
    return s;
}

static int64_t ff_show(struct agx_fflip *m, uint8_t slot, uint32_t stride, uint32_t *seq)
{
    uint64_t a[5], r[6];
    int64_t x0;

    agx_dflip_show_args(slot, m->w, m->h, stride, a);
    x0 = ff_callx(m, AGX_DFLIP_OP_SHOW, a, r);
    *seq = (uint32_t)r[0];
    return x0;
}

static void ff_post(struct agx_fflip *m, uint64_t now_us, uint64_t fence_done, struct agx_fflip_out *o)
{
    uint8_t route = (uint8_t)(m->live ? m->pf_route : AGX_FFLIP_ROUTE_BOOT);
    uint32_t seq = 0;
    int64_t x0;

    if (m->fence_on && fence_done < m->pf.fence) {
        if (now_us - m->pend_us < AGX_FFLIP_FENCE_MAX_US) {
            m->n_fence_wait++;
            o->repoll = 1;
            return;
        }
        m->n_fence_late++;
    }
    if (route == AGX_FFLIP_ROUTE_SLOT) {
        int s = ff_slot_for(m, now_us, o);

        if (s == FF_SLOT_RETRY)
            return; /* a MAP job is running at EL2: the pending flip waits, the route stays */
        if (s >= 0) {
            if (m->clean_each && m->ops.before_show)
                m->ops.before_show(m->ops.ctx, m->pf.pa, m->pf_map, 2u);
            x0 = ff_show(m, (uint8_t)s, m->pf.desc.pitch_bytes, &seq);
            if (x0 == AGX_DFLIP_E_BUSY) {
                m->n_busy++;
                o->repoll = 1;
                return;
            }
            if (x0 == 0) {
                m->slot[s].lru = ++m->lru_clock;
                m->infl = 1;
                m->infl_done = 0;
                m->infl_seq = seq;
                m->infl_slot = (uint8_t)s;
                m->inf = m->pf;
                m->t_show_us = now_us;
                m->pend = 0;
                m->n_flips++;
                return;
            }
            ff_off(m, "SHOW of a primary refused", x0, now_us, o);
        }
        route = AGX_FFLIP_ROUTE_BOOT;
    }
    /* a boot flip: the 2A copy draws the frame into the boot framebuffer; the panel goes there first when it scans a primary of ours */
    if (m->live && m->panel != AGX_DFLIP_SLOT_BOOT) {
        x0 = ff_show(m, AGX_DFLIP_SLOT_BOOT, 0, &seq);
        if (x0 == AGX_DFLIP_E_BUSY) {
            m->n_busy++;
            o->repoll = 1;
            return;
        }
        if (x0 == 0) {
            m->infl = 1;
            m->infl_done = 0;
            m->infl_seq = seq;
            m->infl_slot = AGX_DFLIP_SLOT_BOOT;
            m->inf = m->pf;
            m->t_show_us = now_us;
            m->pend = 0;
            m->n_boot++;
            o->copy = 1;
            o->copy_frame = m->pf;
            return;
        }
        ff_off(m, "SHOW of the boot framebuffer refused", x0, now_us, o);
    }
    m->shown_addr = m->pf.addr;
    m->shown_pid = m->pf.pid;
    m->shown_frame = m->pf;
    m->shown_valid = 1;
    m->shown_slot = AGX_DFLIP_SLOT_BOOT;
    m->unreported = 1;
    m->pend = 0;
    m->n_copy++;
    o->copy = 1;
    o->copy_frame = m->pf;
}

static int64_t ff_home_try(struct agx_fflip *m, uint64_t now_us);

void agx_fflip_run(struct agx_fflip *m, uint64_t now_us, uint64_t fence_done, struct agx_fflip_out *o)
{
    ff_zero(o, sizeof *o);
    if (m->hs_pending)
        (void)ff_home_try(m, now_us);
    if (m->live && m->infl && !m->infl_done) {
        int64_t x0 = agx_fflip_poll(m);

        if (x0 != 0 && x0 != AGX_DFLIP_E_BUSY) /* EL2 answers BUSY while its tick holds the session lock: no news, ask again at the next tick (the stall rule below still ends a flip that never shows) */
            ff_off(m, "STATUS failed", x0, now_us, o);
        else if (x0 == 0 && (m->ev & AGX_DFLIP_EV_DEAD))
            ff_off(m, "the service is dead (DEAD)", AGX_DFLIP_E_NO_SESSION, now_us, o);
        else if (x0 == 0 && agx_dflip_seq_ge(m->seq_done, m->infl_seq)) {
            m->infl_done = 1;
            m->t_seen_us = now_us;
            agx_dflip_lat_add(&m->lat, now_us - m->t_show_us);
            if (m->ev & AGX_DFLIP_EV_FAIL) {
                m->panel = AGX_DFLIP_SLOT_BOOT; /* the monitor put the boot framebuffer back (DISPLAY.md 7.5) */
                ff_off(m, "a flip was refused (FAIL)", 0, now_us, o);
            }
        } else if (now_us - m->t_show_us >= AGX_DFLIP_STALL_US)
            ff_off(m, "STALL (a flip in flight for 500 ms)", 0, now_us, o);
    }
    if (m->infl && m->infl_done) {
        if (m->el2_latch || now_us - m->t_seen_us >= m->gate_us) {
            m->shown_addr = m->inf.addr;
            m->shown_pid = m->inf.pid;
            m->shown_frame = m->inf;
            m->shown_valid = 1;
            m->shown_slot = m->infl_slot;
            m->panel = m->infl_slot;
            m->unreported = 1;
            m->infl = m->infl_done = 0;
            m->n_done++;
        } else
            o->repoll = 1; /* an image without CAP_LATCH: the KMD waits the period out */
    }
    if (!m->live && !m->boot_ok && !(m->ev & AGX_DFLIP_EV_DEAD) && m->boot_tries < AGX_FFLIP_BOOT_TRIES) {
        if (agx_fflip_poll(m) == 0 && m->panel == AGX_DFLIP_SLOT_BOOT)
            m->boot_ok = 1;
        else if (now_us - m->t_boot_us >= 250000u) {
            uint32_t seq;

            (void)ff_show(m, AGX_DFLIP_SLOT_BOOT, 0, &seq); /* BUSY while the stuck swap is in the service: the next try */
            m->boot_tries++;
            m->t_boot_us = now_us;
        }
        o->repoll = m->boot_ok ? 0 : 1;
    }
    if (m->leave) {
        if ((m->panel == AGX_DFLIP_SLOT_BOOT && !m->infl) || !m->live || (m->ev & AGX_DFLIP_EV_DEAD)) {
            /* left; or 2B is off (ff_off already asked for the boot framebuffer, nothing more can move the panel) */
            uint64_t took = now_us - m->leave_us;

            m->leave = 0;
            m->n_left++;
            if (took > m->leave_max_us)
                m->leave_max_us = took;
            m->shown_slot = AGX_DFLIP_SLOT_BOOT;
            if (m->null_report) {
                m->null_report = 0;
                m->shown_addr = m->null_addr;
                m->shown_pid = m->null_pid;
                m->shown_valid = 1;
                ff_zero(&m->shown_frame, sizeof m->shown_frame);
                m->shown_frame.addr = m->null_addr;
                m->shown_frame.pid = m->null_pid;
                m->unreported = 1;
            }
        } else if (!m->infl) {
            uint32_t seq = 0;
            int64_t x0 = ff_show(m, AGX_DFLIP_SLOT_BOOT, 0, &seq);

            if (x0 == 0) {
                m->infl = 1;
                m->infl_done = 0;
                m->infl_seq = seq;
                m->infl_slot = AGX_DFLIP_SLOT_BOOT;
                m->inf = m->shown_frame;
                m->inf.h = 0; /* the boot framebuffer: nothing of dxgkrnl's is scanned; the address it knows stays */
                m->inf.addr = m->shown_addr;
                m->inf.pid = m->shown_pid;
                m->t_show_us = now_us;
                m->n_boot++;
            } else if (x0 == AGX_DFLIP_E_BUSY)
                m->n_busy++;
            else
                ff_off(m, "SHOW of the boot framebuffer refused (scan-out guard)", x0, now_us, o);
        }
        if (m->leave)
            o->repoll = 1;
    }
    for (uint32_t i = 0; i < m->nslots; i++) {
        uint64_t r[6];

        if (!m->stale[i])
            continue;
        if (!m->slot[i].used) {
            m->stale[i] = 0;
            continue;
        }
        if (i == m->panel || (m->infl && i == m->infl_slot))
            continue;
        if (ff_call(m, AGX_DFLIP_OP_UNMAP, i, 0, r) == 0) {
            m->slot[i].used = 0;
            m->stale[i] = 0;
            m->n_unmaps++;
            m->n_stale_unmaps++;
        }
    }
    if (m->map_wait && !(m->live && m->pend && m->pf_route == AGX_FFLIP_ROUTE_SLOT)) {
        /* a MAP job is running at EL2 for a flip that is gone (replaced by a boot flip, or 2B ended): finish it so the slot is known and can be unmapped */
        if (ff_map(m, m->mw_slot, m->mw_pa, m->mw_bytes, now_us, o) == FF_MAP_RETRY)
            o->repoll = 1;
    }
    if (m->pend && !m->infl && !m->unreported && !m->leave)
        ff_post(m, now_us, fence_done, o);
    o->report_valid = m->shown_valid;
    o->report_addr = m->shown_addr;
    o->report_pid = m->shown_pid;
}

void agx_fflip_reported(struct agx_fflip *m, uint64_t now_us)
{
    (void)now_us;
    m->unreported = 0;
}

int64_t agx_fflip_to_boot(struct agx_fflip *m, uint64_t now_us)
{
    uint32_t seq = 0;
    int64_t x0;

    if (!m->live || m->panel == AGX_DFLIP_SLOT_BOOT)
        return 0;
    if (m->infl) {
        (void)agx_fflip_poll(m);
        if (!agx_dflip_seq_ge(m->seq_done, m->infl_seq))
            return AGX_DFLIP_E_BUSY;
        m->shown_pid = m->inf.pid;
        m->shown_addr = m->inf.addr; /* finished meanwhile: it is the shown flip now (reported at the next tick) */
        m->shown_valid = 1;
        m->unreported = 1;
        m->infl = m->infl_done = 0;
    }
    x0 = ff_show(m, AGX_DFLIP_SLOT_BOOT, 0, &seq);
    if (x0 == 0) {
        /* the address dxgkrnl knows stays; only the panel moves */
        m->infl = 1;
        m->infl_done = 0;
        m->infl_seq = seq;
        m->infl_slot = AGX_DFLIP_SLOT_BOOT;
        m->inf.addr = m->shown_addr;
        m->inf.pid = m->shown_pid;
        m->inf.h = 0;
        m->t_show_us = now_us;
        m->n_boot++;
    }
    return x0;
}

static int64_t ff_home_try(struct agx_fflip *m, uint64_t now_us)
{
    uint32_t seq = 0;
    int64_t x0;

    if (!m->live) {
        m->hs_pending = 0;
        return 0;
    }
    if (m->infl)
        return AGX_DFLIP_E_BUSY; /* a flip is in flight: the next tick */
    x0 = ff_show(m, AGX_DFLIP_SLOT_BOOT, 0, &seq);
    if (x0 == 0) {
        m->hs_pending = 0;
        m->infl = 1;
        m->infl_done = 0;
        m->infl_seq = seq;
        m->infl_slot = AGX_DFLIP_SLOT_BOOT;
        m->inf.addr = m->shown_addr;
        m->inf.pid = m->shown_pid;
        m->inf.h = 0;
        m->t_show_us = now_us;
        m->n_boot++;
    } else if ((x0 != AGX_DFLIP_E_BUSY && x0 != AGX_DFLIP_E_NO_SESSION) || now_us - m->hs_t0 >= 5000000u) {
        m->hs_pending = 0; /* a refusal that will not pass, or the failure bound */
        m->n_hs_fail++;
    }
    return x0;
}

int64_t agx_fflip_show_home(struct agx_fflip *m, uint64_t now_us)
{
    if (!m->live)
        return 0;
    m->hs_pending = 1;
    m->hs_t0 = now_us;
    return ff_home_try(m, now_us);
}

uint32_t agx_fflip_unmap_all(struct agx_fflip *m)
{
    uint64_t r[6];
    uint32_t kept = 0;

    if (m->map_wait) {
        struct agx_fflip_out o;

        ff_zero(&o, sizeof o);
        if (ff_map(m, m->mw_slot, m->mw_pa, m->mw_bytes, m->mw_us, &o) == FF_MAP_RETRY)
            kept++; /* a job is still writing leaves for a range we cannot name as unmapped: its memory must not be freed */
    }
    for (uint32_t i = 0; i < m->nslots; i++) {
        if (!m->slot[i].used)
            continue;
        if (ff_call(m, AGX_DFLIP_OP_UNMAP, i, 0, r) == 0) {
            m->slot[i].used = 0;
            m->n_unmaps++;
        } else
            kept++;
    }
    return kept;
}

/* ---- DISPLAY.md 19 (132): the scan-out guard ---------------------------------------------------------------------------------------------------------------------------------------------- */
static _Bool ff_ov(uint64_t a, uint64_t an, uint64_t b, uint64_t bn)
{
    return an != 0 && bn != 0 && a < b + bn && b < a + an;
}

static void ff_known_add(struct agx_fflip_win *w, const void *h)
{
    if (h == NULL)
        return;
    for (uint32_t i = 0; i < w->nk; i++)
        if (w->known[i] == h)
            return;
    if (w->nk < 3u)
        w->known[w->nk++] = h;
}

static void ff_win_add(struct agx_fflip_win *w, const void *h, uint64_t pa, uint64_t bytes)
{
    for (uint32_t i = 0; i < w->n; i++)
        if (w->h[i] == h && w->pa[i] == pa && w->bytes[i] == bytes)
            return;
    if (w->n < AGX_FFLIP_WIN) {
        w->h[w->n] = h;
        w->pa[w->n] = pa;
        w->bytes[w->n] = bytes;
        w->n++;
    }
}

void agx_fflip_window(const struct agx_fflip *m, struct agx_fflip_win *w)
{
    ff_zero(w, sizeof *w);
    if (m->panel != AGX_DFLIP_SLOT_BOOT && m->panel < m->nslots && m->slot[m->panel].used)
        ff_win_add(w, m->shown_slot == m->panel ? m->shown_frame.h : NULL, m->slot[m->panel].pa, m->slot[m->panel].bytes);
    if (m->shown_slot != AGX_DFLIP_SLOT_BOOT && m->shown_slot < m->nslots && m->slot[m->shown_slot].used)
        ff_win_add(w, m->shown_frame.h, m->slot[m->shown_slot].pa, m->slot[m->shown_slot].bytes);
    if (m->infl && m->infl_slot != AGX_DFLIP_SLOT_BOOT && m->infl_slot < m->nslots && m->slot[m->infl_slot].used)
        ff_win_add(w, m->inf.h, m->slot[m->infl_slot].pa, m->slot[m->infl_slot].bytes);
    if (m->pend && m->live && m->pf_route == AGX_FFLIP_ROUTE_SLOT)
        ff_win_add(w, m->pf.h, m->pf.pa, m->pf_map);
    ff_known_add(w, m->shown_frame.h);
    if (m->infl)
        ff_known_add(w, m->inf.h);
    if (m->pend)
        ff_known_add(w, m->pf.h);
}

_Bool agx_fflip_win_knows(const struct agx_fflip_win *w, const void *h)
{
    if (h == NULL)
        return 0;
    for (uint32_t i = 0; i < w->nk; i++)
        if (w->known[i] == h)
            return 1;
    return 0;
}

void agx_fflip_forget(struct agx_fflip *m, const void *h)
{
    if (h == NULL)
        return;
    if (m->shown_frame.h == h) {
        m->shown_frame.h = 0; /* never shown again */
        m->shown_frame.desc_ok = 0;
        m->shown_frame.pa_ok = 0;
    }
    if (m->inf.h == h) {
        m->inf.h = 0; /* its address stays: the report of that flip */
        m->inf.desc_ok = 0;
    }
    if (m->pend && m->pf.h == h) {
        m->pf.h = 0;
        m->pf.desc_ok = 0;
        m->pf.pa_ok = 0;
        m->pf_route = AGX_FFLIP_ROUTE_BOOT;
    }
}

_Bool agx_fflip_win_hit(const struct agx_fflip_win *w, int kind, const void *h, uint64_t pa, uint64_t bytes)
{
    for (uint32_t i = 0; i < w->n; i++) {
        if (kind == AGX_FFLIP_GONE) {
            if ((h != NULL && w->h[i] == h) || ff_ov(w->pa[i], w->bytes[i], pa, bytes))
                return 1;
        } else if (ff_ov(w->pa[i], w->bytes[i], pa, bytes) && (h == NULL || w->h[i] != h))
            return 1;
    }
    return 0;
}

static void ff_stale_over(struct agx_fflip *m, const void *h, uint64_t pa, uint64_t bytes)
{
    for (uint32_t i = 0; i < m->nslots; i++)
        if (m->slot[i].used && ff_ov(m->slot[i].pa, m->slot[i].bytes, pa, bytes))
            m->stale[i] = 1;
    if (h != NULL && m->shown_slot != AGX_DFLIP_SLOT_BOOT && m->shown_slot < m->nslots && m->shown_frame.h == h)
        m->stale[m->shown_slot] = 1;
    if (h != NULL && m->infl && m->infl_slot != AGX_DFLIP_SLOT_BOOT && m->infl_slot < m->nslots && m->inf.h == h)
        m->stale[m->infl_slot] = 1;
}

void agx_fflip_leave(struct agx_fflip *m, const void *h, uint64_t pa, uint64_t bytes, const char *why, uint64_t now_us)
{
    m->n_leave++;
    if (!m->leave)
        m->leave_us = now_us;
    m->leave = 1;
    m->leave_why = why;
    if (m->pend && m->pf_route == AGX_FFLIP_ROUTE_SLOT && ((h != NULL && m->pf.h == h) || ff_ov(m->pf.pa, m->pf_map, pa, bytes)))
        m->pf_route = AGX_FFLIP_ROUTE_BOOT; /* its PA was resolved before the move: the 2A copy draws it (or nothing, if the description is gone) */
    ff_stale_over(m, h, pa, bytes);
    if (m->shown_slot != AGX_DFLIP_SLOT_BOOT && m->shown_slot < m->nslots && m->stale[m->shown_slot]) {
        m->shown_frame.h = 0; /* never shown again (Visibility 1) */
        m->shown_frame.desc_ok = 0; /* 140c: nor copied from (its memory left) */
    }
}

void agx_fflip_null(struct agx_fflip *m, int64_t addr, uint64_t now_us)
{
    agx_fflip_null_pid(m, addr, 0, now_us);
}

void agx_fflip_null_pid(struct agx_fflip *m, int64_t addr, uint64_t pid, uint64_t now_us)
{
    m->n_null++;
    if (m->pend) {
        m->pend = 0;
        m->n_coalesced++;
    }
    if (m->shown_slot != AGX_DFLIP_SLOT_BOOT && m->shown_slot < m->nslots)
        m->stale[m->shown_slot] = 1;
    m->shown_frame.h = 0;
    m->null_report = 1;
    m->null_addr = addr;
    m->null_pid = pid;
    agx_fflip_leave(m, NULL, 0, 0, "a NULL flip (SetVidPnSourceAddress without an allocation)", now_us);
}

_Bool agx_fflip_left(const struct agx_fflip *m)
{
    return !m->leave;
}
