# OpenBoot artwork

- `paw.svg`: the OpenBoot paw mark (own artwork, GPL-2.0-or-later, from the logo set); only its alpha channel is used.
  `tools/ui/gen_ui_assets.py` rasterizes it into the UI asset tables (`openboot/src/ui_assets.c`, generated at build
  time) for the header, the Init page and the boot tile of the macOS volume. The full logo set (colour, mono, lockups,
  PNG, ICO, boot BMPs) is in `assets/logo/`.
- `cat.svg`: Lucide `cat` icon, ISC license, from the Lucide project
  (https://lucide.dev). Rasterized at build time; no Lucide code is linked. Currently unused.
- `wordmark-open.svg`, `wordmark-boot.svg`: the "OpenBoot" wordmark of the final logo lockup (own artwork), outlined
  paths cut from `lockup-dark.svg`, one shared box so the two halves line up. "Open" is Inter Bold and "Boot" is
  JetBrains Mono Bold; both fonts are SIL OFL 1.1 (`tools/ui/fonts/Inter-LICENSE.txt`,
  `tools/ui/fonts/JetBrainsMono-OFL.txt`). Only the outlines are used, no font file is read at run time. The menu
  header draws "Open" in silver and "Boot" in the amber accent.
