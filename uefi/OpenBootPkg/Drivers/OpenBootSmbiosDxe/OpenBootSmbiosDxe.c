/** @file
  Publishes the CPU speed and name Windows shows: SMBIOS Type 7 (L2) and Type 4 (one processor structure for the package, one cache structure per cluster) from the
  OPENBOOT_EXT_CPUSPEED record stage 1 writes. No record, no structure: the firmware then publishes no SMBIOS table, as before.

  SPDX-License-Identifier: BSD-2-Clause-Patent
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include "OpenBootSmbiosDxe.h"
#include <Protocol/Smbios.h>
#include <Library/DebugLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>

STATIC
EFI_STATUS
AddStructure (
  IN EFI_SMBIOS_PROTOCOL  *Smbios,
  IN UINT8                *Buf,
  OUT EFI_SMBIOS_HANDLE   *Handle
  )
{
  *Handle = SMBIOS_HANDLE_PI_RESERVED;
  return Smbios->Add (Smbios, NULL, Handle, (EFI_SMBIOS_TABLE_HEADER *)Buf);
}

EFI_STATUS
EFIAPI
OpenBootSmbiosInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  CONST OPENBOOT_CPUSPEED_EXTENSION  *Ext;
  CONST OPENBOOT_SMP_EXTENSION       *Smp;
  EFI_SMBIOS_PROTOCOL                *Smbios;
  EFI_STATUS                         Status;
  UINT8                              Buf[OPENBOOT_SMBIOS_MAX_STRUCTURE];
  EFI_SMBIOS_HANDLE                  Added[OPENBOOT_CPUSPEED_MAX_CLUSTERS + 1];
  UINTN                              AddedCount;
  UINT32                             BootCluster;
  UINT32                             Cluster;
  EFI_SMBIOS_HANDLE                  L2Handle;

  Ext = (CONST VOID *)OpenBootHandoffFindExtension (OpenBootHandoffGet (), OPENBOOT_EXT_CPUSPEED);
  if (Ext == NULL) {
    return EFI_SUCCESS;
  }
  if ((Ext->Header.Size != sizeof (*Ext)) || (Ext->Version != OPENBOOT_CPUSPEED_VERSION)) {
    // A newer (or older) layout than this driver reads: the handoff validator skipped it too. No structures, boot goes on.
    DEBUG ((DEBUG_WARN, "OpenBootSmbiosDxe: CPUSPEED record version %u not understood, no SMBIOS processor data\n", Ext->Version));
    return EFI_SUCCESS;
  }
  Smp = (CONST VOID *)OpenBootHandoffFindExtension (OpenBootHandoffGet (), OPENBOOT_EXT_SMP);
  if ((Smp == NULL) || (Smp->BootCpuIndex >= Ext->CpuCount) || (Smp->BootCpuIndex >= sizeof (Ext->CpuCluster))) {
    return EFI_INVALID_PARAMETER;
  }
  BootCluster = Ext->CpuCluster[Smp->BootCpuIndex];
  Status = gBS->LocateProtocol (&gEfiSmbiosProtocolGuid, NULL, (VOID **)&Smbios);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  //
  // All or nothing: a failure removes what was added, so the table never holds a Type 7 without its Type 4.
  //
  AddedCount = 0;
  L2Handle   = SMBIOS_HANDLE_PI_RESERVED;
  for (Cluster = 0; Cluster < Ext->ClusterCount; ++Cluster) {
    if (OpenBootSmbiosBuildCache (Buf, sizeof (Buf), Ext, Cluster) == 0) {
      Status = EFI_INVALID_PARAMETER;
      goto Rollback;
    }
    Status = AddStructure (Smbios, Buf, &Added[AddedCount]);
    if (EFI_ERROR (Status)) {
      goto Rollback;
    }
    if (Cluster == BootCluster) {
      L2Handle = Added[AddedCount];
    }
    AddedCount++;
  }
  if (OpenBootSmbiosBuildProcessor (Buf, sizeof (Buf), Ext, BootCluster, (UINT16)L2Handle) == 0) {
    Status = EFI_INVALID_PARAMETER;
    goto Rollback;
  }
  Status = AddStructure (Smbios, Buf, &Added[AddedCount]);
  if (EFI_ERROR (Status)) {
    goto Rollback;
  }
  for (Cluster = 0; Cluster < Ext->ClusterCount; ++Cluster) {
    DEBUG ((DEBUG_INFO, "OpenBootSmbiosDxe: cluster %u: %u cores, boot %u MHz, table max %u MHz (0 = unknown)\n",
            Cluster, Ext->Clusters[Cluster].CpuCount, Ext->Clusters[Cluster].BootMhz, Ext->Clusters[Cluster].MaxMhz));
  }
  return EFI_SUCCESS;

Rollback:
  while (AddedCount > 0) {
    Smbios->Remove (Smbios, Added[--AddedCount]);
  }
  return Status;
}
