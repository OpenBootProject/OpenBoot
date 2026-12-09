/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The boot-time life of the measured install slot (obslot_boot.h). Pure: no I/O, no ADT, no hardware. */

#include "string.h"
#include "fdpkg.h"
#include "obslot_boot.h"
#include "sha256.h"
#include "utils.h"
#include "apple_accept.h"
#if defined(DBG_HOST) || !defined(NVME_NO_WRITE)
#include "nvme_wlatch.h"
#endif

static struct {
    bool done;
    enum obslot_src src;      /* of the authoritative slot */
    struct obslot_view view;  /* the authoritative slot; tp points into bytes */
    u32 nbytes;
    u8 bytes[OBSLOT_REGION_SIZE];
    bool have_shadow;         /* a sideloaded image's own valid slot: print only */
    struct obslot_view shadow;
    u8 vgid[16];
    bool vgid_known;
    enum obslot_rc rc;        /* the verdict on the authoritative candidate: OBSLOT_EMPTY, OK or the refusal */
    bool sideloaded;
#if OB_SIDELOAD_OWN_PIN
    enum obslot_rc shadow_rc; /* the parse verdict of the image's own slot (sideloaded boots) */
    enum obslot_ownpin ownpin;
    struct obslot_view n1view; /* the parent's view with the own slot's pin fields, valid when ownpin is used */
#endif
} g;

const char *obslot_src_name(enum obslot_src s)
{
    return s == OBSLOT_SRC_MEASURED ? "measured" : s == OBSLOT_SRC_PARENT ? "parent" : s == OBSLOT_SRC_SIDELOAD_SHADOW ? "sideload-shadow" : "none";
}

static void put32(u8 *p, u32 v)
{
    for (int i = 0; i < 4; i++)
        p[i] = (u8)(v >> (8 * i));
}

static u32 get32(const u8 *p)
{
    return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24;
}

void obslot_fwd_encode(u8 rec[OBSLOT_FWD_REC_SIZE], const struct obslot_fwd *f)
{
    memset(rec, 0, OBSLOT_FWD_REC_SIZE);
    memcpy(rec, OBSLOT_FWD_MAGIC, 8);
    put32(rec + 8, OBSLOT_FWD_VERSION);
    put32(rec + 12, f->size);
    put32(rec + 16, f->src);
    memcpy(rec + 24, f->sha256, 32);
    put32(rec + 56, fdpkg_crc32(rec, 56));
}

bool obslot_fwd_decode(const u8 rec[OBSLOT_FWD_REC_SIZE], struct obslot_fwd *f)
{
    if (memcmp(rec, OBSLOT_FWD_MAGIC, 8) || get32(rec + 8) != OBSLOT_FWD_VERSION || get32(rec + 56) != fdpkg_crc32(rec, 56))
        return false;
    if (get32(rec + 20) || get32(rec + 60))
        return false;
    f->size = get32(rec + 12);
    f->src = get32(rec + 16);
    if (f->size == 0 || f->size > OBSLOT_REGION_SIZE || (f->src != OBSLOT_SRC_MEASURED && f->src != OBSLOT_SRC_PARENT))
        return false;
    memcpy(f->sha256, rec + 24, 32);
    return true;
}

/* Parse bytes at p; on success copy the declared size into g.bytes and parse the copy, so the view and its tp pointer lie in EL2-private storage. */
static enum obslot_rc adopt(const u8 *p, u64 avail)
{
    struct obslot_view v;
    enum obslot_rc rc = obslot_parse(p, avail, &v);

    if (rc != OBSLOT_OK)
        return rc;
    memset(g.bytes, 0, sizeof g.bytes);
    memcpy(g.bytes, p, v.size);
    g.nbytes = v.size;
    return obslot_parse(g.bytes, sizeof g.bytes, &g.view);
}

void obslot_boot_init(const struct obslot_boot_in *in)
{
    enum obslot_rc rc;

    if (g.done)
        return;
    g.done = true;
    g.src = OBSLOT_SRC_NONE;
    g.rc = OBSLOT_EMPTY;
    g.sideloaded = in->sideloaded;
#if OB_SIDELOAD_OWN_PIN
    g.ownpin = OBSLOT_OWNPIN_NOT_SIDELOADED;
#endif
    if (in->chosen_vgid) {
        memcpy(g.vgid, in->chosen_vgid, 16);
        g.vgid_known = true;
    }
    if (!in->sideloaded) {
        if (in->own) {
            g.rc = adopt(in->own, in->own_avail);
            if (g.rc == OBSLOT_OK)
                g.src = OBSLOT_SRC_MEASURED;
        }
        return;
    }
    /* sideloaded: the parent's slot or none; the image's own slot is a shadow candidate only */
    if (!OB_GATE_IGNORE_PARENT_SLOT && in->fwd && in->fwd_rec) {
        struct obslot_fwd f;

        if (obslot_fwd_decode(in->fwd_rec, &f) && in->fwd_avail >= OBSLOT_REGION_SIZE) {
            u8 sum[32];

            sha256(in->fwd, f.size, sum);
            if (!memcmp(sum, f.sha256, 32)) {
                g.rc = adopt(in->fwd, OBSLOT_REGION_SIZE);
                if (g.rc == OBSLOT_OK && g.nbytes == f.size)
                    g.src = OBSLOT_SRC_PARENT; /* the record's src says what the parent held; for this boot it is the parent's either way */
                else if (g.rc == OBSLOT_OK) { /* the record's size is not the slot's own: not what the parent held */
                    g.rc = OBSLOT_BAD_SIZE;
                    memset(&g.view, 0, sizeof g.view);
                    memset(g.bytes, 0, sizeof g.bytes);
                    g.nbytes = 0;
                }
            } else {
                g.rc = OBSLOT_BAD_HASH;
            }
        } /* no record, or one that does not decode: nothing was forwarded */
    }
    if (in->own) {
        rc = obslot_parse(in->own, in->own_avail, &g.shadow);
        g.have_shadow = rc == OBSLOT_OK;
#if OB_SIDELOAD_OWN_PIN
        g.shadow_rc = rc;
#endif
    }
#if OB_SIDELOAD_OWN_PIN
    g.ownpin = obslot_ownpin_select(obslot_boot_get(), g.src, in->own ? g.shadow_rc : OBSLOT_EMPTY, &g.shadow, &g.n1view);
#endif
}

#if OB_SIDELOAD_OWN_PIN || defined(DBG_HOST)
static bool zero16(const u8 *p)
{
    for (int i = 0; i < 16; i++)
        if (p[i])
            return false;
    return true;
}

enum obslot_ownpin obslot_ownpin_select(const struct obslot_view *auth, enum obslot_src src, enum obslot_rc own_rc, const struct obslot_view *own, struct obslot_view *out)
{
    if (src == OBSLOT_SRC_MEASURED)
        return OBSLOT_OWNPIN_NOT_SIDELOADED;
    if (src != OBSLOT_SRC_PARENT || !auth)
        return OBSLOT_OWNPIN_NO_PARENT;
    if (auth->version >= 2 && auth->n1_size)
        return OBSLOT_OWNPIN_PARENT_PINNED;
    if (own_rc == OBSLOT_EMPTY || !own)
        return OBSLOT_OWNPIN_OWN_EMPTY;
    if (own_rc != OBSLOT_OK)
        return OBSLOT_OWNPIN_OWN_BAD;
    /* obslot_parse already holds a v2 pin to n1_sha256 and esp_guid nonzero; checked again here so this function stands on its own */
    if (own->version < 2 || !own->n1_size || zero16(own->esp_guid) || (zero16(own->n1_sha256) && zero16(own->n1_sha256 + 16)))
        return OBSLOT_OWNPIN_OWN_NO_PIN;
    if (memcmp(own->install_id, auth->install_id, 16))
        return OBSLOT_OWNPIN_OTHER_INSTALL;
    if (memcmp(own->vgid, auth->vgid, 16))
        return OBSLOT_OWNPIN_OTHER_VGID;
    *out = *auth; /* the result is valid for the N1 pin fields only: its sha256/sealed_by trailer stays the parent's and no reader may use it */
    out->version = 2;
    out->n1_size = own->n1_size;
    memcpy(out->n1_sha256, own->n1_sha256, 32);
    memcpy(out->esp_guid, own->esp_guid, 16);
    return OBSLOT_OWNPIN_USED;
}

const char *obslot_ownpin_name(enum obslot_ownpin r)
{
    static const char *const n[] = {"not-sideloaded", "no-parent", "parent-pinned", "own-empty", "own-bad", "own-no-pin", "own-other-install", "own-other-vgid", "used"};

    return (unsigned)r < sizeof n / sizeof n[0] ? n[r] : "?";
}
#endif

#if OB_SIDELOAD_OWN_PIN
/* The own-pin marker: only in an image built with the switch. Never sealed or published: tools/release/mkmanifest.py, tools/obinstall/src/seal.py, check_release_marker.sh
 * and the build scripts refuse it (an installed object is not sideloaded, so the switch does nothing there). Kept through --gc-sections by obslot_boot_ownpin_describe. */
const char ob_sideload_own_pin_marker[] __attribute__((used)) = "ob-sideload-own-pin: 1";

const struct obslot_view *obslot_boot_n1_view(void)
{
    return g.done && g.ownpin == OBSLOT_OWNPIN_USED ? &g.n1view : obslot_boot_get();
}

bool obslot_boot_n1_own(void)
{
    return g.done && g.ownpin == OBSLOT_OWNPIN_USED;
}

u32 obslot_boot_ownpin_describe(char *buf, u32 max)
{
    u32 n;

    __asm__ volatile("" ::"r"(ob_sideload_own_pin_marker));
    if (!max)
        return 0;
    if (obslot_boot_n1_own())
        n = (u32)snprintf(buf, max, "obslot: n1 pin src=own-slot size=%u sha=%02x%02x%02x%02x esp=%02x%02x%02x%02x (OB_SIDELOAD_OWN_PIN)\n", g.n1view.n1_size, g.n1view.n1_sha256[0],
                          g.n1view.n1_sha256[1], g.n1view.n1_sha256[2], g.n1view.n1_sha256[3], g.n1view.esp_guid[0], g.n1view.esp_guid[1], g.n1view.esp_guid[2], g.n1view.esp_guid[3]);
    else if (g.ownpin == OBSLOT_OWNPIN_OWN_BAD)
        n = (u32)snprintf(buf, max, "obslot: n1 pin own-slot not used: %s %s\n", obslot_ownpin_name(g.ownpin), obslot_rc_name(g.shadow_rc));
    else
        n = (u32)snprintf(buf, max, "obslot: n1 pin own-slot not used: %s\n", obslot_ownpin_name(g.ownpin));
    return n < max ? n : max - 1;
}
#endif

bool obslot_boot_done(void)
{
    return g.done;
}

const struct obslot_view *obslot_boot_get(void)
{
    return g.src == OBSLOT_SRC_MEASURED || g.src == OBSLOT_SRC_PARENT ? &g.view : NULL;
}

enum obslot_src obslot_boot_src(void)
{
    return g.src;
}

const struct obslot_view *obslot_boot_shadow_view(enum obslot_src *src)
{
    if (obslot_boot_get()) {
        *src = g.src;
        return &g.view;
    }
    if (g.have_shadow) {
        *src = OBSLOT_SRC_SIDELOAD_SHADOW;
        return &g.shadow;
    }
    *src = OBSLOT_SRC_NONE;
    return NULL;
}

static const char *vgid_state(const struct obslot_view *v)
{
    return !g.vgid_known ? "unknown" : memcmp(v->vgid, g.vgid, 16) ? "DIFFERS" : "ok";
}

u32 obslot_boot_describe(char *buf, u32 max)
{
    u32 n = 0;
    const struct obslot_view *v = obslot_boot_get();

    if (!max)
        return 0;
    buf[0] = 0;
    if (v)
        n += (u32)snprintf(buf + n, max - n, "obslot: id=%02x%02x%02x%02x vgid=%s mode=%u src=%s\n", v->install_id[0], v->install_id[1], v->install_id[2],
                           v->install_id[3], vgid_state(v), v->mode, obslot_src_name(g.src));
    else if (g.rc == OBSLOT_EMPTY && g.sideloaded)
        n += (u32)snprintf(buf + n, max - n, "obslot: none (sideloaded, no parent slot) src=none\n");
    else if (g.rc == OBSLOT_EMPTY)
        n += (u32)snprintf(buf + n, max - n, "obslot: empty src=none\n");
    else
        n += (u32)snprintf(buf + n, max - n, "obslot: bad %s src=none\n", obslot_rc_name(g.rc));
    if (n < max && !v && g.have_shadow) {
        const struct obslot_view *s = &g.shadow;

        n += (u32)snprintf(buf + n, max - n, "obslot: sideload-shadow id=%02x%02x%02x%02x vgid=%s mode=%u\n", s->install_id[0], s->install_id[1],
                           s->install_id[2], s->install_id[3], vgid_state(s), s->mode);
    }
    return n < max ? n : max - 1;
}

u32 obslot_boot_forward(u8 *dst, u64 cap, u8 rec[OBSLOT_FWD_REC_SIZE])
{
    struct obslot_fwd f;

    memset(rec, 0, OBSLOT_FWD_REC_SIZE);
    if (!obslot_boot_get() || cap < OBSLOT_REGION_SIZE)
        return 0;
    memcpy(dst, g.bytes, OBSLOT_REGION_SIZE); /* the whole region: the parser wants the zero tail behind `size` readable and zero */
    f.size = g.nbytes;
    f.src = (u32)g.src;
    sha256(g.bytes, g.nbytes, f.sha256);
    obslot_fwd_encode(rec, &f);
    return OBSLOT_REGION_SIZE;
}

#ifdef DBG_HOST
void obslot_boot_reset_for_test(void)
{
    memset(&g, 0, sizeof g);
}
#endif

#if defined(DBG_HOST) || !defined(NVME_NO_WRITE)
void obslot_boot_latch(const struct med_window *win, const struct med_window *win2)
{
    nvme_wlatch_set(win, win2);
}
#endif

/* ---- the window decision ---- */

static void wres_from(struct obslot_wres *r, int rc, const char *why, const struct med_window *w, const struct med_window *w2, const u8 *esp, const struct gpt_view *v)
{
    memset(r, 0, sizeof *r);
    r->rc = rc ? -1 : 0;
    if (rc || !w || !w->enabled) {
        r->rc = -1;
        snprintf(r->why, sizeof r->why, "%s", why && *why ? why : "refused");
        return;
    }
    r->first = w->first;
    r->last = w->last;
    if (w2 && w2->enabled) {
        r->has2 = true;
        r->first2 = w2->first;
        r->last2 = w2->last;
    }
    if (esp)
        memcpy(r->esp, esp, 16);
    for (u32 i = 0; v && esp && i < GPT_MAX_ENTRIES; i++) { /* the number of the ESP in the array, for the `boot: internal` line */
        static const u8 zero[16];

        if (memcmp(esp, zero, 16) && !memcmp(v->e[i].uniq, esp, 16)) {
            r->esp_part = i + 1;
            break;
        }
    }
}

static void window_verdict(struct obslot_window *out)
{
    if (!out->res.rc)
        out->verdict = "ok";
    else if (!strcmp(out->res.why, "slot-empty"))
        out->verdict = "slot-empty";
    else if (!strcmp(out->res.why, "slot-readonly"))
        out->verdict = "slot-readonly";
    else
        out->verdict = "refused";
}

void obslot_window_eval(struct obslot_window *out, const struct obslot_view *slot, enum obslot_src src, const struct gpt_view *v, const struct nvme_geom *g_, const u8 *vgid)
{
    struct med_window w = {0}, w2 = {0};
    u8 esp[16] = {0};
    const char *why = "";
    int rc;

    memset(out, 0, sizeof *out);
    out->src = slot ? src : OBSLOT_SRC_NONE;
    if (!slot || !v || !g_) {
        wres_from(&out->res, -1, !slot ? "slot-empty" : "gpt-geometry", NULL, NULL, NULL, NULL);
    } else {
        rc = derive_window(slot, v, g_, vgid, &w, &w2, esp, &why);
        wres_from(&out->res, rc, why, &w, &w2, esp, v);
    }
    window_verdict(out);
}

bool obslot_window_accept(struct obslot_window *s, const struct obslot_view *slot, const struct gpt_view *v, const struct nvme_geom *g_, const u8 *vgid, const u8 *nv, u32 nv_len)
{
    struct med_window w = {0}, w2 = {0};
    u8 esp[16] = {0};
    const char *why = "";
    u8 sha[32];

    s->accepted = false;
    if (!slot || !v || !g_ || !vgid || !nv || !s->res.rc || (strcmp(s->res.why, "apple-count") && strcmp(s->res.why, "apple-entries")))
        return false;
    memset(sha, 0, sizeof sha);
    if (derive_window_live_apple(slot, v, g_, vgid, &w, &w2, esp, &why, sha) != 0 || !apple_accept_ok(sha, slot->install_id, nv, nv_len))
        return false;
    wres_from(&s->res, 0, "", &w, &w2, esp, v);
    s->accepted = true;
    window_verdict(s);
    return true;
}

static u32 wtext(char *buf, u32 max, const struct obslot_wres *r)
{
    if (r->rc)
        return (u32)snprintf(buf, max, "refused:%s", r->why);
    if (r->has2)
        return (u32)snprintf(buf, max, "%lu-%lu+%lu-%lu", r->first, r->last, r->first2, r->last2);
    return (u32)snprintf(buf, max, "%lu-%lu", r->first, r->last);
}

u32 obslot_window_format(char *buf, u32 max, const struct obslot_window *s, const char *path)
{
    u32 n = 0;

    if (!max)
        return 0;
    n += (u32)snprintf(buf + n, max - n, "slot: window=");
    if (n < max)
        n += wtext(buf + n, max - n, &s->res);
    if (n < max)
        n += (u32)snprintf(buf + n, max - n, " verdict=%s src=%s path=%s\n", s->verdict, obslot_src_name(s->src), path);
    return n < max ? n : max - 1;
}

bool obslot_window_decide(const struct obslot_window *s, struct med_window *win, struct med_window *win2, char *why, u32 whymax)
{
    memset(win, 0, sizeof *win);
    memset(win2, 0, sizeof *win2);
    if (whymax)
        why[0] = 0;
    if (s->src != OBSLOT_SRC_MEASURED && s->src != OBSLOT_SRC_PARENT) {
        snprintf(why, whymax, "refused %s", s->src == OBSLOT_SRC_SIDELOAD_SHADOW ? "not-authoritative" : s->res.rc ? s->res.why : "no-slot");
        return false;
    }
    if (s->res.rc) {
        snprintf(why, whymax, "refused %s", s->res.why);
        return false;
    }
    win->enabled = true;
    win->first = s->res.first;
    win->last = s->res.last;
    if (s->res.has2) {
        win2->enabled = true;
        win2->first = s->res.first2;
        win2->last = s->res.last2;
    }
    return true;
}

#ifndef OB_LAB_HOLD_VAL
#define OB_LAB_HOLD_VAL 0 /* host tests; the object build passes the build's OB_HOLD (openboot/Makefile) */
#endif

u32 obslot_release_banner(char *buf, u32 max, const struct obslot_view *slot, const struct obslot_window *s, bool opened)
{
    char id[16] = "empty", win[96];
    u32 n;

    if (!max)
        return 0;
    if (slot && (s->src == OBSLOT_SRC_MEASURED || s->src == OBSLOT_SRC_PARENT))
        snprintf(id, sizeof id, "%02x%02x%02x%02x", slot->install_id[0], slot->install_id[1], slot->install_id[2], slot->install_id[3]);
    if (opened)
        snprintf(win, sizeof win, "%lu-%lu", s->res.first, s->res.last);
    else
        snprintf(win, sizeof win, "refused %s", s->res.rc ? s->res.why : "not-authoritative");
    n = (u32)snprintf(buf, max, "nvme: build WRITE-CAPABLE profile=release lab-hold=%d slot=%s window=%s\n", OB_LAB_HOLD_VAL, id, win);
    return n < max ? n : max - 1;
}

u32 obslot_window_banner(char *buf, u32 max, const struct obslot_window *s, bool opened)
{
    u32 n;

    if (!max)
        return 0;
    if (opened)
        n = (u32)snprintf(buf, max, "nvme: slot window=%lu-%lu\n", s->res.first, s->res.last);
    else
        n = (u32)snprintf(buf, max, "nvme: slot window=refused %s\n", s->res.rc ? s->res.why : "not-authoritative");
    return n < max ? n : max - 1;
}
