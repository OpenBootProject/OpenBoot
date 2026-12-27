/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obtb_rc: step RC of the PCIe tunnel (P2c plan 5.7): the root complex of the port (apciec1 for port 2, apciec2 for port 3) from the guest, after the CM path (core/obtb_pcie.c).
 * The sequence is the `tb pcie` of the monitor that passed on the M5 (openboot/src/soc/t6050/tbmon_w.c cmd_pcie, F4 of the plan), with the three
 * pieces only EL2 may do moved to hypercalls: the PCIe gate and the MSI side (TB_RC) and the DART (TB_DART). Every page-0 access of the root goes
 * through the stage-2 trap of EL2 (tbsvc_rc_el2.c), which judges it with the allowlist tbp0_check; this code makes only accesses of that list.
 * Order of up:
 *   1 TB_RC PCIE on (gate; needs ACIO on)     2 TB_DART INSTALL (every stream held by the guest table before any page-0 enable write)
 *   3 page-0 tunables (ADT apcie-config-tunables), 0x814 |= 1 (PERST off), 0x800 |= 1, wait 0x804 b0 (100 ms), 0x800 &= ~0x100
 *   4 root-port tunables (ADT atc-apcie-rc-tunables, ECAM 0:0:0), 0x100 = 0x10c = 0x80a8d000, root port bus numbers 0/1/0x80
 *   5 0x1088 = 0, wait 0x108c b0 clear (100 ms), LTSSM 0x80 |= 1, wait link (INTSTAT b12 or LINKSTS 0x208 b0, 1 s)
 *   6 TB_RC MSI on (EL2: i2a, MSIADDR, table, MSICFG)   7 read the ID of 1:0:0 (ceiling 1 s)
 * Down (undoes what up did, in the reverse order, tolerant of a partial up): MSI clear, then the `tb off` root port sequence (0x108 = 0x4000,
 * LTSSM off, 0x108 / 0x100 = all ones, 0x1088 |= 1, PERST, port enable off), TB_DART REMOVE, TB_RC PCIE off.
 * Pure logic over an ops table; the waits poll with a ceiling that is a failure bound. Host-tested by tests/tb_host/test_obtb_rc.c. */
#ifndef OBTB_RC_H
#define OBTB_RC_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OBTB_RC_OK 0
#define OBTB_RC_E_ARG (-1)    /* a tunable record the allowlist could not accept (size, 64-bit part, too many) */
#define OBTB_RC_E_GATE (-2)   /* TB_RC PCIE on */
#define OBTB_RC_E_DART (-3)   /* TB_DART INSTALL */
#define OBTB_RC_E_PORT (-4)   /* 0x804 bit 0 did not rise */
#define OBTB_RC_E_RESET (-5)  /* 0x108c bit 0 did not clear */
#define OBTB_RC_E_LINK (-6)   /* no link */
#define OBTB_RC_E_MSI (-7)    /* TB_RC MSI on */
#define OBTB_RC_E_ID (-8)     /* 1:0:0 never answered */
#define OBTB_RC_E_STATE (-9)  /* up called twice */

#define OBTB_RC_MAX_TUN 4u
#define OBTB_RC_PORT_US 100000u  /* 0x804 bit 0, 0x108c bit 0: the monitor's 100 ms */
#define OBTB_RC_LINK_US 1000000u /* kext ltssm-timeout 1000 ms */
#define OBTB_RC_ID_US 1000000u
#define OBTB_RC_POLL_US 100u     /* poll interval inside a ceiling */

/* page 0 offsets (tbp0 allowlist) */
#define OBTB_RC_P0_LTSSM 0x80u
#define OBTB_RC_P0_INTSTAT 0x100u
#define OBTB_RC_P0_INTSTAT_CLR 0x108u
#define OBTB_RC_P0_INTMASK_CLR 0x10cu
#define OBTB_RC_P0_LINKSTS 0x208u
#define OBTB_RC_P0_PORTEN 0x800u
#define OBTB_RC_P0_STATUS 0x804u
#define OBTB_RC_P0_PERST 0x814u
#define OBTB_RC_P0_RESET_A 0x1088u
#define OBTB_RC_P0_RESET_B 0x108cu
#define OBTB_RC_INT_VAL 0x80a8d000u
#define OBTB_RC_INT_LINK (1u << 12)
#define OBTB_RC_RP_BUSES 0x00800100u /* root port primary 0, secondary 1, subordinate 0x80 (ECAM 0:0:0 + 0x18) */
#define OBTB_RC_RP_BUSNUM 0x18u

struct obtb_rc_rec { uint32_t off, mask, value; }; /* ADT tunable record, size 4: v = (v & ~mask) | value */

struct obtb_rc_io {
	void *ctx;
	uint32_t (*p0_rd)(void *ctx, uint32_t off);        /* port-config page 0 (trapped by EL2) */
	void (*p0_wr)(void *ctx, uint32_t off, uint32_t v);
	uint32_t (*rp_rd)(void *ctx, uint32_t off);        /* root port config space, ECAM 0:0:0 */
	void (*rp_wr)(void *ctx, uint32_t off, uint32_t v);
	uint32_t (*cfg_id)(void *ctx, unsigned bus, unsigned dev); /* config dword 0 of bus:dev:0 through the ECAM */
	int (*el2_rc)(void *ctx, unsigned op, unsigned arg);       /* TB_RC; 0 or non-zero (the glue logs the EL2 status) */
	int (*el2_dart)(void *ctx, unsigned op);                   /* TB_DART INSTALL / REMOVE */
	uint64_t (*now_us)(void *ctx);
	void (*pause_us)(void *ctx, uint32_t us);
	void (*log)(void *ctx, const char *fmt, ...);
};

struct obtb_rc {
	const struct obtb_rc_io *io;
	struct obtb_rc_rec cfg[OBTB_RC_MAX_TUN], rp[OBTB_RC_MAX_TUN];
	unsigned ncfg, nrp;
	int gate, dart, port, msi; /* what up has done and down owes */
	uint32_t id10;             /* config dword 0 of 1:0:0 */
	uint32_t link_us, id_us;   /* time to link / to the first answer of 1:0:0 */
};

/* Parse ADT tunable records (24 bytes each: u32 offset, u32 size = 4, u64 mask, u64 value; both 64-bit values must fit 32 bits). 0 or OBTB_RC_E_ARG. */
int obtb_rc_parse_tunables(const uint8_t *b, uint32_t len, struct obtb_rc_rec *out, unsigned max, unsigned *n);
void obtb_rc_init(struct obtb_rc *rc, const struct obtb_rc_io *io);
/* init of an object that was used before (or is zeroed): OBTB_RC_E_STATE, nothing changed, while down still owes something. A forgotten root complex stays
 * powered at EL2, which then refuses RELEASE_PORT (order) and every later bring-up of the port. */
int obtb_rc_renew(struct obtb_rc *rc, const struct obtb_rc_io *io);
/* 0, or OBTB_RC_E_*: the state that was reached stays recorded, obtb_rc_down undoes it. Logs "TBV RC PASS" / "TBV RC FAIL stage=...". */
int obtb_rc_up(struct obtb_rc *rc);
/* Always runs every step it owes; returns the first failure of a hypercall (0 if none). Logs "TBV RC DOWN ...". */
int obtb_rc_down(struct obtb_rc *rc);

#ifdef __cplusplus
}
#endif
#endif
