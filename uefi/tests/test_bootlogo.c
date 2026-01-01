// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host tests for the boot logo helpers (BootLogo.c) and the generated payload (BootLogoData.c). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <PiDxe.h>
#include <IndustryStandard/Acpi65.h>
#include <Library/BaseMemoryLib.h>
#include "BootLogo.h"

VOID *EFIAPI ZeroMem(VOID *Buffer, UINTN Length) { return memset(Buffer, 0, Length); }
VOID *EFIAPI CopyMem(VOID *Dest, CONST VOID *Src, UINTN Length) { return memmove(Dest, Src, Length); }

#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

/* A 3x2 bottom-up BMP: file row 0 is the bottom scanline. Row size 12 (9 + 3 pad). */
static uint8_t tiny[54 + 24];
static void make_tiny(void)
{
    memset(tiny, 0, sizeof(tiny));
    memcpy(tiny, "BM", 2);
    uint32_t v[] = { sizeof(tiny), 0, 54, 40, 3, 2 };
    memcpy(tiny + 2, &v[0], 4); memcpy(tiny + 10, &v[2], 4); memcpy(tiny + 14, &v[3], 4);
    memcpy(tiny + 18, &v[4], 4); memcpy(tiny + 22, &v[5], 4);
    tiny[26] = 1; tiny[28] = 24;
    uint32_t sz = 24; memcpy(tiny + 34, &sz, 4);
    /* bottom row: B,G,R of pixel x = (x+1, 0, 0) */
    for (int x = 0; x < 3; x++) tiny[54 + x * 3] = (uint8_t)(x + 1);
    /* top row: red = 0x10 + x */
    for (int x = 0; x < 3; x++) tiny[54 + 12 + x * 3 + 2] = (uint8_t)(0x10 + x);
}

static void validate(void)
{
    UINT32 w, h;
    make_tiny();
    CHECK(BootLogoBmpValidate(tiny, sizeof(tiny), &w, &h) == EFI_SUCCESS && w == 3 && h == 2);
    uint8_t bad[sizeof(tiny)];
    memcpy(bad, tiny, sizeof(tiny)); bad[28] = 32;
    CHECK(BootLogoBmpValidate(bad, sizeof(bad), &w, &h) != EFI_SUCCESS);       /* 32 bpp */
    memcpy(bad, tiny, sizeof(tiny)); bad[30] = 1;
    CHECK(BootLogoBmpValidate(bad, sizeof(bad), &w, &h) != EFI_SUCCESS);       /* compressed */
    memcpy(bad, tiny, sizeof(tiny)); bad[25] = 0x80;
    CHECK(BootLogoBmpValidate(bad, sizeof(bad), &w, &h) != EFI_SUCCESS);       /* top-down (negative height) */
    memcpy(bad, tiny, sizeof(tiny)); bad[0] = 'X';
    CHECK(BootLogoBmpValidate(bad, sizeof(bad), &w, &h) != EFI_SUCCESS);
    CHECK(BootLogoBmpValidate(tiny, sizeof(tiny) - 1, &w, &h) != EFI_SUCCESS); /* size mismatch */
    memcpy(bad, tiny, sizeof(tiny)); bad[14] = 124;
    CHECK(BootLogoBmpValidate(bad, sizeof(bad), &w, &h) != EFI_SUCCESS);       /* V5 header */
    CHECK(BootLogoBmpValidate(NULL, 0, &w, &h) != EFI_SUCCESS);
}

static void to_blt(void)
{
    EFI_GRAPHICS_OUTPUT_BLT_PIXEL px[6];
    make_tiny();
    CHECK(BootLogoBmpToBlt(tiny, sizeof(tiny), px, 5) != EFI_SUCCESS);
    CHECK(BootLogoBmpToBlt(tiny, sizeof(tiny), px, 6) == EFI_SUCCESS);
    CHECK(px[0].Red == 0x10 && px[2].Red == 0x12 && px[0].Blue == 0);          /* output row 0 = top = file row 1 */
    CHECK(px[3].Blue == 1 && px[5].Blue == 3 && px[3].Red == 0 && px[3].Reserved == 0);
}

static void select_layout(void)
{
    CONST BOOT_LOGO_ENTRY l[] = { {320,106,0,0}, {480,159,0,0}, {640,212,0,0}, {768,254,0,0} };
    CHECK(BootLogoSelect(l, 4, 3456, 2234) == 3);                              /* 768 wide on the M5 Pro panel (22% of the width) */
    CHECK(BootLogoSelect(l, 4, 5120, 2880) == 3);
    CHECK(BootLogoSelect(l, 4, 1920, 1080) == 0);                              /* 426 px max */
    CHECK(BootLogoSelect(l, 4, 2560, 1440) == 1);                              /* 568 px max */
    CHECK(BootLogoSelect(l, 4, 1280, 600) == MAX_UINTN);                       /* 100 px high, nothing fits */
    CHECK(BootLogoSelect(l, 4, 1280, 720) == MAX_UINTN);                       /* 284 px wide max */
    CHECK(BootLogoSelect(l, 0, 3456, 2234) == MAX_UINTN);
    UINT32 x, y;
    CHECK(BootLogoLayout(3456, 2234, 768, 254, &x, &y) == EFI_SUCCESS);
    CHECK(x == 1344 && y == 878);                                              /* centre at 45% of the height: 1005 - 127 */
    CHECK(y + 254 < 2234 / 2 + 20);                                            /* bottom edge near the middle, spinner area below clear */
    CHECK(BootLogoLayout(100, 100, 100, 100, &x, &y) == EFI_SUCCESS && x == 0 && y == 0);
    CHECK(BootLogoLayout(100, 100, 100, 60, &x, &y) == EFI_SUCCESS && y == 15);
    CHECK(BootLogoLayout(100, 100, 100, 90, &x, &y) == EFI_SUCCESS && y == 0);  /* clamped to the top */
    CHECK(BootLogoLayout(100, 100, 101, 10, &x, &y) != EFI_SUCCESS);
}

static void bgrt(void)
{
    EFI_ACPI_6_5_BOOT_GRAPHICS_RESOURCE_TABLE t;
    uint8_t sum = 0;
    CHECK(sizeof(t) == 56);
    CHECK(BootLogoBgrtBuild(&t, 0x80000000ULL, 1600, 877, TRUE) == EFI_SUCCESS);
    CHECK(memcmp(&t.Header.Signature, "BGRT", 4) == 0 && t.Header.Length == 56 && t.Header.Revision == 1);
    CHECK(t.Version == 1 && t.Status == 1 && t.ImageType == 0);
    CHECK(t.ImageAddress == 0x80000000ULL && t.ImageOffsetX == 1600 && t.ImageOffsetY == 877);
    for (unsigned i = 0; i < sizeof(t); i++) sum += ((uint8_t *)&t)[i];
    CHECK(sum == 0);
    CHECK(BootLogoBgrtBuild(&t, 1, 0, 0, FALSE) == EFI_SUCCESS && t.Status == 0);
    CHECK(BootLogoBgrtBuild(&t, 0, 0, 0, TRUE) != EFI_SUCCESS);
}

static void payload(void)
{
    CHECK(gBootLogoCount == 4);
    for (UINTN i = 0; i < gBootLogoCount; i++) {
        UINT32 w, h;
        CHECK(BootLogoBmpValidate(gBootLogos[i].Bmp, gBootLogos[i].BmpSize, &w, &h) == EFI_SUCCESS);
        CHECK(w == gBootLogos[i].Width && h == gBootLogos[i].Height && w > 2 * h);   /* wide lockup */
        if (i) CHECK(w > gBootLogos[i - 1].Width);
        CHECK(gBootLogos[i].BmpSize == 54 + (size_t)w * 3 * h);                /* widths are multiples of 4 */
    }
}

int main(void)
{
    validate(); to_blt(); select_layout(); bgrt(); payload();
    puts("test_bootlogo: ok");
    return 0;
}
