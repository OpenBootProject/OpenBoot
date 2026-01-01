/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Every ADT input of the T6050 apcie bring-up (stream D, plan WU5-13), read once from apcie0 and its child pci-bridge0 into a struct
 * with the kext's default for an absent property and a presence flag where the kext tests presence only. Pure: the property source is
 * a callback (host tests use a table; firmware binds it to the ADT in apcie_t6050_params_adt.c, linked where WU5-2/WU5-6 need it).
 * No stage hard-codes an M5 value; the M5 values live in the test fixtures only.
 *
 * Label key. Each property's reader and default are PROVEN by the kext (address ranges in apcie_t6050_params.c). A property whose
 * absent-value is not proven by any kext code (the MSI numbers) reads 0 when absent, and the caller must check the matching *_set flag
 * before using it: UNRESOLVED default. */
#ifndef APCIE_T6050_PARAMS_H
#define APCIE_T6050_PARAMS_H

#include "types.h"

#define APCIE_NODE_RC    "/arm-io/apcie0"
#define APCIE_NODE_PORT0 "/arm-io/apcie0/pci-bridge0"
#define APCIE_NODE_GPIO0 "/arm-io/gpio0" /* the fn_perst pin provider (recon R5-Q3 3.1: phandle 0x1cb, gpio,t8101) */
#define APCIE_MAX_GATES  32u

#define APCIE_TAG_GPIO 0x4750494fu /* the ADT bytes 'GPIO' 4f 49 50 47 as the record's little-endian word 1 */

struct apcie_prop_ops { /* returns the property bytes or NULL; *len is set when found (a present empty property: non-NULL, *len = 0) */
    const void *(*getprop)(void *ctx, const char *node_path, const char *name, u32 *len);
    void *ctx;
};

struct apcie_fn_rec { /* raw little-endian words of a function-* record */
    bool present;
    u32 len;
    u32 w[4];
};

struct apcie_t6050_params {
    /* apcie0 */
    bool ge_present; /* GE present = "ge-harvested" ABSENT */
    u32 ge_lane_width;
    u32 lane_cfg;
    u32 ltssm_timeout_ms;
    bool early_ep_perst_ctrl;
    u32 n_gates;
    u32 gates[APCIE_MAX_GATES];
    bool msi_vectors_set, msi_address_set, msi_vector_offset_set; /* the kext has no default for these: absent = UNRESOLVED */
    u32 msi_vectors;
    u64 msi_address;
    u32 msi_vector_offset;
    /* pci-bridge0 */
    u32 t_refclk_to_perst_us;
    u32 perst_to_config_ms;
    bool disable_perst_to_config;
    u32 clkreq_wait_ms;
    bool appclk_auto_dis;
    bool enable_ptm;
    u32 max_link_speed;
    bool port_msi_vectors_set, port_msi_base_set;
    u32 port_msi_vectors;
    u32 port_msi_base;
    struct apcie_fn_rec fn_perst, fn_reset, fn_dart_force_active;
};

/* 0, or a negative code with *p zeroed: -1 apcie0 missing (no "name" property), -2 a u32 property whose length is not 4 (perst-to-config: < 4), -3 clock-gates
 * length not a multiple of 4 or more than 32 entries, -4 a function record of the wrong length (16, 16, 8), -5 msi-address length != 8. */
int apcie_t6050_params_read(const struct apcie_prop_ops *ops, struct apcie_t6050_params *p);

/* Firmware only (apcie_t6050_params_adt.c): bind `ops` to the live ADT. */
void apcie_t6050_params_ops_adt(struct apcie_prop_ops *ops, const void *adt);

#endif
