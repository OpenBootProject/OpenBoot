/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbcore_ops.h: the only way tbcore touches the world (platform ops table).
 * No globals: every tbcore object keeps a `const struct tb_ops *` plus an opaque ctx.
 * The same core runs in the Windows KMDF driver, in EL2 and in host tests.
 *
 * PERFORMANCE RULE: the TB stack must not cost system performance.
 * No steady-state polling: work is driven by an interrupt, a mailbox message or a
 * hot-plug event. `poll` is allowed only inside one bring-up or teardown step, always
 * bounded by a timeout, and each use names the event that is its alternative.
 * No reserved cores, no RAM beyond small DART pools, no trap on a hot data path.
 */
#ifndef TBCORE_OPS_H
#define TBCORE_OPS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Result codes of tbcore calls. */
enum {
	TB_OK = 0,
	TB_ERR_TIMEOUT = -1,
	TB_ERR_NOMEM = -2,
	TB_ERR_INVAL = -3
};

struct tb_ops {
	void *ctx; /* opaque, handed back to every op */

	uint32_t (*read32)(void *ctx, uint64_t addr);
	void (*write32)(void *ctx, uint64_t addr, uint32_t val);

	/* Bounded wait: re-read `addr` until (value & mask) == want or timeout_us expires.
	 * Returns TB_OK or TB_ERR_TIMEOUT. Bring-up / teardown steps only (see rule above). */
	int (*poll32)(void *ctx, uint64_t addr, uint32_t mask, uint32_t want, uint32_t timeout_us);

	void (*delay_us)(void *ctx, uint32_t us); /* short hardware settle delay, not a wait for events */

	void *(*alloc)(void *ctx, size_t size); /* small objects only; NULL on failure */
	void (*free)(void *ctx, void *p);

	void (*log)(void *ctx, int level, const char *fmt, ...);

	/* Added by pmgr_ps (backward compatible: appended last, may be NULL for users that do not
	 * need it). Write a 32-bit value to an SMC key (fourcc packed big-endian, e.g. 'pmVC'
	 * = 0x706d5643). Used only for the VDD_CIO rail toggle at bring-up / teardown of a
	 * USB_AON domain; never called in steady state.
	 * Returns TB_OK or a negative TB_ERR_*. */
	int (*smc_write32)(void *ctx, uint32_t key, uint32_t val);
};

#ifdef __cplusplus
}
#endif

#endif /* TBCORE_OPS_H */
