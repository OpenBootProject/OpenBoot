// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* DISPLAY.md 10.15 (076): the hardware pointer of the display-only path, the pure part. The DOD claims a pointer (DXGK_DRIVERCAPS PointerCaps) so DWM stops drawing it into
 * its frames, and the worker draws it into the flip buffer from the latest DxgkDdiSetPointerPosition at every vsync tick. Nothing here maps memory or knows the ring: the
 * caller passes surfaces (32 bpp, XRGB/ARGB, little endian 0xAARRGGBB) and rectangles. */
#ifndef AGX_DCUR_H
#define AGX_DCUR_H

#include "agx.h"
#include "agx_fb.h"
#include "agx_dflip.h"

#define AGX_DCUR_MAX 128u            /* MaxPointerWidth / MaxPointerHeight claimed; a larger shape is refused (dxgkrnl draws it in software) */
#define AGX_DCUR_PX (AGX_DCUR_MAX * AGX_DCUR_MAX)

/* DXGK_POINTERFLAGS bits (d3dkmddi.h 28000) */
#define AGX_DCUR_F_MONO   0x1u
#define AGX_DCUR_F_COLOR  0x2u
#define AGX_DCUR_F_MASKED 0x4u

/* One shape in the drawing form. blend: p0 = ARGB, out = p0 * a + dst * (1 - a) (DXGK Color, straight alpha).
 * !blend: out = (dst & p0) ^ p1 on the 24 colour bits (Monochrome: AND / XOR masks; MaskedColor: alpha 0 = replace, alpha 0xFF = XOR). */
struct agx_dcur_shape {
    uint32_t w, h, xhot, yhot;
    _Bool blend;
    uint32_t p0[AGX_DCUR_PX], p1[AGX_DCUR_PX];
};

/* The DXGKARG_SETPOINTERSHAPE fields into the drawing form. Exactly one of the three flags; 1 <= w, h <= AGX_DCUR_MAX; pitch >= the row's bytes (w * 4, or (w + 7) / 8 for
 * Monochrome, whose AND rows come first, then as many XOR rows, top-down). AGX_EINVAL otherwise, out untouched. */
agx_status agx_dcur_convert(uint32_t flags, uint32_t w, uint32_t h, uint32_t pitch, const uint8_t *px, uint32_t xhot, uint32_t yhot, struct agx_dcur_shape *out);

/* The screen rectangle the pointer covers: [x, x + w) x [y, y + h) clipped to [0, sw) x [0, sh); empty (all zero) when nothing is on screen. */
struct agx_fb_rect agx_dcur_rect(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t sw, uint32_t sh);

_Bool agx_dcur_empty(const struct agx_fb_rect *r);
uint64_t agx_dcur_area(const struct agx_fb_rect *r);
/* The bounding box of a and b; an empty one does not count. */
struct agx_fb_rect agx_dcur_union(const struct agx_fb_rect *a, const struct agx_fb_rect *b);

/* save = the pixels of r in fb (r inside the surface, at most AGX_DCUR_PX pixels; rows packed at the rect's width). Nothing for an empty r. */
void agx_dcur_save(const uint8_t *fb, uint32_t pitch, const struct agx_fb_rect *r, uint32_t *save);
/* The inverse: save back into fb at r. */
void agx_dcur_restore(uint8_t *fb, uint32_t pitch, const struct agx_fb_rect *r, const uint32_t *save);
/* fb at r = the shape at (x, y) over clean (the saved pixels under it, as agx_dcur_save packed them). Reads only clean and the shape, writes fb once per pixel, so fb may be
 * write-combined. r must be agx_dcur_rect(x, y, s->w, s->h, ...). */
void agx_dcur_draw(uint8_t *fb, uint32_t pitch, const struct agx_fb_rect *r, int32_t x, int32_t y, const struct agx_dcur_shape *s, const uint32_t *clean);

/* The pointer of the newest composite frame (a DWM frame or a pointer-only frame with the pointer drawn in): where it is drawn and the DWM pixels under it. */
struct agx_dcur_state {
    struct agx_fb_rect drawn;        /* empty: no pointer in the newest frame */
    uint32_t clean[AGX_DCUR_PX];     /* the DWM frame's pixels at drawn, packed */
};

/* 078 (DISPLAY.md 10.17): the one rule for every flip buffer, a present's frame and a pointer-only frame alike.
 * shadow is the one authoritative desktop: DWM's pixels only, never a pointer. A present copies ONLY its own rectangles from DWM's source into it (the DOD contract makes
 * the source valid inside the present's moves and dirty rects, nothing more: 077 copied older frames' rectangles from the current source, and the panel showed stale content
 * whenever that source did not hold them), and agx_dflip_ring_damage gives those rectangles to every slot.
 * agx_dcur_build then brings slot t up to date: it copies from the shadow the union of every rectangle that changed since t was last written (the ring's damage) plus the
 * pointer rectangle drawn into t then (ring.ptr[t]), or the whole surface when t is stale, draws the newest pointer at (x, y) over the shadow's pixels, records it in
 * ring.ptr[t], and marks t written (pending). After every call buf[t] == shadow with the pointer drawn at (x, y), pixel for pixel. Nothing reads a flip buffer (write-combined)
 * or the source outside the present's rectangles; there is no save-under. s NULL = no pointer. scratch: AGX_DCUR_PX words. *copied = pixels copied, *whole = copied whole. */
agx_status agx_dcur_build(struct agx_dflip_ring *r, uint8_t *const *buf, uint32_t stride, uint8_t t, const uint8_t *shadow, uint32_t spitch, uint32_t w, uint32_t h,
                          const struct agx_dcur_shape *s, int32_t x, int32_t y, uint32_t *scratch, uint64_t *copied, _Bool *whole);
/* 080 (DISPLAY.md 10.19): the same, and *bb (NULL = not wanted) = the bounding box of every pixel of buf[t] the call wrote (empty when nothing was written), so a cached
 * buffer can be cleaned to the point of coherency over just those rows (DisplayFlipCache 1). */
agx_status agx_dcur_build_bb(struct agx_dflip_ring *r, uint8_t *const *buf, uint32_t stride, uint8_t t, const uint8_t *shadow, uint32_t spitch, uint32_t w, uint32_t h,
                             const struct agx_dcur_shape *s, int32_t x, int32_t y, uint32_t *scratch, uint64_t *copied, _Bool *whole, struct agx_fb_rect *bb);

/* 083: agx_dcur_build_bb with the copies through bl (NULL = agx_fb_blit) */
agx_status agx_dcur_build_ex(struct agx_dflip_ring *r, uint8_t *const *buf, uint32_t stride, uint8_t t, const uint8_t *shadow, uint32_t spitch, uint32_t w, uint32_t h,
                             const struct agx_dcur_shape *s, int32_t x, int32_t y, uint32_t *scratch, uint64_t *copied, _Bool *whole, struct agx_fb_rect *bb,
                             const struct agx_fb_blitter *bl);

/* ---- 083 (DISPLAY.md 10.20): a big present straight into a flip buffer, the shadow brought up to date later ----------------------------------------------------------------
 * A fullscreen present (video, testufo full screen) changes every pixel: 078 copied 31 MB from DWM's source into the shadow and then the same 31 MB from the shadow into a
 * write-combined flip buffer. The direct path copies the source's rectangles once, straight into the buffer the next flip shows; the shadow then LAGS: it misses exactly those
 * rectangles, which the buffer holds (with the pointer drawn over them, so the pixels under the pointer are kept in under[]). Before anything else reads the shadow (a smaller
 * present, a pointer frame, any build) agx_dcur_shadow_refresh copies them back from that buffer, once. A further big present that covers the lag replaces it, so a run of
 * fullscreen frames never touches the shadow at all. */
struct agx_dcur_lag {
    uint8_t slot;                    /* AGX_DFLIP_NONE: the shadow is current */
    _Bool all;                       /* the whole surface lags */
    uint32_t n;
    struct agx_fb_rect r[AGX_DFLIP_RECTS];
    struct agx_fb_rect ptr;          /* the pointer drawn into slot over the lagging pixels (empty: none) */
    uint32_t under[AGX_DCUR_PX];     /* the desktop at ptr, packed */
};
void agx_dcur_lag_clear(struct agx_dcur_lag *lag);
_Bool agx_dcur_lagging(const struct agx_dcur_lag *lag);
/* the direct path may take this present: it covers at least pct percent of the surface (all = every pixel), and it covers what the shadow lags already (each lagging rect
 * inside one of the present's, or the present is all). pct 0 = never. */
_Bool agx_dcur_direct_ok(const struct agx_dcur_lag *lag, const struct agx_fb_rect *rc, uint32_t n, _Bool all, uint32_t w, uint32_t h, uint32_t pct);
/* The present (rc[0..n), or all) into slot t, from src (valid inside rc): the slot's other damage (and its old pointer) from the shadow except rects inside rc, then rc from
 * src, the pointer at (x, y) over the desktop's pixels; every other slot gains rc; t is written (pending); lag = rc in t. Requires agx_dcur_direct_ok. After the call buf[t] ==
 * the desktop with the pointer, and shadow + lag == the desktop. *from_shadow / *from_src: pixels copied from each; *bb: as agx_dcur_build_bb. */
agx_status agx_dcur_build_direct(struct agx_dflip_ring *r, uint8_t *const *buf, uint32_t stride, uint8_t t, const uint8_t *shadow, uint32_t spitch, const uint8_t *src,
                                 uint32_t pitch, uint32_t w, uint32_t h, const struct agx_fb_rect *rc, uint32_t n, _Bool all, const struct agx_dcur_shape *s, int32_t x,
                                 int32_t y, uint32_t *scratch, struct agx_dcur_lag *lag, uint64_t *from_shadow, uint64_t *from_src, struct agx_fb_rect *bb,
                                 const struct agx_fb_blitter *bl);
/* The lagging rectangles back into the shadow from buf[lag->slot] (one read of that buffer), the pixels under its pointer from under[]; the lag is cleared. *copied: pixels. */
agx_status agx_dcur_shadow_refresh(uint8_t *shadow, uint32_t spitch, uint8_t *const *buf, uint32_t stride, uint32_t w, uint32_t h, struct agx_dcur_lag *lag, uint64_t *copied,
                                   const struct agx_fb_blitter *bl);

/* The 2A path (one buffer, the scanned one): a DWM frame's rectangles were copied from src already, plus agx_dcur_frame_rect (the old pointer); draw the new one over src. */
void agx_dcur_put_over(uint8_t *dst, uint32_t dpitch, const uint8_t *clean_src, uint32_t cpitch, uint32_t w, uint32_t h, const struct agx_dcur_shape *s, int32_t x, int32_t y,
                       struct agx_dcur_state *st);
/* The 2A pointer-only update in place: the DWM pixels back under the old pointer, the pointer at its new place. */
void agx_dcur_move_in_place(uint8_t *dst, uint32_t dpitch, uint32_t w, uint32_t h, const struct agx_dcur_shape *s, int32_t x, int32_t y, struct agx_dcur_state *st);
/* The rectangle a frame must also take from DWM's source to erase the old pointer: the bounding box of the drawn one and the new one. */
struct agx_fb_rect agx_dcur_frame_rect(const struct agx_dcur_state *st, const struct agx_dcur_shape *s, int32_t x, int32_t y, uint32_t w, uint32_t h);

#endif
