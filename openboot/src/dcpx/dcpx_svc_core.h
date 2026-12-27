/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * dcpx_svc_core.h: the pure core of the OB_DCPX service (W1). No MMIO, no globals, no clock, no print: the EL2 glue (a later commit)
 * feeds it snapshots and acts on its answers.
 *
 *  1. x1 decode of EL2_HVC_FID_DCP_FLIP: op = x1 & 0xffff, display = (x1 >> 16) & 0xff. Display 0 is the v1 flip core (unchanged),
 *     1..4 are dcpext0..3, anything above is DCPF_E_INVALID.
 *  2. PROBE(0): the v1 answer bit for bit plus DCPF_CAP_DISPLAYS; version stays 1. PROBE(d >= 1) and STATUS(d >= 1): x1..x3 only.
 *     Every other op of d >= 1 is DCPF_E_NO_SESSION in W1.
 *  3. The tick scheduler: one session per visit, round robin, try-lock, at most DCPX_SVC_MSGS_PER_VISIT messages, visit time recorded.
 *  4. The W1 port-call answers: pure answers for the queries, every action refused and counted.
 *  5. The hide plan builder (R-D2, R-D4): what the guest must not reach while a dcpext session is latched.
 *  6. The pure guest-RAM check of the W2 MAP call (R-D6).
 *  7. The read-only gate of the attach: what the W0 reads must show before the session touches the block.
 */
#ifndef DCPX_SVC_CORE_H
#define DCPX_SVC_CORE_H

#include "types.h"
#include "dcp_flip.h"
#include "dcpx/dcpx.h"
#include "dcpx/dcpx_proto.h"
#include "dcp_zc_proto.h"

/* PROBE(0) caps: "the display index in x1 is understood". Bit 7 of the plan text is DCPF_CAP_GATE_SUB (set in every v1 answer), so the
 * first free bit is used. */
#define DCPF_CAP_DISPLAYS BIT(10)

/* ---- W2 ABI numbers (no behaviour yet) ---- */
/* ops of d >= 1 beyond the v1 set (display FID, OB_DCPX images). 11 is DPX_EV_ACK (display 0), 12..14 are DCPF_E_INVALID until W3. */
#define DCPX_OP_DPX_TUNNEL 8   /* x2: port | k << 8 | dir << 16 | flags << 24; x3 cookie; answer x1 display, x2 link stage, x3 connectTo word */
#define DCPX_OP_DPX_CALL_GET 9 /* x1 = tag | id << 16 | 1 << 31 when a call is queued; x2 value; x3 drive words */
#define DCPX_OP_DPX_REPLY 10   /* x2 = tag | rc << 16, x3 value (SetLinkRate: ignored, EL2 uses the DCP's own rate argument, see dcpx_svc_ext2) */
/* the guest's display number (1..4) <-> the session (0..3). Default: display d = session d - 1. OB_DCPX_DISP_XDR2 (W5): 1 = dcpext0, 2 = dcpext2 (XDR B, ufp 2),
 * 3 = dcpext1, 4 = dcpext3, as macOS binds the second XDR; the map is its own inverse on {1, 2}. */
#ifdef OB_DCPX_DISP_XDR2
#define DCPX_SESS_OF_DISP(d) ((u32)((const unsigned char[4]){0, 2, 1, 3}[(d) - 1u]))
#define DCPX_DISP_OF_SESS(s) ((u32)((const unsigned char[4]){1, 3, 2, 4}[(s)]))
#else
#define DCPX_SESS_OF_DISP(d) ((u32)(d) - 1u)
#define DCPX_DISP_OF_SESS(s) ((u32)(s) + 1u)
#endif
#define DCPX_OP_DPX_EV_ACK 11  /* display 0 only; x2 = port (2 / 3); EL2 lowers the port's DP line; x1 display mask, x2 queued forwarded calls (W2b) */
#define DCPF_E_NO_PIPE (-7)    /* no attached, unbound, live session */

/* ---- W3 ABI numbers (A1: the pure answers; the actions come with A2..A4) ---- */
#define DCPX_OP_MODES 12       /* d >= 1: x2 index -> x1 w | h << 32, x2 refresh 16.16 | valid << 32, x3 raw words 4 | 5 << 32, x4 count */
#define DCPX_OP_SET_MODE 13    /* d >= 1: x2 w | h << 16 | hz << 32 -> x1 0 already set, 1 started */
#define DCPX_OP_DISPLAY_EV 14  /* display 0: x2 bit 0 = arm the SPI pulse -> x1 changed mask (bit d), x2 armed; route SVC, lock-free */
#define DCPX_OP_EDID_CHUNK 15  /* d >= 1, read only: x2 chunk index -> x1 1 | len << 16 (valid, total bytes), x2..x6 = bytes [40 * i, 40 * i + 40) as five LE u64, zero padded.
                                * "none" (no EDID kept, or its block sums were bad, or an image without OB_DCPX_EDID) = DCPF_OK with every out word 0; an index past the end = DCPF_E_INVALID */
#define DCPX_EDID_CHUNK_BYTES 40
#define DCPX_PROBE_FLIP BIT(5) /* PROBE(d) x1: MAP / SHOW usable (attached, live, LINKED, mode SET, slot window free) */
#define DCPX_PROBE_HOME BIT(6) /* PROBE(d) x1: slot 7 is mapped */
#define DCPX_HOME_SLOT 7

#define DCPX_TUN_PORT_SHIFT 0   /* bits 0..7 */
#define DCPX_TUN_K_SHIFT 8      /* DP-IN index */
#define DCPX_TUN_DIR_SHIFT 16   /* 1 up, 0 down */
#define DCPX_TUN_FLAGS_SHIFT 24 /* bit 0 FWD (W2b: the five hardware actions go to the guest; the glue accepts it only with a DP line) */

/* PROBE(d >= 1) x1 additions (x2 / x3 of W1 unchanged) */
#define DCPX_PROBE_BOUND BIT(4)
#define DCPX_PROBE_STAGE_SHIFT 8 /* bits 8..11: link stage */
enum dcpx_link_stage {
    DCPX_LK_IDLE = 0,
    DCPX_LK_VALIDATE,
    DCPX_LK_CONNECT,
    DCPX_LK_REQUEST,
    DCPX_LK_LINKING, /* first call seen */
    DCPX_LK_LINKED,  /* W2b: HPD asserted / training end */
    DCPX_LK_RELEASING,
    DCPX_LK_FAILED
};

/* ---- 1. decode ---- */
/* DCPX_ROUTE_SVC (W2): display 0 + op 8 (DPX_TUNNEL up with EL2 picking the session) or op 11 (DPX_EV_ACK, W2b: the glue lowers the port's DP line and
 * answers the display mask). Display 0 ops 0..7 stay FLIP and any other display-0 op is the flip core's to judge, as before. For display 1..4 every op is EXT; dcpx_svc_ext2 answers ops 11 and up with DCPF_E_INVALID. */
enum dcpx_route { DCPX_ROUTE_FLIP, DCPX_ROUTE_EXT, DCPX_ROUTE_INVALID, DCPX_ROUTE_SVC };
/* W3: display 0 + op 14 (DISPLAY_EV) is also ROUTE_SVC. */

struct dcpx_req {
    u32 op;
    u32 display;  /* x1 bits 16..23 */
    unsigned sess; /* display - 1 when route is EXT */
    enum dcpx_route route;
};

enum dcpx_route dcpx_svc_decode(u64 x1, struct dcpx_req *r);

/* ---- 2. answers ---- */
enum { DCPX_ST_ABSENT, DCPX_ST_ATTACHING, DCPX_ST_ATTACHED, DCPX_ST_LINKED, DCPX_ST_MODESET, DCPX_ST_DEAD };

struct dcpx_svc_cnt { /* the port calls of one session, read without its lock */
    u32 calls, refused, unknown, noted;
};

/* what the glue knows of one session at the moment of the call */
struct dcpx_svc_view {
    bool present;   /* the read-only gate passed (the instance exists and runs) */
    bool attaching; /* attach is in progress */
    bool dead;      /* crashed, or the no-wait ceiling killed it */
    bool linked, modeset;
    int attach_rc;  /* dcpx_info.attach_rc: 0 ok, -step failed, 1 never run */
    u8 step;        /* the attach step now (attaching) or the one that failed */
    u8 pipes;
    u32 hz, width, height; /* the SET mode (W3: from the published mode word), 0 before */
    u32 msgs, syslog_lines;
    struct dcpx_svc_cnt cnt;
    /* W3 A1: the mode machine and the kept lists (the glue fills them; the lists only under the session lock) */
    u32 mm_stage, mm_why, mm_picked; /* enum dcpx_mm_stage / dcpx_mm_why, index of the chosen timing */
    int mm_rc;
    u32 n_timings, n_colors;
    u32 mode_gen;           /* counts SET edges */
    bool flip_ok;           /* PROBE bit 5: the glue's own verdict (slot window free, session live) */
    bool home;              /* slot 7 mapped */
    bool swap_busy;         /* the iBoot endpoint is claimed by this display (A4): a swap is in flight or pending, or a SET_MODE waits for the tick; SET_MODE is then DCPF_E_BUSY */
    bool req_pending;       /* of it: a SET_MODE of the guest waits for the tick */
    const u8 *edid;         /* the EDID kept from the DCP (OB_DCPX_EDID), valid only when edid_ok; NULL / 0 / false otherwise */
    u32 edid_len;
    bool edid_ok;           /* every block sum was ok */
    const u8 *tm;           /* the kept timing list {op, len, count, entries} and its length, NULL / 0 when not read */
    u32 tm_len;
    struct dcpf *flip;      /* the session's flip core when it exists (A4), else NULL: STATUS(d) answers from it */
};

u32 dcpx_svc_state(const struct dcpx_svc_view *v);

/* the v1 PROBE answer (dcpf_probe) with DCPF_CAP_DISPLAYS added to x1 */
void dcpx_svc_probe0(const struct dcpf *f, bool live, u64 out[6]);

/* A request with route EXT: DCPF_OK or a negative DCPF_E_*. out[0..5] = x1..x6.
 * PROBE(d): x1 bits 0..3 attached / linked / modeset / dead, 5 FLIP, 6 HOME; x2 = state | step << 8 | sess << 16 | pipes << 24 | hz << 32;
 * x3 = w | h << 32 (the SET mode); x4 = mm stage | why << 8 | (u8)rc << 16 | picked << 24 | n_timings << 32 | n_colors << 48;
 * x5 = DCPF_SLOTS | DCPX_HOME_SLOT << 8 | mode_gen << 32. STATUS(d): the dcpf_status layout of display 0 (x2 of the call clears event bits; see
 * dcpx_svc_status), zeros with the state in x3 while the session has no flip core. */
s32 dcpx_svc_ext(const struct dcpx_req *r, const struct dcpx_svc_view *v, u64 out[6]);
/* STATUS(d) with the clear mask of the call */
s32 dcpx_svc_status(const struct dcpx_svc_view *v, u64 clear, u64 out[6]);
/* MODES(d): entry i of the kept timing list; DCPF_E_NO_PIPE before the list was read, DCPF_E_INVALID for i >= count */
s32 dcpx_svc_modes(const struct dcpx_svc_view *v, u64 idx, u64 out[6]);
/* EDID_CHUNK(d): x2 = chunk index, see DCPX_OP_EDID_CHUNK. Needs no live session: it only reads the bytes kept. */
s32 dcpx_svc_edid_chunk(const struct dcpx_svc_view *v, u64 idx, u64 out[6]);
/* SET_MODE(d): x2 = w | h << 16 | hz << 32 (bits 16..31 of h are its own, bits 48..63 reserved). The pure decision only, the start is the glue's
 * (dcpx_mm_start with these values). DCPF_OK with *act 0 = already set (nothing to post) or 1 = start; DCPF_E_INVALID (w, h or hz 0, reserved
 * bits), DCPF_E_NO_PIPE (not present / dead / not LINKED), DCPF_E_BUSY (the machine runs, or a swap is in flight). The same mode as the SET one is
 * "already"; another one while SET is a start. While an earlier request waits for its turn every one is BUSY, that for the SET mode too: the answer "already" would be wrong a moment later. */
s32 dcpx_svc_set_mode_decide(const struct dcpx_svc_view *v, u64 x2, u32 *act, u32 *w, u32 *h, u32 *hz);

/* DISPLAY_EV (display 0, op 14): *mask bit d (d 1..4) = display d changed since the last take; *armed = the SPI pulse is wanted. x2 bit 0 arms (0
 * disarms), other bits of x2 are DCPF_E_INVALID. out: x1 = the mask taken and cleared, x2 = armed. Atomic accesses (the glue calls it lock-free). */
/* returns the mask as it was before (0: this note is the 0 -> non-zero edge, the glue then pulses when armed); ~0u for a d outside 1..4 (nothing noted) */
u32 dcpx_dev_note(u32 *mask, unsigned d);
u32 dcpx_dev_take(u32 *mask);
s32 dcpx_svc_display_ev(u32 *mask, u32 *armed, u64 x2, u64 out[6]);

/* ---- 2b. W2: the DPX link, the forward queue, the DPX ops ---- */
/* DCPX_CALL_DEFER (dcpx.h): a handler's return, the call is left unanswered and the answer comes later (dcpx_fwd) */
#define DCPX_TUN_FLAG_FWD 1u
#define DCPX_LINK_ORDER 16
#define DCPX_LINK_POST_US 2000000ull       /* ceiling of the reply of one AP -> DCP post (the dcpx_port_send 2 s) */
#define DCPX_LINK_FIRST_CALL_US 2000000ull /* first DCP call after displayRequest (tbmon_dp.c T_FIRST_CALL_US) */
#define DCPX_FWD_DEPTH 8
#define DCPX_FWD_TAGS 16
#define DCPX_FWD_EXPIRE_US 1000000ull
#define DCPX_LINK_TRAIN_US 5000000ull /* Activate answered rc 0 -> LINKED (tbmon_dp.c T_TRAIN_US) */
#define DCPX_LINK_DEACT_US 2000000ull /* Deactivate after displayRelease + hpd 0 (tbmon_dp.c T_DEACT_US) */

/* why a link failed (dcpx_link.fail): the post that failed, or DCPX_LF_FIRST_CALL */
enum { DCPX_LF_NONE, DCPX_LF_VALIDATE, DCPX_LF_CONNECT, DCPX_LF_REQUEST, DCPX_LF_FIRST_CALL, DCPX_LF_HPD, DCPX_LF_TRAIN /* ret != 0, or no LINKED within DCPX_LINK_TRAIN_US of an Activate answered rc 0 */ };

/* One session's link, driven by the EL2 tick through pure functions that take the time as an argument (no sleep, no clock here). One AP -> DCP
 * post is outstanding at most. Stage = what is being done: VALIDATE / CONNECT / REQUEST name the post due or outstanding, REQUEST also covers the
 * wait for the first call, LINKING = the first call was seen. */
struct dcpx_link {
    bool bound;
    u32 port, k;
    u64 word;      /* connectTo / validateConnection attribute word */
    bool fwd;      /* DCPX_TUN_FLAG_FWD was asked for at bind (W2b): the session's fwd.on follows it, and the release waits for the Deactivate */
    bool activated; /* an Activate was replied rc 0 (W2b): t_act_us starts the training ceiling */
    u64 t_act_us;
    u64 deact_deadline_us; /* fwd release: after the release posts, wait for the Deactivate until this time */
    bool deact_done;       /* fwd: a Deactivate was replied while releasing */
    u32 stage;     /* enum dcpx_link_stage */
    u32 fail;      /* DCPX_LF_* while stage is FAILED */
    u32 posted_op; /* the outstanding post (DCPX_AP_*), 0 none */
    bool abandon;  /* the post timed out (dcpx_link_next): the port endpoint's pending command is to be dropped, see dcpx_link_take_abandon */
    u64 post_at_us, post_deadline_us;
    bool req_posted, req_done; /* displayRequest was posted / answered */
    u64 t_request_us, first_call_deadline_us, first_call_us; /* first_call_us = first call - displayRequest post, valid once linking */
    bool posted_any;
    u32 calls_since_bind;
    u32 norder;
    u8 order[DCPX_LINK_ORDER]; /* ids of the first calls, in order */
    bool hpd_pending;
    int hpd_val;
    u32 release_step; /* 0 displayRelease, 1 hpd 0, 2 done */
    int rc[5];        /* per post: [0] validate, [1] connect, [2] request, [3] release, [4] hpd (the last); -1 until answered */
};

const char *dcpx_link_stage_name(u32 stage);
const char *dcpx_link_fail_name(u32 fail); /* "validate" "connect" "request" "first-call" "hpd" "training", "none" */
/* the session an unbound DPX_TUNNEL up with display 0 gets: the first present, attach_rc 0, not attaching, not dead, not bound; else DCPF_E_NO_PIPE */
s32 dcpx_link_pick(const struct dcpx_svc_view v[DCPX_NSESS], const struct dcpx_link l[DCPX_NSESS]);
/* DCPF_OK (stage VALIDATE, the link is cleared first; l->fwd = flags has FWD); DCPF_E_INVALID (port not 2 / 3, k != 0, flags other than 0 or
 * DCPX_TUN_FLAG_FWD); DCPF_E_BUSY (bound or releasing) */
s32 dcpx_link_bind(struct dcpx_link *l, u32 port, u32 k, u32 flags, u64 now_us);
/* DCPF_OK always: stage RELEASING (displayRelease, then hpd 0; straight to IDLE when no post was ever sent), or already IDLE / RELEASING.
 * A link bound with FWD stays RELEASING after the two posts until a Deactivate is replied or DCPX_LINK_DEACT_US have passed (the guest runs the
 * DCP's Deactivate meanwhile); then IDLE. dcpx_svc_sess_settle then drops the session's fwd. */
s32 dcpx_link_unbind(struct dcpx_link *l, u64 now_us);
/* the AP -> DCP post due now (a DCPX_AP_* op; *word the attribute word of validate / connectTo, *hpd the bool of an hpd post), or 0. Applies the
 * ceilings first: 2 s without the reply of a post -> FAILED (fail = that post), 2 s without a first call after displayRequest -> FAILED "first-call",
 * DCPX_LINK_TRAIN_US after an Activate replied rc 0 without a verdict (stage LINKING) -> FAILED "training". */
u32 dcpx_link_next(struct dcpx_link *l, u64 now_us, u32 *op, u64 *word, int *hpd);
/* the tunnel counts as bound for DP_CLK: bound, stage not FAILED, session not dead */
bool dcpx_link_live(const struct dcpx_link *l, bool dead);
/* true once after dcpx_link_next gave up on a post (no reply within the ceiling); the caller then calls dcpx_port_abandon. Clears the flag. */
bool dcpx_link_take_abandon(struct dcpx_link *l);
/* the result of the outstanding post: reason 0 = ok. A result of another op is ignored. A nonzero reason fails the link (not a release). */
void dcpx_link_on_result(struct dcpx_link *l, u32 op, int reason, u64 now_us);
/* a DCP -> AP port call arrived (any id): order, count, stage LINKING when displayRequest was posted */
void dcpx_link_on_call(struct dcpx_link *l, u32 id, u64 now_us);

/* ---- 2c. W2c: the mode machine (iBoot interface on disp0-service) ---- */
/* After the link is LINKED: GET_HPD (3), GET_TIMING (4), GET_COLOR (5), pick, SET_POWER(1) (2), SET_MODE (6). One post at a time, driven by the EL2
 * tick through pure functions that take the time as an argument. Each post has a 2 s ceiling that is a failure bound, not a wait. SET_MODE is posted
 * when the SET_POWER reply arrives (no settle delay: the monitor's fixed 1 s is not copied). No entry of the wanted size and rate -> FAILED, a mode is
 * never invented. */
#define DCPX_MM_POST_US 2000000ull
#define DCPX_MM_F_NEED_HPD 1u /* a GET_HPD value other than 1 stops the machine (default: logged only, the lists decide, as the monitor does) */
enum dcpx_mm_stage { DCPX_MM_IDLE = 0, DCPX_MM_HPD, DCPX_MM_TIMING, DCPX_MM_COLOR, DCPX_MM_POWER, DCPX_MM_MODE, DCPX_MM_SET, DCPX_MM_FAILED };
enum dcpx_mm_why { DCPX_MW_NONE = 0, DCPX_MW_RC /* a post's result != 0 */, DCPX_MW_TIMEOUT, DCPX_MW_BAD_REPLY, DCPX_MW_HPD0, DCPX_MW_NO_MODE /* no list / no colour / no wanted entry */, DCPX_MW_NO_RGB /* the colour list holds no RGB 8 bpc SDR entry */ };

struct dcpx_mode_m {
    u32 stage;      /* enum dcpx_mm_stage: the step being done (SET = done) */
    u32 flags;
    u32 w, h, hz;
    u32 fail_stage; /* the stage that failed, while stage is FAILED */
    u32 why;        /* enum dcpx_mm_why */
    int rc;         /* the failing result (why RC), else 0 */
    u32 posted_op;  /* the outstanding post, 0 none */
    bool abandon;   /* a post timed out: the endpoint's pending command is to be dropped, see dcpx_mm_take_abandon */
    u64 post_deadline_us, t_start_us, t_set_us;
    int hpd;        /* the GET_HPD value, -1 until read */
    u32 picked;     /* index of the chosen timing entry */
    u32 nposts;
    u8 body[DCPX_MODE_BODY]; /* SET_MODE body (timing entry + colour entry) */
};

/* what a finished post hands over: the reply bytes (GET_HPD) and the session's kept lists (after GET_COLOR) */
struct dcpx_mm_in {
    const u8 *rx;
    u32 rx_len;
    const u8 *tm, *cm;
    u32 tm_len, cm_len;
};

/* W3 colour fix 2. A colour-list entry is 6 words {valid, w1, w2, format, bits, w5}. Word 3 is the pixel encoding, bits = 4 x depth (0x20 -> 8, 0x30 -> 12,
 * 0x28 -> 10), the SDR entries have word 2 = 1, the PQ ones 2. Evidence: the DCP logged entry 0 = {1,1,1,3,0x20,0} (run tb5-dp-w3-g1a) as `encoding: 3` with
 * `YCbCr444 -> cnv_fmt=0x1 is_rgb=0`; the real XDR A list (run tb5-dp-w3-g1b, 19 entries) has NO entry with word 3 = 0, so the DCP's element enum differs from
 * macOS IOAV's (0 = RGB there). HW CANDIDATE, inferred from that list and the YCbCr444 label for 3: RGB = encoding 1 (most entries are enc=1 at 8/10/12 bpc,
 * typical of RGB). Unconfirmed until the DCP's `is_rgb` line for the picked entry (run g1c). */
#define DCPX_COLOR_ENC_RGB 1u
#define DCPX_COLOR_BITS_8BPC 0x20u
#define DCPX_COLOR_W2_SDR 1u
/* 1 when the 24-byte entry is a valid RGB, 8 bpc, SDR entry */
int dcpx_color_is_rgb8_sdr(const uint8_t *e);
/* dcpx_pick_mode with the colour entry of the EL2 machine's policy: the first RGB 8 bpc SDR entry (the monitor's own pick is dcpx_pick_mode and stays as it
 * is). 0 = ok; 1 no timing list, 2 no RGB entry, 3 no timing match (body untouched). */
int dcpx_pick_mode_rgb(const uint8_t *tm, uint32_t tmlen, const uint8_t *cm, uint32_t cmlen, uint32_t w, uint32_t h, uint32_t hz, uint8_t *body,
                       uint32_t *picked);

/* May session n start the machine for the guest's SET_MODE now? One mode machine at a time: two DCPs setting a mode at once crashed the first (W5), and Windows commits the stored modes of all displays in one go. No
 * while another LINKED, living session has its machine running, is about to start it by itself (OB_DCPX_AUTOMODE), or, with a lower number, has a request of its own waiting. */
struct dcpx_mode_peer {
    bool linked;            /* bound, LINKED and not dead */
    bool auto_due;          /* the start of its own is still to come for this link */
    bool req;               /* a request of the guest waits */
    u32 mm_stage;
};
bool dcpx_mode_turn(const struct dcpx_mode_peer p[DCPX_NSESS], u32 n);
/* The time budget of the next dcpext attach before the launch, spent_ms = what the attaches of this boot took so far. A good attach takes 0.6 s; a display processor that does not
 * answer must not keep the machine from booting: 5 s for one, 10 s for all four, 0 = do not start another one (that display stays absent in this boot). */
#define DCPX_ATTACH_ONE_MS 5000u
#define DCPX_ATTACH_ALL_MS 10000u
#define DCPX_ATTACH_MIN_MS 2000u /* less than this left is no fair try */
u32 dcpx_attach_budget_ms(u32 spent_ms);
const char *dcpx_mm_stage_name(u32 stage);
const char *dcpx_mm_why_name(u32 why);
/* DCPF_OK (stage HPD, the machine is cleared first); DCPF_E_BUSY (running); DCPF_E_NO_PIPE (link not LINKED); DCPF_E_INVALID (w, h or hz 0, unknown flags).
 * Allowed from IDLE, SET and FAILED (a re-train re-enters after dcpx_mm_sync dropped the machine). */
s32 dcpx_mm_start(struct dcpx_mode_m *m, const struct dcpx_link *l, u32 w, u32 h, u32 hz, u32 flags, u64 now_us);
/* the iBoot-interface post due now: its op (2..6, with body / *blen: SET_POWER u32 1, SET_MODE DCPX_MODE_BODY bytes, else 0), or 0. Applies the 2 s
 * ceiling first (the stage is then FAILED "timeout" and dcpx_mm_take_abandon is true). body has room for DCPX_MODE_BODY bytes. */
u32 dcpx_mm_next(struct dcpx_mode_m *m, u64 now_us, u8 *body, u32 *blen);
/* the result of the outstanding post (reason 0 = ok; a result of another op is ignored). GET_HPD needs in->rx, GET_COLOR the lists. SET_POWER ok makes
 * SET_MODE due at once. */
void dcpx_mm_on_result(struct dcpx_mode_m *m, u32 op, int reason, u64 now_us, const struct dcpx_mm_in *in);
/* true once after a post timed out; the caller then calls dcpx_ib_abandon. Clears the flag. */
bool dcpx_mm_take_abandon(struct dcpx_mode_m *m);
/* the link left LINKED (unbind, release, re-train, failure) or the session died: a running or finished machine goes to IDLE (a posted command is
 * to be abandoned). A FAILED machine stays until the next start. */
void dcpx_mm_sync(struct dcpx_mode_m *m, const struct dcpx_link *l, bool dead);
/* a post is outstanding */
bool dcpx_mm_busy(const struct dcpx_mode_m *m);

/* The port calls the AP forwards to Windows (W2b) instead of refusing them: a ring of DCPX_FWD_DEPTH, tags 0..15 handed out in turn. */
struct dcpx_fwd_ent {
    u32 tag, id;
    u64 value;    /* the u64 at +0x10 of the call */
    u64 drive;    /* SetDrive: the u32 words 0..1 at +0x20 as one u64, else 0 */
    u64 t_us;
};
typedef void (*dcpx_fwd_answer_fn)(void *ctx, u32 id, u32 retcode, u64 value);
struct dcpx_fwd {
    bool on;
    u32 head, n, next_tag;
    struct dcpx_fwd_ent q[DCPX_FWD_DEPTH];
    dcpx_fwd_answer_fn answer; /* hands the answer of one forwarded call back (the glue sends it with dcpx_call_finish) */
    void *actx;
    u32 pushed, replied, timeout, stale, full, flushed, dropped;
    u64 rt_last_us, rt_max_us; /* push -> REPLY of the last / the slowest replied call (round trip through the guest) */
};
void dcpx_fwd_init(struct dcpx_fwd *f, dcpx_fwd_answer_fn answer, void *actx);
/* the tag (0..15), or -1 when the ring is full (nothing changed, `full` counted) */
int dcpx_fwd_push(struct dcpx_fwd *f, const struct dcpx_call *c, u64 now_us);
/* the head entry, not removed; false when empty */
bool dcpx_fwd_get(const struct dcpx_fwd *f, struct dcpx_fwd_ent *out);
/* the head's tag only: removes it, answers it (retcode rc, value), records the round trip now_us - push time and returns its id in *id; any other tag
 * or an empty ring is DCPF_E_INVALID (`stale`) */
s32 dcpx_fwd_reply(struct dcpx_fwd *f, u32 tag, u32 rc, u64 value, u64 now_us, u32 *id);
/* removes the newest entry without answering it (the glue answered that call itself: dcpx's defer_busy). Counted `dropped`. false when empty. */
bool dcpx_fwd_drop_tail(struct dcpx_fwd *f);
/* every head older than DCPX_FWD_EXPIRE_US is answered retcode 1 (`timeout`); returns how many */
u32 dcpx_fwd_expire(struct dcpx_fwd *f, u64 now_us);
/* every entry answered retcode 1 (unbind); returns how many */
u32 dcpx_fwd_flush(struct dcpx_fwd *f);

/* W2b: what EL2 knows of the DP link while the forwarded calls run in the guest (the monitor's per-link state, tbmon_dp.c on_call). Cleared at bind. */
struct dcpx_lstate {
    u32 rate, lanes, ds, drive[4];
    bool up;               /* DidChange replied rc 0 with a rate; WillChange / Deactivate replied rc 0 clear it */
    u32 train_ret;         /* `Link training ret=0x<v>` of the DCP syslog */
    bool train_by_hpd;     /* LINKED by `display HPD asserted` (with up and a rate) */
    bool train_seen;       /* a `Link training` line was seen */
    u64 t_linked_us;       /* the time (sess.now_us) of the verdict */
    u32 sdp_err;           /* `Invalid SDP base channel index` lines of the DCP syslog since the bind (the per-frame SDP error, W3 A0) */
    u64 sdp_first_us;      /* the time (sess.now_us) of the first one, 0 = none */
};

/* the handler context of one session in W2 */
struct dcpx_svc_sess {
    struct dcpx_svc_cnt cnt;
    struct dcpx_link link;
    struct dcpx_fwd fwd;
    struct dcpx_lstate ls;
    u32 ev_pushed_seen; /* fwd.pushed / link.stage at the last dcpx_svc_sess_take_events */
    u32 ev_stage_seen;
    u64 now_us; /* the glue sets it before it serves the session (the handler has no clock) */
};
void dcpx_svc_sess_init(struct dcpx_svc_sess *s, dcpx_fwd_answer_fn answer, void *actx);
/* dcpx_handler.call with ctx = struct dcpx_svc_sess *. Fwd off: the answers of dcpx_svc_on_call, byte for byte. Fwd on: only the five hardware actions
 * (Activate, Deactivate, WillChange, DidChange, SetLinkRate) are pushed and DCPX_CALL_DEFER returned (retcode 1 at once when the ring is full); every
 * other call is answered here from the session's dcpx_lstate with the monitor's semantics (SetLanes / SetDS / SetDrive store, the GETs answer the
 * state, ForceHPD asks for hpd 1, SetLaneMap / SetResource and the notices are acknowledged). Every call goes into the link's order. */
int dcpx_svc_sess_on_call(void *ctx, const struct dcpx_call *c, struct dcpx_answer *a);
/* dcpx_handler.syslog with ctx = struct dcpx_svc_sess *: counts `Invalid SDP base channel index` lines while the link is bound (any stage). The training verdict: only while the link is bound and LINKING: `Link training ret=0x<hex>`
 * (0: LINKED, else FAILED "training") or `display HPD asserted` with up and a rate (LINKED, train_by_hpd). A bounded scan of the NUL-terminated line;
 * no print, no lock, no clock (the time is sess.now_us). */
void dcpx_svc_sess_on_syslog(void *ctx, const char *line);
/* bit 0: a call was pushed since the last take; bit 1: the link stage changed since the last take. Clears both. For the glue's DP event line. */
#define DCPX_EV_PUSHED BIT(0)
#define DCPX_EV_STAGE BIT(1)
u32 dcpx_svc_sess_take_events(struct dcpx_svc_sess *s);
/* after a tick: a session whose link went IDLE drops its forwarding (the rest of the queue is answered retcode 1, fwd.on = false). true when it did. */
bool dcpx_svc_sess_settle(struct dcpx_svc_sess *s);
/* DPX_TUNNEL with the route SVC (display 0, up only; flags 0 or FWD): picks the session and binds it. s[i] is session i's context, v[i] its view.
 * out: x1 display bound (1..4), x2 stage, x3 word. DCPF_E_INVALID, DCPF_E_NO_PIPE, DCPF_E_BUSY. */
s32 dcpx_svc_svc(const struct dcpx_req *r, const struct dcpx_svc_view v[DCPX_NSESS], struct dcpx_svc_sess *const s[DCPX_NSESS], u64 x2, u64 x3,
                 u64 now_us, u64 out[6]);
/* A request with route EXT and the session's context: ops 0..7 as dcpx_svc_ext (PROBE gains BOUND and the stage), ops 8..10 DPX_TUNNEL (down, or up
 * on the named session), DPX_CALL_GET, DPX_REPLY; ops 11 and up DCPF_E_INVALID. x2 / x3 are the guest's x2 / x3. */
s32 dcpx_svc_ext2(const struct dcpx_req *r, const struct dcpx_svc_view *v, struct dcpx_svc_sess *s, u64 x2, u64 x3, u64 now_us, u64 out[6]);

/* ---- 3. tick scheduler ---- */
#define DCPX_SVC_MSGS_PER_VISIT 4

#define DCPX_HOT_RUN 3u /* hot visits in a row before one visit looks at the other sessions first */
struct dcpx_sched {
    u32 next;                  /* the session the next visit looks at first */
    u32 visits, idle_visits;   /* all visits; visits that served no session */
    u32 skipped_busy;          /* sessions skipped because their lock was held */
    u32 served[DCPX_NSESS];
    u32 hot_run;               /* hot visits in a row (the starvation guard of dcpx_sched_pick) */
    u64 ns_max, ns_sum;
    u32 timed;
};

/* One visit: first the usable sessions of `hot` (a job running, a swap in flight or pending, a mode post), then the others; each pass goes round robin
 * from `next` on and takes the first session whose try-lock succeeds (the lock stays taken, the caller drops it). A hot session whose lock is held is
 * not tried again in the second pass. -1 when none. With hot = 0 it is the plain round robin of W1. */
int dcpx_sched_pick(struct dcpx_sched *s, u32 usable_mask, u32 hot, bool (*trylock)(void *ctx, unsigned i), void *ctx);
void dcpx_sched_done(struct dcpx_sched *s, u64 ns);
u32 dcpx_sched_cap(u32 want); /* messages for one visit */

/* ---- 4. port calls (W1) ---- */
/* dcpx_handler.call with ctx = struct dcpx_svc_cnt *. Always >= 0: a refused call is answered with retcode 1 and the session goes on. */
int dcpx_svc_on_call(void *ctx, const struct dcpx_call *c, struct dcpx_answer *a);

/* ---- 5. hide plan ---- */
#define DCPX_HIDE_MAX_SID 8
#define DCPX_HIDE_MAX_MMIO 8
/* Caps, with their reasons. Counting never stops at a cap: the build walks and counts everything and refuses once, with every count.
 * Tables: up to 4 sessions x (2 SIDs of dart-dcpextN + 2 of dart-dispextN, W0 enable words 0x...800000 / 0x00010001) = 16 trees,
 *   one L0, a few L1 and one L2 per 32 MiB of IOVA space in use: 64 pages per tree = 1024 (a DART tree has its own TTBR, W0).
 * Ranges: 4 pools + 12 register pages + one run per table-page run (at most the table cap) + leaf-in-carveout runs
 *   (206 carveouts observed x 4 sessions = 824 if each session cut every carveout into one run; runs of two sessions merge)
 *   = 1864 <= 2048. DRAM pages that touch or overlap are merged into one range before they count. */
#define DCPX_HIDE_MAX_TABLES 1024
#define DCPX_HIDE_MAX_RNG 2048

struct dcpx_hide_sid {
    u32 sid;
    u64 l0; /* the L0 table PA from the SID's TTBR; 0 = enabled but not walkable (refuses a latched session) */
};

struct dcpx_hide_dart {
    u32 nsid; /* every ENABLED SID of the DART */
    struct dcpx_hide_sid sid[DCPX_HIDE_MAX_SID];
};

struct dcpx_hide_sess {
    bool latched;         /* z.latched: the session mapped at least one leaf */
    u64 pool, pool_len;   /* the reserved pool; 0 = none */
    struct dcpx_hide_dart dcp, disp; /* dart-dcpextN, dart-dispextN */
    u32 nmmio;
    struct dcpx_range mmio[DCPX_HIDE_MAX_MMIO]; /* dcpextN, dart-dcpextN, dart-dispextN register pages */
};

struct dcpx_hide_env {
    int (*rd64)(void *ctx, u64 pa, u64 *v);           /* 0 or < 0 */
    bool (*guest_ram)(void *ctx, u64 pa, u64 len);    /* true when the range overlaps guest RAM */
    void *ctx;
    const struct dcpx_range *forbid; u32 nforbid;         /* the UEFI window, the FD, EL2's own ranges: never hidden */
    const struct dcpx_range *guest_mmio; u32 nguest_mmio; /* register pages of nodes the guest owns */
    const struct dcpx_range *reserved; u32 nreserved;     /* iBoot reserved ranges: a leaf into them is fine */
};

enum { DCPX_HR_DRAM_BLOCK, DCPX_HR_DRAM_PAGE, DCPX_HR_MMIO_PAGE };
struct dcpx_hide_rng {
    u64 pa, len;
    u8 kind, sess;
};

struct dcpx_hide_tbl {
    u64 pa;
    u8 level, sess;
};

enum {
    DCPX_HW_OK,
    DCPX_HW_BAD_RANGE,   /* unaligned, empty or wrapping pool / register range */
    DCPX_HW_FORBIDDEN,   /* a hidden DRAM range overlaps the UEFI window, the FD or EL2 */
    DCPX_HW_MMIO_SHARED, /* a hidden register page is shared with a node the guest owns */
    DCPX_HW_POOL_OVERLAP,
    DCPX_HW_INCOMPLETE,  /* a latched session without pool, SIDs or walkable L0 */
    DCPX_HW_READ,        /* a table word could not be read */
    DCPX_HW_BAD_ENTRY,   /* a table entry that is not iBoot's pointer form, or a bad L0 */
    DCPX_HW_ALIAS,       /* one table page used at two levels */
    DCPX_HW_TOO_MANY,    /* more table pages or ranges than the plan holds */
    DCPX_HW_LEAF_GUEST,  /* a leaf points into guest RAM outside the hidden set */
};

struct dcpx_hide_plan {
    bool ok;
    u32 why, why_sess;
    u64 why_pa;      /* the table or leaf target of the refusal */
    u32 planned;     /* bit i: session i is in the plan */
    u32 latched;     /* bit i: session i was latched when the plan was built */
    u32 nrng, ntbl;
    u32 nrng_over, ntbl_over; /* ranges (after merging) / table pages seen past the caps: counted, not stored; non-zero refuses the plan */
    u32 over_sess;            /* first overflow */
    u64 over_pa;
    u32 sess_tbl[DCPX_NSESS]; /* table pages per session (stored + over) */
    u32 sess_rsv[DCPX_NSESS]; /* leaf pages into reserved ranges per session */
    struct dcpx_hide_rng rng[DCPX_HIDE_MAX_RNG];
    struct dcpx_hide_tbl tbl[DCPX_HIDE_MAX_TABLES]; /* every table page of every walked SID (L0, L1, L2) */
    u32 n_leaf, n_leaf_hidden, n_leaf_outside, n_leaf_invalid;
    u32 n_leaf_rsv; /* leaves into an iBoot reserved range: their pages were added to the ranges (counted in n_leaf_hidden too) */
};

/* 0 and plan->ok, or -1 with why / why_sess / why_pa set (the plan is then not usable). Pass 1 walks every enabled SID of every
 * latched session in full and collects the table pages; pass 2 checks every valid leaf against the hidden set. */
int dcpx_hide_build(struct dcpx_hide_plan *p, const struct dcpx_hide_sess s[DCPX_NSESS], const struct dcpx_hide_env *env);
/* the launch condition (R-D4): the plan is ok and holds every session that is latched now */
bool dcpx_hide_launch_ok(const struct dcpx_hide_plan *p, u32 latched_mask);
/* [pa, pa + len) lies wholly inside the DRAM ranges and table pages of the plan */
bool dcpx_hide_covers(const struct dcpx_hide_plan *p, u64 pa, u64 len);

/* ---- 6. MAP guest-RAM check (R-D6) ---- */
#define DCPX_MAP_MAX_LEN (64ull << 20)
struct dcpx_map_rule {
    u64 win_base, win_len; /* the guest window */
    const struct dcpx_hide_plan *hide;
    const struct dcpx_range *el2; u32 nel2; /* EL2's own ranges */
};
/* DCPF_OK; DCPF_E_INVALID (len 0 or above DCPX_MAP_MAX_LEN, wrap, not DCPF_PAGE aligned); DCPF_E_DENIED (outside the guest window, or on
 * an EL2, hidden, pool or table page) */
s32 dcpx_map_check(const struct dcpx_map_rule *m, u64 pa, u64 len);

/* ---- 6b. W3 (A2): slots and the map job (pure; the glue of A3 / A4 owns the DART accessors and the tick) ---- */

/* The slots of one external display (DCPF_SLOTS, slot 7 = the guest's home surface). admitted[i] is the PA range slot i was admitted for
 * (len 0 = none): it is recorded when the MAP is queued and dropped when the job fails or the UNMAP job is done, so the third map bound
 * (dcpx_slot_bound) already covers the leaves a running job writes. */
struct dcpx_slots {
    struct dcpx_range admitted[DCPF_SLOTS];
    u32 home_stride; /* bytes per row of slot 7, 0 = not set */
    bool home;       /* slot 7 is mapped (the job is DONE) */
};

#define DCPX_HOME_STRIDE_ALIGN 64u
/* the stride of slot 7: arg 0 = align(w * 4, 64); else a multiple of 64 and at least w * 4. DCPF_OK with *stride, or DCPF_E_INVALID. */
s32 dcpx_home_stride(u32 w, u64 arg, u32 *stride);

/* MAP admission for slot (R-D6 and the flip core's rules): DCPF_E_INVALID (slot >= DCPF_SLOTS, len 0 / unaligned / above DCPF_MAX_PAGES
 * pages, wrap), DCPF_E_BUSY (the slot is admitted or, with f, mapped), DCPF_E_DENIED (dcpx_map_check, or guest_ram(pa, len) false or
 * missing). f may be NULL (no flip core yet: the home MAP). *iova / *pages on DCPF_OK. Changes nothing. */
s32 dcpx_slot_admit(const struct dcpx_map_rule *m, const struct dcpx_slots *s, const struct dcpf *f, u32 slot, u64 pa, u64 len,
                    bool (*guest_ram)(u64 pa, u64 len), u64 *iova, u32 *pages);
/* slot 7 only: the surface w x h at stride fits in len */
bool dcpx_home_fits(u32 w, u32 h, u32 stride, u64 len);
void dcpx_slot_commit(struct dcpx_slots *s, u32 slot, u64 pa, u64 len);  /* on queueing the MAP job */
void dcpx_slot_release(struct dcpx_slots *s, u32 slot);                  /* the MAP job failed, or the UNMAP job is done */
/* the third map bound: [pa, pa + len) lies wholly inside one admitted range (len 0, wrap: false) */
bool dcpx_slot_bound(const struct dcpx_slots *s, u64 pa, u64 len);
/* UNMAP: DCPF_OK, DCPF_E_INVALID (slot out of range or not admitted), DCPF_E_BUSY (slot 7 while the link is not idle and the session
 * is alive: the DCP may scan it). On-screen / in-flight refusals are the flip core's (dcpf_unmap_check). */
s32 dcpx_slot_unmap_check(const struct dcpx_slots *s, u32 slot, bool link_idle, bool dead);
/* SHOW: slot DCPF_SLOT_GOP (0xff) is the home surface. DCPF_OK, DCPF_E_NO_SESSION (home not mapped), DCPF_E_INVALID (not admitted) */
s32 dcpx_slot_show_check(const struct dcpx_slots *s, u64 slot);

/* The map job: the leaves of one slot in both DARTs, in chunks, one action per visit, no wait (the tick calls dcpx_mapjob_step). */
enum dcpx_mj_kind { DCPX_MJ_MAP = 1, DCPX_MJ_UNMAP };
enum dcpx_mj_stage {
    DCPX_MJS_IDLE,
    DCPX_MJS_DCP,        /* leaves of dart-dcpext (SID 23) */
    DCPX_MJS_DISP,       /* leaves of dart-dispext (SID 0), uncachable */
    DCPX_MJS_FLUSH_POST, /* the TLB command of both DARTs, one write each, when neither is busy */
    DCPX_MJS_FLUSH_POLL, /* both DARTs idle again, within DCPX_MJ_FLUSH_US of the post */
    DCPX_MJS_VERIFY,     /* every leaf read back (MAP: ours; UNMAP: empty) */
    DCPX_MJS_DONE,
    DCPX_MJS_FAIL
};
enum dcpx_mj_why {
    DCPX_MJW_NONE,
    DCPX_MJW_ARGS,       /* start refused the arguments */
    DCPX_MJW_MAP_DCP,    /* map_range of dart-dcpext failed (nothing written for that chunk) */
    DCPX_MJW_MAP_DISP,
    DCPX_MJW_UNMAP_DCP,  /* unmap_range refused: a leaf is not the one this job mapped */
    DCPX_MJW_UNMAP_DISP,
    DCPX_MJW_FLUSH_POST, /* the glue refused the TLB command */
    DCPX_MJW_FLUSH_CEIL, /* a DART still busy DCPX_MJ_FLUSH_US after the post, or busy that long before it */
    DCPX_MJW_VERIFY      /* a leaf read back differs */
};
#define DCPX_MJ_DCP 0u /* the dart argument of the ops */
#define DCPX_MJ_DISP 1u
/* The ceiling of a TLB flush that is still busy, measured across visits (never a wait). A session is visited once per EL2 tick round (10 ms per
 * vCPU, one session per visit, up to 4 sessions): a flush that was posted on one visit is first looked at 10..40 ms later, so a bound of the
 * 1 ms of dcpx.c DART_FLUSH_US (a spin inside one call) would fail every flush that is busy at its first poll. The flushes seen on HW (dcp_zc,
 * the monitor's dcpx_mode) finished inside that 1 ms spin, so a busy flush after 100 ms (2.5 rounds of four sessions) is a stuck DART, not a slow one. */
#define DCPX_MJ_FLUSH_US 100000u

struct dcpx_mapjob_ops {
    void *ctx;
    /* 0 = done; non-zero = failed with nothing written for this call (dcpzc_map_range / dcpzc_unmap_range) */
    int (*map_range)(void *ctx, u32 dart, u64 iova, u64 pa, u32 n, bool uncachable);
    int (*unmap_range)(void *ctx, u32 dart, u64 iova, u64 pa, u32 n, bool uncachable);
    bool (*flush_post)(void *ctx, u32 dart); /* one write of the TLB command; false = refused */
    bool (*flush_busy)(void *ctx, u32 dart); /* one read */
    /* the leaf of the page at iova: 1 = exactly the leaf for pa, 0 = unmapped, < 0 = anything else */
    int (*probe)(void *ctx, u32 dart, u64 iova, u64 pa, bool uncachable);
    /* told the job's pages before each flush post (the glue posts a range flush for dart-dispext); may be NULL */
    void (*flush_range)(void *ctx, u64 iova, u32 pages);
};

struct dcpx_mapjob {
    u32 kind, slot, pages;
    u64 pa, iova;
    u32 stage, why;
    u64 deadline_us;
    u64 t_start_us, t_end_us;
    u32 visits;
    /* the state machine */
    u32 op;        /* DCPX_MJ_MAP / UNMAP being applied (UNMAP while rolling a failed MAP back) */
    bool rb;       /* a failure happened: the leaves written so far are removed, flushed, then FAIL */
    bool rb_ok;    /* FAIL: nothing this job wrote is left (rollback complete, flushed) */
    u32 lim[2], at[2]; /* leaves to apply / applied, per DART */
    u32 vat;       /* VERIFY cursor */
};

/* 0 and the job in DCP (MAP / UNMAP of `pages` pages at iova -> pa); -1 and the job unchanged when one is running (stage DCP..VERIFY) or the
 * arguments are bad (kind, pages 0 or above DCPF_MAX_PAGES, iova / pa not DCPF_PAGE aligned, wrap). A job in IDLE / DONE / FAIL is replaced. */
int dcpx_mapjob_start(struct dcpx_mapjob *j, u32 kind, u32 slot, u64 pa, u64 iova, u32 pages, u64 now_us);
bool dcpx_mapjob_running(const struct dcpx_mapjob *j);
/* a running job with exactly these arguments (the guest's repeated call: answer BUSY, or the IOVA when DONE) */
bool dcpx_mapjob_same(const struct dcpx_mapjob *j, u32 kind, u32 slot, u64 pa, u32 pages);
/* One visit: at most budget_pages leaves written / checked, or one flush post, or one flush poll. Returns the stage after the visit. */
u32 dcpx_mapjob_step(struct dcpx_mapjob *j, u64 now_us, u32 budget_pages, const struct dcpx_mapjob_ops *ops);
const char *dcpx_mapjob_why_name(u32 why);

/* ---- 6c. W3 (A4): the per-display flip state and the answers of MAP / UNMAP / SHOW / GATE (pure; the glue holds the session lock and owns the DART and the clock) ---- */

/* The window of slot IOVAs (DCPF_IOVA_BASE .. + DCPF_SLOTS * DCPF_SLOT_SPAN) must be free in both DARTs for a session to offer FLIP: info.slot_win of dcpx.c */
#define DCPX_SLOT_WIN_DCP BIT(0)
#define DCPX_SLOT_WIN_DISP BIT(1)
#define DCPX_SLOT_WIN_OK (DCPX_SLOT_WIN_DCP | DCPX_SLOT_WIN_DISP)

/* ---- 6d. the latch poll of an external display (OB_DCPX_LATCH; pure) ----
 * While a committed swap latches, the session asks the DCP (op 0x13, poll form) whether the swap id is still current or pending: retcode 0 = gone, anything the DCP refuses or
 * still holds is the dispatcher's 0xe00002bc (it folds every non-zero result into that one code), so "held" alone proves nothing. The answers count as valid only after
 * DCPX_LATCH_PROOF swaps that were first held and then gone. Mode DONE:
 *   PROVING  a swap ends at the later of "gone" and the old rule (one period after the commit): never earlier than before;
 *   PROVEN   it ends at "gone";
 *   FAILED   the old rule (an unknown answer, a lost reply, a swap without an id, or DCPX_LATCH_MISS swaps in a row that were not gone DCPF_GONE_MAX_US after their commit).
 * Mode ASK asks and counts, the old rule ends the swaps (questions stop 1.5 ms before its end: such a swap counts as held at the end). */
enum { DCPX_LM_OFF, DCPX_LM_ASK, DCPX_LM_DONE };
enum { DCPX_LS_PROVING, DCPX_LS_PROVEN, DCPX_LS_FAILED };
enum { DCPX_LW_NONE, DCPX_LW_UNKNOWN, DCPX_LW_LOST, DCPX_LW_NOID, DCPX_LW_MISS, DCPX_LW_POST };
#define DCPX_LATCH_PROOF 8u
#define DCPX_LATCH_MISS 3u
#define DCPX_LATCH_BUCKETS 7u
extern const u32 dcpx_latch_edges[DCPX_LATCH_BUCKETS - 1]; /* us: 4000, 8000, 12000, 17000, 25000, 34000 */
struct dcpx_latch {
    u32 mode, st, why;
    bool lost;              /* a question got no reply: none is asked until the core opens again */
    bool held;              /* the swap of seq was answered "held" at least once */
    bool irq;               /* OB_DCPX_IRQ, written by the glue: the replies come by interrupt, so a "held" is asked again in the visit that took it and the DCP's own answer time paces the questions.
                             * A millisecond later, as without it, only the next tick of a core would ask, and those leave gaps of 3 ms and more around a boundary */
    u32 seq, run_ok, run_miss;
    u64 t_post;
    /* counters since the boot; a u64 or a u32 may be read a visit apart by the monitor */
    u32 asked, answered, n_held, n_gone, n_first; /* n_first: gone at the first question (no proof) */
    u32 n_unknown, unknown_rc, n_lost, n_miss, n_early; /* n_early: swaps ended before the old rule would have */
    u32 lat_min, lat_max, hist[DCPX_LATCH_BUCKETS];     /* commit -> gone, us */
    u64 lat_sum;
};
/* the flip core opened: the proof starts again, the counters stay */
void dcpx_latch_open(struct dcpx_latch *l);
/* Before the visit's replies: the mode into the core (nothing while a swap latches or a question is out). A changed mode starts the proof again. */
void dcpx_latch_arm(struct dcpx_latch *l, struct dcpf *f, u32 mode);
/* true: post the question for f->swap_id now, then dcpx_latch_posted */
bool dcpx_latch_due(struct dcpx_latch *l, struct dcpf *f, u64 now_us);
void dcpx_latch_posted(struct dcpx_latch *l, struct dcpf *f, u64 now_us);
/* the post was refused for good (not busy) */
void dcpx_latch_post_failed(struct dcpx_latch *l, struct dcpf *f);
void dcpx_latch_reply(struct dcpx_latch *l, struct dcpf *f, u32 rc, u64 now_us);
/* the outstanding question has had no reply for DCPF_STEP_TIMEOUT_US: true once, the caller frees the endpoint */
bool dcpx_latch_lost(struct dcpx_latch *l, struct dcpf *f, u64 now_us);
/* dcpf_latch_poll with the miss rule */
void dcpx_latch_poll(struct dcpx_latch *l, struct dcpf *f, u64 now_us);
const char *dcpx_latch_mode_name(u32 mode);
const char *dcpx_latch_state_name(u32 st);
const char *dcpx_latch_why_name(u32 why);

struct dcpx_xf {
    struct dcpf f;            /* the internal panel's flip core, one per session, valid while open */
    bool open;                /* f is initialised: home mapped and the mode SET (home = gop) */
    u32 gen;                  /* mode_gen the core was opened for */
    struct dcpx_slots slots;  /* the array the session's third map bound reads (dcpx_slots_set): changed under the session lock only */
    struct dcpx_mapjob job;   /* the one map / unmap job of the session; a finished one is kept until the next starts */
    bool job_noted;           /* the effect of the finished job was applied (dcpx_xf_job_finish) */
    enum dcpf_act pend;       /* the swap command the tick has to post next */
    bool sw_posted;           /* a swap command is outstanding on the iBoot endpoint */
    bool req_valid;           /* a guest SET_MODE waits for the tick: dcpx_mm_start with req_w x req_h @ req_hz */
    u32 req_w, req_h, req_hz;
    /* counters: totals over every opening of the core (the core's own are cleared by dcpf_init) */
    u32 n_maps, n_unmaps, n_job_fail;
    u32 t_ok, t_fail, t_rec;
    u32 c_ok, c_fail, c_rec;  /* the core's counts as of the last visit: a change is a finished swap */
    u32 lat_n, lat_max;
    u64 lat_sum_us;
    struct dcpx_latch latch;  /* OB_DCPX_LATCH; else unused */
};

/* MAP (x2 slot, x3 PA, x4 bytes, x5 home stride): see the ABI table. DCPF_E_BUSY = queued or running (call again with the same arguments), DCPF_OK
 * with x1 the IOVA when the job for exactly these arguments is done, DCPF_E_DART when it failed (the failure is consumed: a new call starts again),
 * DCPF_E_NO_PIPE (not in MODESET with the slot window free, or dead), DCPF_E_NO_SESSION (a slot other than 7 before home is mapped), DCPF_E_INVALID /
 * DCPF_E_DENIED as dcpx_slot_admit. a[0..4] = x2..x6. m->hide must not be NULL (the caller refuses first). */
s32 dcpx_svc_map(struct dcpx_xf *x, const struct dcpx_svc_view *v, const struct dcpx_map_rule *m, bool (*guest_ram)(u64 pa, u64 len), u64 now_us,
                 const u64 a[5], u64 out[6]);
/* UNMAP (x2 slot): queued as a job (DCPF_E_BUSY until done, then DCPF_OK for the same call); slot 7 only after the link left (idle) or the session
 * died; a slot on screen or named by the swap in flight is DCPF_E_BUSY (the flip core's rule). */
s32 dcpx_svc_unmap(struct dcpx_xf *x, const struct dcpx_svc_view *v, bool link_idle, u64 now_us, const u64 a[5], u64 out[6]);
/* SHOW (x2..x6 as SWAP of display 0, slot 0xff = home): the swap is submitted to the display's flip core and x->pend set; the tick posts it. */
s32 dcpx_svc_show(struct dcpx_xf *x, const struct dcpx_svc_view *v, u64 now_us, const u64 a[5], u64 out[6]);
/* GATE (x2 us, DCPF_GATE_DEFAULT = one period at the mode's Hz; x3 ignored): x1 = the gate in effect */
s32 dcpx_svc_gate(struct dcpx_xf *x, const struct dcpx_svc_view *v, const u64 a[5], u64 out[6]);
/* The finished job's effect (once per job): a MAP that is DONE marks home / the flip core's slot, one that FAILED releases the slot when the
 * rollback was complete (else the slot stays admitted: leaves may remain, the third bound must still cover them), an UNMAP that is DONE releases the
 * slot (and closes the core when it was home), one that FAILED keeps it. Returns DCPX_XJ_*. */
enum { DCPX_XJ_NONE, DCPX_XJ_MAP_OK, DCPX_XJ_MAP_FAIL, DCPX_XJ_UNMAP_OK, DCPX_XJ_UNMAP_FAIL };
u32 dcpx_xf_job_finish(struct dcpx_xf *x);
/* Open or close the flip core to match the mode: closed when the mode is not SET or its generation changed (*abandon is set when a swap command was
 * outstanding: the caller drops it from the endpoint), opened when home is mapped, the mode is SET and home fits it. Returns 1 when it opened, -1 closed,
 * 0 no change. */
int dcpx_xf_sync(struct dcpx_xf *x, const struct dcpx_svc_view *v, bool *abandon);
/* the guest's SET_MODE request, recorded by the glue after a "start" decision; the tick starts the machine */
void dcpx_xf_request_mode(struct dcpx_xf *x, u32 w, u32 h, u32 hz);
/* the state word DISPLAY_EV compares between visits: state, link / mode stage, dead, flip_ok, home */
u32 dcpx_svc_ev_word(const struct dcpx_svc_view *v);

/* ---- 7. read-only gate ---- */
/* the words the glue reads (through the checked, guarded accessors) before the first write of an attach; read_ok false = a read was refused or faulted */
struct dcpx_gate_in {
    bool read_ok;
    u32 ps_sys, ps_fe;             /* DISPEXTn SYS and FE PS words */
    u32 cpu_control;               /* dcpextN ASC CPU_CONTROL */
    u32 protect_dcp, en_dcp;       /* dart-dcpextN PROTECT word 0 and enable word */
    u32 ttbr_dcp23, ttbr_disp0;    /* dart-dcpextN TTBR of SID 23, dart-dispextN TTBR of SID 0 */
};

enum {
    DCPX_GATE_OK,
    DCPX_GATE_READ,    /* a read failed, or every word reads all ones (a block that is not there) */
    DCPX_GATE_PS,      /* SYS or FE PS ACTUAL is not 0xf */
    DCPX_GATE_RUN,     /* the ASC does not run */
    DCPX_GATE_PROTECT, /* dart-dcpextN is not locked by iBoot (PROTECT low byte 0xff) */
    DCPX_GATE_TTBR,    /* SID 23 not enabled, or a TTBR without its valid bit */
};

/* DCPX_GATE_OK, or why not (the first failing fact, in the order of the enum) */
u32 dcpx_gate_check(const struct dcpx_gate_in *g);
const char *dcpx_gate_name(u32 why);

#endif
