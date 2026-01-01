// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The ADT inputs of the T6050 apcie bring-up (plan WU5-13). Reader and default of each property are PROVEN by the macOS kexts; the
 * addresses below are the readers' code ranges (PCIE and EPCIE as named in the plan WU5-13 facts). The macOS defaults
 * (4, 0, 100) are the only numeric literals; no M5 value is hard-coded. */
#include "apcie_t6050_params.h"

static bool has(const struct apcie_prop_ops *o, const char *node, const char *name)
{
    u32 len = 0;
    return o->getprop(o->ctx, node, name, &len) != NULL;
}

static u32 rd32(const u8 *b) { return (u32)b[0] | (u32)b[1] << 8 | (u32)b[2] << 16 | (u32)b[3] << 24; }

/* u32 property: absent -> *set = false and *v = def; length != 4 (or < 4 when `first`) -> -2 */
static int get32(const struct apcie_prop_ops *o, const char *node, const char *name, u32 def, bool first, u32 *v, bool *set)
{
    u32 len = 0;
    const u8 *b = o->getprop(o->ctx, node, name, &len);
    if (set) *set = b != NULL;
    if (!b) { *v = def; return 0; }
    if (first ? len < 4 : len != 4) return -2;
    *v = rd32(b);
    return 0;
}

static int getfn(const struct apcie_prop_ops *o, const char *node, const char *name, u32 want, struct apcie_fn_rec *r)
{
    u32 len = 0;
    const u8 *b = o->getprop(o->ctx, node, name, &len);
    if (!b) return 0;
    if (len != want) return -4;
    r->present = true;
    r->len = len;
    for (u32 i = 0; i < len / 4; i++) r->w[i] = rd32(b + 4 * i);
    return 0;
}

static int read_all(const struct apcie_prop_ops *o, struct apcie_t6050_params *p)
{
    const char *rc = APCIE_NODE_RC, *pt = APCIE_NODE_PORT0;
    int r;
    u32 len = 0;
    const u8 *b;

    if (!has(o, rc, "name")) return -1; /* every ADT node has "name"; the callback cannot tell a missing node otherwise */
    p->ge_present = !has(o, rc, "ge-harvested");                                                 /* PCIE 0x8530-0x854c: presence only */
    if ((r = get32(o, rc, "ge-lane-width", 4, false, &p->ge_lane_width, NULL))) return r;       /* PCIE 0x8550-0x8570, default 4 */
    if ((r = get32(o, rc, "lane-cfg", 0, false, &p->lane_cfg, NULL))) return r;                 /* PCIE 0x1437c-0x143d4, default 0 */
    if ((r = get32(o, rc, "ltssm-timeout", 100, false, &p->ltssm_timeout_ms, NULL))) return r;  /* EPCIE 0x14140-0x14164, default 100 */
    p->early_ep_perst_ctrl = has(o, rc, "early-end-point-perst-ctrl");                           /* EPCIE 0x141a4-0x141cc: presence only */

    b = o->getprop(o->ctx, rc, "clock-gates", &len);
    if (b) {
        if (len % 4 || len / 4 > APCIE_MAX_GATES) return -3;
        p->n_gates = len / 4;
        for (u32 i = 0; i < p->n_gates; i++) p->gates[i] = rd32(b + 4 * i);
    }
    /* MSI numbers (recon-unk-R5-Q5 2.1): the kext copies them with copyDTProperty and has no default we proved: absent stays flagged */
    if ((r = get32(o, rc, "#msi-vectors", 0, false, &p->msi_vectors, &p->msi_vectors_set))) return r;
    if ((r = get32(o, rc, "msi-vector-offset", 0, false, &p->msi_vector_offset, &p->msi_vector_offset_set))) return r;
    b = o->getprop(o->ctx, rc, "msi-address", &len);
    if (b) {
        if (len != 8) return -5;
        p->msi_address = (u64)rd32(b) | (u64)rd32(b + 4) << 32;
        p->msi_address_set = true;
    }

    if ((r = get32(o, pt, "t-refclk-to-perst", 0, false, &p->t_refclk_to_perst_us, NULL))) return r; /* EPCIE 0x24294-0x242b0, us */
    if ((r = get32(o, pt, "perst-to-config", 0, true, &p->perst_to_config_ms, NULL))) return r;      /* EPCIE 0x2434c-0x24354, ms */
    p->disable_perst_to_config = has(o, pt, "disable-perst-to-config");
    if ((r = get32(o, pt, "clkreq-wait-time", 0, false, &p->clkreq_wait_ms, NULL))) return r;        /* EPCIE 0x24724-0x2473c */
    p->appclk_auto_dis = has(o, pt, "appclk-auto-dis");                                              /* PCIE 0x19bc4-0x19c18 */
    p->enable_ptm = has(o, pt, "enable-ptm");
    if ((r = get32(o, pt, "maximum-link-speed", 0, false, &p->max_link_speed, NULL))) return r;      /* EPCIE 0x243c0-0x243f4 */
    if ((r = get32(o, pt, "#msi-vectors", 0, false, &p->port_msi_vectors, &p->port_msi_vectors_set))) return r;
    if ((r = get32(o, pt, "msi-vector-base", 0, false, &p->port_msi_base, &p->port_msi_base_set))) return r;
    if ((r = getfn(o, pt, "function-perst", 16, &p->fn_perst))) return r;
    if ((r = getfn(o, pt, "function-reset", 16, &p->fn_reset))) return r;
    if ((r = getfn(o, pt, "function-dart_force_active", 8, &p->fn_dart_force_active))) return r;
    return 0;
}

int apcie_t6050_params_read(const struct apcie_prop_ops *ops, struct apcie_t6050_params *p)
{
    u8 *z = (u8 *)p;
    for (u32 i = 0; i < sizeof(*p); i++) z[i] = 0;
    int r = read_all(ops, p);
    if (r)
        for (u32 i = 0; i < sizeof(*p); i++) z[i] = 0;
    return r;
}
