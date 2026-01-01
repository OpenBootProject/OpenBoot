/** @file
  Passive, read-only bootmgfw trace for the A8 hardware gate
  (PHASE-A-PLAN 6 mandatory firmware evidence).

  Wraps gBS->LoadImage/gBS->StartImage while this DXE driver is resident (the
  driver is compiled into the FD only under SECURE_BOOT_ENABLE, so
  capability-off builds contain none of this). The wrappers call the original
  services unconditionally, on every path, and never modify the image, the
  device path, the variables or any state: they only read the file buffer
  LoadImage was handed, hash it, and print. The original return status is
  returned untouched.

  SPDX-License-Identifier: BSD-2-Clause-Patent
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#ifndef OPENBOOT_SECURE_BOOT_TRACE_H_
#define OPENBOOT_SECURE_BOOT_TRACE_H_

/**
  Install the LoadImage/StartImage wrappers.

  @param[in]  SecureBootMode  The SecureBoot mode variable value read after
                              provisioning (1 only on the one-shot ON boot).
                              Decides whether a successful LoadImage of the
                              reviewed bootmgfw may log "(db/dbx verification
                              accepted)"; an OFF boot never claims that.
**/
VOID
EFIAPI
ObSbBootmgfwTraceInstall (
  IN UINT8  SecureBootMode
  );

#endif
