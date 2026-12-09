// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* W3 part B2 (WIN-DP-IMPL.md "W3 plan v2"): the external displays of the full display path, the pure part. Children 1..4 of the adapter are displays 1..4 of the EL2 flip
 * service (dcpext0..3; display 0 is the internal panel and is never touched here). EL2 may set a mode itself right after the link is up (lab flag OB_DCPX_AUTOMODE); this
 * module decides from PROBE(d) answers (agx_dflip_xprobe) what the guest does about it:
 *  - connected = the display is LINKED, its mode is SET (w and h not 0) and the session is not dead. Anything else is disconnected (the link is released, the session died,
 *    or DISPLAY_EV showed a lower state). Display 0 never connects or disconnects here.
 *  - the mode offered to dxgkrnl is exactly the SET mode (the monitor's native one) and only when agx_xdisp_mode_ok accepts it; another mode leaves the child connected without a mode.
 *  - SET_MODE from the guest is asked for only when the display is LINKED, has no mode, the mode machine is IDLE or FAILED, once per LINKED edge; it has a failure ceiling
 *    of AGX_XDISP_SET_CEIL_US (not a delay: nothing waits, the end is seen in PROBE x4 / DISPLAY_EV).
 *  - the EDID of a child is built from the offered mode: one DTD, monitor name "OpenBoot DP", the project's manufacturer id "OBT" (as core/agx_disp.c), never Apple's.
 *  - the slot plan: slots 0..6 are primaries (zero copy), slot 7 is the home surface (the copy buffer, SHOW 0xff).
 *  - the VidPN: source s -> target s only.
 * No OS call, no global, no sleep: the time comes in as an argument; the glue (wddm/agx_wext.c, B4) owns the calls. Host test: tests/agxkmd_host/test_xdisp.c. */
#ifndef AGX_XDISP_H
#define AGX_XDISP_H

#include "agx.h"
#include "agx_dflip.h"
#include "agx_disp.h"

#define AGX_XDISP_N AGX_DFLIP_DISP_EXT_N       /* external displays 1..4 */
/* The mode is the monitor's, never ours: the guest asks EL2 for the native mode (SET_MODE w = h = 0, hz = the cap below) and EL2 picks it from the timing list the DCP read out of the
 * sink's EDID. Only what this driver cannot carry is refused: the refresh above the cap (one pipe; 5K120 needs the peer pipe, WIN-DP-PLAN W7 - lift the cap there), a surface bigger than the
 * flip service's 64 MiB slots, a refresh under 23.9 Hz. */
#define AGX_XDISP_NATIVE_HZ_CAP 60u            /* the refresh cap of the guest's own (default) SET_MODE request: the boot default stays the 60 Hz mode */
#define AGX_XDISP_HZ_MAX 120u                  /* the highest refresh a mode may have to be offered (a mode the sink lists: 5K at 120 Hz); the default request stays at the cap above */
#define AGX_XDISP_HZ_LIST_MAX 8u
#define AGX_XDISP_MODES_MAX 64u                /* entries of the DCP's timing list read with MODES */
#define AGX_XDISP_HZ_MIN_MILLI 23900u
#define AGX_XDISP_HZ_CAP_SLACK_MILLI 500u      /* 59.94 and 60.00 both pass a cap of 60 */
#define AGX_XDISP_DIM_MAX 8192u
#define AGX_XDISP_SURFACE_MAX (64ull << 20)    /* DCPF_MAX_PAGES (4096) x 16 KiB: one slot */
#define AGX_XDISP_SET_CEIL_US 2000000ull       /* a failure bound for a SET_MODE the guest asked for */
#define AGX_XDISP_EDID_BYTES 128u     /* the synthetic EDID: one block */
#define AGX_XDISP_EDID_MAX 1024u      /* the largest EDID the guest keeps and serves: 8 blocks (the real one from the DCP is 6) */
#define AGX_XDISP_PRIMARY_SLOTS 7u             /* slots 0..6 */

/* true for display 1..4 */
_Bool agx_xdisp_is_ext(uint32_t d);
/* hz in 16.16 (as MODES answers) or an integer: a mode this driver can carry (see AGX_XDISP_NATIVE_HZ_CAP) */
_Bool agx_xdisp_mode_ok_q16(uint32_t w, uint32_t h, uint32_t hz_q16);
_Bool agx_xdisp_mode_ok(uint32_t w, uint32_t h, uint32_t hz);

enum agx_xdisp_log {
    AGX_XDISP_LOG_NONE = 0,
    AGX_XDISP_LOG_CONNECT,       /* xdisp: d=n connect <w>x<h>@<hz> */
    AGX_XDISP_LOG_DISCONNECT,    /* xdisp: d=n disconnect (<why>) */
    AGX_XDISP_LOG_NOT_OFFERED,   /* xdisp: d=n mode <w>x<h>@<hz> not offered */
    AGX_XDISP_LOG_SET_START,     /* xdisp: d=n SET_MODE <w>x<h>@<hz> asked */
    AGX_XDISP_LOG_SET_FAIL,      /* xdisp: d=n SET_MODE failed (<why>) */
    AGX_XDISP_LOG_MODE_CHANGE,   /* xdisp: d=n mode <w>x<h>@<hz> gen <g> */
};
enum agx_xdisp_why {
    AGX_XDISP_WHY_NONE = 0,
    AGX_XDISP_WHY_LINK,          /* not LINKED any more */
    AGX_XDISP_WHY_DEAD,          /* the session died */
    AGX_XDISP_WHY_NO_ANSWER,     /* PROBE(d) was refused or absent */
    AGX_XDISP_WHY_STATE,         /* DISPLAY_EV: a state lower than before */
    AGX_XDISP_WHY_MODE_LOST,     /* the SET mode went away while LINKED */
    AGX_XDISP_WHY_REFUSED,       /* the SET_MODE call was refused (x0) */
    AGX_XDISP_WHY_MM_FAILED,     /* the mode machine ended FAILED */
    AGX_XDISP_WHY_CEILING,       /* no end within AGX_XDISP_SET_CEIL_US */
};

/* what one update asks the glue to do */
struct agx_xdisp_act {
    uint32_t d;
    _Bool connect;               /* the child became connected: DxgkCbIndicateChildStatus(connected), build the EDID */
    _Bool disconnect;            /* it became disconnected: stop the flip machine of d (agx_fflip_leave / to_boot), report the child gone; the home buffer stays (never freed while a DCP may scan it) */
    _Bool mode_changed;          /* connected with another SET mode (mode_gen moved): the flip machine of d is re-initialised, the child's mode list is re-read */
    _Bool set_mode;              /* call SET_MODE with set_w / set_h / set_hz, then report the answer with agx_xdisp_set_mode_result */
    uint32_t set_w, set_h, set_hz;
    enum agx_xdisp_log log;
    enum agx_xdisp_why why;
    uint32_t log_w, log_h, log_hz, log_gen;
};

struct agx_xdisp_child {
    _Bool connected;
    _Bool mode_offered;          /* connected and the SET mode is the one offered */
    uint32_t w, h, hz;           /* the SET mode (0 before) */
    uint32_t mode_gen;
    uint32_t state;              /* the last PROBE state (AGX_DFLIP_XS_*) */
    _Bool linked;                /* the last PROBE said LINKED */
    _Bool set_tried;             /* SET_MODE was asked for in this LINKED edge */
    _Bool set_pending;           /* asked, end not seen */
    _Bool set_ran;               /* the mode machine was seen running since the ask (a FAILED before that is stale) */
    uint64_t set_us;
    _Bool not_offered_logged;
    uint32_t n_connect, n_disconnect, n_set, n_set_fail, n_not_offered;
};

struct agx_xdisp {
    struct agx_xdisp_child c[AGX_XDISP_N];
};

void agx_xdisp_init(struct agx_xdisp *x);
/* the child state of display d (1..4); NULL for 0 or above 4 */
const struct agx_xdisp_child *agx_xdisp_child(const struct agx_xdisp *x, uint32_t d);

/* PROBE(d) answered: p (decoded with agx_dflip_xprobe_decode), or NULL when the call was refused (x0 != 0). Updates the child, fills *a (zeroed first). Display 0 and d above 4:
 * nothing changes, *a stays empty. */
void agx_xdisp_update(struct agx_xdisp *x, uint32_t d, const struct agx_dflip_xprobe *p, uint64_t now_us, struct agx_xdisp_act *a);
/* the answer of a SET_MODE the update asked for: x0 and the started flag (agx_dflip_set_mode_decode). BUSY forgets the attempt (the next update asks again); another refusal
 * ends it (counted, once per LINKED edge); 0 keeps it pending until its end is seen or the ceiling passes. */
/* A mode change the user chose (the pinned VidPN target mode has another refresh than the SET one): fills *a (zeroed first) with set_mode = 1 for the SET mode's w x h at hz and returns
 * TRUE when the child is connected with an offered mode and hz is not the SET one and is acceptable (agx_xdisp_mode_ok); else FALSE. It is not the once-per-edge SET_MODE and changes no
 * state: the glue calls EL2 and logs the answer, and the new mode arrives as a mode_gen change in a PROBE. */
_Bool agx_xdisp_hz_request(const struct agx_xdisp *x, uint32_t d, uint32_t hz, struct agx_xdisp_act *a);
void agx_xdisp_set_mode_result(struct agx_xdisp *x, uint32_t d, int64_t x0, _Bool started, uint64_t now_us, struct agx_xdisp_act *a);
/* the DISPLAY_EV mask (bit d, d 1..4) taken from EL2: the bits of the displays to PROBE again, as a mask of the same shape (bit 0 and bits above 4 dropped) */
uint32_t agx_xdisp_ev_probe_mask(uint32_t ev_mask);
/* one line of the log of an act (NUL-terminated, cut at cap); returns the length, 0 when act->log is NONE */
uint32_t agx_xdisp_log_line(const struct agx_xdisp_act *a, char *out, uint32_t cap);

/* the EDID (one block, one DTD) of display d for the mode w x h at hz. FALSE (out untouched) for a display outside 1..4 or a mode that is not offered. */
_Bool agx_xdisp_edid(uint8_t out[AGX_XDISP_EDID_BYTES], uint32_t d, uint32_t w, uint32_t h, uint32_t hz);
/* The EDID Windows sees, built from the real one the DCP read (EL2 op EDID_CHUNK). real / len: whole blocks, 128..1024 bytes (len a multiple of 128, byte 126 = len / 128 - 1, header ok,
 * every block sum ok), else FALSE and out untouched; d 1..4. out: AGX_XDISP_EDID_MAX bytes; *outlen = the bytes made. Block 0 is kept (name, size, bit depth, chromaticity, timings, range)
 * except: serial bytes 12..15 = d, 0, 0, 0, week 0 and year 0x24 (fixed), any monitor serial descriptor (tag 0xff) rewritten to the text "OBn" (n = d). Extension blocks: CTA (0x02) and
 * DisplayID (0x70) Type I timing blocks are kept byte for byte; a DisplayID (0x70) block that holds a tiled display topology data block (tag 0x12) is dropped whole, with everything else
 * in it (the unit's container id, vendor blocks: they identify the unit, and a tile topology makes Windows see two targets), so one target is seen. A 0x70 block that does not parse
 * (section length, DisplayID checksum) makes the whole call FALSE. Byte 126 and every block sum are recomputed. */
_Bool agx_xdisp_edid_from_real(const uint8_t *real, uint32_t len, uint32_t d, uint8_t *out, uint32_t *outlen);
/* the EL2 call of the fetch: op (AGX_DFLIP_OP_*), display d is already in op, arguments a (x2..x6), results r (x1..x6); returns x0 */
typedef int64_t (*agx_xdisp_call_fn)(void *ctx, uint32_t op, uint32_t d, const uint64_t a[5], uint64_t r[6]);
/* The real EDID of display d from EL2 (EDID_CHUNK, chunk by chunk, at most 26 calls): FALSE for "none", any refused chunk, a total that changes between chunks, or a length not
 * 128 * n (1..8). out: AGX_XDISP_EDID_MAX bytes. */
_Bool agx_xdisp_edid_fetch(agx_xdisp_call_fn call, void *ctx, uint32_t d, uint8_t *out, uint32_t *len);
/* The refresh rates (whole Hz, descending) the sink's own timing list offers for one size: what the target mode set of the VidPN carries. Built from the DCP's list (EL2 op MODES),
 * never invented: only valid entries of exactly w x h that agx_xdisp_mode_ok_q16 accepts, each rounded to the nearest whole Hz (60.000 / 59.999 / 59.940 are "60", 120.041 / 120.000
 * "120") and only 60 or 120 (the rates agx_dflip_refresh paces; 50 / 48 Hz entries are left out until the pacing carries them); the refresh of the mode now SET is always in the list (when the call fails the list is that one rate: the behaviour before MODES was read). */
struct agx_xdisp_hzlist {
    uint32_t n;
    uint32_t hz[AGX_XDISP_HZ_LIST_MAX];
};
/* FALSE when the display is not 1..4, the SET mode is not offered, or the list could not be built (out = the SET rate alone when it can). TRUE: out filled from the MODES answers. */
_Bool agx_xdisp_hz_fetch(agx_xdisp_call_fn call, void *ctx, uint32_t d, uint32_t w, uint32_t h, uint32_t set_hz, struct agx_xdisp_hzlist *out);
/* hz is one of the list's rates */
_Bool agx_xdisp_hz_listed(const struct agx_xdisp_hzlist *l, uint32_t hz);
/* the whole-Hz value of a VidPN signal's VSyncFreq (num / den), nearest; 0 for den 0 or a value above 0xffff */
uint32_t agx_xdisp_hz_of_ratio(uint64_t num, uint64_t den);

/* the nominal signal of a mode (active, totals, pixel rate): the blanking of core/agx_disp.c without its 4095 limit. The real timing is the DCP's; Windows only needs a consistent one. FALSE for a mode not offered. */
_Bool agx_xdisp_timing(struct agx_disp_timing *t, uint32_t w, uint32_t h, uint32_t hz);

/* the slot plan */
enum agx_xdisp_slot_kind { AGX_XDISP_SLOT_NONE = 0, AGX_XDISP_SLOT_PRIMARY, AGX_XDISP_SLOT_HOME };
enum agx_xdisp_slot_kind agx_xdisp_slot_kind(uint32_t slot);
/* the home surface of mode w x h: stride = align(w x 4, 64) and the bytes to MAP (16 KiB aligned). FALSE when 0 or too big. */
_Bool agx_xdisp_home_geometry(uint32_t w, uint32_t h, uint32_t *stride, uint64_t *bytes);

/* VidPN path source -> target: source / target are child numbers (0 = the internal panel) */
enum agx_xdisp_path { AGX_XDISP_PATH_NOT_OURS = 0, AGX_XDISP_PATH_OK, AGX_XDISP_PATH_REFUSED };
/* NOT_OURS when both are 0 (the existing path decides); REFUSED for any pair that is not s -> s with s in 1..4, and for an s that is not connected with an offered mode */
enum agx_xdisp_path agx_xdisp_path_check(const struct agx_xdisp *x, uint32_t source, uint32_t target);

#endif
