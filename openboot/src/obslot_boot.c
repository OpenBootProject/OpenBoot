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
    }
}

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

/* ---- shadow and dual ---- */

static void wres_from(struct obslot_wres *r, int rc, const char *why, const struct med_window *w, const struct med_window *w2, bool take2)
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
    if (take2 && w2 && w2->enabled) {
        r->has2 = true;
        r->first2 = w2->first;
        r->last2 = w2->last;
    }
}

static void shadow_verdict(struct obslot_shadow *out)
{
    if (!strcmp(out->newr.why, "slot-empty"))
        out->verdict = "slot-empty";
    else if (!strcmp(out->newr.why, "slot-readonly"))
        out->verdict = "slot-readonly";
    else if (out->oldr.rc && out->newr.rc)
        out->verdict = "both-refused";
    else if (out->newr.rc)
        out->verdict = "new-refused";
    else if (out->oldr.rc)
        out->verdict = "old-refused";
    else {
        bool same = out->oldr.first == out->newr.first && out->oldr.last == out->newr.last;

        if (same && out->old_has_win2)
            same = out->oldr.has2 == out->newr.has2 && (!out->oldr.has2 || (out->oldr.first2 == out->newr.first2 && out->oldr.last2 == out->newr.last2));
        out->verdict = same ? "agree" : "disagree";
    }
}

void obslot_shadow_eval(struct obslot_shadow *out, int old_rc, const char *old_why, const struct med_window *old_w, const struct med_window *old_w2,
                        bool old_has_win2, const struct obslot_view *slot, enum obslot_src src, const struct gpt_view *v, const struct nvme_geom *g_,
                        const u8 *vgid)
{
    struct med_window w = {0}, w2 = {0};
    const char *why = "";
    int rc;

    memset(out, 0, sizeof *out);
    out->old_has_win2 = old_has_win2;
    out->src = slot ? src : OBSLOT_SRC_NONE;
    wres_from(&out->oldr, old_rc, old_why, old_w, old_w2, old_has_win2);
    if (!slot || !v || !g_) {
        wres_from(&out->newr, -1, !slot ? "slot-empty" : "gpt-geometry", NULL, NULL, false);
    } else {
        rc = derive_window(slot, v, g_, vgid, &w, &w2, NULL, &why);
        wres_from(&out->newr, rc, why, &w, &w2, true);
    }
    shadow_verdict(out);
}

bool obslot_shadow_accept(struct obslot_shadow *s, const struct obslot_view *slot, const struct gpt_view *v, const struct nvme_geom *g_, const u8 *vgid, const u8 *nv,
                          u32 nv_len)
{
    struct med_window w = {0}, w2 = {0};
    const char *why = "";
    u8 sha[32];

    s->accepted = false;
    if (!slot || !v || !g_ || !vgid || !nv || !s->newr.rc || (strcmp(s->newr.why, "apple-count") && strcmp(s->newr.why, "apple-entries")))
        return false;
    memset(sha, 0, sizeof sha);
    if (derive_window_live_apple(slot, v, g_, vgid, &w, &w2, NULL, &why, sha) != 0 || !apple_accept_ok(sha, slot->install_id, nv, nv_len))
        return false;
    wres_from(&s->newr, 0, "", &w, &w2, true);
    s->accepted = true;
    shadow_verdict(s);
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

u32 obslot_shadow_format(char *buf, u32 max, const struct obslot_shadow *s, const char *path)
{
    u32 n = 0;

    if (!max)
        return 0;
    n += (u32)snprintf(buf + n, max - n, "shadow: window old=");
    if (n < max)
        n += wtext(buf + n, max - n, &s->oldr);
    if (n < max)
        n += (u32)snprintf(buf + n, max - n, " new=");
    if (n < max)
        n += wtext(buf + n, max - n, &s->newr);
    if (n < max)
        n += (u32)snprintf(buf + n, max - n, " verdict=%s src=%s path=%s\n", s->verdict, obslot_src_name(s->src), path);
    return n < max ? n : max - 1;
}

bool obslot_dual_decide(const struct obslot_shadow *s, struct med_window *win, struct med_window *win2, char *why, u32 whymax)
{
    memset(win, 0, sizeof *win);
    memset(win2, 0, sizeof *win2);
    if (whymax)
        why[0] = 0;
    if (s->src != OBSLOT_SRC_MEASURED && s->src != OBSLOT_SRC_PARENT) {
        snprintf(why, whymax, "refused old=%s|new=%s", s->oldr.rc ? s->oldr.why : "ok", s->src == OBSLOT_SRC_SIDELOAD_SHADOW ? "not-authoritative" : s->newr.why);
        return false;
    }
    if (s->oldr.rc || s->newr.rc) {
        snprintf(why, whymax, "refused old=%s|new=%s", s->oldr.rc ? s->oldr.why : "ok", s->newr.rc ? s->newr.why : "ok");
        return false;
    }
    if (strcmp(s->verdict, "agree")) {
        snprintf(why, whymax, "DIFFER old=%lu-%lu new=%lu-%lu", s->oldr.first, s->oldr.last, s->newr.first, s->newr.last);
        return false;
    }
    win->enabled = true;
    win->first = s->newr.first;
    win->last = s->newr.last;
    if (s->newr.has2) {
        win2->enabled = true;
        win2->first = s->newr.first2;
        win2->last = s->newr.last2;
    }
    return true;
}

u32 obslot_dual_format(char *buf, u32 max, const struct obslot_shadow *s, bool opened)
{
    u32 n;

    if (!max)
        return 0;
    n = (u32)snprintf(buf, max, "nvme: dual old=%s new=%s window=", s->oldr.rc ? s->oldr.why : "ok", s->newr.rc ? s->newr.why : "ok");
    if (n < max) {
        if (opened)
            n += (u32)snprintf(buf + n, max - n, "%lu-%lu\n", s->newr.first, s->newr.last);
        else
            n += (u32)snprintf(buf + n, max - n, "refused\n");
    }
    return n < max ? n : max - 1;
}
