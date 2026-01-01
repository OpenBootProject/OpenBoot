#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# `sideload image` accepts an image only if it carries main.c's version tag, the marker "##openboot_ver##" and the build tag behind it. The marker must
# therefore occur in an image exactly once, at the real tag: a copy in the check's own strings or in the monitor's help would let any binary built from
# these sources, or a window of junk with that string in it, look like one, and the tag the reply names would be wrong. Usage: check_image_tag.sh [image...];
# by default every image of openboot/build (openboot.bin, openboot-full.bin, openboot-raw.elf) that exists. SKIP (success) when there is none.
set -u
here=$(cd "$(dirname "$0")" && pwd)
build=$here/../../openboot/build
fail=0 n=0
imgs=("$@")
if [ ${#imgs[@]} -eq 0 ]; then
    for f in openboot.bin openboot-full.bin openboot-raw.elf; do [ -f "$build/$f" ] && imgs+=("$build/$f"); done
fi
if [ ${#imgs[@]} -eq 0 ]; then echo "check_image_tag: SKIP (no image built)"; exit 0; fi
# the marker is spelled in two pieces here as well, so this script is not an image either
a='##openboot_'; b='ver##'
for f in "${imgs[@]}"; do
    c=$(grep -aoF "$a$b" "$f" | wc -l)
    if [ "$c" -ne 1 ]; then echo "check_image_tag: $f has the version marker $c times, not once" >&2; fail=1; fi
    n=$((n + 1))
done
[ "$fail" -eq 0 ] && echo "check_image_tag: PASS ($n images, the marker once each)"
exit "$fail"
