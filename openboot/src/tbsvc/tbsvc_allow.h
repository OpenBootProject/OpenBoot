/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbsvc_allow.h: allow-list tables and the pure check of the EL2 Thunderbolt service.
 * Pure logic: no MMIO, no timers, no globals besides the const tables of the SoC (under openboot/src/soc/<soc>/, edited by hand).
 * Port numbers are the HVC numbers 1..3; port 1 is the debug link and every window of it is a hard deny for the guest and
 * for EL2 alike.
 */
#ifndef TBSVC_ALLOW_H
#define TBSVC_ALLOW_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TBSVC_NPORTS 3 /* HVC ports 1..3 (ADT index + 1); the state array is indexed by port, slot 0 unused */
#define TBSVC_PORT_DEBUG 1

/* Result codes, returned in x0 of the HVC as a signed 64-bit value. -1 equals the PSCI NOT_SUPPORTED
 * the other OpenBoot calls answer. */
#define TBSVC_OK 0
#define TBSVC_E_NOSYS (-1)    /* call known, no handler registered / switch off */
#define TBSVC_E_INVAL (-2)    /* malformed argument, unknown port or op */
#define TBSVC_E_PORT1 (-3)    /* port 1 (debug link) refused */
#define TBSVC_E_DENIED (-4)   /* on the deny list, wrong owner, or an allow-list entry that is held */
#define TBSVC_E_PRECOND (-5)  /* the window exists, its power / sequence precondition is not met */
#define TBSVC_E_NOWINDOW (-6) /* no allow-list window contains the access (default deny) */
/* TB_PWR (tbsvc_pwr.h): one positive status and three more errors */
#define TBSVC_PENDING 1       /* accepted, not finished: call SETTLE / EDGE_STATUS again (TB_PWR only) */
#define TBSVC_E_BUSY (-7)     /* lock held by another vCPU, or the reconfig register busy before the write: nothing done */
#define TBSVC_E_TIMEOUT (-8)  /* a ceiling passed; the requested state is kept and the next call goes on */
#define TBSVC_E_HW (-9)       /* untrusted PS word, LSTX pin locked or not in the expected function, or port not available */
#define TBSVC_E_NODATA (-10)  /* HPM_GET: no snapshot word for the port (the pre-launch read failed or never ran) */

/* Per-port state bits reported by the owner of each domain (the handler of TB_PWR / TB_DART / TB_RC). The names are
 * INFERRED labels for the power / sequence preconditions. */
#define TBSVC_PRE_ATC_PS (1u << 0)  /* the ATC power domains (USB_AON, PHYMXWRAP ...) are on */
#define TBSVC_PRE_CIO_PS (1u << 1)  /* the four ATCn_CIO gates are on (PS words of the real PMGR records) */
#define TBSVC_PRE_PHY_UP (1u << 2)  /* aciophy_phy_powerup_rst done */
#define TBSVC_PRE_M3_UP (1u << 3)   /* the ACIO M3 runs (needed before a DART install) */
#define TBSVC_PRE_TUNNEL (1u << 4)  /* a tunnel is in use (dpin) */
#define TBSVC_PRE_RC_UP (1u << 5)   /* the apciec root complex is powered */
/* the monitor's DP video table (tbdp_allow_<soc>.c, TB_DP_VIDEO=1 only) */
#define TBSVC_PRE_DISPX0 (1u << 6)    /* DISPEXT0 SYS + FE PS ACTUAL 0xf and CPU ACTUAL 0x4 or 0xf, read in this stage */
#define TBSVC_PRE_DCPX0_RUN (1u << 7) /* dcpext0 ASC CPU_CONTROL bit 4 (RUN) read 1, after DISPX0 */
#define TBSVC_PRE_DART_UP (1u << 8)   /* TB_DART INSTALL finished and audited: dart-apciec1 holds the guest table, every other SID is closed */

#define TBSVC_ACC_R 1u
#define TBSVC_ACC_W 2u

enum tbsvc_owner { TBSVC_OWN_GUEST = 0, TBSVC_OWN_EL2 = 1, TBSVC_OWN_DENY = 2 };
enum tbsvc_who { TBSVC_WHO_GUEST = 0, TBSVC_WHO_EL2 = 1 };

struct tbsvc_win {
	uint64_t base, size;
	uint8_t port;   /* 1..3 */
	uint8_t owner;  /* enum tbsvc_owner */
	uint16_t pre_r; /* TBSVC_PRE_* needed for a read */
	uint16_t pre_w; /* and for a write */
	const char *name;
};

struct tbsvc_sub { /* a range inside a window that is never accessed */
	uint64_t base, size;
	uint8_t port;
	uint8_t acc; /* TBSVC_ACC_* bits that are denied */
	const char *name;
};

struct tbsvc_hpm4cc {
	uint32_t fourcc; /* big-endian packing, e.g. 'SSPS' = 0x53535053 */
	uint8_t port;    /* 0 = ports 2 and 3 */
	uint8_t enabled; /* 0: held until reviewed */
	const char *name;
};

struct tbsvc_tabs {
	const struct tbsvc_win *win;
	unsigned nwin;
	const struct tbsvc_sub *sub;
	unsigned nsub;
	const struct tbsvc_hpm4cc *hpm;
	unsigned nhpm;
};

/* the tables of the SoC (under openboot/src/soc/<soc>/) */
extern const struct tbsvc_win tbsvc_win_tab[];
extern const struct tbsvc_sub tbsvc_sub_tab[];
extern const struct tbsvc_hpm4cc tbsvc_hpm4cc_tab[];
extern const struct tbsvc_tabs tbsvc_tabs_default;

const struct tbsvc_tabs *tbsvc_default_tabs(void);

/* Check an access [pa, pa+len) by `who`. `state[p]` (p = 0..TBSVC_NPORTS) are the TBSVC_PRE_* bits per port.
 * Order: (1) any overlap with a window of port 1 / an owner-deny window -> E_PORT1; (2) overlap with a never-accessed
 * sub-range -> E_DENIED; (3) the range must lie inside one window, else E_NOWINDOW (default deny); (4) a guest may not
 * touch an EL2-owned window -> E_DENIED; (5) every window the range overlaps must have its precondition met in its
 * port's state -> E_PRECOND (the union is conservative where ADT rows overlap, e.g. atc-phy rows 2 / 3). len == 0 or a
 * wrapping range -> E_INVAL. `hit` (may be NULL) receives the containing window on TBSVC_OK / E_PRECOND. */
int tbsvc_allow_check(const struct tbsvc_tabs *t, const uint16_t *state, unsigned who, uint64_t pa, uint64_t len,
		      unsigned acc, const struct tbsvc_win **hit);

/* HPM_CMD 4CC check: E_PORT1 for port 1, E_INVAL for a port outside 2..3, E_DENIED when the 4CC is not listed or is held. */
int tbsvc_hpm_cmd_check(const struct tbsvc_tabs *t, unsigned port, uint32_t fourcc);

/* port argument check shared by every call: 2..3 -> TBSVC_OK, 1 -> E_PORT1, anything else -> E_INVAL. */
int tbsvc_port_check(uint64_t port);

#ifdef __cplusplus
}
#endif

#endif /* TBSVC_ALLOW_H */
