/** @file
  OpenBoot BDS policy: use the EDK II boot manager and register Windows only
  after its real loader has been found through SimpleFileSystem. Volumes are
  ranked: the internal ESP wholly inside the vANS window the mediator publishes
  (or, with no window, the one whose GPT partition GUID is
  PcdOpenBootWindowsEspGuid) first, then removable install media; other
  internal volumes are not offered.

  Only the options this file registers may boot. EDK II's own "UEFI ..." options (EfiBootManagerRefreshAllBootOption makes one per
  volume, e.g. "UEFI Misc Device" for the internal ESP's \EFI\BOOT\BOOTAA64.EFI) are deleted after every refresh and never tried:
  they would start the installed Windows whatever the boot target says (the 2026-11-11 incident).
  BDS never gets a chance at its own fallbacks. PlatformBootManagerAfterConsole is the last thing that runs before BdsEntry's SysPrep, Key####,
  BootNext, Boot#### and PlatformRecovery steps, and it does not return: it starts the options this file registered, and when none starts it reports to
  EL2 (HVC BOOT_FAIL) and resets. BdsEntry's PlatformRecovery (which would start \EFI\BOOT\BOOTAA64.EFI from any volume, the internal disk
  included) and its default-file-path fallback (BdsEntry.c:1139, taken even with PcdPlatformRecoverySupport FALSE) therefore never run. Boot#### options this
  boot did not register (generic or left by an earlier boot) and PlatformRecovery#### options are deleted.
  What is offered follows the boot-policy record's target; with NO record (a chainloaded developer or test boot) the default is the
  REMOVABLE target: the internal disk's Windows is never started unless a record says INTERNAL (or AUTO).

  Based on ArmPkg/Library/PlatformBootManagerLib/PlatformBm.c from edk2.

  Copyright (C) 2015-2016, Red Hat, Inc.
  Copyright (c) 2014 - 2023, Arm Ltd. All rights reserved.<BR>
  Copyright (c) 2004 - 2018, Intel Corporation. All rights reserved.<BR>
  Copyright (c) 2016, Linaro Ltd. All rights reserved.<BR>
  Copyright (c) 2021, Semihalf All rights reserved.<BR>
  Copyright (c) 2026, Sasha Kot

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <PiDxe.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/ArmHvcLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/OpenBootHandoffLib.h>
#include <OpenBootLoaderPath.h>
#include <Library/PcdLib.h>
#include <Library/UefiBootManagerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Guid/EventGroup.h>
#include <Guid/Gpt.h>
#include <Protocol/BlockIo.h>
#include <Protocol/GraphicsOutput.h>
#include <Protocol/SimpleFileSystem.h>

// ConIn: any USB boot keyboard, the short-form path ArmPkg's PlatformBm uses.
// UsbKbDxe's keyboards match it once XhciDxe and UsbBusDxe have enumerated.
#pragma pack (1)
typedef struct {
  USB_CLASS_DEVICE_PATH     Keyboard;
  EFI_DEVICE_PATH_PROTOCOL  End;
} OPENBOOT_USB_KEYBOARD_DEVICE_PATH;
#pragma pack ()

STATIC CONST OPENBOOT_USB_KEYBOARD_DEVICE_PATH  mUsbKeyboard = {
  {
    { MESSAGING_DEVICE_PATH, MSG_USB_CLASS_DP, { sizeof (USB_CLASS_DEVICE_PATH), 0 } },
    0xFFFF,  // VendorId: any
    0xFFFF,  // ProductId: any
    3,       // DeviceClass: HID
    1,       // DeviceSubClass: boot
    1        // DeviceProtocol: keyboard
  },
  { END_DEVICE_PATH_TYPE, END_ENTIRE_DEVICE_PATH_SUBTYPE, { sizeof (EFI_DEVICE_PATH_PROTOCOL), 0 } }
};

STATIC
VOID
RegisterGraphicsConsoles (
  VOID
  )
{
  EFI_HANDLE  *Handles;
  UINTN       Count;
  UINTN       Index;
  EFI_STATUS  Status;

  Handles = NULL;
  Count = 0;
  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiGraphicsOutputProtocolGuid, NULL, &Count, &Handles);
  if (EFI_ERROR (Status)) {
    return;
  }
  for (Index = 0; Index < Count; ++Index) {
    EFI_DEVICE_PATH_PROTOCOL  *Path;

    Path = DevicePathFromHandle (Handles[Index]);
    if (Path != NULL) {
      EfiBootManagerUpdateConsoleVariable (ConOut, Path, NULL);
      EfiBootManagerUpdateConsoleVariable (ErrOut, Path, NULL);
    }
  }
  FreePool (Handles);
}

VOID
EFIAPI
PlatformBootManagerBeforeConsole (
  VOID
  )
{
  EFI_INPUT_KEY  Enter;

  EfiEventGroupSignal (&gEfiEndOfDxeEventGroupGuid);
  EfiBootManagerDispatchDeferredImages ();
  Enter.ScanCode = SCAN_NULL;
  Enter.UnicodeChar = CHAR_CARRIAGE_RETURN;
  EfiBootManagerRegisterContinueKeyOption (0, &Enter, NULL);
  RegisterGraphicsConsoles ();
  EfiBootManagerUpdateConsoleVariable (ConIn, (EFI_DEVICE_PATH_PROTOCOL *)&mUsbKeyboard, NULL);
}

STATIC
BOOLEAN
GuidIsZero (
  IN CONST EFI_GUID  *Guid
  )
{
  CONST UINT8  *Bytes;
  UINTN        Index;

  Bytes = (CONST UINT8 *)Guid;
  for (Index = 0; Index < sizeof (EFI_GUID); ++Index) {
    if (Bytes[Index] != 0) {
      return FALSE;
    }
  }
  return TRUE;
}

STATIC
BOOLEAN
GuidsEqual (
  IN CONST EFI_GUID  *A,
  IN CONST EFI_GUID  *B
  )
{
  CONST UINT8  *Pa;
  CONST UINT8  *Pb;
  UINTN        Index;

  Pa = (CONST UINT8 *)A;
  Pb = (CONST UINT8 *)B;
  for (Index = 0; Index < sizeof (EFI_GUID); ++Index) {
    if (Pa[Index] != Pb[Index]) {
      return FALSE;
    }
  }
  return TRUE;
}

/*
  Rank of a volume holding \EFI\Microsoft\Boot\bootmgfw.efi; lower first;
  MAX_UINT32 = not offered.
  0: an internal ESP-type volume wholly inside [WinFirst, WinLast]; with
     WinLast == 0 (no window published), the internal volume whose GPT
     partition GUID equals a non-zero ConfiguredEspGuid.
  1: removable media with \OBMEDIA or a BCD (install stick).
  2: other removable media.
  3: with a Target of AUTO and a non-zero PolicyEspGuid, another internal ESP inside the window.
  Target (OPENBOOT_BOOT_TARGET_*) narrows this: INTERNAL offers only the in-window ESP whose GPT GUID is the non-zero
  PolicyEspGuid; REMOVABLE offers only removable media, and with a non-zero PolicyEspGuid only the one whose GPT GUID is it (a default
  that is a stick: never another stick); AUTO with a non-zero PolicyEspGuid ranks the matching in-window ESP 0
  and another in-window ESP 3; AUTO with none is the ranking above.
*/
UINT32
OpenBootWindowsBootRank (
  IN BOOLEAN          Removable,
  IN BOOLEAN          HasObMedia,
  IN BOOLEAN          HasBcd,
  IN BOOLEAN          IsEspType,
  IN UINT64           PartFirstLba,
  IN UINT64           PartLastLba,
  IN UINT64           WinFirst,
  IN UINT64           WinLast,
  IN CONST EFI_GUID  *GptPartGuid,
  IN CONST EFI_GUID  *ConfiguredEspGuid,
  IN UINT32          Target,
  IN CONST EFI_GUID  *PolicyEspGuid
  )
{
  BOOLEAN  InWindow;
  BOOLEAN  PolicyMatch;

  if (Removable) {
    if (Target == OPENBOOT_BOOT_TARGET_INTERNAL) {
      return MAX_UINT32;
    }
    if ((Target == OPENBOOT_BOOT_TARGET_REMOVABLE) && (PolicyEspGuid != NULL) && !GuidIsZero (PolicyEspGuid) &&
        ((GptPartGuid == NULL) || !GuidsEqual (GptPartGuid, PolicyEspGuid))) {
      return MAX_UINT32;
    }
    return (HasObMedia || HasBcd) ? 1 : 2;
  }
  if (Target == OPENBOOT_BOOT_TARGET_REMOVABLE) {
    return MAX_UINT32;
  }
  InWindow = (WinLast != 0) && IsEspType && (PartFirstLba <= PartLastLba) && (PartFirstLba >= WinFirst) && (PartLastLba <= WinLast);
  PolicyMatch = (PolicyEspGuid != NULL) && !GuidIsZero (PolicyEspGuid) &&
                (GptPartGuid != NULL) && GuidsEqual (GptPartGuid, PolicyEspGuid);
  if (Target == OPENBOOT_BOOT_TARGET_INTERNAL) {
    return (InWindow && PolicyMatch) ? 0 : MAX_UINT32;
  }
  if (WinLast != 0) {
    if (!InWindow) {
      return MAX_UINT32;
    }
    return ((PolicyEspGuid == NULL) || GuidIsZero (PolicyEspGuid) || PolicyMatch) ? 0 : 3;
  }
  if ((GptPartGuid != NULL) && (ConfiguredEspGuid != NULL) &&
      !GuidIsZero (ConfiguredEspGuid) && GuidsEqual (GptPartGuid, ConfiguredEspGuid)) {
    return 0;
  }
  return MAX_UINT32;
}

//
// The HARDDRIVE node of a volume's path; NULL when the path has none.
//
STATIC
CONST HARDDRIVE_DEVICE_PATH *
HarddriveNode (
  IN EFI_DEVICE_PATH_PROTOCOL  *Path
  )
{
  while ((Path != NULL) && !((Path->Type == END_DEVICE_PATH_TYPE) &&
                             (Path->SubType == END_ENTIRE_DEVICE_PATH_SUBTYPE))) {
    UINTN  Length;

    Length = (UINTN)Path->Length[0] | ((UINTN)Path->Length[1] << 8);
    if (Length < sizeof (EFI_DEVICE_PATH_PROTOCOL)) {
      return NULL;
    }
    if ((Path->Type == MEDIA_DEVICE_PATH) && (Path->SubType == MEDIA_HARDDRIVE_DP) &&
        (Length >= sizeof (HARDDRIVE_DEVICE_PATH))) {
      return (CONST HARDDRIVE_DEVICE_PATH *)Path;
    }
    Path = (EFI_DEVICE_PATH_PROTOCOL *)((UINT8 *)Path + Length);
  }
  return NULL;
}

STATIC
BOOLEAN
FileExists (
  IN EFI_FILE_PROTOCOL  *Root,
  IN CHAR16             *Name
  )
{
  EFI_FILE_PROTOCOL  *File;
  EFI_STATUS         Status;

  File = NULL;
  Status = Root->Open (Root, &File, Name, EFI_FILE_MODE_READ, 0);
  if (EFI_ERROR (Status) || (File == NULL)) {
    return FALSE;
  }
  File->Close (File);
  return TRUE;
}

//
// The loaders a volume may start, in order, as paths in out[] (UCS-2); returns how many. A volume the record does NOT name offers
// \EFI\Microsoft\Boot\bootmgfw.efi only, as before. The volume the record names (Named) offers the record's LoaderPath first (F_LOADER),
// then bootmgfw.efi, then the removable-media default \EFI\BOOT\BOOTAA64.EFI: what OpenBoot names may be any OS loader, nothing else is
// ever started.
//
#define LOADER_CANDIDATES  3

UINTN
OpenBootLoaderCandidates (
  IN  BOOLEAN                              Named,
  IN  CONST OPENBOOT_BOOTPOLICY_EXTENSION  *Policy,
  OUT CHAR16                               Out[LOADER_CANDIDATES][OPENBOOT_LOADER_PATH_MAX]
  )
{
  STATIC CONST CHAR16  Windows[] = L"\\EFI\\Microsoft\\Boot\\bootmgfw.efi";
  STATIC CONST CHAR16  Default[] = L"\\EFI\\BOOT\\BOOTAA64.EFI";
  UINTN                Count;
  UINTN                Index;

  Count = 0;
  if (Named && (Policy != NULL) && ((Policy->Flags & OPENBOOT_BOOTPOLICY_F_LOADER) != 0)) {
    //
    // The record's path is validated here, in the DXE that consumes it (the handoff validator in SEC checks sizes and flags only): a path that
    // is not a loader path names nothing, so this volume offers nothing.
    //
    for (Index = 0; (Index < OPENBOOT_LOADER_PATH_MAX) && (Policy->LoaderPath[Index] != 0); ++Index) {
    }
    if ((Index >= OPENBOOT_LOADER_PATH_MAX) || !OpenBootLoaderPathValid (Policy->LoaderPath, (UINT32)Index)) {
      return 0;
    }
    for (Index = 0; (Index < OPENBOOT_LOADER_PATH_MAX - 1) && (Policy->LoaderPath[Index] != 0); ++Index) {
      Out[Count][Index] = (CHAR16)(UINT8)Policy->LoaderPath[Index];
    }
    Out[Count][Index] = 0;
    ++Count;
  }
  for (Index = 0; Index < sizeof (Windows) / sizeof (Windows[0]); ++Index) {
    Out[Count][Index] = Windows[Index];
  }
  ++Count;
  if (Named) {
    for (Index = 0; Index < sizeof (Default) / sizeof (Default[0]); ++Index) {
      Out[Count][Index] = Default[Index];
    }
    ++Count;
  }
  return Count;
}

//
// Is this volume the one the record names: a non-zero EspGuid equal to the volume's GPT partition GUID. MENU names nothing.
//
BOOLEAN
OpenBootVolumeNamed (
  IN CONST OPENBOOT_BOOTPOLICY_EXTENSION  *Policy,
  IN CONST EFI_GUID                       *GptPartGuid
  )
{
  return (Policy != NULL) && (Policy->Target != OPENBOOT_BOOT_TARGET_MENU) && (GptPartGuid != NULL) && !GuidIsZero (&Policy->EspGuid) &&
         GuidsEqual (GptPartGuid, &Policy->EspGuid);
}

//
// Does the record name this volume: by its GPT partition GUID (OpenBootVolumeNamed), or, for the REMOVABLE target with no GUID, by being removable media
// (the block device's RemovableMedia, never "not the internal disk"). Several removable volumes may qualify then: each offers the full candidate list,
// they are ranked (install stick first) and the first that starts wins; a fixed volume is never named by this rule.
//
BOOLEAN
OpenBootVolumeNamedFor (
  IN CONST OPENBOOT_BOOTPOLICY_EXTENSION  *Policy,
  IN CONST EFI_GUID                       *GptPartGuid,
  IN BOOLEAN                              Removable
  )
{
  if (OpenBootVolumeNamed (Policy, GptPartGuid)) {
    return TRUE;
  }
  return (Policy != NULL) && (Policy->Target == OPENBOOT_BOOT_TARGET_REMOVABLE) && GuidIsZero (&Policy->EspGuid) && Removable;
}

//
// The boot option's description: "Windows Boot Manager" for bootmgfw.efi as always, for any other loader its own path (no OS name is guessed).
//
CONST CHAR16 *
OpenBootLoaderDescription (
  IN CONST CHAR16  *Path
  )
{
  STATIC CONST CHAR16  Windows[] = L"\\EFI\\Microsoft\\Boot\\bootmgfw.efi";
  UINTN                Index;

  for (Index = 0; Index < sizeof (Windows) / sizeof (Windows[0]); ++Index) {
    if (Path[Index] != Windows[Index]) {
      return Path;
    }
  }
  return L"Windows Boot Manager";
}

//
// Probe one volume: which loader does it hold (the first of its candidates that opens, Path gets it), and the install-media markers
// (only the Windows loader has them).
//
STATIC
BOOLEAN
LoaderPresent (
  IN  EFI_HANDLE                           Handle,
  IN  BOOLEAN                              Named,
  IN  CONST OPENBOOT_BOOTPOLICY_EXTENSION  *Policy,
  OUT CHAR16                               Path[OPENBOOT_LOADER_PATH_MAX],
  OUT BOOLEAN                              *HasObMedia,
  OUT BOOLEAN                              *HasBcd
  )
{
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
  EFI_FILE_PROTOCOL                *Root;
  EFI_STATUS                       Status;
  CHAR16                           Candidates[LOADER_CANDIDATES][OPENBOOT_LOADER_PATH_MAX];
  UINTN                            Count;
  UINTN                            Index;
  UINTN                            Char;
  BOOLEAN                          Present;
  BOOLEAN                          Windows;

  *HasObMedia = FALSE;
  *HasBcd = FALSE;
  Status = gBS->HandleProtocol (Handle, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs);
  if (EFI_ERROR (Status)) {
    return FALSE;
  }
  Status = Fs->OpenVolume (Fs, &Root);
  if (EFI_ERROR (Status)) {
    return FALSE;
  }
  Present = FALSE;
  Windows = FALSE;
  Count = OpenBootLoaderCandidates (Named, Policy, Candidates);
  for (Index = 0; (Index < Count) && !Present; ++Index) {
    if (FileExists (Root, Candidates[Index])) {
      Present = TRUE;
      Windows = (Index == Count - (Named ? 2 : 1));   // bootmgfw.efi is the candidate before the removable-media default
      for (Char = 0; Char < OPENBOOT_LOADER_PATH_MAX; ++Char) {
        Path[Char] = Candidates[Index][Char];
      }
    }
  }
  if (Present && Windows) {
    *HasObMedia = FileExists (Root, L"\\OBMEDIA");
    *HasBcd = FileExists (Root, L"\\EFI\\Microsoft\\Boot\\BCD");
  }
  Root->Close (Root);
  return Present;
}

//
// TRUE when the device path has a USB messaging node (USB, USB class, USB WWID) anywhere before its end. Walked by hand like HarddriveNode, so the
// host test needs no DevicePathLib. A malformed node (length below the header) ends the walk with FALSE.
//
STATIC
BOOLEAN
PathHasUsbNode (
  IN EFI_DEVICE_PATH_PROTOCOL  *Path
  )
{
  while ((Path != NULL) && !((Path->Type == END_DEVICE_PATH_TYPE) &&
                             (Path->SubType == END_ENTIRE_DEVICE_PATH_SUBTYPE))) {
    UINTN  Length;

    Length = (UINTN)Path->Length[0] | ((UINTN)Path->Length[1] << 8);
    if (Length < sizeof (EFI_DEVICE_PATH_PROTOCOL)) {
      return FALSE;
    }
    if ((Path->Type == MESSAGING_DEVICE_PATH) &&
        ((Path->SubType == MSG_USB_DP) || (Path->SubType == MSG_USB_CLASS_DP) || (Path->SubType == MSG_USB_WWID_DP))) {
      return TRUE;
    }
    Path = (EFI_DEVICE_PATH_PROTOCOL *)((UINT8 *)Path + Length);
  }
  return FALSE;
}

//
// Removable media: the block device under the file system says so (the INQUIRY RMB bit for USB mass storage), or it sits behind a USB node. USB SSD
// bridges report RMB=0, so a volume on a USB disk counts as removable whatever the bit says; the internal NVMe (the vANS mediator) has no USB node.
// A volume without a Block I/O instance counts as fixed, so it stays hidden unless its GUID is the configured one.
//
STATIC
BOOLEAN
VolumeRemovable (
  IN EFI_HANDLE  Handle
  )
{
  EFI_BLOCK_IO_PROTOCOL  *BlockIo;
  EFI_STATUS             Status;

  Status = gBS->HandleProtocol (Handle, &gEfiBlockIoProtocolGuid, (VOID **)&BlockIo);
  if (EFI_ERROR (Status) || (BlockIo == NULL) || (BlockIo->Media == NULL)) {
    return FALSE;
  }
  return BlockIo->Media->RemovableMedia || PathHasUsbNode (DevicePathFromHandle (Handle));
}

#define MAX_WINDOWS_VOLUMES  16

// Before BDS starts booting: how often to look for a Windows volume to offer (one second apart): file systems that exist (the internal ESP) do not end
// the wait, the install stick enumerates later.
#define NO_FILESYSTEM_ATTEMPTS  20

// After BDS found nothing to start: rounds of one second each. The internal disk does not show up late (USB does): 10 for it, 60 otherwise.
#define UNABLE_TO_BOOT_ROUNDS           60
#define UNABLE_TO_BOOT_ROUNDS_INTERNAL  10

UINT32
UnableToBootRounds (
  IN UINT32  Target
  )
{
  return (Target == OPENBOOT_BOOT_TARGET_INTERNAL) ? UNABLE_TO_BOOT_ROUNDS_INTERNAL : UNABLE_TO_BOOT_ROUNDS;
}

STATIC
CONST OPENBOOT_BOOTPOLICY_EXTENSION *
BootPolicy (
  VOID
  )
{
  return OpenBootHandoffFindExtension (OpenBootHandoffGet (), OPENBOOT_EXT_BOOTPOLICY);
}

//
// The target in force: the record's, or REMOVABLE when the handoff carries none. Without a record nothing says INTERNAL, so the internal disk is
// not offered (the same property as the test firmware of branch test/boot-prefer-removable).
//
STATIC
UINT32
EffectiveTarget (
  IN CONST OPENBOOT_BOOTPOLICY_EXTENSION  *Policy
  )
{
  return (Policy != NULL) ? Policy->Target : OPENBOOT_BOOT_TARGET_REMOVABLE;
}

//
// EDK II's generic options are described "UEFI <device name>". Ours are "Windows Boot Manager".
//
STATIC
BOOLEAN
IsGenericOption (
  IN CONST CHAR16  *Description
  )
{
  STATIC CONST CHAR16  Prefix[] = L"UEFI ";
  UINTN                Index;

  if (Description == NULL) {
    return FALSE;
  }
  for (Index = 0; Index < (sizeof (Prefix) / sizeof (Prefix[0])) - 1; ++Index) {
    if (Description[Index] != Prefix[Index]) {
      return FALSE;
    }
  }
  return TRUE;
}

// What this boot registered: the volume (so a later round does not add it again) and, for each option, its number and a COPY of its file path.
// "Ours" is identity, not a number: Boot#### is a variable any loader that ran can rewrite, so an option counts only while its stored content is still the
// path this file registered under that number.
typedef struct {
  EFI_HANDLE                Handle;
  UINT16                    OptionNumber;
  EFI_DEVICE_PATH_PROTOCOL  *FilePath;
} OPENBOOT_REGISTERED_OPTION;

// Bound for the whole boot, all rounds together: a volume that re-enumerates (a stick on a flaky port) is a new handle every round, so one array of
// MAX_WINDOWS_VOLUMES (the volumes seen at once) is not enough. At the bound registration stops (mRegistrationOverflow) and the boot ends in the
// normal report if none of the registered options starts.
#define MAX_REGISTERED_OPTIONS  32

STATIC OPENBOOT_REGISTERED_OPTION  mRegisteredOptions[MAX_REGISTERED_OPTIONS];
STATIC UINTN                       mRegisteredCount;
STATIC BOOLEAN                     mRegistrationOverflow;

STATIC
BOOLEAN
SameDevicePath (
  IN CONST EFI_DEVICE_PATH_PROTOCOL  *A,
  IN CONST EFI_DEVICE_PATH_PROTOCOL  *B
  )
{
  UINTN  Size;

  if ((A == NULL) || (B == NULL)) {
    return FALSE;
  }
  Size = GetDevicePathSize (A);
  return (Size != 0) && (Size == GetDevicePathSize (B)) && (CompareMem (A, B, Size) == 0);
}

//
// TRUE only for an option this boot registered and nothing has changed since: the same number, a file path byte-equal to the one registered, and the
// no-argument form it was registered in.
//
STATIC
BOOLEAN
IsOurOption (
  IN CONST EFI_BOOT_MANAGER_LOAD_OPTION  *Option
  )
{
  UINTN  Index;

  if ((Option->OptionalDataSize != 0) || (Option->OptionNumber > MAX_UINT16)) {
    return FALSE;
  }
  for (Index = 0; Index < mRegisteredCount; ++Index) {
    if ((mRegisteredOptions[Index].OptionNumber == Option->OptionNumber) && SameDevicePath (mRegisteredOptions[Index].FilePath, Option->FilePath)) {
      return TRUE;
    }
  }
  return FALSE;
}

//
// Deletes from the variable store every Boot#### option this boot did not register (EDK II's generic "UEFI ..." options a refresh just made, and
// anything an earlier boot left: its own Windows entries included) and every PlatformRecovery####. Applications (the boot manager menu) stay.
//
STATIC
VOID
PurgeForeignBootOptions (
  VOID
  )
{
  EFI_BOOT_MANAGER_LOAD_OPTION  *Options;
  UINTN                         Count;
  UINTN                         Index;

  Count = 0;
  Options = EfiBootManagerGetLoadOptions (&Count, LoadOptionTypeBoot);
  for (Index = 0; (Options != NULL) && (Index < Count); ++Index) {
    if (((Options[Index].Attributes & LOAD_OPTION_CATEGORY) == LOAD_OPTION_CATEGORY_BOOT) && !IsOurOption (&Options[Index])) {
      EfiBootManagerDeleteLoadOptionVariable (Options[Index].OptionNumber, LoadOptionTypeBoot);
    }
  }
  if (Options != NULL) {
    EfiBootManagerFreeLoadOptions (Options, Count);
  }
  Count = 0;
  Options = EfiBootManagerGetLoadOptions (&Count, LoadOptionTypePlatformRecovery);
  for (Index = 0; (Options != NULL) && (Index < Count); ++Index) {
    EfiBootManagerDeleteLoadOptionVariable (Options[Index].OptionNumber, LoadOptionTypePlatformRecovery);
  }
  if (Options != NULL) {
    EfiBootManagerFreeLoadOptions (Options, Count);
  }
}

//
// The only refresh this file makes: the file systems are scanned for what they offer, and what EDK II offers on its own is removed again.
//
STATIC
VOID
RefreshBootOptions (
  VOID
  )
{
  EfiBootManagerRefreshAllBootOption ();
  PurgeForeignBootOptions ();
}

STATIC
BOOLEAN
AlreadyRegistered (
  IN EFI_HANDLE  Handle
  )
{
  UINTN  Index;

  for (Index = 0; Index < mRegisteredCount; ++Index) {
    if (mRegisteredOptions[Index].Handle == Handle) {
      return TRUE;
    }
  }
  return FALSE;
}

//
// The GPT partition GUID of a volume's HARDDRIVE node; NULL when the path has none or is not GPT.
//
STATIC
CONST EFI_GUID *
VolumeGptGuid (
  IN EFI_HANDLE  Handle
  )
{
  CONST HARDDRIVE_DEVICE_PATH  *Hd;

  Hd = HarddriveNode (DevicePathFromHandle (Handle));
  return ((Hd != NULL) && (Hd->SignatureType == SIGNATURE_TYPE_GUID)) ? (CONST EFI_GUID *)Hd->Signature : NULL;
}

//
// Two partition paths on the same disk: both have a HARDDRIVE node, and everything ahead of it (controller, USB port, ...) is non-empty and
// byte-equal.
//
STATIC
BOOLEAN
SameDisk (
  IN EFI_DEVICE_PATH_PROTOCOL  *A,
  IN EFI_DEVICE_PATH_PROTOCOL  *B
  )
{
  CONST HARDDRIVE_DEVICE_PATH  *Ha;
  CONST HARDDRIVE_DEVICE_PATH  *Hb;
  UINTN                        La;
  UINTN                        Lb;

  Ha = HarddriveNode (A);
  Hb = HarddriveNode (B);
  if ((Ha == NULL) || (Hb == NULL)) {
    return FALSE;
  }
  La = (UINTN)((CONST UINT8 *)Ha - (CONST UINT8 *)A);
  Lb = (UINTN)((CONST UINT8 *)Hb - (CONST UINT8 *)B);
  return (La != 0) && (La == Lb) && (CompareMem (A, B, La) == 0);
}

//
// The device path of the partition (a Block I/O handle, with or without a file system) whose GPT partition GUID is Guid; NULL when there is none.
//
STATIC
EFI_DEVICE_PATH_PROTOCOL *
PartitionPathByGuid (
  IN CONST EFI_GUID  *Guid
  )
{
  EFI_HANDLE                *Handles;
  UINTN                     Count;
  UINTN                     Index;
  CONST EFI_GUID            *Own;
  EFI_DEVICE_PATH_PROTOCOL  *Found;

  Handles = NULL;
  Count = 0;
  Found = NULL;
  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &Count, &Handles))) {
    return NULL;
  }
  for (Index = 0; (Index < Count) && (Found == NULL); ++Index) {
    Own = VolumeGptGuid (Handles[Index]);
    if ((Own != NULL) && GuidsEqual (Own, Guid)) {
      Found = DevicePathFromHandle (Handles[Index]);
    }
  }
  FreePool (Handles);
  return Found;
}

STATIC
VOID
RegisterWindowsBootOptions (
  IN UINTN  Attempts
  )
{
  EFI_HANDLE  *Handles;
  UINTN       Count;
  UINTN       Index;
  UINTN       Attempt;
  EFI_STATUS  Status;

  for (Attempt = 0; Attempt < Attempts; ++Attempt) {
    Handles = NULL;
    Count = 0;
    Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &Count, &Handles);
    if (!EFI_ERROR (Status)) {
      UINT32  Rank[MAX_WINDOWS_VOLUMES];
      CHAR16  Loader[MAX_WINDOWS_VOLUMES][OPENBOOT_LOADER_PATH_MAX];
      UINT32  Want;
      UINTN   Position;
      UINT64  WinFirst;
      UINT64  WinLast;
      CONST OPENBOOT_BOOTPOLICY_EXTENSION  *Policy;
      EFI_DEVICE_PATH_PROTOCOL             *NamedDisk;

      Policy = BootPolicy ();
      WinFirst = PcdGet64 (PcdOpenBootVansWinFirst);
      WinLast = PcdGet64 (PcdOpenBootVansWinLast);
      if (Count > MAX_WINDOWS_VOLUMES) {
        Count = MAX_WINDOWS_VOLUMES;
      }
      //
      // The REMOVABLE record names a stick by the GPT GUID of the partition OpenBoot found the loader on, and OpenBoot reads NTFS and exFAT where
      // this firmware has no driver: a Windows install stick written as NTFS (Rufus: big NTFS partition + a 1 MiB FAT "UEFI:NTFS" partition) has no
      // file system handle under that GUID, so nothing matched and the boot never started. When no file system carries the named GUID, but the
      // named partition exists, the file systems on the SAME removable disk stand in for it: the FAT partition holds the \EFI\BOOT\BOOTAA64.EFI
      // that reaches the NTFS partition. Nothing outside the named disk is ever offered.
      //
      NamedDisk = NULL;
      if ((Policy != NULL) && (Policy->Target == OPENBOOT_BOOT_TARGET_REMOVABLE) && !GuidIsZero (&Policy->EspGuid)) {
        BOOLEAN  NamedHasFs;

        NamedHasFs = FALSE;
        for (Index = 0; Index < Count; ++Index) {
          CONST EFI_GUID  *Own;

          Own = VolumeGptGuid (Handles[Index]);
          if ((Own != NULL) && GuidsEqual (Own, &Policy->EspGuid)) {
            NamedHasFs = TRUE;
          }
        }
        if (!NamedHasFs) {
          NamedDisk = PartitionPathByGuid (&Policy->EspGuid);
          DEBUG ((DEBUG_INFO, "OpenBoot BDS: the named partition has no file system here, same-disk stand-in %a\n", (NamedDisk != NULL) ? "on" : "off (partition not found)"));
        }
      }
      for (Index = 0; Index < Count; ++Index) {
        BOOLEAN                      HasObMedia;
        BOOLEAN                      HasBcd;
        CONST HARDDRIVE_DEVICE_PATH  *Hd;
        CONST EFI_GUID               *Guid;

        Rank[Index] = MAX_UINT32;
        Hd = HarddriveNode (DevicePathFromHandle (Handles[Index]));
        Guid = VolumeGptGuid (Handles[Index]);
        if ((NamedDisk != NULL) && VolumeRemovable (Handles[Index]) && SameDisk (DevicePathFromHandle (Handles[Index]), NamedDisk)) {
          Guid = &Policy->EspGuid;   // stands in for the named partition
        }
        if (LoaderPresent (Handles[Index], OpenBootVolumeNamedFor (Policy, Guid, VolumeRemovable (Handles[Index])), Policy, Loader[Index], &HasObMedia, &HasBcd)) {
          VOID  *Unused;

          Rank[Index] = OpenBootWindowsBootRank (
                          VolumeRemovable (Handles[Index]),
                          HasObMedia,
                          HasBcd,
                          !EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiPartTypeSystemPartGuid, &Unused)),
                          (Hd != NULL) ? Hd->PartitionStart : 1,
                          (Hd != NULL) ? Hd->PartitionStart + Hd->PartitionSize - 1 : 0,
                          WinFirst,
                          WinLast,
                          Guid,
                          (CONST EFI_GUID *)PcdGetPtr (PcdOpenBootWindowsEspGuid),
                          EffectiveTarget (Policy),
                          (Policy != NULL) ? &Policy->EspGuid : NULL
                          );
        }
      }
      //
      // Register by rank, ties in handle order, each at the next front position.
      //
      Position = 0;
      for (Want = 0; Want <= 3; ++Want) {
        for (Index = 0; Index < Count; ++Index) {
          EFI_DEVICE_PATH_PROTOCOL       *Path;
          EFI_DEVICE_PATH_PROTOCOL       *OwnPath;
          EFI_BOOT_MANAGER_LOAD_OPTION  Option;

          if ((Rank[Index] != Want) || AlreadyRegistered (Handles[Index])) {
            continue;
          }
          if (mRegisteredCount >= MAX_REGISTERED_OPTIONS) {
            if (!mRegistrationOverflow) {
              DEBUG ((DEBUG_ERROR, "OpenBoot BDS: %u options registered in this boot, no more are registered\n", (UINT32)mRegisteredCount));
            }
            mRegistrationOverflow = TRUE;
            continue;
          }
          Path = FileDevicePath (Handles[Index], Loader[Index]);
          if (Path == NULL) {
            continue;
          }
          Status = EfiBootManagerInitializeLoadOption (
                     &Option,
                     LoadOptionNumberUnassigned,
                     LoadOptionTypeBoot,
                     LOAD_OPTION_ACTIVE,
                     (CHAR16 *)OpenBootLoaderDescription (Loader[Index]),
                     Path,
                     NULL,
                     0
                     );
          OwnPath = DuplicateDevicePath (Path);
          FreePool (Path);
          if (EFI_ERROR (Status)) {
            if (OwnPath != NULL) {
              FreePool (OwnPath);
            }
            continue;
          }
          if (OwnPath == NULL) {
            continue;
          }
          Status = EfiBootManagerAddLoadOptionVariable (&Option, Position);
          DEBUG ((DEBUG_INFO, "OpenBoot BDS: Windows option registration: %r\n", Status));
          if (!EFI_ERROR (Status)) {
            ++Position;
            mRegisteredOptions[mRegisteredCount].Handle = Handles[Index];
            mRegisteredOptions[mRegisteredCount].OptionNumber = (UINT16)Option.OptionNumber;
            mRegisteredOptions[mRegisteredCount++].FilePath = OwnPath;
          } else {
            FreePool (OwnPath);
          }
          EfiBootManagerFreeLoadOption (&Option);
        }
      }
      FreePool (Handles);
      //
      // File systems exist (the internal ESP) but nothing is offered: the stick may still be enumerating. Look again, except when only
      // the internal disk could be offered: that one is not late.
      //
      if ((mRegisteredCount > 0) || (Attempt + 1 >= Attempts) || (EffectiveTarget (Policy) == OPENBOOT_BOOT_TARGET_INTERNAL)) {
        return;
      }
      gBS->Stall (1000000);
      RefreshBootOptions ();
      continue;
    }
    if (Attempt + 1 < Attempts) {
      gBS->Stall (1000000);
      RefreshBootOptions ();
    }
  }
  DEBUG ((DEBUG_WARN, "OpenBoot BDS: no filesystem volumes: %r\n", Status));
}

STATIC
BOOLEAN
ShowBootManagerMenu (
  VOID
  )
{
  EFI_BOOT_MANAGER_LOAD_OPTION  Menu;

  if (!EFI_ERROR (EfiBootManagerGetBootManagerMenu (&Menu))) {
    EfiBootManagerBoot (&Menu);
    EfiBootManagerFreeLoadOption (&Menu);
    return TRUE;
  }
  return FALSE;
}

STATIC
BOOLEAN
MenuTarget (
  IN CONST OPENBOOT_BOOTPOLICY_EXTENSION  *Policy
  )
{
  return (Policy != NULL) && (Policy->Target == OPENBOOT_BOOT_TARGET_MENU);
}

//
// Every end of this file's road tells EL2 first (HVC BOOT_FAIL, one of three reasons) and never leaves the firmware in a silent dead loop. With a
// record the machine then resets with the reason; EL2 normally takes the machine at the HVC (noreturn), the reset is the fallback. With no record
// (a developer boot) there is nothing to restart into, so the firmware only parks after the report.
//
STATIC
VOID
ReportAndReset (
  IN UINTN       Code,
  IN EFI_STATUS  ResetStatus
  )
{
  ARM_HVC_ARGS  Args = {
    .Arg0 = OPENBOOT_HVC_FID_BOOT_FAIL,
    .Arg1 = Code
  };

  ArmCallHvc (&Args);
  gRT->ResetSystem (EfiResetCold, ResetStatus, 0, NULL);
  CpuDeadLoop ();
}

STATIC
VOID
ReportNothingStartedAndReset (
  VOID
  )
{
  ReportAndReset (OPENBOOT_BOOT_FAIL_NOTHING_STARTED, EFI_NOT_FOUND);
}

//
// The developer-boot end: the boot manager menu returned (or a loader exited) and nothing more can start. EL2 is told, then CpuDeadLoop.
//
STATIC
VOID
ReportNoRecordAndPark (
  VOID
  )
{
  ARM_HVC_ARGS  Args = {
    .Arg0 = OPENBOOT_HVC_FID_BOOT_FAIL,
    .Arg1 = OPENBOOT_BOOT_FAIL_NO_RECORD
  };

  ArmCallHvc (&Args);
  CpuDeadLoop ();
}

// Set when any registered option was started (EfiBootManagerBoot called), so that the end says "a loader returned" rather than "nothing started".
STATIC BOOLEAN  mLoaderRan;

//
// Starts the options this boot registered, in boot order. Nothing else: not an option a refresh made, not one an earlier boot left, not
// PlatformRecovery, not an option whose stored content is no longer what this file registered. TRUE when one of them returned EFI_SUCCESS (it ran
// and exited by itself).
//
STATIC
BOOLEAN
StartOwnOptions (
  VOID
  )
{
  EFI_BOOT_MANAGER_LOAD_OPTION  *Options;
  UINTN                         Count;
  UINTN                         Index;
  BOOLEAN                       Returned;

  Count = 0;
  Options = EfiBootManagerGetLoadOptions (&Count, LoadOptionTypeBoot);
  Returned = FALSE;
  for (Index = 0; (Options != NULL) && (Index < Count) && !Returned; ++Index) {
    if (((Options[Index].Attributes & LOAD_OPTION_ACTIVE) == 0) ||
        ((Options[Index].Attributes & LOAD_OPTION_CATEGORY) != LOAD_OPTION_CATEGORY_BOOT) ||
        IsGenericOption (Options[Index].Description) ||
        !IsOurOption (&Options[Index])) {
      continue;
    }
    mLoaderRan = TRUE;
    EfiBootManagerBoot (&Options[Index]);
    Returned = Options[Index].Status == EFI_SUCCESS;
  }
  if (Options != NULL) {
    EfiBootManagerFreeLoadOptions (Options, Count);
  }
  return Returned;
}

//
// Everything after the options are registered. Never returns to BDS (in the firmware CpuDeadLoop and the reset do not come back; the host test's
// stubs do, which is why every path ends in a return right after them).
//
STATIC
VOID
StartOrFail (
  VOID
  )
{
  UINTN                                Round;
  UINTN                                Rounds;
  CONST OPENBOOT_BOOTPOLICY_EXTENSION  *Policy;

  Policy = BootPolicy ();
  if (MenuTarget (Policy)) {
    //
    // "Firmware menu": the maintainer's choice. Leaving the menu (Esc) goes back to OpenBoot through a reset, never on to a boot.
    //
    if (ShowBootManagerMenu ()) {
      gRT->ResetSystem (EfiResetCold, EFI_SUCCESS, 0, NULL);
      CpuDeadLoop ();
    } else {
      ReportNothingStartedAndReset ();
    }
    return;
  }
  Rounds = UnableToBootRounds ((Policy != NULL) ? Policy->Target : OPENBOOT_BOOT_TARGET_AUTO);
  //
  // Round 0 starts what is registered. A removable volume can show up later (the USB bus enumerates on a timer event) and file systems that exist
  // do not mean one of them boots: every further round looks again, one second apart.
  //
  for (Round = 0; Round <= Rounds; ++Round) {
    if (Round > 0) {
      DEBUG ((DEBUG_ERROR, "OpenBoot BDS: nothing started, retry round %u of %u\n", (UINT32)Round, (UINT32)Rounds));
      EfiBootManagerConnectAll ();
      RefreshBootOptions ();
      RegisterWindowsBootOptions (1);
    }
    if (StartOwnOptions ()) {
      //
      // A named loader ran and exited cleanly. Nothing else is started after it: EL2 is told (a DARK boot must not freeze with nobody knowing) and, with a
      // record, the machine resets with the reason.
      //
      DEBUG ((DEBUG_ERROR, "OpenBoot BDS: the loader returned EFI_SUCCESS, nothing else starts\n"));
      if (Policy != NULL) {
        ReportAndReset (OPENBOOT_BOOT_FAIL_LOADER_RETURNED, EFI_ABORTED);
      } else {
        ReportNoRecordAndPark ();
      }
      return;
    }
    if (Round > 0) {
      gBS->Stall (1000000);
    }
  }
  DEBUG ((DEBUG_ERROR, "OpenBoot BDS: no bootable UEFI image was started\n"));
  //
  // With a boot policy (a standalone boot) EL2 is told and the machine resets with the reason. With none (a chainloaded developer boot) the boot manager
  // menu comes first, then EL2 is told (a reason of its own, so the screen says why the firmware stopped) and the firmware parks: no reset, which would
  // only repeat the same developer boot.
  //
  if (Policy != NULL) {
    if (mLoaderRan) {
      ReportAndReset (OPENBOOT_BOOT_FAIL_LOADER_RETURNED, EFI_ABORTED);
    } else {
      ReportNothingStartedAndReset ();
    }
    return;
  }
  ShowBootManagerMenu ();
  ReportNoRecordAndPark ();
}

//
// BdsEntry calls this last before its own boot steps (SysPrep, Key####, BootNext, Boot####, PlatformRecovery, the default file path). It never
// returns, so none of them runs: this file starts the options it registered, and that is all that can start.
//
VOID
EFIAPI
PlatformBootManagerAfterConsole (
  VOID
  )
{
  if (OpenBootHandoffGet () == NULL) {
    //
    // The handoff HOB is missing or was refused: nothing says what may boot (EffectiveTarget would offer every stick).
    //
    DEBUG ((DEBUG_ERROR, "OpenBoot BDS: no valid handoff, nothing may start\n"));
    PurgeForeignBootOptions ();
    ReportNothingStartedAndReset ();
    return;
  }
  EfiBootManagerConnectAll ();
  RefreshBootOptions ();
  if (!MenuTarget (BootPolicy ())) {
    RegisterWindowsBootOptions (NO_FILESYSTEM_ATTEMPTS);
  }
  StartOrFail ();
}

VOID
EFIAPI
PlatformBootManagerWaitCallback (
  IN UINT16  TimeoutRemain
  )
{
}

//
// BdsEntry reaches this only if AfterConsole returned (it does not). The same start-or-fail, so a call from anywhere else cannot start more.
//
VOID
EFIAPI
PlatformBootManagerUnableToBoot (
  VOID
  )
{
  StartOrFail ();
}
