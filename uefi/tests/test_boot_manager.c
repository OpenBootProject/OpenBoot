// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <PiDxe.h>
#include <Guid/EventGroup.h>
#include <Library/ArmHvcLib.h>
#include <Library/DevicePathLib.h>
#include <Library/OpenBootHandoffLib.h>
#include <OpenBootLoaderPath.h>
#include <Library/UefiBootManagerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/GraphicsOutput.h>
#include <Protocol/SimpleFileSystem.h>

EFI_BOOT_SERVICES *gBS;
EFI_RUNTIME_SERVICES *gRT;
EFI_GUID gEfiSimpleFileSystemProtocolGuid;
EFI_GUID gEfiGraphicsOutputProtocolGuid;
EFI_GUID gEfiEndOfDxeEventGroupGuid;
EFI_GUID gEfiBlockIoProtocolGuid;
EFI_GUID gEfiPartTypeSystemPartGuid;

static UINT64 test_win_first, test_win_last;
#define _PCD_GET_MODE_64_PcdOpenBootVansWinFirst test_win_first
#define _PCD_GET_MODE_64_PcdOpenBootVansWinLast test_win_last

#define MAX_VOLUMES 80   /* the tests use 3; the churn test needs a new handle for every round */

typedef struct {
    BOOLEAN removable, obmedia, bcd, has_hd, esp;
    const CHAR16 *extra;           /* one more file the volume holds (a loader other than bootmgfw.efi) */
    BOOLEAN nofs;                  /* a partition with a Block I/O handle but no file system (NTFS: this firmware has no driver) */
    BOOLEAN noloader, bootfails;   /* an empty file system; a loader that fails to start */
    unsigned appears;              /* visible once this many Stall calls have run */
    UINT64 part_start, part_size;
    EFI_GUID part_guid;
    UINT8 lead_type, lead_subtype;   /* a node ahead of the HD node (needs has_hd), e.g. the USB node of a USB disk; 0 = none */
} VOLUME;

static unsigned locate_calls, stall_calls, refresh_calls, add_calls;
static unsigned volume_on_call, volume_count;
static BOOLEAN always_locate, menu_available, churn;
static unsigned churn_next;
static unsigned boot_calls, menu_boots, booted_at_stall;
static EFI_DEVICE_PATH_PROTOCOL menu_path;
/* The boot-option variable store: what GetLoadOptions returns. Registered options are inserted at their position; a refresh adds a generic
 * "UEFI Misc Device" option per volume when refresh_makes_generic is set (EfiBootManagerRefreshAllBootOption); tests may seed generic options
 * that an earlier boot left behind. */
#define MAX_STORE 80
static EFI_BOOT_MANAGER_LOAD_OPTION store[MAX_STORE];
static EFI_BOOT_MANAGER_LOAD_OPTION got[MAX_STORE];
static unsigned store_n, next_option_number, delete_calls, generic_boots;
/* PlatformRecovery####: BdsEntry.c:823-865 makes "Default PlatformRecovery" (\EFI\BOOT\BOOTAA64.EFI) before any platform hook runs */
static unsigned rec_n;
static EFI_BOOT_MANAGER_LOAD_OPTION rec_got[2];
static unsigned dead_loops;
/* a loader that ran (EfiBootManagerBoot of an option whose path is volume i's): how often, and what it does to the variable store afterwards */
static unsigned vol_attempts[MAX_VOLUMES];
static void (*boot_hook)(EFI_BOOT_MANAGER_LOAD_OPTION *started);
static BOOLEAN refresh_makes_generic, delete_ignored;
static EFI_DEVICE_PATH_PROTOCOL generic_path[MAX_VOLUMES];
static VOLUME volumes[MAX_VOLUMES];
static VOLUME *cur;
static EFI_BLOCK_IO_MEDIA media[MAX_VOLUMES];
static EFI_BLOCK_IO_PROTOCOL block_io[MAX_VOLUMES];
static EFI_SIMPLE_FILE_SYSTEM_PROTOCOL fs;
static EFI_FILE_PROTOCOL root, loader;
static EFI_DEVICE_PATH_PROTOCOL end_path;
static EFI_DEVICE_PATH_PROTOCOL file_path[MAX_VOLUMES];
static EFI_DEVICE_PATH_PROTOCOL *added_path[MAX_VOLUMES];
static UINTN added_position[MAX_VOLUMES];

#pragma pack(1)
typedef struct {
    HARDDRIVE_DEVICE_PATH hd;
    EFI_DEVICE_PATH_PROTOCOL end;
} HD_PATH;
#pragma pack()
static HD_PATH hd_path[MAX_VOLUMES];

/* path of a volume with a leading node: [lead][HD][end]. The lead node is the 6-byte USB_DEVICE_PATH whatever its type/subtype (the code under test
 * reads only Type, SubType and Length). */
#pragma pack(1)
typedef struct {
    USB_DEVICE_PATH lead;
    HARDDRIVE_DEVICE_PATH hd;
    EFI_DEVICE_PATH_PROTOCOL end;
} LEAD_HD_PATH;
#pragma pack()
static LEAD_HD_PATH lead_path[MAX_VOLUMES];

static EFI_STATUS EFIAPI open_volume(IN EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *This,
                                      OUT EFI_FILE_PROTOCOL **Root)
{
    *Root = &root;
    return EFI_SUCCESS;
}

static int ucs2_eq(const CHAR16 *a, const CHAR16 *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static EFI_STATUS EFIAPI root_open(IN EFI_FILE_PROTOCOL *This, OUT EFI_FILE_PROTOCOL **NewHandle,
                                    IN CHAR16 *FileName, IN UINT64 OpenMode, IN UINT64 Attributes)
{
    if ((ucs2_eq(FileName, L"\\EFI\\Microsoft\\Boot\\bootmgfw.efi") && !cur->noloader) ||
        (ucs2_eq(FileName, L"\\OBMEDIA") && cur->obmedia) ||
        (ucs2_eq(FileName, L"\\EFI\\Microsoft\\Boot\\BCD") && cur->bcd)) {
        *NewHandle = &loader;
        return EFI_SUCCESS;
    }
    if (cur->extra && ucs2_eq(FileName, cur->extra)) {
        *NewHandle = &loader;
        return EFI_SUCCESS;
    }
    return EFI_NOT_FOUND;
}

static EFI_STATUS EFIAPI file_close(IN EFI_FILE_PROTOCOL *This)
{
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI locate_handle_buffer(IN EFI_LOCATE_SEARCH_TYPE SearchType,
                                               IN EFI_GUID *Protocol,
                                               IN VOID *SearchKey,
                                               IN OUT UINTN *NoHandles,
                                               OUT EFI_HANDLE **Buffer)
{
    static EFI_HANDLE handles[MAX_VOLUMES];
    unsigned visible = 0, n;

    for (n = 0; n < MAX_VOLUMES; n++)
        handles[n] = (EFI_HANDLE)(UINTN)(n + 1);
    if (Protocol == &gEfiBlockIoProtocolGuid) {
        /* every partition that has appeared, with or without a file system */
        if (churn)
            return EFI_NOT_FOUND;
        while (visible < volume_count && volumes[visible].appears <= stall_calls)
            visible++;
        if (visible == 0)
            return EFI_NOT_FOUND;
        *NoHandles = visible;
        *Buffer = handles;
        return EFI_SUCCESS;
    }
    locate_calls++;
    if (churn) {
        /* a stick that re-enumerates: every look finds it under a new handle */
        *NoHandles = 1;
        *Buffer = &handles[churn_next++ % MAX_VOLUMES];
        return EFI_SUCCESS;
    }
    if (!always_locate && volume_on_call != locate_calls)
        return EFI_NOT_FOUND;
    while (visible < volume_count && volumes[visible].appears <= stall_calls)
        visible++;
    if (visible == 0)
        return EFI_NOT_FOUND;
    {
        /* file-system handles only: a partition without one is not in the list (the handles keep their numbers) */
        static EFI_HANDLE fs_handles[MAX_VOLUMES];
        unsigned k, m = 0;

        for (k = 0; k < visible; k++)
            if (!volumes[k].nofs)
                fs_handles[m++] = handles[k];
        if (m == 0)
            return EFI_NOT_FOUND;
        *NoHandles = m;
        *Buffer = fs_handles;
    }
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI handle_protocol(IN EFI_HANDLE Handle, IN EFI_GUID *Protocol,
                                          OUT VOID **Interface)
{
    unsigned i = (unsigned)(UINTN)Handle - 1;

    if (Protocol == &gEfiBlockIoProtocolGuid) {
        *Interface = &block_io[i];
        return EFI_SUCCESS;
    }
    if (Protocol == &gEfiPartTypeSystemPartGuid) {
        *Interface = NULL;
        return volumes[i].esp ? EFI_SUCCESS : EFI_UNSUPPORTED;
    }
    if (volumes[i].nofs)
        return EFI_UNSUPPORTED;
    cur = &volumes[i];
    *Interface = &fs;
    return EFI_SUCCESS;
}

static UINTN EFIAPI stall(IN UINTN Microseconds)
{
    stall_calls++;
    return Microseconds;
}

static BOOLEAN store_has_path(const EFI_DEVICE_PATH_PROTOCOL *path)
{
    unsigned i;

    for (i = 0; i < store_n; i++)
        if (store[i].FilePath == path)
            return TRUE;
    return FALSE;
}

static void store_insert(unsigned pos, const EFI_BOOT_MANAGER_LOAD_OPTION *o)
{
    unsigned i;

    assert(store_n < MAX_STORE);
    if (pos > store_n)
        pos = store_n;
    for (i = store_n; i > pos; i--)
        store[i] = store[i - 1];
    store[pos] = *o;
    store[pos].OptionNumber = next_option_number++;
    store_n++;
}

/* an option left in the variable store by an earlier boot, or made by a refresh */
static void seed_generic(unsigned volume)
{
    EFI_BOOT_MANAGER_LOAD_OPTION o;

    memset(&o, 0, sizeof(o));
    o.Attributes = LOAD_OPTION_ACTIVE;
    o.Description = (CHAR16 *)L"UEFI Misc Device";
    o.FilePath = &generic_path[volume];
    store_insert(store_n, &o);
}

VOID EFIAPI EfiBootManagerRefreshAllBootOption(VOID)
{
    unsigned i;

    refresh_calls++;
    if (!refresh_makes_generic)
        return;
    for (i = 0; i < volume_count && i < MAX_VOLUMES; i++)
        if (volumes[i].appears <= stall_calls && !store_has_path(&generic_path[i]))
            seed_generic(i);
}

EFI_STATUS EFIAPI EfiBootManagerDeleteLoadOptionVariable(IN UINTN OptionNumber, IN EFI_BOOT_MANAGER_LOAD_OPTION_TYPE OptionType)
{
    unsigned i, j;

    delete_calls++;
    if (OptionType == LoadOptionTypePlatformRecovery) {
        if (rec_n == 0)
            return EFI_NOT_FOUND;
        rec_n--;
        return EFI_SUCCESS;
    }
    if (delete_ignored)
        return EFI_SUCCESS;   /* a store that keeps the variable: only the loop's own filter protects */
    for (i = 0; i < store_n; i++)
        if (store[i].OptionNumber == OptionNumber) {
            for (j = i + 1; j < store_n; j++)
                store[j - 1] = store[j];
            store_n--;
            return EFI_SUCCESS;
        }
    return EFI_NOT_FOUND;
}

EFI_BOOT_MANAGER_LOAD_OPTION *EFIAPI EfiBootManagerGetLoadOptions(OUT UINTN *OptionCount,
                                                                   IN EFI_BOOT_MANAGER_LOAD_OPTION_TYPE OptionType)
{
    if (OptionType == LoadOptionTypePlatformRecovery) {
        memset(rec_got, 0, sizeof(rec_got));
        rec_got[0].OptionNumber = 0;
        rec_got[0].Attributes = LOAD_OPTION_ACTIVE;
        rec_got[0].Description = (CHAR16 *)L"Default PlatformRecovery";
        *OptionCount = rec_n;
        return rec_n ? rec_got : NULL;
    }
    memcpy(got, store, sizeof(got));
    *OptionCount = store_n;
    return store_n ? got : NULL;
}

EFI_STATUS EFIAPI EfiBootManagerFreeLoadOptions(IN EFI_BOOT_MANAGER_LOAD_OPTION *Option, IN UINTN OptionCount) { return EFI_SUCCESS; }

EFI_STATUS EFIAPI EfiBootManagerGetBootManagerMenu(EFI_BOOT_MANAGER_LOAD_OPTION *BootOption)
{
    if (!menu_available)
        return EFI_NOT_FOUND;
    BootOption->FilePath = &menu_path;
    return EFI_SUCCESS;
}

VOID EFIAPI EfiBootManagerBoot(IN EFI_BOOT_MANAGER_LOAD_OPTION *BootOption)
{
    unsigned i;

    if (BootOption->FilePath == &menu_path) {
        menu_boots++;
        return;
    }
    boot_calls++;
    BootOption->Status = EFI_LOAD_ERROR;
    for (i = 0; i < MAX_VOLUMES; i++)
        if (BootOption->FilePath == &file_path[i])
            vol_attempts[i]++;
    for (i = 0; i < MAX_VOLUMES; i++)
        if (BootOption->FilePath == &generic_path[i]) {
            generic_boots++;   /* a generic option started: the incident this test guards against */
            BootOption->Status = EFI_SUCCESS;
        }
    for (i = 0; i < MAX_VOLUMES; i++)
        if (BootOption->FilePath == &file_path[i] && !volumes[i].bootfails) {
            BootOption->Status = EFI_SUCCESS;
            booted_at_stall = stall_calls;
        }
    if (boot_hook)
        boot_hook(BootOption);   /* the loader's own SetVariable calls, which happen before it returns */
}
VOID EFIAPI EfiBootManagerConnectAll(VOID) {}
EFI_STATUS EFIAPI EfiBootManagerDispatchDeferredImages(VOID) { return EFI_SUCCESS; }
EFI_STATUS EFIAPI EfiEventGroupSignal(IN CONST EFI_GUID *EventGroup) { return EFI_SUCCESS; }
EFI_STATUS EFIAPI EfiBootManagerUpdateConsoleVariable(IN CONSOLE_TYPE ConsoleType,
                                                       IN EFI_DEVICE_PATH_PROTOCOL *Customized,
                                                       IN EFI_DEVICE_PATH_PROTOCOL *Exclusive) { return EFI_SUCCESS; }
EFI_STATUS EFIAPI EfiBootManagerRegisterContinueKeyOption(IN UINT32 Modifier, ...) { return EFI_SUCCESS; }
static CHAR16 file_name[MAX_VOLUMES][OPENBOOT_LOADER_PATH_MAX], file_desc[MAX_VOLUMES][OPENBOOT_LOADER_PATH_MAX];
/* A device path in this model is one 4-byte node; the bytes tell which volume and loader it is (reset() sets them, FileDevicePath tags the loader). */
#include <stdlib.h>
UINTN EFIAPI GetDevicePathSize(IN CONST EFI_DEVICE_PATH_PROTOCOL *DevicePath) { return DevicePath ? sizeof(EFI_DEVICE_PATH_PROTOCOL) : 0; }
EFI_DEVICE_PATH_PROTOCOL *EFIAPI DuplicateDevicePath(IN CONST EFI_DEVICE_PATH_PROTOCOL *DevicePath)
{
    EFI_DEVICE_PATH_PROTOCOL *p = malloc(sizeof(*p));

    memcpy(p, DevicePath, sizeof(*p));
    return p;
}
INTN EFIAPI CompareMem(IN CONST VOID *A, IN CONST VOID *B, IN UINTN Length) { return memcmp(A, B, Length); }
EFI_DEVICE_PATH_PROTOCOL *EFIAPI FileDevicePath(IN EFI_HANDLE Device, IN CONST CHAR16 *FileName)
{
    unsigned i;

    for (i = 0; i < OPENBOOT_LOADER_PATH_MAX && (file_name[(UINTN)Device - 1][i] = FileName[i]); i++)
        ;
    {
        unsigned h = 0;

        for (i = 0; FileName[i]; i++)
            h = h * 31 + FileName[i];
        file_path[(UINTN)Device - 1].SubType = (UINT8)(0x20 + (h & 0x3f));   /* another loader on the volume is another path */
    }
    return &file_path[(UINTN)Device - 1];
}
EFI_DEVICE_PATH_PROTOCOL *EFIAPI DevicePathFromHandle(IN EFI_HANDLE Handle)
{
    unsigned i = (unsigned)(UINTN)Handle - 1;

    if (volumes[i].has_hd && volumes[i].lead_type)
        return &lead_path[i].lead.Header;
    return volumes[i].has_hd ? &hd_path[i].hd.Header : &end_path;
}
VOID EFIAPI FreePool(IN VOID *Buffer) {}

EFI_STATUS EFIAPI EfiBootManagerInitializeLoadOption(
    IN OUT EFI_BOOT_MANAGER_LOAD_OPTION *Option,
    IN UINTN OptionNumber,
    IN EFI_BOOT_MANAGER_LOAD_OPTION_TYPE OptionType,
    IN UINT32 Attributes,
    IN CHAR16 *Description,
    IN EFI_DEVICE_PATH_PROTOCOL *FilePath,
    IN UINT8 *OptionalData,
    IN UINT32 OptionalDataSize)
{
    memset(Option, 0, sizeof(*Option));
    Option->FilePath = FilePath;
    Option->Attributes = Attributes;
    Option->Description = Description;
    if (add_calls < MAX_VOLUMES) {
        unsigned i;

        for (i = 0; i < OPENBOOT_LOADER_PATH_MAX && (file_desc[add_calls][i] = Description[i]); i++)
            ;
    }
    return EFI_SUCCESS;
}

EFI_STATUS EFIAPI EfiBootManagerAddLoadOptionVariable(IN OUT EFI_BOOT_MANAGER_LOAD_OPTION *Option,
                                                       IN UINTN Position)
{
    if (add_calls < MAX_VOLUMES) {
        added_path[add_calls] = Option->FilePath;
        added_position[add_calls] = Position;
    }
    add_calls++;
    Option->OptionNumber = next_option_number;   /* store_insert numbers the new entry with this */
    store_insert((unsigned)Position, Option);
    return EFI_SUCCESS;
}

EFI_STATUS EFIAPI EfiBootManagerFreeLoadOption(IN EFI_BOOT_MANAGER_LOAD_OPTION *LoadOption)
{
    return EFI_SUCCESS;
}

/* The boot-policy record the handoff carries (absent unless a test sets policy_present), the HVC to EL2 and the firmware reset. */
static OPENBOOT_UEFI_HANDOFF handoff;
static OPENBOOT_BOOTPOLICY_EXTENSION policy;
static BOOLEAN policy_present;
static unsigned hvc_calls, reset_calls;
static UINTN hvc_fid, hvc_code, reset_status;
static EFI_RESET_TYPE reset_type;
static unsigned stall_at_hvc;

static BOOLEAN handoff_null;   /* the HOB is missing or was refused */
CONST OPENBOOT_UEFI_HANDOFF *EFIAPI OpenBootHandoffGet(VOID) { return handoff_null ? NULL : &handoff; }
VOID EFIAPI CpuDeadLoop(VOID) { dead_loops++; }
CONST VOID *EFIAPI OpenBootHandoffFindExtension(IN CONST OPENBOOT_UEFI_HANDOFF *Handoff, IN UINT32 Type)
{
    return (Type == OPENBOOT_EXT_BOOTPOLICY && policy_present) ? &policy : NULL;
}
VOID ArmCallHvc(IN OUT ARM_HVC_ARGS *Args)
{
    hvc_calls++;
    hvc_fid = Args->Arg0;
    hvc_code = Args->Arg1;
    stall_at_hvc = stall_calls;
}
static VOID EFIAPI reset_system(IN EFI_RESET_TYPE ResetType, IN EFI_STATUS ResetStatus, IN UINTN DataSize, IN VOID *ResetData OPTIONAL)
{
    reset_calls++;
    reset_type = ResetType;
    reset_status = ResetStatus;
}

#include "../OpenBootPkg/Library/OpenBootBootManagerLib/OpenBootBootManagerLib.c"

static void reset(unsigned SuccessOnCall)
{
    static EFI_BOOT_SERVICES services;

    memset(&services, 0, sizeof(services));
    services.LocateHandleBuffer = locate_handle_buffer;
    services.HandleProtocol = handle_protocol;
    services.Stall = stall;
    static EFI_RUNTIME_SERVICES runtime;

    runtime.ResetSystem = reset_system;
    gRT = &runtime;
    gBS = &services;
    policy_present = FALSE;
    handoff_null = FALSE;
    dead_loops = rec_n = 0;
    memset(&policy, 0, sizeof(policy));
    hvc_calls = reset_calls = 0;
    memset(&fs, 0, sizeof(fs));
    memset(&root, 0, sizeof(root));
    memset(&loader, 0, sizeof(loader));
    fs.OpenVolume = open_volume;
    root.Open = root_open;
    root.Close = file_close;
    loader.Close = file_close;
    locate_calls = stall_calls = refresh_calls = add_calls = 0;
    boot_calls = menu_boots = booted_at_stall = 0;
    store_n = delete_calls = generic_boots = 0;
    next_option_number = 1;
    refresh_makes_generic = delete_ignored = FALSE;
    memset(store, 0, sizeof(store));
    always_locate = menu_available = FALSE;
    mRegisteredCount = 0;
    mRegistrationOverflow = FALSE;
    mLoaderRan = FALSE;
    volume_on_call = SuccessOnCall;
    memset(volumes, 0, sizeof(volumes));
    memset(media, 0, sizeof(media));
    memset(block_io, 0, sizeof(block_io));
    memset(added_path, 0, sizeof(added_path));
    memset(added_position, 0, sizeof(added_position));
    test_win_first = test_win_last = 0;
    end_path.Type = END_DEVICE_PATH_TYPE;
    end_path.SubType = END_ENTIRE_DEVICE_PATH_SUBTYPE;
    end_path.Length[0] = sizeof(end_path);
    for (unsigned i = 0; i < MAX_VOLUMES; i++) {
        file_path[i].Type = (UINT8)(0x10 + i);
        file_path[i].SubType = 0x20;
        file_path[i].Length[0] = sizeof(EFI_DEVICE_PATH_PROTOCOL);
        file_path[i].Length[1] = 0;
        generic_path[i].Type = (UINT8)(0x30 + i);
        generic_path[i].SubType = 0x20;
        generic_path[i].Length[0] = sizeof(EFI_DEVICE_PATH_PROTOCOL);
        generic_path[i].Length[1] = 0;
    }
    memset(vol_attempts, 0, sizeof(vol_attempts));
    churn = FALSE;
    churn_next = 0;
    boot_hook = NULL;
    volume_count = 1;
    volumes[0].removable = TRUE;   /* the existing retry tests offer one USB stick */
    cur = &volumes[0];
}

static void volume_finish(unsigned i)
{
    media[i].RemovableMedia = volumes[i].removable;
    block_io[i].Media = &media[i];
    if (volumes[i].has_hd) {
        HD_PATH *p = &hd_path[i];

        memset(p, 0, sizeof(*p));
        p->hd.Header.Type = MEDIA_DEVICE_PATH;
        p->hd.Header.SubType = MEDIA_HARDDRIVE_DP;
        p->hd.Header.Length[0] = sizeof(p->hd);
        memcpy(p->hd.Signature, &volumes[i].part_guid, 16);
        p->hd.PartitionStart = volumes[i].part_start;
        p->hd.PartitionSize = volumes[i].part_size;
        p->hd.SignatureType = SIGNATURE_TYPE_GUID;
        p->end = end_path;
        if (volumes[i].lead_type) {
            LEAD_HD_PATH *l = &lead_path[i];

            memset(l, 0, sizeof(*l));
            l->lead.Header.Type = volumes[i].lead_type;
            l->lead.Header.SubType = volumes[i].lead_subtype;
            l->lead.Header.Length[0] = sizeof(l->lead);
            l->hd = p->hd;
            l->end = end_path;
        }
    }
}

/*
 * BdsEntry.c's real order after PlatformBootManagerAfterConsole returns (the review of 2026-11-12, B1). In the firmware AfterConsole and the dead
 * loop / reset it ends in never come back; in this host model they do, so "AfterConsole did not return" is "it called CpuDeadLoop".
 *   1. BootNext (the variable was cached before the platform hooks) and Key#### hotkeys,
 *   2. every active Boot#### option of category BOOT in BootOrder (BootBootOptions, :375-435),
 *   3. PlatformRecovery#### options (:1129-1134), or with PcdPlatformRecoverySupport FALSE the default file path (:1135-1140): both start
 *      \EFI\BOOT\BOOTAA64.EFI over every SimpleFileSystem handle, removable media first, then fixed disks (BmBoot.c),
 *   4. PlatformBootManagerUnableToBoot, then CpuDeadLoop.
 */
static BOOLEAN pcd_recovery_support = TRUE;
static BOOLEAN bootnext_set;
static unsigned bootnext_number, recovery_started, bds_continued;
static int recovery_volume;

static void bds_start_removable_default(void)
{
    unsigned i, pass;

    for (pass = 0; pass < 2; pass++)
        for (i = 0; i < volume_count && i < MAX_VOLUMES; i++)
            if (volumes[i].appears <= stall_calls && volumes[i].removable == (pass == 0) && !volumes[i].noloader && !volumes[i].bootfails &&
                !recovery_started) {
                recovery_started = 1;
                recovery_volume = (int)i;
            }
}

static void bds_run(void)
{
    unsigned i, before;

    recovery_started = bds_continued = 0;
    recovery_volume = -1;
    rec_n = 1;
    before = dead_loops;
    PlatformBootManagerAfterConsole();
    if (dead_loops != before) {
        /* the hook parked or reset the machine: BDS never saw control again */
        assert(recovery_started == 0 && generic_boots == 0);
        return;
    }
    bds_continued = 1;
    if (bootnext_set)
        for (i = 0; i < store_n; i++)
            if (store[i].OptionNumber == bootnext_number)
                EfiBootManagerBoot(&store[i]);
    for (i = 0; i < store_n; i++) {
        EFI_BOOT_MANAGER_LOAD_OPTION o = store[i];

        if ((o.Attributes & LOAD_OPTION_ACTIVE) && (o.Attributes & LOAD_OPTION_CATEGORY) == LOAD_OPTION_CATEGORY_BOOT)
            EfiBootManagerBoot(&o);
    }
    if (pcd_recovery_support) {
        if (rec_n)
            bds_start_removable_default();
    } else
        bds_start_removable_default();
    PlatformBootManagerUnableToBoot();
    CpuDeadLoop();
    /* the firmware never gets here with a volume started by the fallbacks */
    assert(recovery_started == 0 && "BDS ran PlatformRecovery / the default file path and started a loader the boot policy did not name");
    assert(generic_boots == 0);
}

static const EFI_GUID guid_a = { 0x11111111, 0x1111, 0x1111, { 1, 1, 1, 1, 1, 1, 1, 1 } };
static const EFI_GUID guid_b = { 0x22222222, 0x2222, 0x2222, { 2, 2, 2, 2, 2, 2, 2, 2 } };
static const EFI_GUID guid_zero;

#define WIN_FIRST 1000
#define WIN_LAST 2000

static void boot_rank_stick_only(void)
{
    /* no internal candidate: the stick with install markers is first, a bare removable volume after it */
    assert(OpenBootWindowsBootRank(TRUE, TRUE, FALSE, FALSE, 0, 0, 0, 0, NULL, OPENBOOT_BOOT_TARGET_AUTO, &guid_zero) == 1);
    assert(OpenBootWindowsBootRank(TRUE, FALSE, TRUE, FALSE, 0, 0, 0, 0, NULL, OPENBOOT_BOOT_TARGET_AUTO, &guid_zero) == 1);
    assert(OpenBootWindowsBootRank(TRUE, TRUE, TRUE, FALSE, 0, 0, WIN_FIRST, WIN_LAST, &guid_a, OPENBOOT_BOOT_TARGET_AUTO, &guid_zero) == 1);
    assert(OpenBootWindowsBootRank(TRUE, FALSE, FALSE, FALSE, 0, 0, 0, 0, NULL, OPENBOOT_BOOT_TARGET_AUTO, &guid_zero) == 2);
}

static void boot_rank_internal_esp_inside_window_first(void)
{
    /* the window ends are inside; media markers do not matter on a fixed disk */
    assert(OpenBootWindowsBootRank(FALSE, FALSE, FALSE, TRUE, 1100, 1999, WIN_FIRST, WIN_LAST, &guid_b, OPENBOOT_BOOT_TARGET_AUTO, &guid_zero) == 0);
    assert(OpenBootWindowsBootRank(FALSE, TRUE, TRUE, TRUE, WIN_FIRST, WIN_LAST, WIN_FIRST, WIN_LAST, &guid_b, OPENBOOT_BOOT_TARGET_AUTO, &guid_zero) == 0);
}

static void boot_rank_esp_outside_window_never(void)
{
    assert(OpenBootWindowsBootRank(FALSE, FALSE, FALSE, TRUE, 10, 500, WIN_FIRST, WIN_LAST, &guid_b, OPENBOOT_BOOT_TARGET_AUTO, &guid_zero) == MAX_UINT32);
    assert(OpenBootWindowsBootRank(FALSE, FALSE, FALSE, TRUE, 3000, 4000, WIN_FIRST, WIN_LAST, &guid_b, OPENBOOT_BOOT_TARGET_AUTO, &guid_zero) == MAX_UINT32);
    /* straddling either end, and a volume that has no HARDDRIVE node (first > last) */
    assert(OpenBootWindowsBootRank(FALSE, FALSE, FALSE, TRUE, 900, 1500, WIN_FIRST, WIN_LAST, &guid_b, OPENBOOT_BOOT_TARGET_AUTO, &guid_zero) == MAX_UINT32);
    assert(OpenBootWindowsBootRank(FALSE, FALSE, FALSE, TRUE, 1500, 2001, WIN_FIRST, WIN_LAST, &guid_b, OPENBOOT_BOOT_TARGET_AUTO, &guid_zero) == MAX_UINT32);
    assert(OpenBootWindowsBootRank(FALSE, FALSE, FALSE, TRUE, 1, 0, WIN_FIRST, WIN_LAST, NULL, OPENBOOT_BOOT_TARGET_AUTO, &guid_zero) == MAX_UINT32);
    /* with a window configured the ESP GUID does not offer a volume outside it */
    assert(OpenBootWindowsBootRank(FALSE, FALSE, FALSE, TRUE, 10, 500, WIN_FIRST, WIN_LAST, &guid_a, OPENBOOT_BOOT_TARGET_AUTO, &guid_zero) == MAX_UINT32);
}

static void boot_rank_internal_non_esp_never(void)
{
    assert(OpenBootWindowsBootRank(FALSE, FALSE, TRUE, FALSE, 1100, 1999, WIN_FIRST, WIN_LAST, &guid_b, OPENBOOT_BOOT_TARGET_AUTO, &guid_zero) == MAX_UINT32);
}

static void boot_rank_no_window_offers_no_internal_volume(void)
{
    /* with no window published (WinLast == 0) no internal volume is offered, whatever its GPT GUID or type: nothing about the disk is configured in the firmware */
    assert(OpenBootWindowsBootRank(FALSE, FALSE, FALSE, FALSE, 0, 0, 0, 0, &guid_a, OPENBOOT_BOOT_TARGET_AUTO, &guid_a) == MAX_UINT32);
    assert(OpenBootWindowsBootRank(FALSE, TRUE, TRUE, TRUE, 1100, 1999, 0, 0, &guid_a, OPENBOOT_BOOT_TARGET_AUTO, &guid_zero) == MAX_UINT32);
    assert(OpenBootWindowsBootRank(FALSE, FALSE, FALSE, FALSE, 0, 0, 0, 0, &guid_zero, OPENBOOT_BOOT_TARGET_AUTO, &guid_zero) == MAX_UINT32);
    assert(OpenBootWindowsBootRank(FALSE, FALSE, FALSE, FALSE, 0, 0, 0, 0, NULL, OPENBOOT_BOOT_TARGET_AUTO, &guid_zero) == MAX_UINT32);
}

static void boot_rank_internal_only_window_esp(void)
{
    /* INTERNAL starts the ESP inside the window whose GPT GUID is the record's (the window's ESP, found by the firmware): never an ESP outside the window, even with that
     * GUID, never another ESP inside it, never a stick */
    assert(OpenBootWindowsBootRank(FALSE, FALSE, FALSE, TRUE, 1100, 1999, WIN_FIRST, WIN_LAST, &guid_a, OPENBOOT_BOOT_TARGET_INTERNAL, &guid_a) == 0);
    assert(OpenBootWindowsBootRank(FALSE, FALSE, FALSE, TRUE, 10, 500, WIN_FIRST, WIN_LAST, &guid_a, OPENBOOT_BOOT_TARGET_INTERNAL, &guid_a) == MAX_UINT32);
    assert(OpenBootWindowsBootRank(FALSE, FALSE, FALSE, TRUE, 1100, 1999, WIN_FIRST, WIN_LAST, &guid_b, OPENBOOT_BOOT_TARGET_INTERNAL, &guid_a) == MAX_UINT32);
    assert(OpenBootWindowsBootRank(FALSE, FALSE, FALSE, TRUE, 10, 500, 0, 0, &guid_a, OPENBOOT_BOOT_TARGET_INTERNAL, &guid_a) == MAX_UINT32); /* no window published */
    assert(OpenBootWindowsBootRank(FALSE, FALSE, FALSE, TRUE, 1100, 1999, WIN_FIRST, WIN_LAST, &guid_a, OPENBOOT_BOOT_TARGET_INTERNAL, &guid_zero) == MAX_UINT32); /* no ESP named */
}

static void boot_order_internal_inside_window_before_stick(void)
{
    reset(1);
    volume_count = 2;
    volumes[0].removable = TRUE;       /* handle 1: install stick */
    volumes[0].obmedia = TRUE;
    volumes[1].removable = FALSE;      /* handle 2: internal ESP inside the window */
    volumes[1].has_hd = TRUE;
    volumes[1].esp = TRUE;
    volumes[1].part_start = 1100;
    volumes[1].part_size = 900;
    test_win_first = WIN_FIRST;
    test_win_last = WIN_LAST;
    policy_present = TRUE;             /* AUTO is the target that offers the internal disk with the stick; no record offers only the stick */
    policy.Target = OPENBOOT_BOOT_TARGET_AUTO;
    volume_finish(0);
    volume_finish(1);
    RegisterWindowsBootOptions(5);
    assert(add_calls == 2);
    assert(added_path[0] == &file_path[1] && added_position[0] == 0);   /* internal first */
    assert(added_path[1] == &file_path[0] && added_position[1] == 1);   /* then the stick */
}

static void unable_to_boot_late_stick_is_booted_in_its_round(void)
{
    /* no file system at all, the stick shows up after three one-second waits: booted in round 4 */
    reset(0);
    always_locate = TRUE;
    volumes[0].appears = 3;
    volume_finish(0);
    PlatformBootManagerUnableToBoot();
    assert(stall_calls == 3 && refresh_calls == 4);
    assert(add_calls == 1 && boot_calls == 1 && booted_at_stall == 3);
    assert(menu_boots == 0 && dead_loops == 1);   /* the loader exited cleanly: nothing else starts after it */
}

static void unable_to_boot_boots_at_once_with_no_wait(void)
{
    reset(0);
    always_locate = TRUE;
    volume_finish(0);
    PlatformBootManagerUnableToBoot();
    assert(stall_calls == 0 && boot_calls == 1);
}

static void unable_to_boot_waits_when_the_file_systems_hold_no_loader(void)
{
    /* the internal ESP (empty FAT32) and nothing else; the stick never comes: 60 rounds, then the boot manager menu */
    reset(0);
    always_locate = TRUE;
    menu_available = TRUE;
    volume_count = 1;
    volumes[0].removable = FALSE;
    volumes[0].noloader = TRUE;
    volume_finish(0);
    PlatformBootManagerUnableToBoot();
    assert(stall_calls == 60 && refresh_calls == 60);
    assert(add_calls == 0 && boot_calls == 0);
    assert(menu_boots == 1);

    /* no menu: it just returns (BDS dead-loops as before) */
    menu_available = FALSE;
    stall_calls = menu_boots = 0;
    PlatformBootManagerUnableToBoot();
    assert(stall_calls == 60 && menu_boots == 0);
}

static void unable_to_boot_registers_a_volume_once(void)
{
    /* a loader that fails to start stays in the boot order once, however many rounds retry it */
    reset(0);
    always_locate = TRUE;
    volumes[0].bootfails = TRUE;
    volume_finish(0);
    PlatformBootManagerUnableToBoot();
    assert(add_calls == 1 && boot_calls == 60);   /* UnableToBoot alone registers in round 1 */
}


static void boot_rank_policy_targets(void)
{
    /* INTERNAL: only the in-window ESP whose GUID is the policy's */
    assert(OpenBootWindowsBootRank(FALSE, FALSE, FALSE, TRUE, 1100, 1999, WIN_FIRST, WIN_LAST, &guid_a, OPENBOOT_BOOT_TARGET_INTERNAL, &guid_a) == 0);
    assert(OpenBootWindowsBootRank(FALSE, FALSE, FALSE, TRUE, 1100, 1999, WIN_FIRST, WIN_LAST, &guid_b, OPENBOOT_BOOT_TARGET_INTERNAL, &guid_a) == MAX_UINT32);
    assert(OpenBootWindowsBootRank(TRUE, TRUE, TRUE, FALSE, 0, 0, WIN_FIRST, WIN_LAST, NULL, OPENBOOT_BOOT_TARGET_INTERNAL, &guid_a) == MAX_UINT32);
    /* REMOVABLE: removable media as today, no internal volume; a policy GUID names the one stick (a default that is a stick), none names any */
    assert(OpenBootWindowsBootRank(TRUE, FALSE, TRUE, FALSE, 0, 0, WIN_FIRST, WIN_LAST, NULL, OPENBOOT_BOOT_TARGET_REMOVABLE, &guid_zero) == 1);
    assert(OpenBootWindowsBootRank(TRUE, FALSE, TRUE, FALSE, 0, 0, WIN_FIRST, WIN_LAST, &guid_b, OPENBOOT_BOOT_TARGET_REMOVABLE, &guid_zero) == 1);
    assert(OpenBootWindowsBootRank(TRUE, FALSE, TRUE, FALSE, 0, 0, WIN_FIRST, WIN_LAST, &guid_b, OPENBOOT_BOOT_TARGET_REMOVABLE, &guid_b) == 1);
    assert(OpenBootWindowsBootRank(TRUE, TRUE, TRUE, FALSE, 0, 0, WIN_FIRST, WIN_LAST, &guid_a, OPENBOOT_BOOT_TARGET_REMOVABLE, &guid_b) == MAX_UINT32);
    assert(OpenBootWindowsBootRank(TRUE, FALSE, TRUE, FALSE, 0, 0, WIN_FIRST, WIN_LAST, NULL, OPENBOOT_BOOT_TARGET_REMOVABLE, &guid_b) == MAX_UINT32);
    assert(OpenBootWindowsBootRank(TRUE, FALSE, TRUE, FALSE, 0, 0, WIN_FIRST, WIN_LAST, &guid_a, OPENBOOT_BOOT_TARGET_AUTO, &guid_b) == 1);   /* only REMOVABLE names a stick */
    assert(OpenBootWindowsBootRank(FALSE, FALSE, FALSE, TRUE, 1100, 1999, WIN_FIRST, WIN_LAST, &guid_a, OPENBOOT_BOOT_TARGET_REMOVABLE, &guid_a) == MAX_UINT32);
    /* AUTO with a policy GUID: the match first, another in-window ESP after the removable media */
    assert(OpenBootWindowsBootRank(FALSE, FALSE, FALSE, TRUE, 1100, 1999, WIN_FIRST, WIN_LAST, &guid_a, OPENBOOT_BOOT_TARGET_AUTO, &guid_a) == 0);
    assert(OpenBootWindowsBootRank(FALSE, FALSE, FALSE, TRUE, 1100, 1999, WIN_FIRST, WIN_LAST, &guid_b, OPENBOOT_BOOT_TARGET_AUTO, &guid_a) == 3);
    assert(OpenBootWindowsBootRank(TRUE, FALSE, FALSE, FALSE, 0, 0, WIN_FIRST, WIN_LAST, NULL, OPENBOOT_BOOT_TARGET_AUTO, &guid_a) == 2);
}

static void boot_order_internal_policy_offers_only_the_named_esp(void)
{
    reset(1);
    volume_count = 3;
    volumes[0].removable = TRUE;       /* install stick */
    volumes[0].obmedia = TRUE;
    volumes[1].has_hd = TRUE;          /* second ESP in the window, other GUID */
    volumes[1].esp = TRUE;
    volumes[1].part_start = 1100;
    volumes[1].part_size = 400;
    volumes[1].part_guid = guid_b;
    volumes[2].has_hd = TRUE;          /* the ESP the policy names */
    volumes[2].esp = TRUE;
    volumes[2].part_start = 1600;
    volumes[2].part_size = 300;
    volumes[2].part_guid = guid_a;
    test_win_first = WIN_FIRST;
    test_win_last = WIN_LAST;
    policy_present = TRUE;
    policy.Target = OPENBOOT_BOOT_TARGET_INTERNAL;
    policy.EspGuid = guid_a;
    volume_finish(0);
    volume_finish(1);
    volume_finish(2);
    RegisterWindowsBootOptions(5);
    assert(add_calls == 1 && added_path[0] == &file_path[2]);
}

/* any OS the record names. A named volume starts the record's loader path, else bootmgfw.efi, else \EFI\BOOT\BOOTAA64.EFI; a volume it
 * does not name offers bootmgfw.efi only; a named volume that is missing starts nothing. */
static const CHAR16 *Bootaa64 = L"\\EFI\\BOOT\\BOOTAA64.EFI";
static const CHAR16 *Grub = L"\\EFI\\debian\\grubaa64.efi";

static void loader_volume(unsigned i, const EFI_GUID *guid, BOOLEAN removable, BOOLEAN with_windows, const CHAR16 *extra)
{
    volumes[i].has_hd = TRUE;
    volumes[i].esp = TRUE;
    volumes[i].removable = removable;
    volumes[i].part_start = 1100 + 100 * i;
    volumes[i].part_size = 50;
    volumes[i].part_guid = *guid;
    volumes[i].noloader = !with_windows;
    volumes[i].extra = extra;
    volume_finish(i);
}

static void named_policy(UINT32 target, const EFI_GUID *guid, const char *path)
{
    policy_present = TRUE;
    policy.Target = target;
    policy.EspGuid = *guid;
    if (path) {
        policy.Flags = OPENBOOT_BOOTPOLICY_F_LOADER;
        strcpy((char *)policy.LoaderPath, path);
    }
}

static void loader_candidates_of_a_named_and_an_unnamed_volume(void)
{
    CHAR16 c[LOADER_CANDIDATES][OPENBOOT_LOADER_PATH_MAX];
    OPENBOOT_BOOTPOLICY_EXTENSION p = {0};

    assert(OpenBootLoaderCandidates(FALSE, NULL, c) == 1 && ucs2_eq(c[0], L"\\EFI\\Microsoft\\Boot\\bootmgfw.efi"));
    p.Flags = OPENBOOT_BOOTPOLICY_F_LOADER;
    strcpy((char *)p.LoaderPath, "\\EFI\\debian\\grubaa64.efi");
    assert(OpenBootLoaderCandidates(FALSE, &p, c) == 1);   /* a volume the record does not name ignores the path */
    assert(OpenBootLoaderCandidates(TRUE, &p, c) == 3 && ucs2_eq(c[0], Grub) && ucs2_eq(c[1], L"\\EFI\\Microsoft\\Boot\\bootmgfw.efi") &&
           ucs2_eq(c[2], Bootaa64));
    p.Flags = 0;
    assert(OpenBootLoaderCandidates(TRUE, &p, c) == 2 && ucs2_eq(c[1], Bootaa64));
}

static void loader_path_validator(void)
{
    assert(OpenBootLoaderPathValid((const unsigned char *)"\\EFI\\BOOT\\BOOTAA64.EFI", 22));
    assert(OpenBootLoaderPathValid((const unsigned char *)"\\a.efi", 6));
    assert(!OpenBootLoaderPathValid((const unsigned char *)"EFI\\a.efi", 9));            /* no leading backslash */
    assert(!OpenBootLoaderPathValid((const unsigned char *)"\\EFI/BOOT\\a.efi", 15));    /* a slash */
    assert(!OpenBootLoaderPathValid((const unsigned char *)"\\EFI\\..\\a.efi", 12));    /* .. */
    assert(!OpenBootLoaderPathValid((const unsigned char *)"\\EFI\\\\a.efi", 11));     /* an empty component */
    assert(!OpenBootLoaderPathValid((const unsigned char *)"\\EFI\\a.exe", 10));         /* not .efi */
    assert(!OpenBootLoaderPathValid((const unsigned char *)"\\EFI\\.efi", 9));          /* nothing before .efi */
    assert(!OpenBootLoaderPathValid((const unsigned char *)"\\EFI\\a b\\\x01.efi", 12));  /* a control character */
    assert(!OpenBootLoaderPathValid((const unsigned char *)"\\EFI\\a:b.efi", 11));       /* a colon */
    {
        unsigned char longp[130];

        /* one limit: OPENBOOT_LOADER_PATH_CHARS (86) characters, the same number obnvram and ob_settings use */
        assert(OPENBOOT_LOADER_PATH_CHARS == 86 && OPENBOOT_LOADER_PATH_CHARS < OPENBOOT_LOADER_PATH_MAX);
        memset(longp, 'a', sizeof(longp));
        longp[0] = '\\';
        memcpy(longp + OPENBOOT_LOADER_PATH_CHARS - 4, ".efi", 4);
        assert(OpenBootLoaderPathValid(longp, OPENBOOT_LOADER_PATH_CHARS));
        memcpy(longp + OPENBOOT_LOADER_PATH_CHARS - 3, ".efi", 4);
        assert(!OpenBootLoaderPathValid(longp, OPENBOOT_LOADER_PATH_CHARS + 1));   /* one too long */
    }
}

static void invalid_record_path_names_nothing(void)
{
    CHAR16 c[LOADER_CANDIDATES][OPENBOOT_LOADER_PATH_MAX];
    OPENBOOT_BOOTPOLICY_EXTENSION p = {0};

    p.Flags = OPENBOOT_BOOTPOLICY_F_LOADER;
    strcpy((char *)p.LoaderPath, "\\EFI\\..\\x.efi");
    assert(OpenBootLoaderCandidates(TRUE, &p, c) == 0);
    strcpy((char *)p.LoaderPath, "\\EFI\\x.exe");
    assert(OpenBootLoaderCandidates(TRUE, &p, c) == 0);
    memset(p.LoaderPath, 'a', sizeof(p.LoaderPath));   /* no terminator */
    assert(OpenBootLoaderCandidates(TRUE, &p, c) == 0);
    p.Flags = 0;
    assert(OpenBootLoaderCandidates(TRUE, &p, c) == 2);
}

static void named_internal_esp_with_a_non_windows_loader_starts_it(void)
{
    reset(1);
    volume_count = 1;
    test_win_first = WIN_FIRST;
    test_win_last = WIN_LAST;
    named_policy(OPENBOOT_BOOT_TARGET_INTERNAL, &guid_a, "\\EFI\\debian\\grubaa64.efi");
    loader_volume(0, &guid_a, FALSE, FALSE, Grub);
    RegisterWindowsBootOptions(1);
    assert(add_calls == 1 && ucs2_eq(file_name[0], Grub));
    assert(ucs2_eq(file_desc[0], Grub));   /* labelled with the path, not an OS name */
}

static void named_esp_without_a_path_falls_to_bootmgfw_then_the_removable_default(void)
{
    reset(1);
    volume_count = 1;
    test_win_first = WIN_FIRST;
    test_win_last = WIN_LAST;
    named_policy(OPENBOOT_BOOT_TARGET_INTERNAL, &guid_a, NULL);
    loader_volume(0, &guid_a, FALSE, TRUE, Bootaa64);
    RegisterWindowsBootOptions(1);
    assert(add_calls == 1 && ucs2_eq(file_name[0], L"\\EFI\\Microsoft\\Boot\\bootmgfw.efi") && ucs2_eq(file_desc[0], L"Windows Boot Manager"));
    reset(1);
    volume_count = 1;
    test_win_first = WIN_FIRST;
    test_win_last = WIN_LAST;
    named_policy(OPENBOOT_BOOT_TARGET_INTERNAL, &guid_a, NULL);
    loader_volume(0, &guid_a, FALSE, FALSE, Bootaa64);
    RegisterWindowsBootOptions(1);
    assert(add_calls == 1 && ucs2_eq(file_name[0], Bootaa64) && ucs2_eq(file_desc[0], Bootaa64));
}

static void named_path_that_is_not_on_the_volume_falls_back(void)
{
    reset(1);
    volume_count = 1;
    test_win_first = WIN_FIRST;
    test_win_last = WIN_LAST;
    named_policy(OPENBOOT_BOOT_TARGET_INTERNAL, &guid_a, "\\EFI\\debian\\grubaa64.efi");
    loader_volume(0, &guid_a, FALSE, FALSE, Bootaa64);
    RegisterWindowsBootOptions(1);
    assert(add_calls == 1 && ucs2_eq(file_name[0], Bootaa64));
}

static void named_removable_esp_with_another_os_loader_starts_it_and_no_other_stick(void)
{
    reset(1);
    volume_count = 2;
    named_policy(OPENBOOT_BOOT_TARGET_REMOVABLE, &guid_a, "\\EFI\\debian\\grubaa64.efi");
    loader_volume(0, &guid_b, TRUE, TRUE, Bootaa64);   /* another stick: an install stick, not named */
    loader_volume(1, &guid_a, TRUE, FALSE, Grub);
    RegisterWindowsBootOptions(1);
    assert(add_calls == 1 && added_path[0] == &file_path[1] && ucs2_eq(file_name[1], Grub));
}

/* A USB SSD bridge reports RMB=0 (RemovableMedia FALSE) but sits behind a USB node: it counts as removable, so the REMOVABLE target offers it.
 * A fixed disk with no USB node, or with another messaging node, or with a node of another type whose subtype equals a USB one, does not. */
static void usb_volume(unsigned i, const EFI_GUID *guid, UINT8 lead_type, UINT8 lead_subtype)
{
    loader_volume(i, guid, FALSE, TRUE, NULL);   /* RemovableMedia FALSE */
    volumes[i].lead_type = lead_type;
    volumes[i].lead_subtype = lead_subtype;
    volume_finish(i);
}

static void usb_ssd_with_rmb_zero_counts_as_removable(void)
{
    static const UINT8 usb_subtypes[] = { MSG_USB_DP, MSG_USB_CLASS_DP, MSG_USB_WWID_DP };
    unsigned k;

    for (k = 0; k < sizeof(usb_subtypes); k++) {
        /* the named stick: target REMOVABLE with the ESP GUID of the SSD */
        reset(1);
        volume_count = 1;
        named_policy(OPENBOOT_BOOT_TARGET_REMOVABLE, &guid_a, NULL);
        usb_volume(0, &guid_a, MESSAGING_DEVICE_PATH, usb_subtypes[k]);
        assert(media[0].RemovableMedia == FALSE && VolumeRemovable((EFI_HANDLE)(UINTN)1));
        RegisterWindowsBootOptions(1);
        assert(add_calls == 1 && added_path[0] == &file_path[0] && ucs2_eq(file_desc[0], L"Windows Boot Manager"));
    }
    /* no record (REMOVABLE is the default without one): the USB SSD is offered like a stick */
    reset(1);
    volume_count = 1;
    policy_present = FALSE;
    usb_volume(0, &guid_a, MESSAGING_DEVICE_PATH, MSG_USB_DP);
    RegisterWindowsBootOptions(1);
    assert(add_calls == 1 && added_path[0] == &file_path[0]);
    /* target INTERNAL: removable media, so a USB SSD is never the internal Windows */
    reset(0);
    volume_count = 1;
    test_win_first = WIN_FIRST;
    test_win_last = WIN_LAST;
    named_policy(OPENBOOT_BOOT_TARGET_INTERNAL, &guid_a, NULL);
    usb_volume(0, &guid_a, MESSAGING_DEVICE_PATH, MSG_USB_DP);
    RegisterWindowsBootOptions(1);
    assert(add_calls == 0);
    /* a named USB SSD does not let another USB SSD with a different GUID in */
    reset(1);
    volume_count = 2;
    named_policy(OPENBOOT_BOOT_TARGET_REMOVABLE, &guid_a, NULL);
    usb_volume(0, &guid_b, MESSAGING_DEVICE_PATH, MSG_USB_DP);
    usb_volume(1, &guid_a, MESSAGING_DEVICE_PATH, MSG_USB_DP);
    RegisterWindowsBootOptions(1);
    assert(add_calls == 1 && added_path[0] == &file_path[1]);
}

static void fixed_disk_without_a_usb_node_stays_fixed(void)
{
    /* no leading node: the internal ESP of the maintainer's disk (RMB=0, no USB) */
    reset(0);
    volume_count = 1;
    named_policy(OPENBOOT_BOOT_TARGET_REMOVABLE, &guid_a, NULL);
    usb_volume(0, &guid_a, 0, 0);
    assert(!VolumeRemovable((EFI_HANDLE)(UINTN)1));
    RegisterWindowsBootOptions(1);
    assert(add_calls == 0);
    /* a messaging node that is not USB (SATA, NVMe namespace) */
    reset(0);
    volume_count = 1;
    named_policy(OPENBOOT_BOOT_TARGET_REMOVABLE, &guid_a, NULL);
    usb_volume(0, &guid_a, MESSAGING_DEVICE_PATH, MSG_SATA_DP);
    assert(!VolumeRemovable((EFI_HANDLE)(UINTN)1));
    reset(0);
    volume_count = 1;
    named_policy(OPENBOOT_BOOT_TARGET_REMOVABLE, &guid_a, NULL);
    usb_volume(0, &guid_a, MESSAGING_DEVICE_PATH, MSG_NVME_NAMESPACE_DP);
    assert(!VolumeRemovable((EFI_HANDLE)(UINTN)1));
    /* the USB subtype under another node type is not a USB node */
    reset(0);
    volume_count = 1;
    named_policy(OPENBOOT_BOOT_TARGET_REMOVABLE, &guid_a, NULL);
    usb_volume(0, &guid_a, HARDWARE_DEVICE_PATH, MSG_USB_DP);
    assert(!VolumeRemovable((EFI_HANDLE)(UINTN)1));
    RegisterWindowsBootOptions(1);
    assert(add_calls == 0);
    /* a malformed leading node (length below the header) ends the walk with FALSE */
    reset(0);
    volume_count = 1;
    usb_volume(0, &guid_a, MESSAGING_DEVICE_PATH, MSG_USB_DP);
    lead_path[0].lead.Header.Length[0] = 2;
    assert(!VolumeRemovable((EFI_HANDLE)(UINTN)1));
    /* RemovableMedia TRUE stays removable with no USB node (a flash stick that reports RMB=1 in any bus) */
    reset(0);
    volume_count = 1;
    loader_volume(0, &guid_a, TRUE, TRUE, NULL);
    assert(VolumeRemovable((EFI_HANDLE)(UINTN)1));
}

static void unnamed_volume_never_starts_the_removable_default(void)
{
    reset(0);
    volume_count = 2;
    test_win_first = WIN_FIRST;
    test_win_last = WIN_LAST;
    named_policy(OPENBOOT_BOOT_TARGET_INTERNAL, &guid_a, NULL);
    loader_volume(0, &guid_b, FALSE, FALSE, Bootaa64);   /* in the window, not named, only BOOTAA64.EFI */
    loader_volume(1, &guid_b, TRUE, FALSE, Bootaa64);    /* a stick with only BOOTAA64.EFI, target INTERNAL */
    RegisterWindowsBootOptions(1);
    assert(add_calls == 0);
    reset(0);
    volume_count = 1;
    /* no record at all (a chainloaded developer boot): the stick is not named, BOOTAA64.EFI is not offered */
    policy_present = FALSE;
    loader_volume(0, &guid_b, TRUE, FALSE, Bootaa64);
    RegisterWindowsBootOptions(1);
    assert(add_calls == 0);
}

/* Hardware 2026-11-12: a stick that holds only \EFI\BOOT\BOOTAA64.EFI booted ONLY through PlatformRecovery. When OpenBoot names removable media
 * (target REMOVABLE, with or without a partition GUID) the firmware itself starts the loader on that removable volume. */
static void two_volumes(BOOLEAN internal, BOOLEAN stick, unsigned stick_appears);
static void removable_named_stick_with_only_bootaa64_is_started_by_the_firmware(void)
{
    /* no GUID, one stick, BOOTAA64.EFI only; the internal ESP holds Windows and its own BOOTAA64.EFI and must stay unstarted */
    reset(0);
    two_volumes(TRUE, FALSE, 0);
    volumes[1].noloader = TRUE;
    volumes[1].extra = Bootaa64;
    volumes[0].extra = Bootaa64;
    refresh_makes_generic = TRUE;
    policy_present = TRUE;
    policy.Target = OPENBOOT_BOOT_TARGET_REMOVABLE;
    volume_finish(0);
    volume_finish(1);
    bds_run();
    assert(add_calls == 1 && added_path[0] == &file_path[1] && ucs2_eq(file_name[1], Bootaa64));
    assert(boot_calls == 1 && recovery_started == 0 && dead_loops == 1);
    assert(hvc_calls == 1 && hvc_code == OPENBOOT_BOOT_FAIL_LOADER_RETURNED && reset_calls == 1);   /* R2: the loader exited, EL2 is told */

    /* the same stick, with the GUID it is named by: started; another GUID: not */
    reset(0);
    two_volumes(TRUE, FALSE, 0);
    volumes[1].noloader = TRUE;
    volumes[1].extra = Bootaa64;
    volumes[1].has_hd = TRUE;
    volumes[1].part_guid = guid_b;
    policy_present = TRUE;
    policy.Target = OPENBOOT_BOOT_TARGET_REMOVABLE;
    policy.EspGuid = guid_b;
    volume_finish(0);
    volume_finish(1);
    bds_run();
    assert(add_calls == 1 && boot_calls == 1 && added_path[0] == &file_path[1]);
    reset(0);
    two_volumes(TRUE, FALSE, 0);
    volumes[1].noloader = TRUE;
    volumes[1].extra = Bootaa64;
    volumes[1].has_hd = TRUE;
    volumes[1].part_guid = guid_b;
    policy_present = TRUE;
    policy.Target = OPENBOOT_BOOT_TARGET_REMOVABLE;
    policy.EspGuid = guid_a;           /* names another stick (not there) */
    volume_finish(0);
    volume_finish(1);
    bds_run();
    assert(add_calls == 0 && boot_calls == 0 && recovery_started == 0 && hvc_calls == 1 && reset_calls == 1);
}

static void same_stick_not_named_is_not_started(void)
{
    /* no record */
    reset(0);
    two_volumes(TRUE, FALSE, 0);
    volumes[1].noloader = TRUE;
    volumes[1].extra = Bootaa64;
    volume_finish(1);
    bds_run();
    assert(add_calls == 0 && boot_calls == 0 && recovery_started == 0 && dead_loops == 1);

    /* a record that names the internal ESP (INTERNAL) or the menu */
    reset(0);
    two_volumes(TRUE, FALSE, 0);
    volumes[1].noloader = TRUE;
    volumes[1].extra = Bootaa64;
    volume_finish(1);
    policy_present = TRUE;
    policy.Target = OPENBOOT_BOOT_TARGET_INTERNAL;
    policy.EspGuid = guid_a;
    bds_run();
    assert(add_calls == 1 && added_path[0] == &file_path[0] && boot_calls == 1);   /* the ESP, never the stick */
}

static void removable_named_but_absent_with_bootaa64_on_the_internal_esp_starts_nothing(void)
{
    reset(0);
    two_volumes(TRUE, FALSE, 0);
    volume_count = 1;
    volumes[0].extra = Bootaa64;       /* the internal ESP has \EFI\BOOT\BOOTAA64.EFI */
    volume_finish(0);
    refresh_makes_generic = TRUE;
    policy_present = TRUE;
    policy.Target = OPENBOOT_BOOT_TARGET_REMOVABLE;
    bds_run();
    assert(add_calls == 0 && boot_calls == 0 && recovery_started == 0);
    assert(hvc_calls == 1 && hvc_code == OPENBOOT_BOOT_FAIL_NOTHING_STARTED && reset_calls == 1);
}

/* The rule when no GUID is given and several removable volumes qualify: all of them are offered with the full candidate list, an install stick
 * (OBMEDIA or BCD) ranks before another one, ties in handle order; the first that starts wins; a fixed volume is never offered. */
static void several_removable_volumes_without_a_guid_rank_install_media_first(void)
{
    reset(0);
    volume_count = 3;
    always_locate = TRUE;
    volumes[0].removable = TRUE;       /* a plain stick, BOOTAA64.EFI only */
    volumes[0].noloader = TRUE;
    volumes[0].extra = Bootaa64;
    volumes[1].removable = TRUE;       /* the install stick */
    volumes[1].obmedia = TRUE;
    volumes[2].removable = FALSE;      /* an internal volume with BOOTAA64.EFI */
    volumes[2].noloader = TRUE;
    volumes[2].extra = Bootaa64;
    policy_present = TRUE;
    policy.Target = OPENBOOT_BOOT_TARGET_REMOVABLE;
    volume_finish(0);
    volume_finish(1);
    volume_finish(2);
    bds_run();
    assert(add_calls == 2 && added_path[0] == &file_path[1] && added_path[1] == &file_path[0]);
    assert(boot_calls == 1 && recovery_started == 0);   /* the install stick starts first and stays the only start */
}

static void named_esp_that_is_missing_starts_nothing_and_no_other_disk(void)
{
    reset(1);
    volume_count = 1;
    test_win_first = WIN_FIRST;
    test_win_last = WIN_LAST;
    named_policy(OPENBOOT_BOOT_TARGET_INTERNAL, &guid_a, "\\EFI\\debian\\grubaa64.efi");
    loader_volume(0, &guid_b, FALSE, TRUE, Bootaa64);   /* another ESP in the window with a Windows loader */
    RegisterWindowsBootOptions(1);
    assert(add_calls == 0);
}

static void unable_to_boot_rounds_by_target(void)
{
    assert(UnableToBootRounds(OPENBOOT_BOOT_TARGET_INTERNAL) == 10);
    assert(UnableToBootRounds(OPENBOOT_BOOT_TARGET_AUTO) == 60);
}

static void unable_to_boot_with_a_policy_resets_with_a_reason(void)
{
    /* the internal disk holds nothing bootable: 10 rounds, then hvc BOOT_FAIL with code 3 and a cold reset, no menu */
    reset(0);
    always_locate = TRUE;
    menu_available = TRUE;
    volumes[0].removable = FALSE;
    volumes[0].noloader = TRUE;
    volume_finish(0);
    policy_present = TRUE;
    policy.Target = OPENBOOT_BOOT_TARGET_INTERNAL;
    PlatformBootManagerUnableToBoot();
    assert(stall_calls == 10 && stall_at_hvc == 10);
    assert(hvc_calls == 1 && hvc_fid == 0xC6000004U && hvc_code == OPENBOOT_BOOT_FAIL_NOTHING_STARTED);
    assert(reset_calls == 1 && reset_type == EfiResetCold && reset_status == EFI_NOT_FOUND);
    assert(menu_boots == 0);

    /* any other target waits 60 rounds first */
    stall_calls = hvc_calls = reset_calls = 0;
    policy.Target = OPENBOOT_BOOT_TARGET_AUTO;
    PlatformBootManagerUnableToBoot();
    assert(stall_calls == 60 && hvc_calls == 1 && reset_calls == 1);
}

static void after_console_menu_target_registers_nothing_and_boots_the_menu(void)
{
    reset(1);
    menu_available = TRUE;
    volumes[0].removable = FALSE;
    volume_finish(0);
    policy_present = TRUE;
    policy.Target = OPENBOOT_BOOT_TARGET_MENU;
    PlatformBootManagerAfterConsole();
    assert(add_calls == 0 && menu_boots == 1);
    assert(hvc_calls == 0 && reset_calls == 1 && reset_status == EFI_SUCCESS && dead_loops == 1);   /* Esc: back to OpenBoot, no report */
}

static void unable_to_boot_menu_target_shows_the_menu_then_resets_without_a_report(void)
{
    reset(0);
    always_locate = TRUE;
    menu_available = TRUE;
    policy_present = TRUE;
    policy.Target = OPENBOOT_BOOT_TARGET_MENU;
    PlatformBootManagerUnableToBoot();
    assert(stall_calls == 0 && menu_boots == 1 && hvc_calls == 0 && reset_calls == 1 && reset_status == EFI_SUCCESS);
}


/*
 * Generic "UEFI ..." options and the no-record default. Volume 0 is the internal ESP (inside the vANS window, its GUID the policy's), volume 1 the
 * Windows Setup stick. Every scenario runs the firmware's own sequence: AfterConsole (refresh, purge, register) and then UnableToBoot (rounds
 * that refresh again and try every active option); `generic_boots` counts a generic option that EfiBootManagerBoot was asked to start.
 */
static void two_volumes(BOOLEAN internal, BOOLEAN stick, unsigned stick_appears)
{
    volume_count = 2;
    always_locate = TRUE;
    menu_available = TRUE;
    volumes[0].removable = FALSE;      /* internal ESP */
    volumes[0].has_hd = TRUE;
    volumes[0].esp = TRUE;
    volumes[0].part_start = 1100;
    volumes[0].part_size = 900;
    volumes[0].part_guid = guid_a;
    volumes[0].noloader = !internal;
    volumes[1].removable = TRUE;       /* stick */
    volumes[1].obmedia = TRUE;
    volumes[1].noloader = !stick;
    volumes[1].appears = stick_appears;
    test_win_first = WIN_FIRST;
    test_win_last = WIN_LAST;
    volume_finish(0);
    volume_finish(1);
}

static void run_firmware_sequence(void)
{
    bds_run();
}

static BOOLEAN store_has_generic(void)
{
    unsigned i;

    for (i = 0; i < store_n; i++)
        if (IsGenericOption(store[i].Description))
            return TRUE;
    return FALSE;
}

static void no_record_only_the_stick_is_offered(void)
{
    /* both volumes carry Windows, no boot-policy record, the refresh makes generic options for both: the stick boots, the internal ESP is never
     * registered and no generic option is tried */
    reset(0);
    two_volumes(TRUE, TRUE, 0);
    refresh_makes_generic = TRUE;
    bds_run();
    assert(add_calls == 1 && added_path[0] == &file_path[1]);
    assert(!store_has_generic());
    assert(boot_calls == 1 && generic_boots == 0 && booted_at_stall == 0 && recovery_started == 0 && !bds_continued);
    assert(!store_has_generic() && reset_calls == 0);
    assert(hvc_calls == 1 && hvc_code == OPENBOOT_BOOT_FAIL_NO_RECORD && dead_loops == 1);   /* a developer boot whose loader exited: EL2 is told, no reset loop */
}

static void no_record_stick_that_fails_to_start_never_falls_back_to_the_internal_disk(void)
{
    reset(0);
    two_volumes(TRUE, TRUE, 0);
    volumes[1].bootfails = TRUE;
    refresh_makes_generic = TRUE;
    run_firmware_sequence();
    assert(add_calls == 1 && boot_calls == 61 && generic_boots == 0);
    assert(menu_boots == 1);           /* then the menu, no reset (a developer boot: a reset would only repeat it) */
    assert(hvc_calls == 1 && hvc_code == OPENBOOT_BOOT_FAIL_NO_RECORD && reset_calls == 0 && dead_loops == 1);   /* EL2 is told before the dead loop */
    assert(recovery_started == 0 && !bds_continued);   /* B1: PlatformRecovery would have started the internal Windows here */
}

static void no_record_only_the_internal_esp_is_never_booted(void)
{
    /* the internal ESP holds Windows, the stick is absent: AfterConsole waits the 20 attempts, nothing is registered, UnableToBoot waits its
     * 60 rounds and ends in the menu; the generic option for the internal ESP that every refresh makes is deleted each time */
    reset(0);
    two_volumes(TRUE, FALSE, 0);
    volume_count = 1;
    refresh_makes_generic = TRUE;
    run_firmware_sequence();
    assert(add_calls == 0 && boot_calls == 0 && generic_boots == 0);
    assert(stall_calls == 19 + 60);
    assert(menu_boots == 1);
    assert(hvc_calls == 1 && hvc_code == OPENBOOT_BOOT_FAIL_NO_RECORD && reset_calls == 0 && dead_loops == 1);
    assert(recovery_started == 0 && !bds_continued);
    assert(!store_has_generic() && delete_calls >= 60);
}

static void no_record_stick_that_appears_late_is_found_while_only_the_internal_esp_exists(void)
{
    reset(0);
    two_volumes(TRUE, TRUE, 7);
    refresh_makes_generic = TRUE;
    bds_run();
    assert(add_calls == 1 && added_path[0] == &file_path[1]);
    assert(stall_calls == 7);
    assert(boot_calls == 1 && generic_boots == 0 && recovery_started == 0);
}

static void generic_option_from_an_earlier_boot_is_deleted_not_booted(void)
{
    /* the store already holds "UEFI Misc Device" for both volumes (no refresh makes them now) */
    reset(0);
    two_volumes(TRUE, TRUE, 0);
    seed_generic(0);
    seed_generic(1);
    assert(store_n == 2);
    PlatformBootManagerAfterConsole();
    assert(!store_has_generic() && delete_calls == 2);
    assert(store_n == 1 && store[0].FilePath == &file_path[1]);   /* only the registered stick option is left */
    assert(boot_calls == 1 && generic_boots == 0);   /* AfterConsole started it itself */

    /* and a generic option that appears after the purge (made by some other refresh) is not started by the unable-to-boot loop either */
    reset(0);
    two_volumes(TRUE, FALSE, 0);
    volumes[1].noloader = TRUE;
    volume_count = 1;
    PlatformBootManagerAfterConsole();
    seed_generic(0);
    PlatformBootManagerUnableToBoot();   /* its refresh purges it first */
    assert(generic_boots == 0 && boot_calls == 0);
}

static void generic_option_is_never_started_even_if_purge_misses_it(void)
{
    /* the loop's own filter: a generic option in the list at boot time is skipped */
    reset(0);
    always_locate = TRUE;
    menu_available = TRUE;
    volume_count = 1;
    volumes[0].removable = FALSE;
    volumes[0].noloader = TRUE;
    volume_finish(0);
    seed_generic(0);
    {
        EFI_BOOT_MANAGER_LOAD_OPTION *o = &store[0];
        assert(IsGenericOption(o->Description));
    }
    delete_ignored = TRUE;
    PlatformBootManagerUnableToBoot();
    assert(generic_boots == 0 && boot_calls == 0);
}

static void policy_internal_offers_exactly_the_named_esp(void)
{
    reset(0);
    two_volumes(TRUE, TRUE, 0);
    refresh_makes_generic = TRUE;
    policy_present = TRUE;
    policy.Target = OPENBOOT_BOOT_TARGET_INTERNAL;
    policy.EspGuid = guid_a;
    run_firmware_sequence();
    assert(add_calls == 1 && added_path[0] == &file_path[0]);   /* the ESP, not the stick */
    assert(boot_calls == 1 && generic_boots == 0 && !store_has_generic());
    assert(stall_calls == 0);          /* the internal disk is not late: no 20 s wait */
}

static void policy_internal_with_no_matching_esp_reports_and_resets_never_booting_generic(void)
{
    reset(0);
    two_volumes(TRUE, TRUE, 0);
    refresh_makes_generic = TRUE;
    policy_present = TRUE;
    policy.Target = OPENBOOT_BOOT_TARGET_INTERNAL;
    policy.EspGuid = guid_b;           /* names an ESP that is not there */
    run_firmware_sequence();
    assert(add_calls == 0 && boot_calls == 0 && generic_boots == 0);
    assert(hvc_calls == 1 && hvc_code == OPENBOOT_BOOT_FAIL_NOTHING_STARTED && reset_calls == 1 && stall_calls == 10);
}

static void policy_removable_offers_only_the_stick(void)
{
    reset(0);
    two_volumes(TRUE, TRUE, 0);
    refresh_makes_generic = TRUE;
    policy_present = TRUE;
    policy.Target = OPENBOOT_BOOT_TARGET_REMOVABLE;
    policy.EspGuid = guid_zero;        /* a development launch names no stick */
    run_firmware_sequence();
    assert(add_calls == 1 && added_path[0] == &file_path[1]);
    assert(boot_calls == 1 && generic_boots == 0 && !store_has_generic());
}

static void policy_removable_boots_the_stick_it_names_not_another(void)
{
    /* two sticks plugged in, the default is the second one: only it is registered and booted */
    reset(0);
    volume_count = 3;
    always_locate = TRUE;
    menu_available = TRUE;
    volumes[0].removable = TRUE;       /* a stick that comes first in handle order */
    volumes[0].obmedia = TRUE;
    volumes[0].has_hd = TRUE;
    volumes[0].part_guid = guid_a;
    volumes[1].removable = TRUE;       /* the one the default names */
    volumes[1].obmedia = TRUE;
    volumes[1].has_hd = TRUE;
    volumes[1].part_guid = guid_b;
    volumes[2].removable = TRUE;       /* a stick that cannot say its GUID */
    volumes[2].obmedia = TRUE;
    refresh_makes_generic = TRUE;
    policy_present = TRUE;
    policy.Target = OPENBOOT_BOOT_TARGET_REMOVABLE;
    policy.EspGuid = guid_b;
    volume_finish(0);
    volume_finish(1);
    volume_finish(2);
    run_firmware_sequence();
    assert(add_calls == 1 && added_path[0] == &file_path[1]);
    assert(boot_calls == 1 && generic_boots == 0 && !store_has_generic());
}

static void policy_removable_with_no_stick_never_falls_back_to_the_internal_disk(void)
{
    reset(0);
    two_volumes(TRUE, FALSE, 0);
    volume_count = 1;
    refresh_makes_generic = TRUE;
    policy_present = TRUE;
    policy.Target = OPENBOOT_BOOT_TARGET_REMOVABLE;
    run_firmware_sequence();
    assert(add_calls == 0 && boot_calls == 0 && generic_boots == 0);
    assert(hvc_calls == 1 && reset_calls == 1);   /* a record exists: the reason goes to EL2 */
}

static void policy_auto_offers_the_named_esp_then_the_stick(void)
{
    reset(0);
    two_volumes(TRUE, TRUE, 0);
    refresh_makes_generic = TRUE;
    policy_present = TRUE;
    policy.Target = OPENBOOT_BOOT_TARGET_AUTO;
    policy.EspGuid = guid_a;
    bds_run();
    assert(add_calls == 2 && added_path[0] == &file_path[0] && added_path[1] == &file_path[1]);
    assert(!store_has_generic());
    assert(generic_boots == 0 && boot_calls == 1);
}

static void policy_menu_registers_nothing_and_purges_the_generic_options(void)
{
    reset(0);
    two_volumes(TRUE, TRUE, 0);
    refresh_makes_generic = TRUE;
    policy_present = TRUE;
    policy.Target = OPENBOOT_BOOT_TARGET_MENU;
    run_firmware_sequence();
    assert(add_calls == 0 && boot_calls == 0 && generic_boots == 0 && !store_has_generic());
    assert(menu_boots == 1 && hvc_calls == 0 && reset_calls == 1 && !bds_continued);   /* the menu, Esc, a reset: BDS's recovery never runs */
}

static void no_record_and_a_removable_record_register_the_same_volumes(void)
{
    unsigned a, b;

    reset(0);
    two_volumes(TRUE, TRUE, 0);
    PlatformBootManagerAfterConsole();
    a = add_calls;
    assert(added_path[0] == &file_path[1]);
    reset(0);
    two_volumes(TRUE, TRUE, 0);
    policy_present = TRUE;
    policy.Target = OPENBOOT_BOOT_TARGET_REMOVABLE;
    PlatformBootManagerAfterConsole();
    b = add_calls;
    assert(a == 1 && b == 1 && added_path[0] == &file_path[1]);
}

/* An option that is "ours" by description but that this boot did not register (an earlier boot left it, or a tool wrote it). */
static void seed_stale(unsigned volume)
{
    EFI_BOOT_MANAGER_LOAD_OPTION o;

    memset(&o, 0, sizeof(o));
    o.Attributes = LOAD_OPTION_ACTIVE;
    o.Description = (CHAR16 *)L"Windows Boot Manager";
    o.FilePath = &file_path[volume];
    store_insert(store_n, &o);
}

/*
 * B1: after the last registered option fails (or none was registered) BDS runs PlatformRecovery, which starts \EFI\BOOT\BOOTAA64.EFI from the first
 * volume that has one, removable media first, then the internal disk. Each scenario runs the real BDS order (bds_run) and with
 * PcdPlatformRecoverySupport both ways: with it FALSE BdsEntry.c:1135-1140 starts the same file anyway.
 */
static void b1_scenarios(BOOLEAN recovery_pcd)
{
    pcd_recovery_support = recovery_pcd;

    /* 1. the default is a stick that is out: the internal disk's \EFI\BOOT\BOOTAA64.EFI must stay unstarted, EL2 is told */
    reset(0);
    two_volumes(TRUE, FALSE, 0);
    volume_count = 1;
    refresh_makes_generic = TRUE;
    policy_present = TRUE;
    policy.Target = OPENBOOT_BOOT_TARGET_REMOVABLE;
    policy.EspGuid = guid_b;
    bds_run();
    assert(recovery_started == 0 && !bds_continued && boot_calls == 0);
    assert(hvc_calls == 1 && hvc_code == OPENBOOT_BOOT_FAIL_NOTHING_STARTED && reset_calls == 1 && reset_type == EfiResetCold);

    /* 2. a chainloaded developer boot, no record, and no stick */
    reset(0);
    two_volumes(TRUE, FALSE, 0);
    volume_count = 1;
    refresh_makes_generic = TRUE;
    bds_run();
    assert(recovery_started == 0 && !bds_continued && boot_calls == 0 && dead_loops == 1);
    assert(hvc_calls == 1 && hvc_code == OPENBOOT_BOOT_FAIL_NO_RECORD && reset_calls == 0);   /* the menu returned: EL2 is told, nothing resets */

    /* 3. "Firmware menu": the maintainer presses Esc in the menu */
    reset(0);
    two_volumes(TRUE, TRUE, 0);
    refresh_makes_generic = TRUE;
    policy_present = TRUE;
    policy.Target = OPENBOOT_BOOT_TARGET_MENU;
    bds_run();
    assert(recovery_started == 0 && !bds_continued && boot_calls == 0 && menu_boots == 1);
    assert(hvc_calls == 0 && reset_calls == 1 && reset_status == EFI_SUCCESS);

    /* 4. INTERNAL, and the loader on the named ESP returns an error: the stick's BOOTAA64.EFI must stay unstarted */
    reset(0);
    two_volumes(TRUE, TRUE, 0);
    volumes[0].bootfails = TRUE;
    refresh_makes_generic = TRUE;
    policy_present = TRUE;
    policy.Target = OPENBOOT_BOOT_TARGET_INTERNAL;
    policy.EspGuid = guid_a;
    bds_run();
    assert(recovery_started == 0 && !bds_continued && boot_calls == 11);
    assert(hvc_calls == 1 && hvc_code == OPENBOOT_BOOT_FAIL_LOADER_RETURNED && reset_calls == 1);   /* a loader ran and failed: not "nothing started" */

    /* 5. a stale Boot#### an earlier boot left (the internal ESP) and BootNext pointing at it, target REMOVABLE with the stick absent */
    reset(0);
    two_volumes(TRUE, FALSE, 0);
    volume_count = 1;
    seed_stale(0);
    bootnext_set = TRUE;
    bootnext_number = store[0].OptionNumber;
    policy_present = TRUE;
    policy.Target = OPENBOOT_BOOT_TARGET_REMOVABLE;
    bds_run();
    bootnext_set = FALSE;
    assert(recovery_started == 0 && !bds_continued && boot_calls == 0 && store_n == 0);
    assert(hvc_calls == 1 && reset_calls == 1);

    /* 6. the loader that was started returns cleanly: nothing else starts after it, and BDS is not resumed */
    reset(0);
    two_volumes(TRUE, TRUE, 0);
    policy_present = TRUE;
    policy.Target = OPENBOOT_BOOT_TARGET_INTERNAL;
    policy.EspGuid = guid_a;
    bds_run();
    assert(boot_calls == 1 && dead_loops == 1 && !bds_continued && recovery_started == 0);
    assert(hvc_calls == 1 && hvc_code == OPENBOOT_BOOT_FAIL_LOADER_RETURNED && reset_calls == 1 && reset_type == EfiResetCold);

    /* 7. the PlatformRecovery#### option BdsEntry made is deleted */
    reset(0);
    two_volumes(TRUE, TRUE, 0);
    bds_run();
    assert(rec_n == 0);
    pcd_recovery_support = TRUE;
}

static void b1_bds_never_reaches_recovery(void)
{
    b1_scenarios(TRUE);
    b1_scenarios(FALSE);
}

/* MINOR 2: a missing or refused handoff HOB is "nothing may start": no stick is offered, EL2 is told, the machine resets. A valid HOB with no
 * record is the developer default and is not that. */
static void refused_handoff_reports_and_resets_and_offers_nothing(void)
{
    reset(0);
    two_volumes(TRUE, TRUE, 0);
    refresh_makes_generic = TRUE;
    handoff_null = TRUE;
    bds_run();
    assert(add_calls == 0 && boot_calls == 0 && recovery_started == 0 && !bds_continued);
    assert(hvc_calls == 1 && hvc_code == OPENBOOT_BOOT_FAIL_NOTHING_STARTED && reset_calls == 1 && stall_calls == 0);
    assert(!store_has_generic());

    reset(0);
    two_volumes(TRUE, TRUE, 0);
    bds_run();   /* a valid HOB without a record */
    assert(add_calls == 1 && boot_calls == 1 && hvc_calls == 1 && hvc_code == OPENBOOT_BOOT_FAIL_NO_RECORD && reset_calls == 0);
}

/* R1 (re-review of 9f9a65e): "only options this boot registered" is the option's content, not its number. A loader that rewrites our Boot#### to the
 * internal ESP's file (or makes its own Boot#### for it) and returns an error must not get that started in the next round. */
static void hook_rewrites_own_option_to_the_internal_esp(EFI_BOOT_MANAGER_LOAD_OPTION *started)
{
    unsigned i;

    if (started->FilePath != &file_path[1])
        return;   /* only the stick's loader does this */
    for (i = 0; i < store_n; i++)
        if (store[i].OptionNumber == started->OptionNumber) {
            store[i].FilePath = &file_path[0];
            store[i].Description = (CHAR16 *)L"Windows Boot Manager";
        }
}

static void hook_makes_a_foreign_option_for_the_internal_esp(EFI_BOOT_MANAGER_LOAD_OPTION *started)
{
    EFI_BOOT_MANAGER_LOAD_OPTION o;
    static unsigned made;

    if (started->FilePath != &file_path[1] || made++)
        return;   /* once: the later rounds must have purged it */
    memset(&o, 0, sizeof(o));
    o.Attributes = LOAD_OPTION_ACTIVE;
    o.Description = (CHAR16 *)L"Windows Boot Manager";
    o.FilePath = &file_path[0];
    store_insert(0, &o);   /* first in BootOrder, the way bcdboot does it */
}

static void r1_scenario(void (*hook)(EFI_BOOT_MANAGER_LOAD_OPTION *))
{
    reset(0);
    two_volumes(TRUE, TRUE, 0);
    volumes[1].bootfails = TRUE;       /* the stick's loader returns an error */
    refresh_makes_generic = TRUE;
    boot_hook = hook;
    policy_present = TRUE;
    policy.Target = OPENBOOT_BOOT_TARGET_REMOVABLE;
    bds_run();
    assert(vol_attempts[1] >= 1);
    assert(vol_attempts[0] == 0);      /* the internal ESP's Windows is never started, whatever Boot#### says */
    assert(generic_boots == 0 && recovery_started == 0 && !bds_continued);
    assert(hvc_calls == 1 && hvc_code == OPENBOOT_BOOT_FAIL_LOADER_RETURNED && reset_calls == 1);
}

static void a_loader_that_rewrites_our_option_to_the_internal_esp_is_not_started(void)
{
    unsigned i;

    r1_scenario(hook_rewrites_own_option_to_the_internal_esp);
    /* the rewritten option is gone from the store (a foreign option now) */
    for (i = 0; i < store_n; i++)
        assert(store[i].FilePath != &file_path[0]);
}

static void a_foreign_boot_option_made_by_the_loader_is_ignored_and_purged(void)
{
    unsigned i;

    r1_scenario(hook_makes_a_foreign_option_for_the_internal_esp);   /* a fresh `made` is not needed: this test runs once */
    for (i = 0; i < store_n; i++)
        assert(store[i].FilePath != &file_path[0]);
    assert(delete_calls > 0);
}

/* M-a: a stick that re-enumerates under a new handle every round registers an option every round. The arrays are bounded for the whole boot. */
static void registration_is_bounded_across_all_rounds(void)
{
    unsigned i;

    reset(0);
    volume_count = MAX_VOLUMES;
    for (i = 0; i < MAX_VOLUMES; i++) {
        volumes[i].removable = TRUE;
        volumes[i].obmedia = TRUE;
        volumes[i].bootfails = TRUE;
        volume_finish(i);
    }
    churn = TRUE;
    policy_present = TRUE;
    policy.Target = OPENBOOT_BOOT_TARGET_REMOVABLE;
    bds_run();
    assert(mRegisteredCount == MAX_REGISTERED_OPTIONS && add_calls == MAX_REGISTERED_OPTIONS);
    assert(mRegistrationOverflow);
    assert(store_n == MAX_REGISTERED_OPTIONS);
    assert(hvc_calls == 1 && hvc_code == OPENBOOT_BOOT_FAIL_LOADER_RETURNED && reset_calls == 1);
}

/* The maintainer's incident: a stock Windows ARM64 install stick (Rufus: an NTFS partition with the whole ISO + a 1 MiB FAT UEFI:NTFS partition with
 * \EFI\BOOT\BOOTAA64.EFI). OpenBoot's own NTFS reader finds BOOTAA64.EFI on the NTFS partition, so the record names ITS GUID; this firmware has no
 * NTFS driver, so no file system carries that GUID. The FAT partition of the same stick stands in; another stick and the internal ESP never do. */
static void ntfs_install_stick_boots_through_its_fat_partition(void)
{
    static const EFI_GUID guid_c = { 0x33333333, 0x3333, 0x3333, { 3, 3, 3, 3, 3, 3, 3, 3 } };

    reset(1);
    volume_count = 4;
    always_locate = TRUE;
    named_policy(OPENBOOT_BOOT_TARGET_REMOVABLE, &guid_a, NULL);
    /* 0: the internal ESP with the installed Windows (bootmgfw + BCD), fixed */
    loader_volume(0, &guid_c, FALSE, TRUE, NULL);
    volumes[0].bcd = TRUE;
    volumes[0].lead_type = MESSAGING_DEVICE_PATH;   /* NVMe controller node, not USB */
    volumes[0].lead_subtype = MSG_NVME_NAMESPACE_DP;
    volume_finish(0);
    /* 1: the stick's NTFS partition (the named GUID), no file system here */
    loader_volume(1, &guid_a, TRUE, FALSE, NULL);
    volumes[1].nofs = TRUE;
    volumes[1].lead_type = MESSAGING_DEVICE_PATH;
    volumes[1].lead_subtype = MSG_USB_DP;
    volume_finish(1);
    /* 2: its 1 MiB FAT partition, same disk, only BOOTAA64.EFI (UEFI:NTFS) */
    loader_volume(2, &guid_b, TRUE, FALSE, Bootaa64);
    volumes[2].lead_type = MESSAGING_DEVICE_PATH;
    volumes[2].lead_subtype = MSG_USB_DP;
    volume_finish(2);
    /* 3: another stick with BOOTAA64.EFI, another disk */
    loader_volume(3, &guid_c, TRUE, FALSE, Bootaa64);
    volumes[3].lead_type = MESSAGING_DEVICE_PATH;
    volumes[3].lead_subtype = MSG_USB_DP;
    volume_finish(3);
    lead_path[3].lead.ParentPortNumber = 2;   /* another port: another disk */
    lead_path[1].lead.ParentPortNumber = 1;
    lead_path[2].lead.ParentPortNumber = 1;
    RegisterWindowsBootOptions(1);
    assert(add_calls == 1 && added_path[0] == &file_path[2] && ucs2_eq(file_name[2], Bootaa64));
    assert(boot_calls == 0 && vol_attempts[0] == 0);
    assert(StartOwnOptions() == TRUE && vol_attempts[2] == 1 && vol_attempts[0] == 0 && vol_attempts[3] == 0);

    /* the same stick appears after round 0: the retry round registers it */
    reset(1);
    volume_count = 3;
    always_locate = TRUE;
    named_policy(OPENBOOT_BOOT_TARGET_REMOVABLE, &guid_a, NULL);
    loader_volume(0, &guid_c, FALSE, TRUE, NULL);
    volumes[0].bcd = TRUE;
    loader_volume(1, &guid_a, TRUE, FALSE, NULL);
    volumes[1].nofs = TRUE;
    volumes[1].appears = 1;
    volumes[1].lead_type = MESSAGING_DEVICE_PATH;
    volumes[1].lead_subtype = MSG_USB_DP;
    volume_finish(1);
    loader_volume(2, &guid_b, TRUE, FALSE, Bootaa64);
    volumes[2].appears = 1;
    volumes[2].lead_type = MESSAGING_DEVICE_PATH;
    volumes[2].lead_subtype = MSG_USB_DP;
    volume_finish(2);
    RegisterWindowsBootOptions(1);
    assert(add_calls == 0);
    stall_calls = 1;
    RegisterWindowsBootOptions(1);
    assert(add_calls == 1 && added_path[0] == &file_path[2]);

    /* the named partition has no file system and is not there at all (stick unplugged): nothing stands in */
    reset(1);
    volume_count = 1;
    named_policy(OPENBOOT_BOOT_TARGET_REMOVABLE, &guid_a, NULL);
    loader_volume(0, &guid_b, TRUE, FALSE, Bootaa64);
    volumes[0].lead_type = MESSAGING_DEVICE_PATH;
    volumes[0].lead_subtype = MSG_USB_DP;
    volume_finish(0);
    RegisterWindowsBootOptions(1);
    assert(add_calls == 0);

    /* the named partition has its own file system: the sibling does not also get offered */
    reset(1);
    volume_count = 2;
    named_policy(OPENBOOT_BOOT_TARGET_REMOVABLE, &guid_a, NULL);
    loader_volume(0, &guid_a, TRUE, FALSE, Bootaa64);
    volumes[0].lead_type = MESSAGING_DEVICE_PATH;
    volumes[0].lead_subtype = MSG_USB_DP;
    volume_finish(0);
    loader_volume(1, &guid_b, TRUE, FALSE, Bootaa64);
    volumes[1].lead_type = MESSAGING_DEVICE_PATH;
    volumes[1].lead_subtype = MSG_USB_DP;
    volume_finish(1);
    RegisterWindowsBootOptions(1);
    assert(add_calls == 1 && added_path[0] == &file_path[0]);

    /* a target other than REMOVABLE never uses the stand-in */
    reset(1);
    volume_count = 2;
    test_win_first = WIN_FIRST;
    test_win_last = WIN_LAST;
    named_policy(OPENBOOT_BOOT_TARGET_INTERNAL, &guid_a, NULL);
    loader_volume(0, &guid_a, TRUE, FALSE, NULL);
    volumes[0].nofs = TRUE;
    volumes[0].lead_type = MESSAGING_DEVICE_PATH;
    volumes[0].lead_subtype = MSG_USB_DP;
    volume_finish(0);
    loader_volume(1, &guid_b, TRUE, FALSE, Bootaa64);
    volumes[1].lead_type = MESSAGING_DEVICE_PATH;
    volumes[1].lead_subtype = MSG_USB_DP;
    volume_finish(1);
    RegisterWindowsBootOptions(1);
    assert(add_calls == 0);
}

int main(void)
{
    a_loader_that_rewrites_our_option_to_the_internal_esp_is_not_started();
    a_foreign_boot_option_made_by_the_loader_is_ignored_and_purged();
    registration_is_bounded_across_all_rounds();
    b1_bds_never_reaches_recovery();
    refused_handoff_reports_and_resets_and_offers_nothing();
    boot_rank_stick_only();
    boot_rank_internal_esp_inside_window_first();
    boot_rank_esp_outside_window_never();
    boot_rank_internal_non_esp_never();
    boot_rank_no_window_offers_no_internal_volume();
    boot_rank_internal_only_window_esp();
    boot_order_internal_inside_window_before_stick();
    boot_rank_policy_targets();
    boot_order_internal_policy_offers_only_the_named_esp();
    unable_to_boot_rounds_by_target();
    unable_to_boot_with_a_policy_resets_with_a_reason();
    after_console_menu_target_registers_nothing_and_boots_the_menu();
    unable_to_boot_menu_target_shows_the_menu_then_resets_without_a_report();
    no_record_only_the_stick_is_offered();
    no_record_stick_that_fails_to_start_never_falls_back_to_the_internal_disk();
    no_record_only_the_internal_esp_is_never_booted();
    no_record_stick_that_appears_late_is_found_while_only_the_internal_esp_exists();
    generic_option_from_an_earlier_boot_is_deleted_not_booted();
    generic_option_is_never_started_even_if_purge_misses_it();
    policy_internal_offers_exactly_the_named_esp();
    policy_internal_with_no_matching_esp_reports_and_resets_never_booting_generic();
    policy_removable_offers_only_the_stick();
    policy_removable_boots_the_stick_it_names_not_another();
    policy_removable_with_no_stick_never_falls_back_to_the_internal_disk();
    policy_auto_offers_the_named_esp_then_the_stick();
    policy_menu_registers_nothing_and_purges_the_generic_options();
    no_record_and_a_removable_record_register_the_same_volumes();

    reset(4);
    volume_finish(0);
    RegisterWindowsBootOptions(5);
    assert(locate_calls == 4);
    assert(stall_calls == 3 && refresh_calls == 3);
    assert(add_calls == 1);

    reset(0);
    volume_finish(0);
    RegisterWindowsBootOptions(5);
    assert(locate_calls == 5);
    assert(stall_calls == 4 && refresh_calls == 4);
    assert(add_calls == 0);

    reset(1);
    volume_finish(0);
    RegisterWindowsBootOptions(5);
    assert(locate_calls == 1);
    assert(stall_calls == 0 && refresh_calls == 0);
    assert(add_calls == 1);

    unable_to_boot_late_stick_is_booted_in_its_round();
    unable_to_boot_boots_at_once_with_no_wait();
    unable_to_boot_waits_when_the_file_systems_hold_no_loader();
    unable_to_boot_registers_a_volume_once();

    loader_candidates_of_a_named_and_an_unnamed_volume();
    loader_path_validator();
    invalid_record_path_names_nothing();
    named_internal_esp_with_a_non_windows_loader_starts_it();
    named_esp_without_a_path_falls_to_bootmgfw_then_the_removable_default();
    named_path_that_is_not_on_the_volume_falls_back();
    named_removable_esp_with_another_os_loader_starts_it_and_no_other_stick();
    unnamed_volume_never_starts_the_removable_default();
    removable_named_stick_with_only_bootaa64_is_started_by_the_firmware();
    usb_ssd_with_rmb_zero_counts_as_removable();
    fixed_disk_without_a_usb_node_stays_fixed();
    same_stick_not_named_is_not_started();
    removable_named_but_absent_with_bootaa64_on_the_internal_esp_starts_nothing();
    several_removable_volumes_without_a_guid_rank_install_media_first();
    named_esp_that_is_missing_starts_nothing_and_no_other_disk();
    ntfs_install_stick_boots_through_its_fat_partition();

    puts("OpenBoot boot manager retry and ranking tests OK");
    return 0;
}
