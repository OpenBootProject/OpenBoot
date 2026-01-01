/** @file
  The SSDT "CPUS": one ACPI0007 processor device per guest CPU, built with AmlLib from the OPENBOOT_EXT_CPUPERF record.

  The ASL it encodes (design D§5.7.2; Microsoft requires each processor as a Device with _HID ACPI0007 and a _UID that matches its
  MADT entry, F17):
    Scope (\_SB) {
      Device (C000) { Name (_HID, "ACPI0007") Name (_UID, 0) }      // _UID == MADT GICC AcpiProcessorUid (Madt.c) == PPTT AcpiProcessorId
      ...
      Device (C00F) { Name (_HID, "ACPI0007") Name (_UID, 15) } }

  Stage 1 adds nothing else: no _CPC, no _PSD, no _STA, no methods. Stage 2 (, flag OPENBOOT_ACPI_CPPC, needs
  OPENBOOT_ACPI_CPUS) adds, to the same nodes and only when the record has OPENBOOT_CPUPERF_CPPC_VALID:
    Name (_CPC, Package { 23, 3, Highest, Nominal, LowestNonlinear, Lowest, <Guaranteed>, <Desired>, <Minimum>, <Maximum>, <null>,
                          <null>, <null>, <RefCounter>, <DelCounter>, <PerfLimited>, <CppcEnable>, 0, <null>, <null>, 0, LowestFreq, NominalFreq })
    Name (_PSD, Package { Package { 5, 0, <cluster index>, 0xFE (HW_ALL), <guest CPUs of the cluster> } })
  <reg> is a Generic Register in SystemMemory at CppcBase + 0x40 * cpu + offset (CpuSsdt.h CPUS_CPPC_*; 32 bit with DWORD access, 64 bit
  with QWORD access); <null> is the NULL resource (SystemMemory, 0, 0, 0, 0). Performance unit MHz (R-C3): Lowest = LowestNonlinear =
  StateKhz[0] / 1000, Nominal = Highest = StateKhz[CeilingIndex] / 1000 (CppcMaxIndex == CeilingIndex in this image). HW_ALL because EL2
  combines the per-CPU requests of a cluster (R-C2; SW_ANY 0xFD is the one-line fallback). The registers do not exist on hardware: EL2
  must trap the window (stage 2b, next plan); without that the objects must not be published (the flag is off by default).
  Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with EL2-backed registers), later a native
  Windows driver. This table itself is not a shim: it describes the processors as they are. Whether Windows changes behaviour for
  ACPI0007 devices without _CPC is UNRESOLVED (U-B11, hardware gate H7); whether it evaluates a SystemMemory _CPC without a PEP is
  UNRESOLVED (U-C1, gate H-S1).
  The platform-wide \_SB._OSC (U-C9: Windows grants no CPPC revision without it) is NOT in this table: CpusOscSsdtBuild below emits it as a
  second SSDT (source CpusOsc.asl); this table still has no _OSC object.

  SPDX-License-Identifier: BSD-2-Clause-Patent
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include "OpenBootAcpiDxe.h"
#include "AcpiTable.h"

#if defined(OPENBOOT_ACPI_MADT)

#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include "CpuSsdt.h"

EFI_STATUS
EFIAPI
CpusSsdtAddCpus (
  IN  AML_OBJECT_NODE_HANDLE              Scope,
  IN  CONST OPENBOOT_CPUPERF_EXTENSION    *Cp,
  OUT AML_OBJECT_NODE_HANDLE              Devices[CPUS_SSDT_MAX_CPUS]
  )
{
  EFI_STATUS              Status;
  AML_OBJECT_NODE_HANDLE  Device;
  AML_OBJECT_NODE_HANDLE  Found[CPUS_SSDT_MAX_CPUS];
  UINT32                  Index;
  UINT32                  Count;
  CHAR8                   Name[5];

  if ((Scope == NULL) || (Cp == NULL) || (Devices == NULL) || (Cp->CpuCount == 0) || (Cp->CpuCount > CPUS_SSDT_MAX_CPUS)) {
    return EFI_INVALID_PARAMETER;
  }
  Count = Cp->CpuCount;
  for (Index = 0; Index < CPUS_SSDT_MAX_CPUS; Index++) {
    Found[Index] = NULL;
  }
  for (Index = 0; Index < Count; Index++) {
    // "C" and three upper-case hex digits: C000 .. C011.
    Name[0] = 'C';
    Name[1] = "0123456789ABCDEF"[(Index >> 8) & 0xF];
    Name[2] = "0123456789ABCDEF"[(Index >> 4) & 0xF];
    Name[3] = "0123456789ABCDEF"[Index & 0xF];
    Name[4] = 0;
    Status  = AmlCodeGenDevice (Name, Scope, &Device);
    if (EFI_ERROR (Status)) return Status;
    Status = AmlCodeGenNameString ("_HID", "ACPI0007", Device, NULL);
    if (EFI_ERROR (Status)) return Status;
    Status = AmlCodeGenNameInteger ("_UID", Index, Device, NULL);
    if (EFI_ERROR (Status)) return Status;
    Found[Index] = Device;
  }
  for (Index = 0; Index < CPUS_SSDT_MAX_CPUS; Index++) {
    Devices[Index] = Found[Index];
  }
  return EFI_SUCCESS;
}

#if defined(OPENBOOT_ACPI_CPPC)

//
// Checks the part of the record that _CPC and _PSD read (the handoff validator already checks most of it; the generator does not rely
// on that): a window that holds one block per CPU, 8-byte aligned and not wrapping, every CPU in a cluster of the record, every used
// cluster with a ceiling inside its table and Lowest and Nominal of at least 1 MHz (a zero integer is refused by AmlCreateCpcNode). At
// most CPUS_CPPC_MAX_CPUS CPUs: the EL2 register model serves 18 blocks, and a CPU past them would read 0 counters forever (S-6, T21 S1).
// A failure here is not fatal to the install: CpusSsdtBuild builds the plain table instead (S-6, T21 S2).
//
STATIC
EFI_STATUS
CppcRecordCheck (
  IN CONST OPENBOOT_CPUPERF_EXTENSION  *Cp
  )
{
  UINT32  Index;
  UINT32  Cl;

  if (((Cp->Flags & OPENBOOT_CPUPERF_CPPC_VALID) == 0) ||
      (Cp->ClusterCount == 0) || (Cp->ClusterCount > OPENBOOT_CPUPERF_MAX_CLUSTERS) ||
      (Cp->CpuCount > CPUS_CPPC_MAX_CPUS) ||
      ((Cp->CppcBase & 7U) != 0) ||
      (Cp->CppcSize < (UINT64)CPUS_CPPC_STRIDE * Cp->CpuCount) ||
      (Cp->CppcBase + Cp->CppcSize < Cp->CppcBase))
  {
    return EFI_INVALID_PARAMETER;
  }
  for (Index = 0; Index < Cp->CpuCount; Index++) {
    Cl = Cp->CpuCluster[Index];
    if ((Cl >= Cp->ClusterCount) ||
        (Cp->Clusters[Cl].StateCount == 0) || (Cp->Clusters[Cl].StateCount > OPENBOOT_CPUPERF_MAX_STATES) ||
        (Cp->Clusters[Cl].CeilingIndex >= Cp->Clusters[Cl].StateCount) ||
        ((Cp->Clusters[Cl].StateKhz[0] / 1000U) == 0) ||
        (Cp->Clusters[Cl].StateKhz[Cp->Clusters[Cl].CeilingIndex] < Cp->Clusters[Cl].StateKhz[0]))
    {
      return EFI_INVALID_PARAMETER;
    }
  }
  return EFI_SUCCESS;
}

STATIC
VOID
CppcSetRegister (
  OUT EFI_ACPI_6_4_GENERIC_ADDRESS_STRUCTURE  *Gas,
  IN  UINT8                                   Width,
  IN  UINT64                                  Address
  )
{
  Gas->AddressSpaceId    = EFI_ACPI_6_5_SYSTEM_MEMORY;
  Gas->RegisterBitWidth  = Width;
  Gas->RegisterBitOffset = 0;
  Gas->AccessSize        = (Width == 64) ? EFI_ACPI_6_5_QWORD : EFI_ACPI_6_5_DWORD;
  Gas->Address           = Address;
}

//
// AmlLib's AmlCreateCpcNode writes an all-zero register field as an Integer 0, and the public API cannot reach a package element. Windows
// ARM64 fxppm.sys has no Integer row for _CPC element 12 (CounterWraparoundTime): only a Buffer (register) is accepted there, and one
// unmatched element rejects the whole _CPC (cpu-cppc-fxppm-gates.md, HW narrowing 2026-11-14, N2). So after AmlCreateCpcNode element 12
// is swapped for a copy of element 11 (TimeWindow, the NULL register ResourceTemplate(){Register(SystemMemory,0,0,0,,)}). These four
// AmlLib functions (and public AmlCloneTree/AmlDetachNode/AmlDeleteTree) are exported by the pinned AmlLib (DynamicTablesPkg/Library/Common/AmlLib, AmlCoreInterface.h) but not declared in
// the public header; the prototypes below are copied from it and EAmlParseIndexTerm1 is 1 (AmlDefines.h).
EFI_STATUS EFIAPI AmlVarListAddBefore (IN AML_NODE_HANDLE Node, IN AML_NODE_HANDLE NewNode);
AML_NODE_HANDLE EFIAPI AmlGetNextVariableArgument (IN AML_NODE_HANDLE Node, IN AML_NODE_HANDLE CurrVarArg);
AML_NODE_HANDLE EFIAPI AmlGetFixedArgument (IN AML_OBJECT_NODE_HANDLE ObjectNode, IN UINT32 Index);

#define CPC_ELEMENT_TIME_WINDOW          11U
#define CPC_ELEMENT_COUNTER_WRAPAROUND   12U

STATIC
EFI_STATUS
CppcWraparoundToRegister (
  IN AML_OBJECT_NODE_HANDLE  CpcNode
  )
{
  EFI_STATUS       Status;
  AML_NODE_HANDLE  Package;
  AML_NODE_HANDLE  Element;
  AML_NODE_HANDLE  TimeWindow;
  AML_NODE_HANDLE  Clone;
  UINT32           Index;

  Package = AmlGetFixedArgument (CpcNode, 1);
  if (Package == NULL) return EFI_NOT_FOUND;
  Element    = NULL;
  TimeWindow = NULL;
  for (Index = 0; Index <= CPC_ELEMENT_COUNTER_WRAPAROUND; Index++) {
    Element = AmlGetNextVariableArgument (Package, Element);
    if (Element == NULL) return EFI_NOT_FOUND;
    if (Index == CPC_ELEMENT_TIME_WINDOW) TimeWindow = Element;
  }
  Status = AmlCloneTree (TimeWindow, &Clone);
  if (EFI_ERROR (Status)) return Status;
  // Not AmlReplaceVariableArgument: in this AmlLib it links the new node after the old node's successor (RemoveEntryList returns the next link).
  Status = AmlVarListAddBefore (Element, Clone);
  if (!EFI_ERROR (Status)) Status = AmlDetachNode (Element);
  if (EFI_ERROR (Status)) {
    AmlDeleteTree (Clone);
    return Status;
  }
  return AmlDeleteTree (Element);
}

// Adds Name (_CPC, ...) and Name (_PSD, ...) to every device of Devices[0 .. CpuCount - 1] (CpusSsdtAddCpus' handles). The record must
// have passed CppcRecordCheck. The unsupported optional registers stay all-zero in AML_CPC_INFO, which AmlLib encodes as the NULL
// resource.
//
// UNRESOLVED U-C9: whether Windows needs a platform \_SB._OSC grant ("Flexible Address Space for CPPC Registers", ACPI 6.5 8.4.6.1) before
// it uses a non-PCC _CPC, and the bit positions of that grant, are unknown (design-stage2-cppc.md S15 B3). No _OSC object is emitted
// here and no bit number is guessed; hardware gate H-S1 decides, and U-C9 is examined first if it is negative.
//
STATIC
EFI_STATUS
CppcAddObjects (
  IN CONST OPENBOOT_CPUPERF_EXTENSION  *Cp,
  IN AML_OBJECT_NODE_HANDLE            Devices[CPUS_SSDT_MAX_CPUS]
  )
{
  EFI_STATUS    Status;
  UINT32        Index;
  UINT32        Cl;
  UINT32        InCluster[OPENBOOT_CPUPERF_MAX_CLUSTERS];
  UINT64        Block;
  AML_CPC_INFO  Cpc;
  AML_PSD_INFO  Psd;
  AML_OBJECT_NODE_HANDLE  CpcNode;

  for (Cl = 0; Cl < OPENBOOT_CPUPERF_MAX_CLUSTERS; Cl++) {
    InCluster[Cl] = 0;
  }
  for (Index = 0; Index < Cp->CpuCount; Index++) {
    InCluster[Cp->CpuCluster[Index]]++;
  }
  for (Index = 0; Index < Cp->CpuCount; Index++) {
    Cl    = Cp->CpuCluster[Index];
    Block = Cp->CppcBase + (UINT64)CPUS_CPPC_STRIDE * Index;

    SetMem (&Cpc, sizeof (Cpc), 0);
    Cpc.Revision                  = EFI_ACPI_6_5_AML_CPC_REVISION;
    Cpc.LowestPerformanceInteger  = Cp->Clusters[Cl].StateKhz[0] / 1000U;
    Cpc.LowestNonlinearPerformanceInteger = Cpc.LowestPerformanceInteger;
    Cpc.NominalPerformanceInteger = Cp->Clusters[Cl].StateKhz[Cp->Clusters[Cl].CeilingIndex] / 1000U;
    Cpc.HighestPerformanceInteger = Cpc.NominalPerformanceInteger;   // CppcMaxIndex == CeilingIndex (R-C3)
    Cpc.LowestFrequencyInteger    = Cpc.LowestPerformanceInteger;
    Cpc.NominalFrequencyInteger   = Cpc.NominalPerformanceInteger;
    CppcSetRegister (&Cpc.GuaranteedPerformanceRegister, 32, Block + CPUS_CPPC_GUARANTEED);
    CppcSetRegister (&Cpc.DesiredPerformanceRegister, 32, Block + CPUS_CPPC_DESIRED);
    CppcSetRegister (&Cpc.MinimumPerformanceRegister, 32, Block + CPUS_CPPC_MINIMUM);
    CppcSetRegister (&Cpc.MaximumPerformanceRegister, 32, Block + CPUS_CPPC_MAXIMUM);
    CppcSetRegister (&Cpc.ReferencePerformanceCounterRegister, 64, Block + CPUS_CPPC_REF_CTR);
    CppcSetRegister (&Cpc.DeliveredPerformanceCounterRegister, 64, Block + CPUS_CPPC_DEL_CTR);
    CppcSetRegister (&Cpc.PerformanceLimitedRegister, 32, Block + CPUS_CPPC_PERF_LIMITED);
    CppcSetRegister (&Cpc.CPPCEnableRegister, 32, Block + CPUS_CPPC_ENABLE);
    // PerformanceReductionTolerance, TimeWindow, AutonomousActivityWindow, EnergyPerformancePreference: NULL resource.
    // AutonomousSelectionEnable 0, ReferencePerformance 0 (the reference counter counts at Nominal): zero integers (fxppm has Integer rows
    // for both). CounterWraparoundTime is made a NULL register after the call (CppcWraparoundToRegister).
    Status = AmlCreateCpcNode (&Cpc, (AML_NODE_HANDLE)Devices[Index], &CpcNode);
    if (EFI_ERROR (Status)) return Status;
    Status = CppcWraparoundToRegister (CpcNode);
    if (EFI_ERROR (Status)) return Status;

    Psd.Revision  = EFI_ACPI_6_5_AML_PSD_REVISION;
    Psd.Domain    = Cl;
    Psd.CoordType = ACPI_AML_COORD_TYPE_HW_ALL;   // 0xFE: EL2 combines the requests of a cluster (R-C2)
    Psd.NumProc   = InCluster[Cl];
    Status        = AmlCreatePsdNode (&Psd, (AML_NODE_HANDLE)Devices[Index], NULL);
    if (EFI_ERROR (Status)) return Status;
  }
  return EFI_SUCCESS;
}


//
// \_SB._OSC (platform-wide, UUID 0811B06E-4A27-44F9-8D60-3CBBC22E7B48), a second SSDT "OSC     " next to CPUS (research doc
// cpu-cppc-windows-ignores.md: without it Windows records no CPPC revision and never touches the _CPC window). It grants CPPC (DWORD2
// bit 5), CPPC v2 (bit 6) and flexible address space for CPPC registers (bit 14) and nothing else: the request's DWORD2 is ANDed with
// 0x4060, DWORD1 keeps only the Query bit of the request (bits 1..4 cleared) and gains bit 3 for a revision other than 1, bit 4 when a
// bit was masked, bit 2 for another UUID; a DWORD3 (platform control) is zeroed. The ASL source is CpusOsc.asl next to this file;
// the blob is its iasl 20250404 output and uefi/tests/test_cppc_osc.c compares them when iasl is installed. An OperationRegion at
// CppcBase + CPUS_OSC_TRACE_OFFSET holds four DWORDs {evaluation count, last request DWORD2, last returned DWORD2, last request DWORD1}
// that EL2 sees in the trapped window; the region address is the QWORD at CPUS_OSC_ADDR_OFFSET of the blob.
// Shim reason: the platform firmware of a real machine publishes _OSC; ours has an empty DSDT. Exit path: a DSDT with \_SB._OSC.
//
STATIC CONST UINT8  mCpusOscSsdt[] = {
  0x53,0x53,0x44,0x54,0x30,0x01,0x00,0x00,0x02,0x07,0x4f,0x50,0x45,0x4e,0x42,0x54,
  0x4f,0x53,0x43,0x20,0x20,0x20,0x20,0x20,0x01,0x00,0x00,0x00,0x49,0x4e,0x54,0x4c,
  0x04,0x04,0x25,0x20,0x10,0x4b,0x10,0x5c,0x5f,0x53,0x42,0x5f,0x5b,0x80,0x4f,0x53,
  0x43,0x4d,0x00,0x0e,0xc0,0x0f,0x20,0x01,0xf0,0x01,0x00,0x00,0x0a,0x10,0x5b,0x81,
  0x1a,0x4f,0x53,0x43,0x4d,0x03,0x4f,0x53,0x43,0x4e,0x20,0x4f,0x53,0x43,0x32,0x20,
  0x4f,0x53,0x43,0x33,0x20,0x4f,0x53,0x43,0x51,0x20,0x14,0x45,0x0d,0x5f,0x4f,0x53,
  0x43,0x04,0xa0,0x08,0x95,0x87,0x6b,0x0a,0x08,0xa4,0x6b,0x8a,0x6b,0x00,0x43,0x44,
  0x57,0x31,0x8a,0x6b,0x0a,0x04,0x43,0x44,0x57,0x32,0xa0,0x46,0x0a,0x93,0x68,0x11,
  0x13,0x0a,0x10,0x6e,0xb0,0x11,0x08,0x27,0x4a,0xf9,0x44,0x8d,0x60,0x3c,0xbb,0xc2,
  0x2e,0x7b,0x48,0x72,0x4f,0x53,0x43,0x4e,0x01,0x4f,0x53,0x43,0x4e,0x70,0x43,0x44,
  0x57,0x31,0x4f,0x53,0x43,0x51,0x70,0x43,0x44,0x57,0x32,0x4f,0x53,0x43,0x32,0x7b,
  0x43,0x44,0x57,0x31,0x0c,0xe1,0xff,0xff,0xff,0x43,0x44,0x57,0x31,0xa0,0x10,0x92,
  0x93,0x69,0x01,0x7d,0x43,0x44,0x57,0x31,0x0a,0x08,0x43,0x44,0x57,0x31,0x7b,0x43,
  0x44,0x57,0x32,0x0b,0x60,0x40,0x60,0xa0,0x13,0x92,0x93,0x60,0x43,0x44,0x57,0x32,
  0x7d,0x43,0x44,0x57,0x31,0x0a,0x10,0x43,0x44,0x57,0x31,0x70,0x60,0x43,0x44,0x57,
  0x32,0x70,0x60,0x4f,0x53,0x43,0x33,0xa0,0x29,0x92,0x95,0x87,0x6b,0x0a,0x0c,0x8a,
  0x6b,0x0a,0x08,0x43,0x44,0x57,0x33,0xa0,0x19,0x92,0x93,0x43,0x44,0x57,0x33,0x00,
  0x7d,0x43,0x44,0x57,0x31,0x0a,0x10,0x43,0x44,0x57,0x31,0x70,0x00,0x43,0x44,0x57,
  0x33,0xa1,0x0c,0x7d,0x43,0x44,0x57,0x31,0x0a,0x04,0x43,0x44,0x57,0x31,0xa4,0x6b
};

EFI_STATUS
EFIAPI
CpusOscSsdtBuild (
  IN CONST OPENBOOT_CPUPERF_EXTENSION  *Cp,
  OUT EFI_ACPI_DESCRIPTION_HEADER      **Table
  )
{
  UINT8   *Copy;
  UINT64  Addr;

  if (Table == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  *Table = NULL;
  if ((Cp == NULL) || ((Cp->Flags & OPENBOOT_CPUPERF_CPPC_VALID) == 0)) {
    return EFI_INVALID_PARAMETER;
  }
  //
  // Same record gate as the _CPC objects (no _CPC, no reason for an _OSC), and the four trace words must lie inside the window.
  //
  if (EFI_ERROR (CppcRecordCheck (Cp)) ||
      (Cp->CppcSize < (UINT64)CPUS_OSC_TRACE_OFFSET + CPUS_OSC_TRACE_SIZE))
  {
    return EFI_UNSUPPORTED;
  }
  Copy = AllocateCopyPool (sizeof (mCpusOscSsdt), mCpusOscSsdt);
  if (Copy == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }
  Addr = Cp->CppcBase + CPUS_OSC_TRACE_OFFSET;
  CopyMem (Copy + CPUS_OSC_ADDR_OFFSET, &Addr, sizeof (Addr));
  ((EFI_ACPI_DESCRIPTION_HEADER *)Copy)->Checksum = 0;
  ((EFI_ACPI_DESCRIPTION_HEADER *)Copy)->Checksum = AcpiChecksum (Copy, sizeof (mCpusOscSsdt));
  *Table = (EFI_ACPI_DESCRIPTION_HEADER *)Copy;
  return EFI_SUCCESS;
}

#endif  // OPENBOOT_ACPI_CPPC

EFI_STATUS
EFIAPI
CpusSsdtBuild (
  IN CONST OPENBOOT_CPUPERF_EXTENSION  *Cp,
  OUT EFI_ACPI_DESCRIPTION_HEADER      **Table
  )
{
  EFI_STATUS                   Status;
  AML_ROOT_NODE_HANDLE         Root;
  AML_OBJECT_NODE_HANDLE       Scope;
  AML_OBJECT_NODE_HANDLE       Devices[CPUS_SSDT_MAX_CPUS];
  EFI_ACPI_DESCRIPTION_HEADER  *Out;
#if defined(OPENBOOT_ACPI_CPPC)
  BOOLEAN                      WithCppc;
#endif

  if (Table == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  *Table = NULL;
  if ((Cp == NULL) || (Cp->CpuCount == 0) || (Cp->CpuCount > CPUS_SSDT_MAX_CPUS)) {
    return EFI_INVALID_PARAMETER;
  }
#if defined(OPENBOOT_ACPI_CPPC)
  WithCppc = FALSE;
  if ((Cp->Flags & OPENBOOT_CPUPERF_CPPC_VALID) != 0) {
    //
    // A CPPC_VALID record that _CPC cannot describe gets no _CPC and no _PSD, not an error: the plain table is built (the same
    // table as without the flag), and the install goes on to the PPTT and DBG2. Refusing here would return EFI_INVALID_PARAMETER up to
    // OpenBootAcpiInitialize, which would then skip them (final-review S-6, T21 S2).
    //
    Status = CppcRecordCheck (Cp);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_WARN, "OpenBootAcpiDxe: cpus ssdt: CPPC record not describable (cpus %u, window 0x%lx+0x%lx), no _CPC/_PSD\n",
              Cp->CpuCount, Cp->CppcBase, Cp->CppcSize));
    } else {
      WithCppc = TRUE;
    }
  }
#endif

  Root   = NULL;
  Status = AmlCodeGenDefinitionBlock ("SSDT", "OPENBT", "CPUS    ", 1, &Root);
  if (EFI_ERROR (Status)) return Status;
  Status = AmlCodeGenScope ("\\_SB_", Root, &Scope);
  if (EFI_ERROR (Status)) goto Fail;
  Status = CpusSsdtAddCpus (Scope, Cp, Devices);
  if (EFI_ERROR (Status)) goto Fail;
#if defined(OPENBOOT_ACPI_CPPC)
  if (WithCppc) {
    Status = CppcAddObjects (Cp, Devices);
    if (EFI_ERROR (Status)) goto Fail;
  }
#endif

  Status = AmlSerializeDefinitionBlock (Root, &Out);
  if (EFI_ERROR (Status)) goto Fail;
  AmlDeleteTree (Root);

  // The serializer's header revision is not the contract: SSDT revision 2, checksum recomputed.
  Out->Revision = 2;
  Out->Checksum = 0;
  Out->Checksum = AcpiChecksum (Out, Out->Length);
  *Table        = Out;
  return EFI_SUCCESS;

Fail:
  AmlDeleteTree (Root);
  return Status;
}

#endif
