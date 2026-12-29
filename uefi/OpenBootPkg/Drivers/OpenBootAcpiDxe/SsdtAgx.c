/** @file
  The AGX SSDT (, design 8.1 as amended by design 14 item 5): the render-only GPU node GPU0 and the display-only node DSP0,
  built with AmlLib from the OPENBOOT_EXT_AGX record (type 18). Without the record there is no table and no behaviour change;
  the DXE installs it only in OPENBOOT_ACPI_MADT builds (the GPU's SPIs exist only in the vGIC the MADT describes).

  The ASL it encodes:
    Scope (\_SB) {
      Device (GPU0) {                                   // Ruling D-2; agxkmd.sys
        Name (_HID, EISAID ("OBG0001"))                 // the integer 0x0100473C, no _CID
        Name (_UID, 0)
        Name (_CCA, 0)                                  // Ruling D-3: not coherent until X-05 is answered
        Method (_STA, 0) { Return (0x0F) }
        Name (_CRS, ResourceTemplate () {
          QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                       0, GpuBase, GpuBase + GpuSize - 1, 0, GpuSize)       // the one sgx window (Ruling D-4)
          Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { IntidOutbox }  // AIC 2800 gfx-asc outbox (Ruling D-7: 140)
          Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { IntidMcw }     // AIC 2463 (141)
          Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { IntidSapt }    // AIC 2465 (142)
          [type-29 Fw1Intid: 4 more Level lines; type-29 F_DCP_FLIP: last, Interrupt (ResourceConsumer, Edge, ActiveHigh, Exclusive) { FlipIntid } (148)] })
        Method (_DSM, 4) {                              // hand-written AML (AmlLib has no If/LEqual), PkgLengths computed
          If (LEqual (Arg0, ToUUID ("b954166a-9211-4cdc-9067-cbfb6ba80248"))) {
            If (LEqual (Arg2, 0)) { Return (Buffer (1) {0x03}) }                     // functions 0 and 1
            If (LEqual (Arg2, 1)) { Return (Buffer (144) {<Region[9][2] as u64 LE>}) }
          }
          Return (Buffer (1) {0}) } }
      Device (DSP0) {                                   // Rulings D-1, D-2; agxdod.sys
        Name (_HID, EISAID ("OBD0001"))                 // the integer 0x0100443C
        Name (_UID, 0)
        Method (_STA, 0) { Return (0x0F) } } }          // no _CRS (gap G-1: no source requires one)

  All values are project choices or the record's (design 8.1, Rulings D-2, D-3, D-4, D-7, design 14 item 5); the window and the INTIDs
  come from the record, which agx_ext_fill writes from the ADT values. IntidDrain and the Flags are not read: the AIC 450 row is not
  in _CRS in this run (Ruling D-8), it stays disabled until a KMD ring-ready event is proven.

  SPDX-License-Identifier: BSD-2-Clause-Patent
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include "AcpiTable.h"

#include <Library/AmlLib/AmlLib.h>
#include <Library/BaseMemoryLib.h>

#define AGX_EISAID_OBG0001  0x0100473CU   // EISAID ("OBG0001"), Ruling D-2
#define AGX_EISAID_OBD0001  0x0100443CU   // EISAID ("OBD0001"), Ruling D-2
#define AGX_GIC_SPI_FIRST   32U           // GIC architecture: SPI INTIDs are 32..1019
#define AGX_GIC_SPI_LAST    1019U
#define AGX_DSM_FUNCTIONS   0x03U         // function 0 (query) and function 1 (regions), design 14 item 5
#define AGX_DSM_FN3_BIT     0x08U         // SMC_TELEM images (type 30 record): function 3 = {base, size} of the SMC telemetry window, bit 3 of the function 0 mask
#define AGX_DSM_REGION_BYTES  (OPENBOOT_AGX_REGIONS * 2U * sizeof (UINT64))   // 144

// the GUID memory image of b954166a-9211-4cdc-9067-cbfb6ba80248, the bytes ToUUID produces (design 14 item 5; same bytes as
// agx_dsm_uuid in openboot-windows-drivers/drivers/gpu/agxkmd/core/agx_dsm.c)
STATIC CONST UINT8  mAgxDsmUuid[16] = {
  0x6A, 0x16, 0x54, 0xB9, 0x11, 0x92, 0xDC, 0x4C, 0x90, 0x67, 0xCB, 0xFB, 0x6B, 0xA8, 0x02, 0x48
};

// AML opcodes: AML_ZERO_OP/ONE_OP/BUFFER_OP/METHOD_OP/LEQUAL_OP/IF_OP/RETURN_OP come from MdePkg AcpiAml.h (the
// remaining two have no MdePkg spelling and stay local, prefixed like the local aliases below for clarity).
#define AGX_AML_BYTE_PFX  0x0A
#define AGX_AML_WORD_PFX  0x0B
#define AGX_AML_ARG0_OP   0x68
#define AGX_AML_ARG2_OP   0x6A

// The method is emitted back to front: a payload is written first and then wrapped by its PkgLength and opcode, so every PkgLength
// is computed from the bytes actually written.
typedef struct {
  UINT8    *Base;
  UINTN    Pos;        // index of the first byte written; writing moves it down
  BOOLEAN  Overflow;
} AGX_AML_REV;

STATIC
VOID
AgxPut (
  IN OUT AGX_AML_REV  *W,
  IN CONST UINT8      *Bytes,
  IN UINTN            Count
  )
{
  if (W->Overflow || (Count > W->Pos)) {
    W->Overflow = TRUE;
    return;
  }
  W->Pos -= Count;
  CopyMem (W->Base + W->Pos, Bytes, Count);
}

STATIC
VOID
AgxPut1 (
  IN OUT AGX_AML_REV  *W,
  IN UINT8            Byte
  )
{
  AgxPut (W, &Byte, 1);
}

// Wraps the bytes written since Mark (the Pos before the payload) as Op PkgLength payload (ACPI 6.5 section 20.2.4).
STATIC
VOID
AgxWrap (
  IN OUT AGX_AML_REV  *W,
  IN UINTN            Mark,
  IN UINT8            Op
  )
{
  UINT8   Enc[4];
  UINTN   Payload;
  UINTN   Count;
  UINT32  Value;
  UINTN   Index;

  if (W->Overflow) {
    return;
  }
  Payload = Mark - W->Pos;
  if (Payload + 1 <= 0x3F) {
    Count = 1;
  } else if (Payload + 2 <= 0xFFF) {
    Count = 2;
  } else if (Payload + 3 <= 0xFFFFF) {
    Count = 3;
  } else if (Payload + 4 <= 0xFFFFFFF) {
    Count = 4;
  } else {
    W->Overflow = TRUE;
    return;
  }
  Value = (UINT32)(Payload + Count);
  if (Count == 1) {
    Enc[0] = (UINT8)Value;
  } else {
    Enc[0] = (UINT8)(((Count - 1) << 6) | (Value & 0x0F));
    for (Index = 1; Index < Count; Index++) {
      Enc[Index] = (UINT8)(Value >> (8 * Index - 4));
    }
  }
  AgxPut (W, Enc, Count);
  AgxPut1 (W, Op);
}

// Buffer (Count) {Data}
STATIC
VOID
AgxBuffer (
  IN OUT AGX_AML_REV  *W,
  IN CONST UINT8      *Data,
  IN UINTN            Count
  )
{
  UINTN  Mark;

  Mark = W->Pos;
  AgxPut (W, Data, Count);
  if (Count <= 0xFF) {
    AgxPut1 (W, (UINT8)Count);
    AgxPut1 (W, AGX_AML_BYTE_PFX);
  } else {
    AgxPut1 (W, (UINT8)(Count >> 8));
    AgxPut1 (W, (UINT8)Count);
    AgxPut1 (W, AGX_AML_WORD_PFX);
  }
  AgxWrap (W, Mark, AML_BUFFER_OP);
}

// If (LEqual (Arg2, Function)) { Return (Buffer (Count) {Data}) }; Function 0, 1 or (AGX_GUEST) 2
STATIC
VOID
AgxIfFunction (
  IN OUT AGX_AML_REV  *W,
  IN UINT8            Function,
  IN CONST UINT8      *Data,
  IN UINTN            Count
  )
{
  UINTN  Mark;

  Mark = W->Pos;
  AgxBuffer (W, Data, Count);
  AgxPut1 (W, AML_RETURN_OP);
  if (Function <= 1) {
    AgxPut1 (W, (Function == 0) ? AML_ZERO_OP : AML_ONE_OP);
  } else {
    AgxPut1 (W, Function);          // ByteConst: prefix 0x0A, then the value (written back to front)
    AgxPut1 (W, AGX_AML_BYTE_PFX);
  }
  AgxPut1 (W, AGX_AML_ARG2_OP);
  AgxPut1 (W, AML_LEQUAL_OP);
  AgxWrap (W, Mark, AML_IF_OP);
}

/**
  Writes Method (_DSM, 4) for the record's region table to Out[0 .. *Length).

  @retval EFI_BUFFER_TOO_SMALL  Out cannot hold the method (a programming error: the method has a fixed size).
**/
STATIC
EFI_STATUS
AgxDsmMethod (
  IN CONST OPENBOOT_AGX_EXTENSION        *Ext,
  IN CONST OPENBOOT_AGX_GUEST_EXTENSION  *Guest,
  IN CONST OPENBOOT_SMCTELEM_EXTENSION   *Telem,
  OUT UINT8                              *Out,
  IN UINTN                         Capacity,
  OUT UINTN                        *Length
  )
{
  AGX_AML_REV  W;
  UINT8        Regions[AGX_DSM_REGION_BYTES];
  UINT8        Gfx1Ro[16];
  UINT8        TelemPair[16];
  BOOLEAN      HaveRo;
  BOOLEAN      HaveTelem;
  UINT8        Query;
  UINT8        Nothing;
  UINTN        Index;
  UINTN        MarkMethod;
  UINTN        MarkIf;

  // 9 x {UINT64 base, UINT64 size}, little-endian, in enum agx_region order (the record's order, )
  for (Index = 0; Index < AGX_DSM_REGION_BYTES; Index++) {
    Regions[Index] = (UINT8)(Ext->Region[Index / 16][(Index / 8) % 2] >> (8 * (Index % 8)));
  }
  // AGX_GUEST: function 2 = one 16-byte {UINT64 base, UINT64 size} buffer, the gfx1 shared-ro pair (bit 2 of the function 0 mask). Function 1 stays the
  // 144 bytes above, byte for byte: the driver's enum agx_region and its DataLength 144 check do not move.
  HaveRo = (Guest != NULL) && ((Guest->Flags & OPENBOOT_AGX_GUEST_F_GFX1_RO) != 0);
  for (Index = 0; Index < sizeof (Gfx1Ro); Index++) {
    Gfx1Ro[Index] = HaveRo ? (UINT8)((((Index < 8) ? Guest->Gfx1SharedRoBase : Guest->Gfx1SharedRoSize)) >> (8 * (Index % 8))) : 0;
  }
  // SMC_TELEM: function 3 = one 16-byte {UINT64 base, UINT64 size} buffer, the telemetry window (bit 3 of the function 0 mask). Functions 1 and 2 stay byte for byte.
  HaveTelem = (Telem != NULL);
  for (Index = 0; Index < sizeof (TelemPair); Index++) {
    TelemPair[Index] = HaveTelem ? (UINT8)((((Index < 8) ? Telem->Base : Telem->Size)) >> (8 * (Index % 8))) : 0;
  }
  Query   = (UINT8)(AGX_DSM_FUNCTIONS | (HaveRo ? 0x04U : 0U) | (HaveTelem ? AGX_DSM_FN3_BIT : 0U));
  Nothing = 0;

  W.Base     = Out;
  W.Pos      = Capacity;
  W.Overflow = FALSE;

  MarkMethod = W.Pos;
  // Return (Buffer (1) {0})
  AgxBuffer (&W, &Nothing, 1);
  AgxPut1 (&W, AML_RETURN_OP);
  // If (LEqual (Arg0, ToUUID (...))) { function 0; function 1 }
  MarkIf = W.Pos;
  if (HaveTelem) {
    AgxIfFunction (&W, 3, TelemPair, sizeof (TelemPair));
  }
  if (HaveRo) {
    AgxIfFunction (&W, 2, Gfx1Ro, sizeof (Gfx1Ro));
  }
  AgxIfFunction (&W, 1, Regions, sizeof (Regions));
  AgxIfFunction (&W, 0, &Query, 1);
  AgxBuffer (&W, mAgxDsmUuid, sizeof (mAgxDsmUuid));
  AgxPut1 (&W, AGX_AML_ARG0_OP);
  AgxPut1 (&W, AML_LEQUAL_OP);
  AgxWrap (&W, MarkIf, AML_IF_OP);
  // Method (_DSM, 4, NotSerialized)
  AgxPut1 (&W, 0x04);
  AgxPut (&W, (CONST UINT8 *)"_DSM", 4);
  AgxWrap (&W, MarkMethod, AML_METHOD_OP);

  if (W.Overflow) {
    return EFI_BUFFER_TOO_SMALL;
  }
  *Length = Capacity - W.Pos;
  CopyMem (Out, Out + W.Pos, *Length);   // overlapping move to the front: CopyMem handles overlap
  return EFI_SUCCESS;
}

// Parses the method inside a tiny SSDT so its tree node can move into the device; the table length stays AmlLib's (as Ssdt.c does).
STATIC
EFI_STATUS
AgxAddDsm (
  IN CONST OPENBOOT_AGX_EXTENSION        *Ext,
  IN CONST OPENBOOT_AGX_GUEST_EXTENSION  *Guest,
  IN CONST OPENBOOT_SMCTELEM_EXTENSION   *Telem,
  IN AML_OBJECT_NODE_HANDLE              Device
  )
{
  EFI_STATUS                   Status;
  UINT8                        Fragment[sizeof (EFI_ACPI_DESCRIPTION_HEADER) + 512] = { 0 };
  UINTN                        MethodLength;
  EFI_ACPI_DESCRIPTION_HEADER  *Header;
  AML_ROOT_NODE_HANDLE         FragRoot;
  AML_NODE_HANDLE              Method;

  Status = AgxDsmMethod (
             Ext,
             Guest,
             Telem,
             Fragment + sizeof (EFI_ACPI_DESCRIPTION_HEADER),
             sizeof (Fragment) - sizeof (EFI_ACPI_DESCRIPTION_HEADER),
             &MethodLength
             );
  if (EFI_ERROR (Status)) return Status;

  Header            = (EFI_ACPI_DESCRIPTION_HEADER *)Fragment;
  Header->Signature = EFI_ACPI_6_5_SECONDARY_SYSTEM_DESCRIPTION_TABLE_SIGNATURE;
  Header->Length    = (UINT32)(sizeof (EFI_ACPI_DESCRIPTION_HEADER) + MethodLength);
  Header->Revision  = 2;
  CopyMem (Header->OemId, "OPENBT", sizeof (Header->OemId));
  Header->OemTableId = SIGNATURE_64 ('F', 'R', 'A', 'G', ' ', ' ', ' ', ' ');
  Header->Checksum   = AcpiChecksum (Header, Header->Length);

  FragRoot = NULL;
  Status   = AmlParseDefinitionBlock (Header, &FragRoot);
  if (EFI_ERROR (Status)) return Status;
  Method = NULL;
  Status = AmlFindNode (FragRoot, "_DSM", &Method);
  if (!EFI_ERROR (Status) && (Method == NULL)) Status = EFI_NOT_FOUND;
  if (!EFI_ERROR (Status)) Status = AmlDetachNode (Method);
  if (!EFI_ERROR (Status)) Status = AmlAttachNode (Device, Method);
  AmlDeleteTree (FragRoot);   // the method moved out of it
  return Status;
}

STATIC
BOOLEAN
AgxIsSpi (
  IN UINT32  Intid
  )
{
  return (Intid >= AGX_GIC_SPI_FIRST) && (Intid <= AGX_GIC_SPI_LAST);
}

// The content rules the consumer owns (report: the handoff validator checks the record size only).
STATIC
BOOLEAN
AgxRecordValid (
  IN CONST OPENBOOT_AGX_EXTENSION  *Ext
  )
{
  if ((Ext->Header.Type != OPENBOOT_EXT_AGX) || (Ext->Header.Size != sizeof (*Ext)) || (Ext->Version != OPENBOOT_AGX_VERSION)) {
    return FALSE;
  }
  if ((Ext->GpuSize == 0) || (Ext->GpuBase > MAX_UINT64 - Ext->GpuSize)) {
    return FALSE;
  }
  if (!AgxIsSpi (Ext->IntidOutbox) || !AgxIsSpi (Ext->IntidMcw) || !AgxIsSpi (Ext->IntidSapt)) {
    return FALSE;
  }
  if ((Ext->IntidOutbox == Ext->IntidMcw) || (Ext->IntidOutbox == Ext->IntidSapt) || (Ext->IntidMcw == Ext->IntidSapt)) {
    return FALSE;
  }
  return TRUE;
}

// The content rules of the type 29 record (AGX_GUEST). The extra INTIDs must be SPIs, distinct from each other and from the three of the type-18 record.
STATIC
BOOLEAN
AgxGuestValid (
  IN CONST OPENBOOT_AGX_EXTENSION        *Ext,
  IN CONST OPENBOOT_AGX_GUEST_EXTENSION  *Guest
  )
{
  UINTN  Index;
  UINTN  Other;

  if ((Guest->Header.Type != OPENBOOT_EXT_AGX_GUEST) || (Guest->Header.Size != sizeof (*Guest)) || (Guest->Version != OPENBOOT_AGX_GUEST_VERSION)) {
    return FALSE;
  }
  if ((Guest->Flags & ~OPENBOOT_AGX_GUEST_FLAGS_KNOWN) != 0) {
    return FALSE;
  }
  if ((Guest->Flags & OPENBOOT_AGX_GUEST_F_GFX1_RO) != 0) {
    if ((Guest->Gfx1SharedRoSize == 0) || (Guest->Gfx1SharedRoBase > MAX_UINT64 - Guest->Gfx1SharedRoSize) ||
        ((Guest->Gfx1SharedRoBase & (SIZE_16KB - 1)) != 0) || ((Guest->Gfx1SharedRoSize & (SIZE_16KB - 1)) != 0))
    {
      return FALSE;
    }
  } else if ((Guest->Gfx1SharedRoBase != 0) || (Guest->Gfx1SharedRoSize != 0)) {
    return FALSE;
  }
  if ((Guest->Flags & OPENBOOT_AGX_GUEST_F_FW1_IRQ) != 0) {
    if (Guest->Fw1IntidCount != OPENBOOT_AGX_GUEST_FW1_MAX) {
      return FALSE;
    }
  } else if (Guest->Fw1IntidCount != 0) {
    return FALSE;
  }
  for (Index = 0; Index < OPENBOOT_AGX_GUEST_FW1_MAX; Index++) {
    if (Index >= Guest->Fw1IntidCount) {
      if (Guest->Fw1Intid[Index] != 0) return FALSE;
      continue;
    }
    if (!AgxIsSpi (Guest->Fw1Intid[Index])) return FALSE;
    if ((Guest->Fw1Intid[Index] == Ext->IntidOutbox) || (Guest->Fw1Intid[Index] == Ext->IntidMcw) || (Guest->Fw1Intid[Index] == Ext->IntidSapt)) {
      return FALSE;
    }
    for (Other = 0; Other < Index; Other++) {
      if (Guest->Fw1Intid[Other] == Guest->Fw1Intid[Index]) return FALSE;
    }
  }
  // OB_DCP_FLIP images (display stage 2B): one more SPI, the flip events EL2 pulses (148); distinct from every other line of the node
  if ((Guest->Flags & OPENBOOT_AGX_GUEST_F_DCP_FLIP) != 0) {
    if (!AgxIsSpi (Guest->FlipIntid)) return FALSE;
    if ((Guest->FlipIntid == Ext->IntidOutbox) || (Guest->FlipIntid == Ext->IntidMcw) || (Guest->FlipIntid == Ext->IntidSapt)) {
      return FALSE;
    }
    for (Index = 0; Index < Guest->Fw1IntidCount; Index++) {
      if (Guest->Fw1Intid[Index] == Guest->FlipIntid) return FALSE;
    }
  } else if (Guest->FlipIntid != 0) {
    return FALSE;
  }
  return TRUE;
}

// The content rules of the type 30 record (SMC_TELEM) for the `_DSM` pair: version, page format 1, a 4 KiB aligned 4 KiB window that does not wrap. (The thermal-zone table, SmcTelemSsdt.c,
// applies the same rules; the handoff validator checks the size only.)
STATIC
BOOLEAN
AgxTelemValid (
  IN CONST OPENBOOT_SMCTELEM_EXTENSION  *Telem
  )
{
  return (Telem->Header.Type == OPENBOOT_EXT_SMCTELEM) && (Telem->Header.Size == sizeof (*Telem)) && (Telem->Version == OPENBOOT_SMCTELEM_VERSION) &&
         (Telem->PageVersion == 1) && (Telem->Size == SIZE_4KB) && ((Telem->Base & (SIZE_4KB - 1)) == 0) && (Telem->Base != 0) &&
         (Telem->Base <= MAX_UINT64 - Telem->Size);
}

STATIC
EFI_STATUS
AgxGpu0 (
  IN CONST OPENBOOT_AGX_EXTENSION        *Ext,
  IN CONST OPENBOOT_AGX_GUEST_EXTENSION  *Guest,
  IN CONST OPENBOOT_SMCTELEM_EXTENSION   *Telem,
  IN AML_OBJECT_NODE_HANDLE              Scope
  )
{
  EFI_STATUS              Status;
  AML_OBJECT_NODE_HANDLE  Device;
  AML_OBJECT_NODE_HANDLE  Crs;
  UINT32                  Intid[3 + OPENBOOT_AGX_GUEST_FW1_MAX];
  UINTN                   Index;
  UINTN                   Count;

  Status = AmlCodeGenDevice ("GPU0", Scope, &Device);
  if (EFI_ERROR (Status)) return Status;
  Status = AmlCodeGenNameInteger ("_HID", AGX_EISAID_OBG0001, Device, NULL);
  if (EFI_ERROR (Status)) return Status;
  Status = AmlCodeGenNameInteger ("_UID", 0, Device, NULL);
  if (EFI_ERROR (Status)) return Status;
  Status = AmlCodeGenNameInteger ("_CCA", 0, Device, NULL);
  if (EFI_ERROR (Status)) return Status;
  Status = AmlCodeGenMethodRetInteger ("_STA", 0x0F, 0, FALSE, 0, Device, NULL);
  if (EFI_ERROR (Status)) return Status;
  Status = AmlCodeGenNameResourceTemplate ("_CRS", Device, &Crs);
  if (EFI_ERROR (Status)) return Status;
  Status = AmlCodeGenRdQWordMemory (
             TRUE,                    // ResourceConsumer
             TRUE,                    // PosDecode
             TRUE,                    // MinFixed
             TRUE,                    // MaxFixed
             AmlMemoryNonCacheable,
             TRUE,                    // ReadWrite
             0,                       // granularity
             Ext->GpuBase,
             Ext->GpuBase + Ext->GpuSize - 1,
             0,                       // translation
             Ext->GpuSize,
             0,
             NULL,
             AmlAddressRangeMemory,
             TRUE,                    // TypeStatic (TTP bit clear)
             Crs,
             NULL
             );
  if (EFI_ERROR (Status)) return Status;
  // one descriptor per line, in the record's order: outbox, MCW, SAPT
  Intid[0] = Ext->IntidOutbox;
  Intid[1] = Ext->IntidMcw;
  Intid[2] = Ext->IntidSapt;
  // AGX_GUEST_FW1_IRQ: the gfx1-asc lines AFTER these three, so the translated order the proven driver relies on does not move
  Count = 3;
  if (Guest != NULL) {
    for (Index = 0; Index < Guest->Fw1IntidCount; Index++) {
      Intid[Count++] = Guest->Fw1Intid[Index];
    }
  }
  for (Index = 0; Index < Count; Index++) {
    Status = AmlCodeGenRdInterrupt (
               TRUE,                  // ResourceConsumer
               FALSE,                 // Level (not edge)
               FALSE,                 // ActiveHigh
               FALSE,                 // Exclusive
               &Intid[Index],
               1,
               Crs,
               NULL
               );
    if (EFI_ERROR (Status)) return Status;
  }
  // OPENBOOT_AGX_GUEST_F_DCP_FLIP: the flip-event SPI LAST and EDGE (EL2 pulses it once per finished flip, el2_vgic_spi_pulse_now; no AIC line, no level to
  // hold), so the order of every line above does not move (DISPLAY.md 7.2)
  if ((Guest != NULL) && ((Guest->Flags & OPENBOOT_AGX_GUEST_F_DCP_FLIP) != 0)) {
    UINT32  FlipIntid;

    FlipIntid = Guest->FlipIntid;
    Status = AmlCodeGenRdInterrupt (
               TRUE,                  // ResourceConsumer
               TRUE,                  // Edge
               FALSE,                 // ActiveHigh
               FALSE,                 // Exclusive
               &FlipIntid,
               1,
               Crs,
               NULL
               );
    if (EFI_ERROR (Status)) return Status;
  }
  return AgxAddDsm (Ext, Guest, Telem, Device);
}

STATIC
EFI_STATUS
AgxDsp0 (
  IN AML_OBJECT_NODE_HANDLE  Scope
  )
{
  EFI_STATUS              Status;
  AML_OBJECT_NODE_HANDLE  Device;

  Status = AmlCodeGenDevice ("DSP0", Scope, &Device);
  if (EFI_ERROR (Status)) return Status;
  Status = AmlCodeGenNameInteger ("_HID", AGX_EISAID_OBD0001, Device, NULL);
  if (EFI_ERROR (Status)) return Status;
  Status = AmlCodeGenNameInteger ("_UID", 0, Device, NULL);
  if (EFI_ERROR (Status)) return Status;
  return AmlCodeGenMethodRetInteger ("_STA", 0x0F, 0, FALSE, 0, Device, NULL);
}

EFI_STATUS
EFIAPI
SsdtAgxBuildEx3 (
  IN CONST OPENBOOT_AGX_EXTENSION        *Ext,
  IN CONST OPENBOOT_AGX_GUEST_EXTENSION  *Guest OPTIONAL,
  IN CONST OPENBOOT_SMCTELEM_EXTENSION   *Telem OPTIONAL,
  OUT EFI_ACPI_DESCRIPTION_HEADER        **Table
  )
{
  EFI_STATUS                   Status;
  AML_ROOT_NODE_HANDLE         Root;
  AML_OBJECT_NODE_HANDLE       Scope;
  EFI_ACPI_DESCRIPTION_HEADER  *Out;

  if (Table == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  *Table = NULL;
  if (Ext == NULL) {
    return EFI_NOT_FOUND;
  }
  if (!AgxRecordValid (Ext)) {
    return EFI_INVALID_PARAMETER;
  }
  if ((Guest != NULL) && !AgxGuestValid (Ext, Guest)) {
    return EFI_INVALID_PARAMETER;
  }
  if ((Telem != NULL) && !AgxTelemValid (Telem)) {
    return EFI_INVALID_PARAMETER;
  }

  Root   = NULL;
  Status = AmlCodeGenDefinitionBlock ("SSDT", "OPENBT", "AGX     ", 1, &Root);
  if (EFI_ERROR (Status)) return Status;
  Status = AmlCodeGenScope ("\\_SB_", Root, &Scope);
  if (EFI_ERROR (Status)) goto Fail;
  Status = AgxGpu0 (Ext, Guest, Telem, Scope);
  if (EFI_ERROR (Status)) goto Fail;
  Status = AgxDsp0 (Scope);
  if (EFI_ERROR (Status)) goto Fail;

  Status = AmlSerializeDefinitionBlock (Root, &Out);
  if (EFI_ERROR (Status)) goto Fail;
  AmlDeleteTree (Root);

  // The serializer's header revision is not the contract: SSDT revision 2, checksum recomputed (as Ssdt.c does).
  Out->Revision = 2;
  Out->Checksum = 0;
  Out->Checksum = AcpiChecksum (Out, Out->Length);
  *Table        = Out;
  return EFI_SUCCESS;

Fail:
  AmlDeleteTree (Root);
  return Status;
}

EFI_STATUS
EFIAPI
SsdtAgxBuildEx (
  IN CONST OPENBOOT_AGX_EXTENSION        *Ext,
  IN CONST OPENBOOT_AGX_GUEST_EXTENSION  *Guest OPTIONAL,
  OUT EFI_ACPI_DESCRIPTION_HEADER        **Table
  )
{
  return SsdtAgxBuildEx3 (Ext, Guest, NULL, Table);
}

EFI_STATUS
EFIAPI
SsdtAgxBuild (
  IN CONST OPENBOOT_AGX_EXTENSION   *Ext,
  OUT EFI_ACPI_DESCRIPTION_HEADER   **Table
  )
{
  return SsdtAgxBuildEx (Ext, NULL, Table);
}
