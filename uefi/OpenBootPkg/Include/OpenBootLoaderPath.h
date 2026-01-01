/** @file
  The loader path of a boot-policy record: the file the firmware starts on the ESP the record names. One validator for
  the hypervisor (ob-default's ":<path>" suffix, read straight from the NVRAM bytes), the handoff validator and the boot manager.
  Plain C types: it is included from both worlds.

  SPDX-License-Identifier: BSD-2-Clause-Patent
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#ifndef OPENBOOT_LOADER_PATH_H_
#define OPENBOOT_LOADER_PATH_H_

#define OPENBOOT_LOADER_PATH_MAX    96U   // bytes in the record field, with the terminating NUL
// The one limit on a path's characters, everywhere (this validator, ob_settings, the record, tools/macos/obnvram): ob-default is "esp:<GUID>:<path>" =
// 41 characters before the path inside a value of at most 127 characters. tests/dbg_host/test_obnvram.sh compares obnvram's copy of this number.
#define OPENBOOT_LOADER_PATH_CHARS  86U

// 1 when p[0..n) is a loader path: backslash separated starting with a backslash, printable ASCII without the characters FAT and UEFI file
// names refuse (" * / : < > ? |), no empty component, no "..", ends in ".efi" (any case), at most OPENBOOT_LOADER_PATH_CHARS characters.
static inline int
OpenBootLoaderPathValid (
  const unsigned char  *p,
  unsigned int         n
  )
{
  unsigned int  i;

  if ((p == 0) || (n < 6) || (n > OPENBOOT_LOADER_PATH_CHARS) || (p[0] != '\\')) {
    return 0;
  }
  for (i = 0; i < n; ++i) {
    unsigned char  c = p[i];

    if ((c < 0x20) || (c > 0x7E) || (c == '"') || (c == '*') || (c == '/') || (c == ':') || (c == '<') || (c == '>') || (c == '?') || (c == '|')) {
      return 0;
    }
    if ((i + 1 < n) && (c == '.') && (p[i + 1] == '.')) {
      return 0;
    }
    if ((i + 1 < n) && (c == '\\') && (p[i + 1] == '\\')) {
      return 0;
    }
  }
  if ((p[n - 4] != '.') || ((p[n - 3] | 0x20) != 'e') || ((p[n - 2] | 0x20) != 'f') || ((p[n - 1] | 0x20) != 'i') || (p[n - 5] == '\\')) {
    return 0;
  }
  return 1;
}

#endif
