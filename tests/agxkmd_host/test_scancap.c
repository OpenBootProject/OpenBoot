// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* P9HANG.md Round 21c: the scan-out capture (core/agx_scancap.c): which frame the panel shows (from a flip machine in each state), the chunked read, and the file `agxlog -P` writes
 * (the real struct agxsys_scanout_hdr of sys/agxsys_ioctl.h) for tools/agxcap/scanout2png.py (check_scancap_png.sh decodes what AGX_SCANCAP_OUT writes and compares it). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agx_scancap.h"
#include "agx_fbc.h"
#include "../../win/gpu/agxumd/agx_submit_abi.h"

typedef uint32_t ULONG;
typedef int32_t LONG;
typedef uint64_t ULONGLONG;
#define _NTDDK_ 1
#define CTL_CODE(t, f, m, a) (((t) << 16) | ((a) << 14) | ((f) << 2) | (m))
#define METHOD_BUFFERED 0
#define METHOD_OUT_DIRECT 2
#define FILE_READ_ACCESS 1
#define FILE_WRITE_ACCESS 2
#include "../../win/gpu/agxkmd/sys/agxsys_ioctl.h"

_Static_assert(sizeof(struct agxsys_scanout_hdr) == 80, "the header is 80 bytes (scanout2png.py HDR)");
_Static_assert(sizeof(struct agxsys_scanout_in) == 8, "input");

static struct agx_fflip live_machine(uint32_t layout, uint32_t fmt, uint32_t w, uint32_t h, uint32_t pitch)
{
    struct agx_fflip m;

    memset(&m, 0, sizeof m);
    m.live = 1;
    m.shown_valid = 1;
    m.shown_slot = 2;
    m.panel = 2;
    m.n_done = 41;
    m.shown_frame.h = (void *)(uintptr_t)0x1234;
    m.shown_frame.addr = 0x10000000;
    m.shown_frame.pid = 77;
    m.shown_frame.desc_ok = 1;
    m.shown_frame.desc.kind = AGX_ALLOC_KIND_TARGET;
    m.shown_frame.desc.layout = layout;
    m.shown_frame.desc.format = fmt;
    m.shown_frame.desc.width = w;
    m.shown_frame.desc.height = h;
    m.shown_frame.desc.pitch_bytes = pitch;
    m.shown_frame.bytes = 0x4000000;
    m.shown_frame.pa_ok = 1;
    m.shown_frame.pa = 0x10b00000000ull;
    return m;
}

TEST(src_says_why_there_is_no_frame)
{
    struct agx_scancap_src s;
    struct agx_fflip m = live_machine(AGX_LAYOUT_LINEAR, AGX_FMT_BGRA8_UNORM, 64, 32, 256);

    agx_scancap_src_make(&m, &s);
    CHECK_EQ(s.status, AGX_SCAN_OK);
    m.live = 0; /* 2B off: DM0 / DM1 / DM2, or 2B ended */
    agx_scancap_src_make(&m, &s);
    CHECK_EQ(s.status, AGX_SCAN_OFF);
    CHECK_EQ(agx_scancap_chunk(&s, 0, 100), 0);
    m.live = 1;
    m.shown_valid = 0;
    agx_scancap_src_make(&m, &s);
    CHECK_EQ(s.status, AGX_SCAN_NO_FRAME);
    m.shown_valid = 1;
    m.leave = 1; /* the panel is leaving to the boot framebuffer */
    agx_scancap_src_make(&m, &s);
    CHECK_EQ(s.status, AGX_SCAN_NO_FRAME);
    m.leave = 0;
    m.shown_frame.h = NULL; /* a NULL flip / a forgotten allocation */
    agx_scancap_src_make(&m, &s);
    CHECK_EQ(s.status, AGX_SCAN_NO_FRAME);
}

TEST(src_gone_when_the_frame_cannot_be_read)
{
    struct agx_scancap_src s;
    struct agx_fflip m = live_machine(AGX_LAYOUT_LINEAR, AGX_FMT_BGRA8_UNORM, 64, 32, 256);

    m.shown_frame.desc_ok = 0;
    agx_scancap_src_make(&m, &s);
    CHECK_EQ(s.status, AGX_SCAN_GONE);
    m = live_machine(AGX_LAYOUT_LINEAR, AGX_FMT_BGRA8_UNORM, 64, 32, 256);
    m.shown_frame.pa_ok = 0;
    agx_scancap_src_make(&m, &s);
    CHECK_EQ(s.status, AGX_SCAN_GONE);
    m = live_machine(AGX_LAYOUT_LINEAR, 99, 64, 32, 256); /* a format the scan-out refuses */
    agx_scancap_src_make(&m, &s);
    CHECK_EQ(s.status, AGX_SCAN_GONE);
    m = live_machine(AGX_LAYOUT_LINEAR, AGX_FMT_BGRA8_UNORM, 64, 32, 256);
    m.shown_frame.bytes = 100; /* smaller than its layout */
    agx_scancap_src_make(&m, &s);
    CHECK_EQ(s.status, AGX_SCAN_GONE);
}

TEST(src_describes_linear_and_compressed)
{
    struct agx_scancap_src s;
    struct agx_fbc_surf fs;
    struct agx_fflip m = live_machine(AGX_LAYOUT_LINEAR, AGX_FMT_BGRA8_UNORM, 100, 70, 448);

    agx_scancap_src_make(&m, &s);
    CHECK_EQ(s.status, AGX_SCAN_OK);
    CHECK_EQ(s.w, 100);
    CHECK_EQ(s.h, 70);
    CHECK_EQ(s.pitch, 448);
    CHECK_EQ(s.compressed, 0);
    CHECK_EQ(s.swiz_rb, 0);
    CHECK_EQ(s.boot_route, 0);
    CHECK_EQ(s.total, 448 * 69 + 400);
    CHECK_EQ(s.seq, 41);
    CHECK_EQ(s.pid, 77);
    CHECK_EQ(s.pa, 0x10b00000000ull);
    m.shown_slot = AGX_DFLIP_SLOT_BOOT; /* 2A: the copy thread draws it */
    m.shown_frame.desc.format = AGX_FMT_RGBA8_UNORM;
    agx_scancap_src_make(&m, &s);
    CHECK_EQ(s.boot_route, 1);
    CHECK_EQ(s.swiz_rb, 1);
    m = live_machine(AGX_LAYOUT_COMPRESSED, AGX_FMT_BGRA8_UNORM, 256, 130, 0);
    agx_scancap_src_make(&m, &s);
    CHECK_EQ(s.status, AGX_SCAN_OK);
    CHECK_EQ(agx_fbc_layout(&fs, 256, 130, AGX_FBC_BGRA8, 1, 1), AGX_OK);
    CHECK_EQ(s.compressed, 1);
    CHECK_EQ(s.pitch, 0);
    CHECK_EQ(s.data_bytes, fs.data_bytes);
    CHECK_EQ(s.tag_bytes, fs.tag_bytes);
    CHECK_EQ(s.total, fs.data_bytes + fs.tag_bytes);
}

/* the fake segment: one buffer at the frame's PA */
static uint8_t *g_seg;
static uint64_t g_seg_pa, g_seg_len;
static int g_views;
static const uint8_t *seg_view(void *ctx, uint64_t pa, uint64_t bytes)
{
    (void)ctx;
    g_views++;
    return pa >= g_seg_pa && pa - g_seg_pa + bytes <= g_seg_len ? g_seg + (pa - g_seg_pa) : NULL;
}

TEST(chunks_reassemble_the_frame)
{
    struct agx_scancap_src s;
    struct agx_fflip m = live_machine(AGX_LAYOUT_LINEAR, AGX_FMT_BGRA8_UNORM, 100, 70, 448);
    uint8_t seg[448 * 70], out[448 * 70], *p;
    uint32_t off = 0, n;

    for (unsigned i = 0; i < sizeof seg; i++)
        seg[i] = (uint8_t)(i * 31 + (i >> 8));
    g_seg = seg;
    g_seg_pa = m.shown_frame.pa;
    g_seg_len = sizeof seg;
    agx_scancap_src_make(&m, &s);
    memset(out, 0xee, sizeof out);
    p = out;
    while ((n = agx_scancap_read(&s, off, p, 1000, seg_view, NULL)) != 0) { /* odd chunk size: 1000 bytes */
        CHECK(n <= 1000);
        off += n;
        p += n;
    }
    CHECK_EQ(off, s.total);
    CHECK_MEM(out, seg, s.total);
    CHECK_EQ(out[s.total], 0xee); /* nothing past the frame */
    CHECK_EQ(agx_scancap_chunk(&s, s.total, 10), 0);
    CHECK_EQ(agx_scancap_chunk(&s, s.total + 5, 10), 0);
    CHECK_EQ(agx_scancap_chunk(&s, s.total - 3, 10), 3);
    g_seg_len = 100; /* the PA range left the view: nothing is copied */
    memset(out, 0, 16);
    CHECK_EQ(agx_scancap_read(&s, 0, out, 16, seg_view, NULL), 0);
    CHECK_EQ(out[0], 0);
}

static void write_file(const char *dir, const char *name, const struct agxsys_scanout_hdr *h, const uint8_t *raw, uint32_t len)
{
    char path[512];
    FILE *f;

    snprintf(path, sizeof path, "%s/%s", dir, name);
    f = fopen(path, "wb");
    CHECK(f != NULL);
    if (f == NULL)
        return;
    CHECK_EQ(fwrite(h, sizeof *h, 1, f), 1);
    CHECK_EQ(fwrite(raw, 1, len, f), len);
    fclose(f);
}

/* the file agxlog -P writes, filled exactly as agx_wddm_ctl_scanout fills the header, for a frame in each layout; the expected RGBA is written next to it */
static void serve_to_file(const char *dir, const char *name, struct agx_fflip *m, const uint8_t *seg, uint64_t seglen, const uint8_t *want_rgba, uint32_t w, uint32_t h)
{
    struct agx_scancap_src s;
    struct agxsys_scanout_hdr hdr;
    uint8_t *frame;
    uint32_t off = 0, n;
    char fn[64];

    g_seg = (uint8_t *)(uintptr_t)seg;
    g_seg_pa = m->shown_frame.pa;
    g_seg_len = seglen;
    agx_scancap_src_make(m, &s);
    CHECK_EQ(s.status, AGX_SCAN_OK);
    frame = malloc(s.total);
    while ((n = agx_scancap_read(&s, off, frame + off, 4096, seg_view, NULL)) != 0)
        off += n;
    CHECK_EQ(off, s.total);
    memset(&hdr, 0, sizeof hdr);
    hdr.magic = AGXSYS_SCANOUT_MAGIC;
    hdr.version = 1;
    hdr.status = s.status;
    hdr.seq = s.seq;
    hdr.width = s.w;
    hdr.height = s.h;
    hdr.pitch = s.pitch;
    hdr.layout = s.compressed ? AGXSYS_SCANOUT_COMPRESSED : AGXSYS_SCANOUT_LINEAR;
    hdr.format = s.swiz_rb ? AGXSYS_SCANOUT_FMT_RGBA8 : AGXSYS_SCANOUT_FMT_BGRA8;
    hdr.route = s.boot_route ? AGXSYS_SCANOUT_ROUTE_BOOT : AGXSYS_SCANOUT_ROUTE_SLOT;
    hdr.total = s.total;
    hdr.got = s.total;
    hdr.data_bytes = s.data_bytes;
    hdr.tag_bytes = s.tag_bytes;
    hdr.pid = s.pid;
    hdr.addr = (ULONGLONG)s.addr;
    write_file(dir, name, &hdr, frame, s.total);
    snprintf(fn, sizeof fn, "%s.rgba", name);
    {
        struct agxsys_scanout_hdr e = {0};
        e.width = w;
        e.height = h;
        write_file(dir, fn, &e, want_rgba, w * h * 4); /* header only carries w x h for the checker */
    }
    free(frame);
}

static void pixel(uint8_t *bgra, unsigned x, unsigned y)
{
    if (((x / 16) + (y / 16)) % 3) {
        bgra[0] = (uint8_t)(x * 3);
        bgra[1] = (uint8_t)(y * 5);
        bgra[2] = (uint8_t)((x ^ y) * 7);
    } else {
        bgra[0] = 10;
        bgra[1] = 20;
        bgra[2] = 30;
    }
    bgra[3] = 255;
}

TEST(a_frame_in_each_layout_goes_to_a_file_for_the_decoder)
{
    const char *dir = getenv("AGX_SCANCAP_OUT");
    enum { W1 = 100, H1 = 70, PITCH1 = 448, W2 = 256, H2 = 130 };
    static uint8_t lin[PITCH1 * H1], img[W2 * H2 * 4], rgba[W2 * H2 * 4], rgba1[W1 * H1 * 4];
    uint8_t *st;
    struct agx_fbc_surf fs;
    struct agx_fflip m;

    if (dir == NULL) {
        CHECK(1); /* check_scancap_png.sh sets AGX_SCANCAP_OUT and runs the decoder over the files */
        return;
    }
    for (unsigned y = 0; y < H1; y++)
        for (unsigned x = 0; x < W1; x++) {
            uint8_t px[4];

            pixel(px, x, y);
            memcpy(lin + y * PITCH1 + x * 4, px, 4);
            rgba1[(y * W1 + x) * 4 + 0] = px[2];
            rgba1[(y * W1 + x) * 4 + 1] = px[1];
            rgba1[(y * W1 + x) * 4 + 2] = px[0];
            rgba1[(y * W1 + x) * 4 + 3] = 255;
        }
    m = live_machine(AGX_LAYOUT_LINEAR, AGX_FMT_BGRA8_UNORM, W1, H1, PITCH1);
    serve_to_file(dir, "linear.bin", &m, lin, sizeof lin, rgba1, W1, H1);
    for (unsigned y = 0; y < H2; y++)
        for (unsigned x = 0; x < W2; x++) {
            pixel(img + (y * W2 + x) * 4, x, y);
            rgba[(y * W2 + x) * 4 + 0] = img[(y * W2 + x) * 4 + 2];
            rgba[(y * W2 + x) * 4 + 1] = img[(y * W2 + x) * 4 + 1];
            rgba[(y * W2 + x) * 4 + 2] = img[(y * W2 + x) * 4 + 0];
            rgba[(y * W2 + x) * 4 + 3] = 255;
        }
    CHECK_EQ(agx_fbc_layout(&fs, W2, H2, AGX_FBC_BGRA8, 1, 1), AGX_OK);
    st = calloc(1, fs.data_bytes + fs.tag_bytes);
    CHECK_EQ(agx_fbc_encode(&fs, img, sizeof img, 1, st, fs.data_bytes, st + fs.data_bytes, fs.tag_bytes), AGX_OK); /* the codec's own storage: solid and raw records */
    m = live_machine(AGX_LAYOUT_COMPRESSED, AGX_FMT_BGRA8_UNORM, W2, H2, 0);
    m.shown_slot = AGX_DFLIP_SLOT_BOOT;
    serve_to_file(dir, "compressed.bin", &m, st, fs.data_bytes + fs.tag_bytes, rgba, W2, H2);
    free(st);
}
