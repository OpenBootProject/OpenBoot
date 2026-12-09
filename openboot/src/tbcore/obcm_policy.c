/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obcm_policy.c: see obcm_policy.h. Order and numbers follow the observed behaviour of the reference system
 * (macOS); nothing is taken from Linux. */
#include <string.h>
#include "obcm_policy.h"

#define LOG(p, ...) do { const struct tb_ops *o_ = (p)->e->cfg->ops; if (o_->log) o_->log(o_->ctx, 3, __VA_ARGS__); } while (0)

/* ---- config helpers (router / adapter space through the obcm_pkt client) ---- */

static int rd(struct obcm_policy *p, uint64_t route, unsigned space, unsigned adp, unsigned off, uint32_t *v)
{
	return obcm_cfg_read(p->e->cfg, route, (uint8_t)space, (uint8_t)adp, (uint16_t)off, 1, v);
}

static int wr(struct obcm_policy *p, uint64_t route, unsigned space, unsigned adp, unsigned off, uint32_t v)
{
	return obcm_cfg_write(p->e->cfg, route, (uint8_t)space, (uint8_t)adp, (uint16_t)off, 1, &v);
}

/* Read-modify-write, skipped when nothing changes (INFERRED, same choice as obcm_enum.c modify). */
static int modify(struct obcm_policy *p, uint64_t route, unsigned space, unsigned adp, unsigned off,
		  uint32_t mask, uint32_t val)
{
	uint32_t v, nv;
	int rc = rd(p, route, space, adp, off, &v);

	if (rc)
		return rc;
	nv = (v & ~mask) | (val & mask);
	if (nv == v)
		return TB_OK;
	return wr(p, route, space, adp, off, nv);
}

/* Bounded poll of one config dword (bring-up / transition only; the event alternative is UNKNOWN). */
static int poll_cfg(struct obcm_policy *p, uint64_t route, unsigned space, unsigned adp, unsigned off,
		    uint32_t mask, uint32_t want, uint32_t interval_us, uint32_t tries)
{
	const struct tb_ops *ops = p->e->cfg->ops;
	uint32_t v, i;
	int rc;

	for (i = 0; i < tries; i++) {
		rc = rd(p, route, space, adp, off, &v);
		if (rc)
			return rc;
		if ((v & mask) == want)
			return TB_OK;
		if (i + 1 < tries && ops->delay_us)
			ops->delay_us(ops->ctx, interval_us);
	}
	return TB_ERR_TIMEOUT;
}

/* Capability of the given id in router or adapter space: chain from ROUTER_CS_1 / ADP_CS_1 bits 7:0 (INFERRED
 * spec convention, as in obcm_enum.c), id in bits 15:8 (PROVEN macOS masks). *off = 0 when absent. */
static int find_cap(struct obcm_policy *p, uint64_t route, unsigned space, unsigned adp, unsigned id, unsigned *off)
{
	uint32_t v;
	unsigned n, ptr;
	int rc = rd(p, route, space, adp, space == OBCM_SPACE_ROUTER ? OBCM_ROUTER_CS_1 : OBCM_ADP_CS_1, &v);

	*off = 0;
	if (rc)
		return rc;
	ptr = v & OBCM_CAP_NEXT_MASK;
	for (n = 0; ptr && n < OBCM_CAP_CHAIN_MAX; n++) {
		rc = rd(p, route, space, adp, ptr, &v);
		if (rc)
			return rc;
		if (((v >> OBCM_CAP_ID_SHIFT) & OBCM_CAP_ID_MASK) == id) {
			*off = ptr;
			return TB_OK;
		}
		ptr = v & OBCM_CAP_NEXT_MASK;
	}
	return TB_OK;
}

/* ---- model helpers ---- */

static struct obcm_router *rtr(struct obcm_policy *p, unsigned idx)
{
	return (idx < OBCM_ENUM_MAX_ROUTERS && p->e->rt[idx].used) ? &p->e->rt[idx] : NULL;
}

static int is_lane(const struct obcm_adapter *a)
{
	return a->present && (a->type & OBCM_ADP_TYPE_MASK) == OBCM_ADP_LANE;
}

/* USB4 version of a router: host = ADT spec-version, device = ROUTER_CS_4 bits 31:24 (cs4 as read by obcm_enum). The
 * port's spec version in the reference system equals this: INFERRED. */
static unsigned router_spec(const struct obcm_policy *p, const struct obcm_router *r)
{
	return r->is_host ? p->opt.host_spec_version : (r->cs4 >> OBCM_CS4_USB4_VERSION_SHIFT) & 0xffu;
}

static int lane_cs1(struct obcm_policy *p, const struct obcm_router *r, unsigned a, uint32_t *v)
{
	if (a == 0 || a >= OBCM_ENUM_MAX_ADAPTERS || !is_lane(&r->ad[a]) || !r->ad[a].cap_lane)
		return OBCM_POL_ERR_STATE;
	return rd(p, r->route, OBCM_SPACE_ADAPTER, a, r->ad[a].cap_lane + OBCM_LANE_CS_1, v);
}

static unsigned cs1_speed(uint32_t v) { return (v >> OBCM_LANE1_SPEED_SHIFT) & OBCM_LANE1_SPEED_MASK; }
static unsigned cs1_width(uint32_t v) { return (v >> OBCM_LANE1_WIDTH_SHIFT) & OBCM_LANE1_WIDTH_MASK; }

/* ---- options / lifetime ---- */

void obcm_policy_opts_default(struct obcm_policy_opts *o)
{
	memset(o, 0, sizeof(*o));
	o->host_spec_version = OBCM_SPEC_USB4_V2;        /* PROVEN: M5 ADT spec-version 0x40 */
	o->clx_supported = OBCM_CLX_ALL;                  /* PROVEN: tb_clx_enable default 7 */
	o->clx_options = 0;                               /* INFERRED: tb_clx_options has no default store */
	o->asym_threshold_100mbps = OBCM_ASYM_THRESHOLD_100MBPS;
	o->tmu_default_mode = OBCM_TMU_MODE_OFF;
}

struct obcm_policy *obcm_policy_create(struct obcm_enum *e, const struct obcm_policy_opts *o)
{
	struct obcm_policy *p;

	if (!e || !e->cfg || !e->cfg->ops || !e->cfg->ops->alloc)
		return NULL;
	p = e->cfg->ops->alloc(e->cfg->ops->ctx, sizeof(*p));
	if (!p)
		return NULL;
	memset(p, 0, sizeof(*p));
	p->e = e;
	if (o)
		p->opt = *o;
	else
		obcm_policy_opts_default(&p->opt);
	return p;
}

void obcm_policy_destroy(struct obcm_policy *p)
{
	if (p)
		p->e->cfg->ops->free(p->e->cfg->ops->ctx, p);
}

void obcm_policy_attach(struct obcm_policy *p)
{
	p->e->opt.router_hook = obcm_policy_router_hook;
	p->e->opt.done_hook = obcm_policy_done_hook;
	p->e->opt.hook_ctx = p;
}

int obcm_policy_router_hook(void *ctx, struct obcm_enum *e, unsigned idx)
{
	struct obcm_policy *p = ctx;

	(void)e;
	return obcm_policy_tmu_setup(p, idx);
}

void obcm_policy_done_hook(void *ctx, struct obcm_enum *e)
{
	struct obcm_policy *p = ctx;

	(void)e;
	(void)obcm_policy_clx_update(p, 1);     /* controller->updateCLxMode(1) */
}

/* ---- TMU ---- */

unsigned obcm_policy_tmu_required_mode(const struct obcm_policy *p, unsigned idx)
{
	const struct obcm_router *r;
	const struct obcm_router *pr;

	if (idx >= OBCM_ENUM_MAX_ROUTERS || !p->e->rt[idx].used)
		return OBCM_TMU_MODE_OFF;
	r = &p->e->rt[idx];
	if (r->is_host || r->parent >= OBCM_ENUM_MAX_ROUTERS)
		return OBCM_TMU_MODE_OFF;
	pr = &p->e->rt[r->parent];
	if (r->legacy)
		return OBCM_TMU_MODE_OFF;                  /* Thunderbolt 1/2/3: no TMU registers written */
	/* enhanced uni-directional TMU is a USB4 v2 feature of both ends: a v1 router below a v2 parent runs with TMU off (every router
	 * seen on the bench, dock and displays, is v2, so the desk is unchanged) */
	if (router_spec(p, pr) >= OBCM_SPEC_USB4_V2 && router_spec(p, r) >= OBCM_SPEC_USB4_V2)       /* PROVEN: getRequiredTMUMode (parent); the child rule is INFERRED from the spec */
		return OBCM_TMU_MODE_ENH_UNI;
	if (router_spec(p, pr) >= OBCM_SPEC_USB4_V2)
		return OBCM_TMU_MODE_OFF;
	if (p->opt.tmu_disable)
		return OBCM_TMU_MODE_OFF;
	return p->opt.tmu_default_mode;
}

/* TMU parameters on the replenish side go on the DFP, the parent's downstream lane adapter (PROVEN, REFUTED the
 * Linux placement); the enhanced uni enable goes on both link ports, UFP first. The order of every step below is the
 * order of the reference system (decompile of IOThunderboltFamily, M5 KDK: finishTMUSetup af5c004, enableTMU
 * afbcf4c, setTMUParameters afbc850, Port::enableEnhancedUniDirTMU af2d208 writes CS_9 then CS_8, Port::
 * enableTimeSync af2c3fc, postLocalTime aef92f8; the virtual slots e00 / e08 / e10 / e18 / bf0 / bf8 / f90 / 12f8
 * were resolved from the vtables of IOThunderboltSwitch, IOThunderboltSwitchOS2 and IOThunderboltSwitchIntelJHL9580). */
/* Port::enableTimeSync(on): TMU_ADP_CS_6 DTS = !on (PROVEN af2c3fc; macOS writes even when the bit already
 * holds the value, our modify skips that write: INFERRED harmless, every call here flips the bit). */
static int time_sync(struct obcm_policy *p, uint64_t route, unsigned adp, unsigned cap, int on)
{
	return modify(p, route, OBCM_SPACE_ADAPTER, adp, cap + OBCM_TMU_ADP_CS_6, OBCM_TMU_ADP_DTS, on ? 0 : OBCM_TMU_ADP_DTS);
}

uint64_t obcm_policy_tmu_time_ns(uint32_t cs1, uint32_t cs2, uint32_t cs3, uint32_t *frac)
{
	if (frac)
		*frac = cs1 & 0xffffu;
	/* getLocalTime: high word = CS_3[15:0] << 16 | CS_2[31:16], low word = CS_2[15:0] << 16 | CS_1[31:16] */
	return (uint64_t)(cs3 & 0xffffu) << 48 | (uint64_t)cs2 << 16 | cs1 >> 16;
}

/* syncLocalTimeToRootSwitch + postLocalTime (PROVEN aef914c / aef92f8, short path only). */
static int post_root_time(struct obcm_policy *p, unsigned idx)
{
	struct obcm_router *r = rtr(p, idx), *h = rtr(p, 0);
	uint32_t t[3], v, w[4];
	uint64_t ns;
	int rc;

	if (r->vid == OBCM_VENDOR_APPLE || r->vid == OBCM_VENDOR_NOPOST) {
		p->tmu_post[idx] = OBCM_TMU_POST_VENDOR;
		return TB_OK;
	}
	if (!h || !h->tmu_cap) {
		p->tmu_post[idx] = OBCM_TMU_POST_NOHOST;
		LOG(p, "obcm: TMU post skipped at route 0x%llx: no host TMU capability", (unsigned long long)r->route);
		return TB_OK;
	}
	rc = rd(p, 0, OBCM_SPACE_ROUTER, 0, h->tmu_cap + OBCM_TMU_RTR_CS_1, &t[0]);
	if (!rc)
		rc = rd(p, 0, OBCM_SPACE_ROUTER, 0, h->tmu_cap + OBCM_TMU_RTR_CS_1 + 1, &t[1]);
	if (!rc)
		rc = rd(p, 0, OBCM_SPACE_ROUTER, 0, h->tmu_cap + OBCM_TMU_RTR_CS_3, &t[2]);
	if (!rc)
		rc = rd(p, r->route, OBCM_SPACE_ROUTER, 0, r->tmu_cap + OBCM_TMU_RTR_CS_3, &v);
	if (rc)
		return rc;
	if (v & OBCM_TMU_RTR_TSPI_MASK) {
		p->tmu_post[idx] = OBCM_TMU_POST_TSPI;     /* macOS's other path (CS_15 / CS_0 change, 200 ms sleep): not done */
		LOG(p, "obcm: TMU post skipped at route 0x%llx: TS packet interval set (0x%08x)", (unsigned long long)r->route, v);
		return TB_OK;
	}
	ns = obcm_policy_tmu_time_ns(t[0], t[1], t[2], NULL);
	w[0] = (uint32_t)ns;                    /* CS_22 */
	w[1] = (uint32_t)(ns >> 32);            /* CS_23 */
	w[2] = 1;                               /* CS_24 */
	w[3] = 0xffffffffu;                     /* CS_25 */
	rc = wr(p, r->route, OBCM_SPACE_ROUTER, 0, r->tmu_cap + OBCM_TMU_RTR_CS_22, w[0]);
	if (!rc)
		rc = wr(p, r->route, OBCM_SPACE_ROUTER, 0, r->tmu_cap + OBCM_TMU_RTR_CS_23, w[1]);
	if (!rc)
		rc = wr(p, r->route, OBCM_SPACE_ROUTER, 0, r->tmu_cap + OBCM_TMU_RTR_CS_24, w[2]);
	if (!rc)
		rc = wr(p, r->route, OBCM_SPACE_ROUTER, 0, r->tmu_cap + OBCM_TMU_RTR_CS_25, w[3]);
	if (!rc)
		rc = wr(p, r->route, OBCM_SPACE_ROUTER, 0, r->tmu_cap + OBCM_TMU_RTR_CS_25, 0);
	if (rc)
		return rc;
	p->tmu_post_ns[idx] = ns;
	rc = poll_cfg(p, r->route, OBCM_SPACE_ROUTER, 0, r->tmu_cap + OBCM_TMU_RTR_CS_24, 0xffffffffu, 0,
		      OBCM_TMU_POST_POLL_US, OBCM_TMU_POST_POLL_TRIES);
	p->tmu_post[idx] = rc ? OBCM_TMU_POST_TIMEOUT : OBCM_TMU_POST_DONE;
	if (rc)
		LOG(p, "obcm: TMU post at route 0x%llx: CS_24 never cleared (%d)", (unsigned long long)r->route, rc);
	return rc;
}

unsigned obcm_policy_tmu_current_mode(uint32_t up_cs8)
{
	return (up_cs8 & OBCM_TMU_ADP_EUDM) ? OBCM_TMU_MODE_ENH_UNI : OBCM_TMU_MODE_OFF;
}

unsigned obcm_policy_tmu_check(const struct obcm_tmu_snap *s)
{
	const uint32_t ts = (OBCM_TMU_TS_INTERVAL << 16) | (OBCM_TMU_DIRSWITCH << 8);
	unsigned m = 0;

	if ((s->rtr_cs0 & OBCM_TMU_RTR_FREQ_WINDOW_MASK) != (OBCM_TMU_FREQ_WINDOW << OBCM_TMU_RTR_FREQ_WINDOW_SHIFT))
		m |= OBCM_TMUCHK_FREQ;
	if ((s->rtr_cs15 & OBCM_TMU_RTR_AVG_MASK) != OBCM_TMU_RTR_AVG_VAL)
		m |= OBCM_TMUCHK_AVG;
	if ((s->rtr_cs18 & OBCM_TMU_RTR_DELTA_MASK) != (OBCM_TMU_DELTA << OBCM_TMU_RTR_DELTA_SHIFT))
		m |= OBCM_TMUCHK_DELTA;
	if ((s->dn_cs8 & (OBCM_TMU_ADP_REPL_TIMEOUT_MASK | OBCM_TMU_ADP_REPL_THRESH_MASK)) !=
	    (OBCM_TMU_REPL_TIMEOUT | (OBCM_TMU_REPL_THRESHOLD << 16)))
		m |= OBCM_TMUCHK_DN_REPL;
	if (!(s->dn_cs8 & OBCM_TMU_ADP_EUDM))
		m |= OBCM_TMUCHK_DN_EUDM;
	if ((s->dn_cs9 & OBCM_TMU_ADP_REPL_N_MASK) != OBCM_TMU_REPL_N)
		m |= OBCM_TMUCHK_DN_REPLN;
	if ((s->dn_cs9 & OBCM_TMU_ADP_TS_MASK) != ts)
		m |= OBCM_TMUCHK_DN_TS;
	if (!(s->up_cs8 & OBCM_TMU_ADP_EUDM))
		m |= OBCM_TMUCHK_UP_EUDM;
	if ((s->up_cs9 & OBCM_TMU_ADP_TS_MASK) != ts)
		m |= OBCM_TMUCHK_UP_TS;
	if (s->up_cs6 & OBCM_TMU_ADP_DTS)
		m |= OBCM_TMUCHK_UP_DTS;
	if (s->dn_cs6 & OBCM_TMU_ADP_DTS)
		m |= OBCM_TMUCHK_DN_DTS;
	return m;
}

int obcm_policy_tmu_setup(struct obcm_policy *p, unsigned idx)
{
	struct obcm_router *r = rtr(p, idx), *pr;
	unsigned mode, ufp, dfp, uc = 0, dc = 0;
	uint32_t cs8;
	int rc;

	if (!r || r->is_host)
		return TB_ERR_INVAL;
	mode = obcm_policy_tmu_required_mode(p, idx);
	if (mode == OBCM_TMU_MODE_OFF)
		return TB_OK;                              /* INFERRED: mode 0 writes nothing (no register of the off path recovered) */
	if (mode != OBCM_TMU_MODE_ENH_UNI) {
		p->tmu_unsup++;                            /* modes 1..3: register layout not recovered (UNKNOWN) */
		LOG(p, "obcm: TMU mode %u unsupported (route 0x%llx)", mode, (unsigned long long)r->route);
		return OBCM_POL_ERR_UNSUP;
	}
	pr = &p->e->rt[r->parent];
	ufp = r->upstream;
	dfp = r->parent_adapter;
	if (!r->tmu_cap) {
		p->tmu_nocap++;
		LOG(p, "obcm: no router TMU capability at route 0x%llx, TMU left off", (unsigned long long)r->route);
		return TB_OK;
	}
	rc = find_cap(p, r->route, OBCM_SPACE_ADAPTER, ufp, 3, &uc);
	if (rc)
		return rc;
	rc = find_cap(p, pr->route, OBCM_SPACE_ADAPTER, dfp, 3, &dc);
	if (rc)
		return rc;
	if (!uc || !dc) {
		p->tmu_nocap++;
		LOG(p, "obcm: no adapter TMU capability at route 0x%llx, TMU left off", (unsigned long long)r->route);
		return TB_OK;
	}
	/* setTMUMode(4) with current mode 4 (UFP EUDM) does nothing */
	rc = rd(p, r->route, OBCM_SPACE_ADAPTER, ufp, uc + OBCM_TMU_ADP_CS_8, &cs8);
	if (rc)
		return rc;
	if (obcm_policy_tmu_current_mode(cs8) == mode) {
		p->tmu_mode[idx] = (uint8_t)mode;
		return TB_OK;
	}
	/* 1. finishTMUSetup: Time Sync off on the DFP, then the UFP */
	rc = time_sync(p, pr->route, dfp, dc, 0);
	if (!rc)
		rc = time_sync(p, r->route, ufp, uc, 0);
	/* 2. the host router's time posted to this router; a failure ends the setup with Time Sync off (macOS) */
	if (!rc)
		rc = post_root_time(p, idx);
	if (rc) {
		p->tmu_failed++;
		return rc;
	}
	/* 3. enableTMU -> setTMUParameters: router block, then replenish on the DFP: setUpstreamTMUParameters(0x753, 0, 0xde) */
	rc = modify(p, r->route, OBCM_SPACE_ROUTER, 0, r->tmu_cap + OBCM_TMU_RTR_CS_0, OBCM_TMU_RTR_FREQ_WINDOW_MASK,
		    OBCM_TMU_FREQ_WINDOW << OBCM_TMU_RTR_FREQ_WINDOW_SHIFT);
	if (!rc)
		rc = modify(p, r->route, OBCM_SPACE_ROUTER, 0, r->tmu_cap + OBCM_TMU_RTR_CS_15, OBCM_TMU_RTR_AVG_MASK,
			    OBCM_TMU_RTR_AVG_VAL);
	if (!rc)
		rc = modify(p, r->route, OBCM_SPACE_ROUTER, 0, r->tmu_cap + OBCM_TMU_RTR_CS_18, OBCM_TMU_RTR_DELTA_MASK,
			    OBCM_TMU_DELTA << OBCM_TMU_RTR_DELTA_SHIFT);
	if (!rc)
		rc = modify(p, pr->route, OBCM_SPACE_ADAPTER, dfp, dc + OBCM_TMU_ADP_CS_8,
			    OBCM_TMU_ADP_REPL_TIMEOUT_MASK | OBCM_TMU_ADP_REPL_THRESH_MASK,
			    OBCM_TMU_REPL_TIMEOUT | (OBCM_TMU_REPL_THRESHOLD << 16));
	if (!rc)
		rc = modify(p, pr->route, OBCM_SPACE_ADAPTER, dfp, dc + OBCM_TMU_ADP_CS_9, OBCM_TMU_ADP_REPL_N_MASK,
			    OBCM_TMU_REPL_N);
	/* 4. enableEnhancedUniDirTMU(1, 0x10, 0xff) on the UFP, then the DFP */
	if (!rc)
		rc = modify(p, r->route, OBCM_SPACE_ADAPTER, ufp, uc + OBCM_TMU_ADP_CS_9, OBCM_TMU_ADP_TS_MASK,
			    (OBCM_TMU_TS_INTERVAL << 16) | (OBCM_TMU_DIRSWITCH << 8));
	if (!rc)
		rc = modify(p, r->route, OBCM_SPACE_ADAPTER, ufp, uc + OBCM_TMU_ADP_CS_8, OBCM_TMU_ADP_EUDM, OBCM_TMU_ADP_EUDM);
	if (!rc)
		rc = modify(p, pr->route, OBCM_SPACE_ADAPTER, dfp, dc + OBCM_TMU_ADP_CS_9, OBCM_TMU_ADP_TS_MASK,
			    (OBCM_TMU_TS_INTERVAL << 16) | (OBCM_TMU_DIRSWITCH << 8));
	if (!rc)
		rc = modify(p, pr->route, OBCM_SPACE_ADAPTER, dfp, dc + OBCM_TMU_ADP_CS_8, OBCM_TMU_ADP_EUDM, OBCM_TMU_ADP_EUDM);
	/* 5. enableTimeSync(1) on the UFP, then the DFP */
	if (!rc)
		rc = time_sync(p, r->route, ufp, uc, 1);
	if (!rc)
		rc = time_sync(p, pr->route, dfp, dc, 1);
	if (rc) {
		p->tmu_failed++;
		return rc;
	}
	p->tmu_mode[idx] = (uint8_t)mode;
	return TB_OK;
}

int obcm_policy_tmu_hook(void *ctx, struct obcm_enum *e, unsigned idx)
{
	(void)obcm_policy_tmu_setup(ctx, idx);
	(void)e;
	return TB_OK;
}

void obcm_policy_attach_tmu(struct obcm_policy *p)
{
	p->e->opt.router_hook = obcm_policy_tmu_hook;
	p->e->opt.done_hook = NULL;
	p->e->opt.hook_ctx = p;
}

/* ---- CLx ---- */

static int clx_enabled(struct obcm_policy *p, const struct obcm_router *r, unsigned a, unsigned *st)
{
	uint32_t v;
	int rc = lane_cs1(p, r, a, &v);

	if (rc)
		return rc;
	*st = (v & OBCM_LANE1_CLX_MASK) >> OBCM_LANE1_CLX_SHIFT;
	return TB_OK;
}

/* Port::getSupportedCLxStates + the switch override chain (PROVEN code). */
int obcm_policy_clx_supported(struct obcm_policy *p, unsigned idx, unsigned adapter, unsigned *states)
{
	struct obcm_router *r = rtr(p, idx);
	const struct obcm_adapter *ad;
	uint32_t c18, c0, cs1;
	unsigned s = 0, spec, speed, w;
	int ok, rc;

	*states = 0;
	if (!r || adapter == 0 || adapter >= OBCM_ENUM_MAX_ADAPTERS)
		return TB_ERR_INVAL;
	ad = &r->ad[adapter];
	if (!is_lane(ad))
		return TB_OK;                                /* port type must be lane, else 0 */
	if (!ad->cap_usb4 || !ad->cap_lane)
		return OBCM_POL_ERR_STATE;
	rc = rd(p, r->route, OBCM_SPACE_ADAPTER, adapter, ad->cap_usb4 + OBCM_PORTCAP_CS18, &c18);
	if (rc)
		return rc;
	spec = router_spec(p, r);
	ok = (c18 & OBCM_PORT_CS18_CLX_MASK) == OBCM_PORT_CS18_CLX_OK;
	if (spec >= OBCM_SPEC_USB4_V2 && !(c18 & OBCM_PORT_CS18_CLX_V2))
		ok = 0;
	if (ok) {
		rc = rd(p, r->route, OBCM_SPACE_ADAPTER, adapter, ad->cap_lane + OBCM_LANE_CS_0, &c0);
		if (rc)
			return rc;
		s = (c0 >> OBCM_LANE0_CLX_SUPPORT_SHIFT) & 7u;
	}
	rc = rd(p, r->route, OBCM_SPACE_ADAPTER, adapter, ad->cap_lane + OBCM_LANE_CS_1, &cs1);
	if (rc)
		return rc;
	speed = cs1_speed(cs1);
	/* SwitchType7::overrideSupportedCLxStates: asymmetric width (4 or 8) and option bit 5 -> 0 */
	w = ad->last_width;
	if ((w == 4 || w == 8) && (p->opt.clx_options & OBCM_CLXOPT_ASYM_OFF))
		s = 0;
	/* SwitchIntelJHL9580: revision < 0x85 at Gen4 -> 0 unless option bit 6 */
	if (r->jhl9580 && speed == OBCM_LANE_SPEED_GEN4 && !(p->opt.clx_options & OBCM_CLXOPT_JHL_REV_OFF)) {
		uint32_t cs1r;

		rc = rd(p, r->route, OBCM_SPACE_ROUTER, 0, OBCM_ROUTER_CS_1, &cs1r);
		if (rc)
			return rc;
		if ((cs1r >> 24) < OBCM_JHL9580_MIN_REV_GEN4)
			s = 0;
	}
	/* SwitchDelegateACIO (host router): option bit 2 starts from 7, Gen2 loses CL0s (and CL1 / CL2 unless bit 4) */
	if (r->is_host) {
		if (p->opt.clx_options & OBCM_CLXOPT_ACIO_FORCE7)
			s = OBCM_CLX_ALL;
		if (!(p->opt.clx_options & OBCM_CLXOPT_ACIO_SKIP_GEN2) && speed == OBCM_LANE_SPEED_GEN2)
			s = ((p->opt.clx_options & OBCM_CLXOPT_KEEP_CL12) ? s : 0u) & ~OBCM_CLX_CL0S;
	}
	if (p->clx_off[idx])                               /* forces 0 */
		s = 0;
	s &= ~(unsigned)p->fsw_obj;                        /* SW objection mask */
	*states = s & OBCM_CLX_ALL;
	return TB_OK;
}

/* setEnabledCLxStatesForLink : write the first adapter, then the second; if the second fails
 * restore the first. Only the two primary lane adapters are written. */
static int clx_set_link(struct obcm_policy *p, const struct obcm_router *pr, unsigned a, const struct obcm_router *cr,
			unsigned b, unsigned s)
{
	unsigned cur;
	int rc;

	rc = clx_enabled(p, pr, a, &cur);
	if (rc)
		return rc;
	if (cur == s)
		return TB_OK;
	rc = modify(p, pr->route, OBCM_SPACE_ADAPTER, a, pr->ad[a].cap_lane + OBCM_LANE_CS_1, OBCM_LANE1_CLX_MASK,
		    s << OBCM_LANE1_CLX_SHIFT);
	if (rc)
		return rc;
	rc = modify(p, cr->route, OBCM_SPACE_ADAPTER, b, cr->ad[b].cap_lane + OBCM_LANE_CS_1, OBCM_LANE1_CLX_MASK,
		    s << OBCM_LANE1_CLX_SHIFT);
	if (rc) {
		(void)modify(p, pr->route, OBCM_SPACE_ADAPTER, a, pr->ad[a].cap_lane + OBCM_LANE_CS_1, OBCM_LANE1_CLX_MASK,
			     cur << OBCM_LANE1_CLX_SHIFT);
		return rc;
	}
	return TB_OK;
}

/* configureUpstreamCLx for the link above device router idx: PMS step, then Switch::configureCLx. */
static int clx_link(struct obcm_policy *p, unsigned idx, int enable)
{
	struct obcm_router *c = &p->e->rt[idx], *pr = &p->e->rt[c->parent];
	unsigned c1 = c->upstream, c2 = c->ad[c1].dual, p1 = c->parent_adapter, p2 = pr->ad[p1].dual;
	unsigned allow = enable ? 1u : 0u, speed, supp, common, result, cur, cs, ps, opts = p->opt.clx_options;
	uint32_t v;
	int rc;

	if (!is_lane(&c->ad[c1]) || !is_lane(&pr->ad[p1]) || !c->ad[c1].cap_lane || !pr->ad[p1].cap_lane)
		return OBCM_POL_ERR_STATE;
	/* PMS: set on child1, cleared on parent1, only when all four ports are lane adapters */
	if (c2 && p2 && is_lane(&c->ad[c2]) && is_lane(&pr->ad[p2])) {
		rc = modify(p, c->route, OBCM_SPACE_ADAPTER, c1, c->ad[c1].cap_lane + OBCM_LANE_CS_1, OBCM_LANE1_PMS,
			    OBCM_LANE1_PMS);
		if (!rc)
			rc = modify(p, pr->route, OBCM_SPACE_ADAPTER, p1, pr->ad[p1].cap_lane + OBCM_LANE_CS_1,
				    OBCM_LANE1_PMS, 0);
		if (rc)
			return rc;
	}
	/* 1. parent first: a non-root parent whose own upstream link has no CLx enabled blocks this link */
	if (!pr->is_host) {
		rc = clx_enabled(p, pr, pr->upstream, &cur);
		if (rc)
			return rc;
		if (cur == 0)
			allow = 0;
	}
	/* 2. single-lane refusal */
	rc = lane_cs1(p, c, c1, &v);
	if (rc)
		return rc;
	if (cs1_width(v) == 1)
		allow = 0;
	p->clx_off[idx] = allow ? 0u : 1u;
	/* 3. speed and controller support */
	rc = lane_cs1(p, pr, p1, &v);
	if (rc)
		return rc;
	speed = cs1_speed(v);
	supp = p->opt.clx_supported;
	/* 4. common = child & parent & controller (each port runs the override chain) */
	rc = obcm_policy_clx_supported(p, idx, c1, &cs);
	if (!rc)
		rc = obcm_policy_clx_supported(p, c->parent, p1, &ps);
	if (rc)
		return rc;
	common = cs & ps & supp;
	result = common;
	if (supp == 0) {
		result = 0;
	} else if (speed == OBCM_LANE_SPEED_GEN2 || speed == OBCM_LANE_SPEED_GEN3) {
		/* 5. Gen2 / Gen3 pruning, unless option bit 4 */
		unsigned x = common;

		if ((x & 3u) == 2u)
			x &= ~3u;
		if ((x & 6u) == 4u)
			x &= ~6u;
		result = (opts & OBCM_CLXOPT_KEEP_CL12) ? common : x;
	} else if (speed == OBCM_LANE_SPEED_GEN4) {
		/* 6. Gen4: CL1 / CL2 need CL0s */
		if (!(common & OBCM_CLX_CL0S) && (common & 6u))
			result = 0;
	}
	if (opts & OBCM_CLXOPT_FORCE_ALL)                  /* 7. */
		result = supp;
	if (!allow)                                        /* 8. */
		result = 0;
	/* 9. apply: Gen4 enables CL0s first and drops CL1 / CL2 first when CL0s goes away */
	rc = clx_enabled(p, pr, p1, &cur);
	if (rc)
		return rc;
	if (speed == OBCM_LANE_SPEED_GEN4) {
		if (!(cur & 1u) && (result & 1u))
			rc = clx_set_link(p, pr, p1, c, c1, 1u);
		else if ((cur & 1u) && !(result & 1u))
			rc = clx_set_link(p, pr, p1, c, c1, 1u);
		if (!rc)
			rc = clx_set_link(p, pr, p1, c, c1, result);
	} else {
		rc = clx_set_link(p, pr, p1, c, c1, result);
	}
	if (rc)
		return rc;
	p->clx_en[idx] = (uint8_t)result;
	/* calculateUpstreamCLxTiming: Gen4 only, numbers stored, never written (PROVEN no write) */
	if (speed == OBCM_LANE_SPEED_GEN4) {
		unsigned x = (unsigned)p->retimers[idx] * OBCM_CLX_EXIT_PER_RETIMER;

		p->clx_exit_us[idx][0] = (result & 1u) ? x + OBCM_CLX_EXIT_CL0S_BASE : 0;
		p->clx_exit_us[idx][1] = (result & 2u) ? x + OBCM_CLX_EXIT_CL1_BASE : 0;
		p->clx_exit_us[idx][2] = (result & 4u) ? x + OBCM_CLX_EXIT_CL2_BASE : 0;
	}
	return TB_OK;
}

void obcm_policy_set_objection(struct obcm_policy *p, unsigned idx, unsigned mask)
{
	if (idx < OBCM_ENUM_MAX_ROUTERS)
		p->sw_obj[idx] = (uint8_t)(mask & OBCM_CLX_ALL);
}

int obcm_policy_clx_update(struct obcm_policy *p, int enable)
{
	unsigned i, d, maxd = 0;

	if (p->opt.no_clx)
		return TB_OK;
	p->clx_runs++;
	p->fsw_obj = 0;
	for (i = 0; i < p->e->nrt; i++)
		if (p->e->rt[i].used) {
			p->fsw_obj |= p->sw_obj[i];
			if (p->e->rt[i].depth > maxd)
				maxd = p->e->rt[i].depth;
		}
	for (d = 1; d <= maxd; d++)                       /* breadth-first: parents before children */
		for (i = 0; i < p->e->nrt; i++) {
			struct obcm_router *r = &p->e->rt[i];
			int rc;

			if (!r->used || r->is_host || r->depth != d || r->parent >= OBCM_ENUM_MAX_ROUTERS ||
			    !p->e->rt[r->parent].used)
				continue;
			rc = clx_link(p, i, enable);
			if (rc) {
				LOG(p, "obcm: CLx at route 0x%llx failed (%d), link skipped", (unsigned long long)r->route, rc);
				p->e->last_error = rc;
			}
		}
	return TB_OK;
}

/* ---- asymmetric link ---- */

static uint32_t per_lane_mbps(unsigned speed)
{
	return speed == OBCM_LANE_SPEED_GEN4 ? OBCM_BW_PER_LANE_GEN4_MBPS :
	       speed == OBCM_LANE_SPEED_GEN3 ? OBCM_BW_PER_LANE_GEN3_MBPS : OBCM_BW_PER_LANE_OTHER_MBPS;
}

int obcm_policy_asym_capable(const struct obcm_policy *p, unsigned idx)
{
	const struct obcm_router *r;

	if (idx >= OBCM_ENUM_MAX_ROUTERS || !p->e->rt[idx].used)
		return 0;
	r = &p->e->rt[idx];
	if (r->is_host || r->parent >= OBCM_ENUM_MAX_ROUTERS || !p->e->rt[r->parent].used)
		return 0;
	/* INFERRED rule: both ends USB4 v2 and the cable reported asymmetric (checkCanEnterLinkModeForPort inputs,
	 * the x3 transmitter bits, are not recovered). Only the host link has a cable word: deeper links are not
	 * capable until their rule is known (UNKNOWN). */
	return r->depth == 1 && router_spec(p, &p->e->rt[r->parent]) >= OBCM_SPEC_USB4_V2 &&
	       router_spec(p, r) >= OBCM_SPEC_USB4_V2 && p->cable_asym;
}

uint32_t obcm_policy_hw_bw(struct obcm_policy *p, unsigned idx, uint32_t *max_mbps)
{
	struct obcm_router *r = rtr(p, idx);
	uint32_t v, lane, mult;

	if (max_mbps)
		*max_mbps = 0;
	if (!r || r->is_host || lane_cs1(p, r, r->upstream, &v))
		return 0;
	lane = per_lane_mbps(cs1_speed(v));
	switch (cs1_width(v)) {                            /* width 4 -> x1, width 8 -> x3 (receive direction) */
	case 2: mult = 2; break;
	case 8: mult = 3; break;
	default: mult = 1; break;
	}
	if (max_mbps)
		*max_mbps = lane * (obcm_policy_asym_capable(p, idx) ? 3u : 2u);
	return lane * mult;
}

static void set_objection_pair(struct obcm_policy *p, unsigned idx, unsigned mask)
{
	p->sw_obj[idx] = (uint8_t)mask;
	p->sw_obj[p->e->rt[idx].parent] = (uint8_t)mask;
}

/* sym -> asym (mode 1 or 2). All polls that time out FAIL here: macOS goes on regardless for the CL0,
 * START_ASYM-clear and TIP-clear polls (a PROVEN accident of its poll helper); this CM makes it a deliberate
 * failure so no width is changed on a link that did not reach the state. */
static int asym_up(struct obcm_policy *p, unsigned idx, unsigned mode)
{
	struct obcm_router *c = &p->e->rt[idx], *pr = &p->e->rt[c->parent];
	unsigned ufp = c->upstream, dfp = c->parent_adapter;
	unsigned ucap = c->ad[ufp].cap_lane, dcap = pr->ad[dfp].cap_lane;
	unsigned st = mode == OBCM_ASYM_TX3 ? ufp : dfp;        /* START_ASYM target: UFP for mode 2, DFP for mode 1 */
	const struct obcm_router *sr = mode == OBCM_ASYM_TX3 ? c : pr;
	unsigned scap = sr->ad[st].cap_usb4;
	uint32_t dv = mode == OBCM_ASYM_RX3 ? OBCM_LANE1_ASYM_RX : OBCM_LANE1_ASYM_TX;
	uint32_t uv = mode == OBCM_ASYM_RX3 ? OBCM_LANE1_ASYM_TX : OBCM_LANE1_ASYM_RX;
	uint32_t uw = mode == OBCM_ASYM_RX3 ? 4u : 8u, dw = mode == OBCM_ASYM_RX3 ? 8u : 4u;
	int rc;

	if (!ucap || !dcap || !scap)
		return OBCM_POL_ERR_STATE;
	rc = poll_cfg(p, c->route, OBCM_SPACE_ADAPTER, ufp, ucap + OBCM_LANE_CS_1, OBCM_LANE1_STATE_FIELD_MASK,
		      OBCM_LANE1_STATE_CL0_FIELD, OBCM_ASYM_CL0_POLL_US, OBCM_ASYM_CL0_POLL_TRIES);
	if (!rc)
		rc = poll_cfg(p, pr->route, OBCM_SPACE_ADAPTER, dfp, dcap + OBCM_LANE_CS_1, OBCM_LANE1_STATE_FIELD_MASK,
			      OBCM_LANE1_STATE_CL0_FIELD, OBCM_ASYM_CL0_POLL_US, OBCM_ASYM_CL0_POLL_TRIES);
	if (rc)
		return rc;
	rc = modify(p, pr->route, OBCM_SPACE_ADAPTER, dfp, dcap + OBCM_LANE_CS_1, OBCM_LANE1_ASYM_MASK, dv);
	if (!rc)
		rc = modify(p, c->route, OBCM_SPACE_ADAPTER, ufp, ucap + OBCM_LANE_CS_1, OBCM_LANE1_ASYM_MASK, uv);
	if (!rc)
		rc = modify(p, sr->route, OBCM_SPACE_ADAPTER, st, scap + OBCM_PORTCAP_CS19, OBCM_PORT_CS19_START_ASYM,
			    OBCM_PORT_CS19_START_ASYM);
	if (!rc)
		rc = poll_cfg(p, sr->route, OBCM_SPACE_ADAPTER, st, scap + OBCM_PORTCAP_CS19, OBCM_PORT_CS19_START_ASYM, 0,
			      OBCM_ASYM_POLL_US, OBCM_ASYM_POLL_TRIES);
	if (!rc)
		rc = poll_cfg(p, sr->route, OBCM_SPACE_ADAPTER, st, scap + OBCM_PORTCAP_CS18, OBCM_PORT_CS18_TIP, 0,
			      OBCM_ASYM_POLL_US, OBCM_ASYM_POLL_TRIES);
	if (rc)
		return rc;
	/* widths: UFP first, then DFP */
	rc = poll_cfg(p, c->route, OBCM_SPACE_ADAPTER, ufp, ucap + OBCM_LANE_CS_1, 0x3f00000u, uw << OBCM_LANE1_WIDTH_SHIFT,
		      OBCM_ASYM_POLL_US, OBCM_ASYM_POLL_TRIES);
	if (!rc)
		rc = poll_cfg(p, pr->route, OBCM_SPACE_ADAPTER, dfp, dcap + OBCM_LANE_CS_1, 0x3f00000u,
			      dw << OBCM_LANE1_WIDTH_SHIFT, OBCM_ASYM_POLL_US, OBCM_ASYM_POLL_TRIES);
	if (rc == TB_ERR_TIMEOUT)
		return OBCM_POL_ERR_WIDTH;
	if (rc)
		return rc;
	c->ad[ufp].last_width = (uint8_t)uw;
	pr->ad[dfp].last_width = (uint8_t)dw;
	return TB_OK;
}

/* asym -> sym: clear the bits DFP then UFP, START_ASYM on the UFP when the current mode is 1, else on the
 * DFP, wait, TIP clear, widths == 2 (DFP first, then UFP). */
static int asym_down(struct obcm_policy *p, unsigned idx, unsigned cur)
{
	struct obcm_router *c = &p->e->rt[idx], *pr = &p->e->rt[c->parent];
	unsigned ufp = c->upstream, dfp = c->parent_adapter;
	unsigned ucap = c->ad[ufp].cap_lane, dcap = pr->ad[dfp].cap_lane;
	const struct obcm_router *sr = cur == OBCM_ASYM_RX3 ? c : pr;
	unsigned st = cur == OBCM_ASYM_RX3 ? ufp : dfp, scap = sr->ad[st].cap_usb4;
	int rc;

	if (!ucap || !dcap || !scap)
		return OBCM_POL_ERR_STATE;
	rc = poll_cfg(p, c->route, OBCM_SPACE_ADAPTER, ufp, ucap + OBCM_LANE_CS_1, OBCM_LANE1_STATE_FIELD_MASK,
		      OBCM_LANE1_STATE_CL0_FIELD, OBCM_ASYM_CL0_POLL_US, OBCM_ASYM_CL0_POLL_TRIES);
	if (!rc)
		rc = poll_cfg(p, pr->route, OBCM_SPACE_ADAPTER, dfp, dcap + OBCM_LANE_CS_1, OBCM_LANE1_STATE_FIELD_MASK,
			      OBCM_LANE1_STATE_CL0_FIELD, OBCM_ASYM_CL0_POLL_US, OBCM_ASYM_CL0_POLL_TRIES);
	if (rc)
		return rc;
	rc = modify(p, pr->route, OBCM_SPACE_ADAPTER, dfp, dcap + OBCM_LANE_CS_1, OBCM_LANE1_ASYM_MASK, 0);
	if (!rc)
		rc = modify(p, c->route, OBCM_SPACE_ADAPTER, ufp, ucap + OBCM_LANE_CS_1, OBCM_LANE1_ASYM_MASK, 0);
	if (!rc)
		rc = modify(p, sr->route, OBCM_SPACE_ADAPTER, st, scap + OBCM_PORTCAP_CS19, OBCM_PORT_CS19_START_ASYM,
			    OBCM_PORT_CS19_START_ASYM);
	if (!rc)
		rc = poll_cfg(p, sr->route, OBCM_SPACE_ADAPTER, st, scap + OBCM_PORTCAP_CS19, OBCM_PORT_CS19_START_ASYM, 0,
			      OBCM_ASYM_POLL_US, OBCM_ASYM_POLL_TRIES);
	if (!rc)
		rc = poll_cfg(p, sr->route, OBCM_SPACE_ADAPTER, st, scap + OBCM_PORTCAP_CS18, OBCM_PORT_CS18_TIP, 0,
			      OBCM_ASYM_POLL_US, OBCM_ASYM_POLL_TRIES);
	if (rc)
		return rc;
	rc = poll_cfg(p, pr->route, OBCM_SPACE_ADAPTER, dfp, dcap + OBCM_LANE_CS_1, 0x3f00000u, 0x200000u,
		      OBCM_ASYM_POLL_US, OBCM_ASYM_POLL_TRIES);
	if (!rc)
		rc = poll_cfg(p, c->route, OBCM_SPACE_ADAPTER, ufp, ucap + OBCM_LANE_CS_1, 0x3f00000u, 0x200000u,
			      OBCM_ASYM_POLL_US, OBCM_ASYM_POLL_TRIES);
	if (rc == TB_ERR_TIMEOUT)
		return OBCM_POL_ERR_WIDTH;
	if (rc)
		return rc;
	c->ad[ufp].last_width = OBCM_LANE_WIDTH_DUAL;
	pr->ad[dfp].last_width = OBCM_LANE_WIDTH_DUAL;
	return TB_OK;
}

int obcm_policy_asym_set(struct obcm_policy *p, unsigned idx, unsigned mode)
{
	struct obcm_router *r = rtr(p, idx);
	unsigned cur;
	int rc = TB_OK;

	if (!r || r->is_host || r->parent >= OBCM_ENUM_MAX_ROUTERS || !p->e->rt[r->parent].used || mode > OBCM_ASYM_TX3)
		return TB_ERR_INVAL;
	cur = p->asym_mode[idx];
	if (cur == mode)
		return TB_OK;
	if (mode != OBCM_ASYM_SYM && !obcm_policy_asym_capable(p, idx))
		return OBCM_POL_ERR_UNSUP;
	if (p->busy)                                       /* "wait for an in-progress transition": single caller here, so refuse */
		return OBCM_POL_ERR_BUSY;
	p->busy = 1;
	/* step 0: raise the CLx objection (setCLxObjection(1, ufp, dfp), INFERRED to put the mask on both switches) and
	 * apply it, so the lanes leave CL1 / CL2 before the CL0 polls. */
	set_objection_pair(p, idx, OBCM_CLX_ALL);
	(void)obcm_policy_clx_update(p, 1);
	if (cur != OBCM_ASYM_SYM) {
		rc = asym_down(p, idx, cur);
		if (!rc)
			p->asym_mode[idx] = OBCM_ASYM_SYM;
	}
	if (!rc && mode != OBCM_ASYM_SYM) {
		rc = asym_up(p, idx, mode);
		if (!rc)
			p->asym_mode[idx] = (uint8_t)mode;
	}
	/* the objection is lifted afterwards (INFERRED: nothing in the sequence keeps it) and CLx comes back by policy */
	set_objection_pair(p, idx, 0);
	(void)obcm_policy_clx_update(p, 1);
	p->busy = 0;
	if (!rc)
		p->asym_done++;
	return rc;
}

/* configureLinkMode. Which counter decides a downgrade is INFERRED (the one of the
 * current mode's direction). */
int obcm_policy_asym_evaluate(struct obcm_policy *p, unsigned idx)
{
	uint32_t thr = p->opt.asym_threshold_100mbps * 100u, hw, mx;
	unsigned cur;

	if (p->opt.no_asym || !rtr(p, idx) || p->e->rt[idx].is_host)
		return TB_OK;
	cur = p->asym_mode[idx];
	if (cur == OBCM_ASYM_SYM) {
		if (!obcm_policy_asym_capable(p, idx))
			return TB_OK;
		hw = obcm_policy_hw_bw(p, idx, &mx);
		if (hw >= mx)
			return TB_OK;
		if (p->req_ufp[idx] > thr)
			return obcm_policy_asym_set(p, idx, OBCM_ASYM_TX3);
		if (p->req_dfp[idx] > thr)
			return obcm_policy_asym_set(p, idx, OBCM_ASYM_RX3);
		return TB_OK;
	}
	if ((cur == OBCM_ASYM_TX3 ? p->req_ufp[idx] : p->req_dfp[idx]) <= thr)
		return obcm_policy_asym_set(p, idx, OBCM_ASYM_SYM);
	return TB_OK;
}

/* allocateBandwidth / deallocateBandwidth (counters only, no config write
 * (PROVEN); the link mode is then re-evaluated. */
int obcm_policy_bw_change(struct obcm_policy *p, unsigned idx, int dir, int32_t delta_mbps)
{
	unsigned i = idx, hops = 0;
	int first = TB_OK, rc;

	if (!rtr(p, idx) || p->e->rt[idx].is_host)
		return TB_ERR_INVAL;
	while (i < OBCM_ENUM_MAX_ROUTERS && p->e->rt[i].used && !p->e->rt[i].is_host && hops++ < OBCM_ENUM_MAX_ROUTERS) {
		uint32_t *c = dir ? &p->req_dfp[i] : &p->req_ufp[i];

		if (delta_mbps < 0 && *c < (uint32_t)-delta_mbps)
			*c = 0;
		else
			*c = (uint32_t)((int64_t)*c + delta_mbps);
		i = p->e->rt[i].parent;
	}
	i = idx;
	hops = 0;
	while (i < OBCM_ENUM_MAX_ROUTERS && p->e->rt[i].used && !p->e->rt[i].is_host && hops++ < OBCM_ENUM_MAX_ROUTERS) {
		rc = obcm_policy_asym_evaluate(p, i);
		if (rc && first == TB_OK)
			first = rc;
		i = p->e->rt[i].parent;
	}
	return first;
}

/* ---- cable word hook ---- */

int obcm_policy_cable_update(struct obcm_policy *p, const struct cable_state *cs, int *wrote)
{
	struct obcm_router *h = &p->e->rt[0];
	uint32_t word, cur = 0;
	enum cable_write_action act;
	unsigned off;
	int rc, have = 0;

	if (wrote)
		*wrote = 0;
	p->cable_asym = (uint8_t)(cs->connected && cs->asymmetric);
	if (!p->opt.cable_word_enable || !h->used)
		return TB_OK;                              /* the word is a branch decided by hardware testing: default no write */
	word = cable_word_build(cs, p->opt.cable_cfg);
	if (!h->vse_cap) {
		uint32_t v;
		unsigned n, ptr;

		rc = rd(p, 0, OBCM_SPACE_ROUTER, 0, OBCM_ROUTER_CS_1, &v);
		if (rc)
			return rc;
		ptr = v & OBCM_CAP_NEXT_MASK;
		for (n = 0; ptr && n < OBCM_CAP_CHAIN_MAX; n++) {      /* mask 0xffff00 value 0x500: id 5, vsec id 0 */
			rc = rd(p, 0, OBCM_SPACE_ROUTER, 0, ptr, &v);
			if (rc)
				return rc;
			if ((v & 0xffff00u) == ((uint32_t)OBCM_CAPID_VSE << OBCM_CAP_ID_SHIFT)) {
				h->vse_cap = (uint8_t)ptr;
				break;
			}
			ptr = v & OBCM_CAP_NEXT_MASK;
		}
	}
	if (!h->vse_cap)
		return TB_OK;
	off = (unsigned)h->vse_cap + 1u;                   /* VSE + 1 only; VSE + 0x15 is never written */
	if (!(p->opt.cable_cfg & CW_CFG_SKIP_WRITE)) {
		rc = rd(p, 0, OBCM_SPACE_ROUTER, 0, off, &cur);
		have = rc == TB_OK;
	}
	act = cable_word_plan(word, p->opt.cable_cfg, have, cur);
	if (act != CW_ACT_WRITE)
		return TB_OK;
	rc = wr(p, 0, OBCM_SPACE_ROUTER, 0, off, word);
	if (!rc && wrote)
		*wrote = 1;
	return rc;
}

/* ---- DP bandwidth allocation, CM side ---- */

static uint32_t gran_mbps(unsigned code)
{
	return code == 0 ? 250u : code == 1 ? 500u : code == 2 ? 1000u : 0u;
}

static uint32_t est_units(const struct obcm_dpbw_params *par, uint32_t avail)
{
	uint32_t g = gran_mbps(par->gran_code), u = g ? avail / g : 0;

	return u > 255u ? 255u : u;                        /* the field is 8 bits wide */
}

static int dp_write_est(struct obcm_policy *p, struct obcm_dpbw *d)
{
	struct obcm_router *r = &p->e->rt[d->par.router];

	d->est_units = est_units(&d->par, d->par.avail_mbps);
	return modify(p, r->route, OBCM_SPACE_ADAPTER, d->par.adapter, d->par.base + OBCM_DPREG_CS_2,
		      OBCM_DPCS2_GRAN_MASK | OBCM_DPCS2_EST_MASK,
		      (d->par.gran_code << OBCM_DPCS2_GRAN_SHIFT) | (d->est_units << OBCM_DPCS2_EST_SHIFT));
}

int obcm_policy_dpbw_open(struct obcm_policy *p, const struct obcm_dpbw_params *par, unsigned *id)
{
	struct obcm_router *r;
	struct obcm_dpbw *d = NULL;
	uint32_t lc, rc_;
	unsigned i, base;
	int rc;

	if (!par || !id || !(r = rtr(p, par->router)) || !rtr(p, par->dev_router) || p->e->rt[par->dev_router].is_host ||
	    par->adapter == 0 || par->adapter >= OBCM_ENUM_MAX_ADAPTERS || par->gran_code > 2 || par->cm_id > 0xf ||
	    par->max_rate > 7 || par->max_lanes > 7)
		return TB_ERR_INVAL;
	for (i = 0; i < OBCM_DPBW_MAX; i++)
		if (!p->dp[i].used) {
			d = &p->dp[i];
			break;
		}
	if (!d)
		return TB_ERR_NOMEM;
	base = par->base;
	/* 1-2: both DP caps must advertise BW allocation mode, else skip (nothing written) */
	rc = rd(p, r->route, OBCM_SPACE_ADAPTER, par->adapter, base + OBCM_DPREG_LOCAL_CAP, &lc);
	if (rc)
		return rc;
	rc = rd(p, r->route, OBCM_SPACE_ADAPTER, par->adapter, base + OBCM_DPREG_REMOTE_CAP, &rc_);
	if (rc)
		return rc;
	if (!(lc & OBCM_DPCAP_BW_MODE) || !(rc_ & OBCM_DPCAP_BW_MODE))
		return OBCM_POL_ERR_UNSUP;
	memset(d, 0, sizeof(*d));
	d->used = 1;
	d->par = *par;
	/* 3: CM_ID and CMMS */
	rc = modify(p, r->route, OBCM_SPACE_ADAPTER, par->adapter, base + OBCM_DPREG_CS_2,
		    OBCM_DPCS2_CM_ID_MASK | OBCM_DPCS2_CMMS, (par->cm_id << OBCM_DPCS2_CM_ID_SHIFT) | OBCM_DPCS2_CMMS);
	/* 4: group id evaluated: unchanged (rule UNKNOWN). 5: NRD max link rate / lane count */
	if (!rc)
		rc = modify(p, r->route, OBCM_SPACE_ADAPTER, par->adapter, base + OBCM_DPREG_CS_2,
			    OBCM_DPCS2_NRD_MLR_MASK | OBCM_DPCS2_NRD_MLC_MASK,
			    (par->max_rate << OBCM_DPCS2_NRD_MLR_SHIFT) | par->max_lanes);
	/* 6: granularity + estimated BW */
	if (!rc)
		rc = dp_write_est(p, d);
	/* 7: clear DP_STATUS allocated BW and the CM Ack */
	if (!rc)
		rc = modify(p, r->route, OBCM_SPACE_ADAPTER, par->adapter, base + OBCM_DPREG_STATUS, OBCM_DP_STATUS_ALLOC_MASK, 0);
	if (!rc)
		rc = modify(p, r->route, OBCM_SPACE_ADAPTER, par->adapter, base + OBCM_DPREG_CS_2, OBCM_DPCS2_CA, 0);
	if (rc) {
		d->used = 0;
		return rc;
	}
	d->open = 1;
	*id = (unsigned)(d - p->dp);
	return TB_OK;
}

int obcm_policy_dpbw_estimate(struct obcm_policy *p, unsigned id, uint32_t avail_mbps)
{
	struct obcm_dpbw *d;

	if (id >= OBCM_DPBW_MAX || !p->dp[id].open)
		return TB_ERR_INVAL;
	d = &p->dp[id];
	d->par.avail_mbps = avail_mbps;
	return dp_write_est(p, d);
}

int obcm_policy_dpbw_service(struct obcm_policy *p, unsigned id)
{
	struct obcm_dpbw *d;
	struct obcm_router *r;
	uint32_t cs8, cs2, req;
	unsigned a, base;
	int rc, grant, ctl;
	int32_t delta;

	if (id >= OBCM_DPBW_MAX || !p->dp[id].open)
		return TB_ERR_INVAL;
	d = &p->dp[id];
	r = &p->e->rt[d->par.router];
	a = d->par.adapter;
	base = d->par.base;
	rc = rd(p, r->route, OBCM_SPACE_ADAPTER, a, base + OBCM_DPREG_CS_8, &cs8);
	if (rc)
		return rc;
	if (!(cs8 & OBCM_DPCS8_DR))
		return TB_OK;                              /* spurious event: nothing pending */
	d->requests++;
	req = cs8 & OBCM_DPCS8_REQ_MASK;
	rc = rd(p, r->route, OBCM_SPACE_ADAPTER, a, base + OBCM_DPREG_CS_2, &cs2);
	if (rc)
		return rc;
	if (cs2 & OBCM_DPCS2_CA) {                         /* "CM Ack is already set! Applying workaround": clear before the ack */
		d->workaround++;
		rc = modify(p, r->route, OBCM_SPACE_ADAPTER, a, base + OBCM_DPREG_CS_2, OBCM_DPCS2_CA, 0);
		if (rc)
			return rc;
	}
	grant = req <= d->est_units;
	if (grant)
		rc = modify(p, r->route, OBCM_SPACE_ADAPTER, a, base + OBCM_DPREG_STATUS, OBCM_DP_STATUS_ALLOC_MASK,
			    req << OBCM_DP_STATUS_ALLOC_SHIFT);
	if (!rc)
		rc = modify(p, r->route, OBCM_SPACE_ADAPTER, a, base + OBCM_DPREG_CS_2, OBCM_DPCS2_CA, OBCM_DPCS2_CA);
	if (rc)
		return rc;
	/* wait for the DPTX to drop its request (macOS: up to 10 s); event alternative UNKNOWN; this happens only
	 * per request, never in steady state */
	ctl = poll_cfg(p, r->route, OBCM_SPACE_ADAPTER, a, base + OBCM_DPREG_CS_8, OBCM_DPCS8_DR, 0,
		       OBCM_DPBW_ACK_POLL_US, OBCM_DPBW_ACK_POLL_TRIES);
	rc = modify(p, r->route, OBCM_SPACE_ADAPTER, a, base + OBCM_DPREG_CS_2, OBCM_DPCS2_CA, 0);   /* ClearDpBwCMAck */
	if (rc)
		return rc;
	if (ctl)
		return ctl;
	if (!grant) {
		d->denied++;
		return TB_OK;
	}
	d->granted++;
	delta = ((int32_t)req - (int32_t)d->alloc_units) * (int32_t)gran_mbps(d->par.gran_code);
	d->alloc_units = req;
	if (delta)
		return obcm_policy_bw_change(p, d->par.dev_router, 0, delta);
	return TB_OK;
}

int obcm_policy_dpbw_close(struct obcm_policy *p, unsigned id)
{
	struct obcm_dpbw *d;
	int rc = TB_OK;

	if (id >= OBCM_DPBW_MAX || !p->dp[id].used)
		return TB_ERR_INVAL;
	d = &p->dp[id];
	if (d->alloc_units && rtr(p, d->par.dev_router))
		rc = obcm_policy_bw_change(p, d->par.dev_router, 0,
					   -(int32_t)(d->alloc_units * gran_mbps(d->par.gran_code)));
	memset(d, 0, sizeof(*d));
	return rc;
}
