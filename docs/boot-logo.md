# Boot logo (BGRT)

Update 2026-12-03 (maintainer decision): every boot picture is the FULL lockup (paw + "OpenBoot" wordmark), dark-theme variant
(silver on black, amber "Boot"), not the paw alone. Source: `openboot/data/lockup-dark-512h.png` (copy of the final
`lockup-dark-512h.png`, transparent background composited on black). The sections below describe the paw-only design;
what changed: BGRT sizes are now 320x106, 480x159, 640x212, 768x254 (generator `tools/bootlogo/gen_bootlogo_data.py`),
selection rule width <= 2/9 of the screen width and height <= 1/6 of the screen height (3456x2234 picks 768x254,
X = 1344, Y = 878, vertical centre still 45%, so the logo bottom edge is at 51% and the Windows spinner area below is
clear); stage 1 (`early_logo*.c`, `fb.c`) uses 640x212 with the retina flag, 320x106 without, the 128 px paw when the
lockup does not fit in 3/4 of the screen, nothing when even that does not fit (`makelogo.py`). Pixel previews:
Still to check on hardware: wordmark legibility and the spinner position below
the wide logo (G3), early logo size on the real panel.

Status: G1 and G3 verified on the M5 Pro (2026-12-02): with BGRT Status = 0 Windows draws the paw itself at boot. With Status = 1 the screen stayed black (bootmgr trusts the firmware to have drawn it, and the firmware's draw does not survive until bootmgr). G2, G4, G5 and the spinner placement are still to be checked.

## What exists

- Stage 1 (`openboot/src/fb.c`, `openboot/data/makelogo.py`): RGBA rasters `bootlogo_{48,128,256}.bin`,
  blitted centred on the m1n1-derived framebuffer. This is the stage-1 splash, not UEFI. It used to be an
  "OB" rounded square; it is now the paw, rendered by `makelogo.py` (deterministic, Pillow only) from
  `openboot/data/logo-mono-white-1024.png` (copy of the final mono-white 1024 png) on opaque black. Same
  sizes and raster format as before, `fb.c` is unchanged.
- The framebuffer reaches UEFI through the handoff (`OpenBootHandoff.h`: FrameBufferBase/Size/Width/
  Height/Stride, PixelFormat). `OpenBootGopDxe` wraps it as a GOP with one mode (3456x2234 on the M5 Pro,
  pitch 13824, 30 bpp class, docs-src/m5/hardware-results.md). Depex is TRUE.
- No BGRT, no boot-logo or Logo.efi code existed anywhere in `uefi/` (`OpenBootAcpiDxe` builds FADT,
  GTDT, MADT, DBG2, PPTT and SSDTs only).
- Final artwork: `~/oss-logo/final/boot/boot-logo-{128,192,256}.bmp` (24-bit, uncompressed,
  BITMAPINFOHEADER, black background, white paw), also `menu-mark-256.bmp` (identical image content).

## What Windows needs from BGRT (ACPI 6.5 5.2.22; Microsoft boot-graphics guidance)

- Table "BGRT", revision 1, length 56: header, Version u16 = 1, Status u8, ImageType u8 = 0 (BMP),
  ImageAddress u64, ImageOffsetX u32, ImageOffsetY u32.
- Status bit 0 = the firmware displayed the image; bits 1-2 = clockwise orientation (0 for us).
- Image: BMP in memory the OS preserves. We use EfiACPIReclaimMemory (EDK2's own BootLogoLib uses
  EfiBootServicesData; Reclaim is the conservative choice, it survives until the OS has parsed ACPI).
- BMP flavour: 24 bpp, BI_RGB (no compression), 40-byte BITMAPINFOHEADER, bottom-up rows padded to 4
  bytes, no colour space/V4/V5 header, no palette. The builder rejects anything else.
- Offsets are in pixels of the current GOP mode, relative to the top-left. The image must fit the screen.
- Windows draws the BGRT image itself at the given offset and puts its spinner below it, so the firmware
  copy only has to look the same and sit at the same place (otherwise the logo "jumps" at the hand-over).
  The Windows spinner position is not specified; the placement below is a guess that needs the
  panel check (gate G3).
- Not verified (no source in the repo, do not rely): any hard size limit on the BMP, and whether Windows
  honours BGRT under Secure Boot differently. The BMP lives in firmware memory and is not an executable
  image, so no signature is involved and Secure Boot state is expected to be irrelevant, but this is
  hardware gate G5.

## Panel implications (3456x2234)

- 2x-class panel; a 320 px logo is 9.3% of the width. Embedded sizes: 128/192/256/320/384. Selection rule in
  `BootLogoSelect`: the largest logo with width <= W/10 and height <= H/6. 3456x2234 picks 320 (384 is
  excluded by the height: 2234/6 = 372), 1920x1080 picks 128, 5120x2880 picks 384.
- Centred horizontally. Vertically the logo centre is placed at 45% of the height, leaving room for the
  Windows spinner below (y = H*45/100 - h/2). 3456x2234, 320 px: X = 1568, Y = 845.
- The mark is white on black, matching the black Windows boot background; no alpha is needed.

## Design

New driver `OpenBootBootLogoDxe` (depex: GOP and ACPI table protocols; a separate driver because the GOP
driver may dispatch after `OpenBootAcpiDxe`, which has no GOP dependency):

1. pick the embedded BMP for the GOP mode, compute the offsets;
2. draw it with `Gop->Blt` (BufferToVideo, BMP converted to a top-down BGRA buffer);
3. copy the BMP into EfiACPIReclaimMemory and install the BGRT via EFI_ACPI_TABLE_PROTOCOL, status = 0 always (see Status line at the top: 1 gave a black screen on the M5 Pro)
   if the draw succeeded.

`BootLogo.c` holds the pure parts (validate, select, layout, BMP to Blt, BGRT build) and is host-tested
(`uefi/tests/test_bootlogo.c`). `tools/bootlogo/gen_bootlogo_data.py` converts the final BMPs (128/192/256) and renders 320/384 from the
1024 px paw into `BootLogoData.c` (verified against the source BMPs by `tools/bootlogo/test_gen.py`).

## Size cost (host build, RELEASE_CLANGDWARF, OPENBOOT_ACPI_MADT=TRUE, FD_BASE default)

- OpenBootBootLogoDxe.efi about 1.1 MB raw (all five sizes; the mono image compresses well).
- FVMAIN_COMPACT: 0x120640 taken of 0x7e0000 (about 7.1 MB free); the 8 MiB FD still builds.
- SEC headroom (`uefi/tests/check_sec_headroom.sh`): PASS, text 44640 of 47104, 2464 bytes free (SEC is untouched by this change).

## Hardware gates (for the scheduler)

- G1 log: `OpenBootBootLogo: gop WxH logo N offset X,Y blt <status> bgrt <status>`; expect 3456x2234, 320,
  1568,845, Success, Success.
- G0 stage-1 splash: the paw (not the OB square) at boot, white on black.
- G2 panel in OpenBoot/UEFI: paw drawn, white on black, centred, not distorted, no leftover garbage; check
  that nothing later (GraphicsConsole, boot manager) wipes it before the OS loader, and say when it goes.
- G3 Windows boot: the logo shown is the paw (not the Windows logo), no visible jump between firmware and
  Windows copy, spinner not overlapping it.
- G4 in Windows: dump ACPI BGRT (`Get-WmiObject`/RWEverything-style raw table read, or the EL2 table dump),
  confirm Status=1, ImageAddress inside a reclaim region, checksum valid.
- G5 repeat G3 with Secure Boot ON (the installed Windows must boot SB ON anyway).
