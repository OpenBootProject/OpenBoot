// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <PiDxe.h>
#include <Guid/EventGroup.h>
#include <Library/BaseMemoryLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/MemoryAttribute.h>
#include <Guid/Acpi.h>
#include <IndustryStandard/Acpi65.h>

EFI_BOOT_SERVICES *gBS;
EFI_SYSTEM_TABLE *gST;
EFI_GUID gEfiAcpiTableGuid = EFI_ACPI_TABLE_GUID;
EFI_GUID gEfiAcpi10TableGuid = ACPI_10_TABLE_GUID;
EFI_RUNTIME_SERVICES *gRT;
EFI_GUID gEfiEventReadyToBootGuid = EFI_EVENT_GROUP_READY_TO_BOOT;
EFI_GUID gEfiBlockIoProtocolGuid = EFI_BLOCK_IO_PROTOCOL_GUID;
EFI_GUID gEfiMemoryAttributeProtocolGuid = EFI_MEMORY_ATTRIBUTE_PROTOCOL_GUID;

static EFI_EVENT_NOTIFY ready_callback;
static unsigned original_calls;
static char log_buffer[16384];
static UINTN log_length;

static EFI_GUID *seen_protocol;
static VOID *seen_registration;
static VOID **seen_interface;
static EFI_LOCATE_SEARCH_TYPE seen_search_type;
static VOID *seen_search_key;
static UINTN *seen_buffer_size;
static EFI_HANDLE *seen_buffer;
static EFI_HANDLE seen_handle;
static EFI_HANDLE seen_agent;
static EFI_HANDLE seen_controller;
static UINT32 seen_attributes;
static CHAR16 *seen_variable_name;
static EFI_GUID *seen_vendor_guid;
static UINT32 *seen_variable_attributes;
static UINTN *seen_data_size;
static VOID *seen_data;
static EFI_HANDLE seen_image;
static UINTN seen_map_key;

static void append_log(IN CONST CHAR8 *Text)
{
    UINTN length = strlen(Text);

    assert(log_length + length < sizeof(log_buffer));
    memcpy(log_buffer + log_length, Text, length + 1);
    log_length += length;
}

static const char *status_text(IN EFI_STATUS Status)
{
    if (Status == EFI_NOT_FOUND) return "Not Found";
    if (Status == EFI_SUCCESS) return "Success";
    if (Status == EFI_DEVICE_ERROR) return "Device Error";
    if (Status == EFI_UNSUPPORTED) return "Unsupported";
    return "Error";
}

static void append_guid_status(IN CONST CHAR8 *Service, IN EFI_GUID *Guid, IN EFI_STATUS Status)
{
    CHAR8 text[256];

    snprintf(text, sizeof(text), "%s %08x -> %s\n", Service, Guid->Data1, status_text(Status));
    append_log(text);
}

VOID EFIAPI DebugPrint(IN UINTN ErrorLevel, IN CONST CHAR8 *Format, ...)
{
    __builtin_va_list args;
    int written;

    __builtin_va_start(args, Format);
    if (strstr(Format, "LocateProtocol") != NULL) {
        EFI_GUID *guid = __builtin_va_arg(args, EFI_GUID *);
        EFI_STATUS status = __builtin_va_arg(args, EFI_STATUS);
        append_guid_status("OpenBoot EFI trace: LocateProtocol", guid, status);
    } else if (strstr(Format, "LocateHandle") != NULL) {
        EFI_LOCATE_SEARCH_TYPE search_type = __builtin_va_arg(args, EFI_LOCATE_SEARCH_TYPE);
        EFI_GUID *guid = __builtin_va_arg(args, EFI_GUID *);
        EFI_STATUS status = __builtin_va_arg(args, EFI_STATUS);
        CHAR8 service[96];

        snprintf(service, sizeof(service), "OpenBoot EFI trace: LocateHandle type %u guid", search_type);
        append_guid_status(service, guid, status);
    } else if (strstr(Format, "OpenProtocol") != NULL) {
        EFI_HANDLE handle = __builtin_va_arg(args, EFI_HANDLE);
        EFI_GUID *guid = __builtin_va_arg(args, EFI_GUID *);
        EFI_STATUS status = __builtin_va_arg(args, EFI_STATUS);
        CHAR8 service[96];

        snprintf(service, sizeof(service), "OpenBoot EFI trace: OpenProtocol handle 0x%lx guid",
                 (unsigned long)(UINTN)handle);
        append_guid_status(service, guid, status);
    } else if (strstr(Format, "GetVariable") != NULL) {
        CHAR16 *name = __builtin_va_arg(args, CHAR16 *);
        EFI_GUID *guid = __builtin_va_arg(args, EFI_GUID *);
        EFI_STATUS status = __builtin_va_arg(args, EFI_STATUS);
        CHAR8 service[128];
        char ascii_name[32];
        UINTN index = 0;

        while (index < sizeof(ascii_name) - 1 && name[index] != 0) {
            ascii_name[index] = (char)name[index];
            index++;
        }
        ascii_name[index] = '\0';
        snprintf(service, sizeof(service), "OpenBoot EFI trace: GetVariable %s guid", ascii_name);
        append_guid_status(service, guid, status);
    } else if (strstr(Format, "ReadBlocks") != NULL) {
        EFI_HANDLE handle = __builtin_va_arg(args, EFI_HANDLE);
        EFI_LBA lba = __builtin_va_arg(args, EFI_LBA);
        UINTN bytes = __builtin_va_arg(args, UINTN);
        EFI_STATUS status = __builtin_va_arg(args, EFI_STATUS);
        CHAR8 text[192];

        snprintf(text, sizeof(text), "OpenBoot EFI trace: ReadBlocks handle 0x%lx LBA 0x%llx bytes 0x%lx -> %s\n",
                 (unsigned long)(UINTN)handle, (unsigned long long)lba, (unsigned long)bytes,
                 status_text(status));
        append_log(text);
    } else if (strstr(Format, "GetMemoryMap") != NULL) {
        UINTN map_key = __builtin_va_arg(args, UINTN);
        UINTN bytes = __builtin_va_arg(args, UINTN);
        UINTN descriptor_size = __builtin_va_arg(args, UINTN);
        UINTN descriptors = __builtin_va_arg(args, UINTN);
        EFI_STATUS status = __builtin_va_arg(args, EFI_STATUS);
        CHAR8 text[224];

        snprintf(text, sizeof(text),
                 "OpenBoot EFI trace: GetMemoryMap key 0x%lx bytes 0x%lx descriptor size 0x%lx descriptors 0x%lx -> %s\n",
                 (unsigned long)map_key, (unsigned long)bytes, (unsigned long)descriptor_size,
                 (unsigned long)descriptors, status_text(status));
        append_log(text);
    } else if (strstr(Format, "AllocatePages") != NULL) {
        EFI_ALLOCATE_TYPE type = __builtin_va_arg(args, EFI_ALLOCATE_TYPE);
        EFI_MEMORY_TYPE memory_type = __builtin_va_arg(args, EFI_MEMORY_TYPE);
        UINTN pages = __builtin_va_arg(args, UINTN);
        EFI_PHYSICAL_ADDRESS base = __builtin_va_arg(args, EFI_PHYSICAL_ADDRESS);
        EFI_STATUS status = __builtin_va_arg(args, EFI_STATUS);
        CHAR8 text[192];

        snprintf(text, sizeof(text),
                 "OpenBoot EFI trace: AllocatePages type %u memory type %u pages 0x%lx base 0x%llx -> %s\n",
                 type, memory_type, (unsigned long)pages, (unsigned long long)base, status_text(status));
        append_log(text);
    } else if (strstr(Format, "FreePages") != NULL) {
        EFI_PHYSICAL_ADDRESS base = __builtin_va_arg(args, EFI_PHYSICAL_ADDRESS);
        UINTN pages = __builtin_va_arg(args, UINTN);
        EFI_STATUS status = __builtin_va_arg(args, EFI_STATUS);
        CHAR8 text[160];

        snprintf(text, sizeof(text), "OpenBoot EFI trace: FreePages base 0x%llx pages 0x%lx -> %s\n",
                 (unsigned long long)base, (unsigned long)pages, status_text(status));
        append_log(text);
    } else if (strstr(Format, "ExitBootServices -> %r") != NULL) {
        EFI_STATUS status = __builtin_va_arg(args, EFI_STATUS);
        CHAR8 text[96];

        snprintf(text, sizeof(text), "OpenBoot EFI trace: ExitBootServices -> %s\n", status_text(status));
        append_log(text);
    } else {
        char host_format[256];
        UINTN in = 0, out = 0;

        /* EDK II %a is an ASCII string, host printf spells it %s. */
        while (Format[in] != '\0') {
            assert(out + 2 < sizeof(host_format));
            host_format[out++] = Format[in];
            if (Format[in] == '%' && Format[in + 1] == 'a') {
                host_format[out++] = 's';
                in += 2;
                continue;
            }
            in++;
        }
        host_format[out] = '\0';
        written = vsnprintf(log_buffer + log_length, sizeof(log_buffer) - log_length, host_format, args);
        assert(written >= 0 && (UINTN)written < sizeof(log_buffer) - log_length);
        log_length += (UINTN)written;
    }
    __builtin_va_end(args);
}

BOOLEAN EFIAPI DebugPrintEnabled(VOID) { return TRUE; }
BOOLEAN EFIAPI DebugPrintLevelEnabled(IN CONST UINTN ErrorLevel) { return TRUE; }

static EFI_STATUS EFIAPI create_event_ex(IN UINT32 Type, IN EFI_TPL Tpl,
                                         IN EFI_EVENT_NOTIFY Notify, IN CONST VOID *Context,
                                         IN CONST EFI_GUID *Group, OUT EFI_EVENT *Event)
{
    assert(Type == EVT_NOTIFY_SIGNAL);
    assert(Tpl == TPL_CALLBACK);
    assert(Group != NULL && Group->Data1 == 0x7ce88fb3);
    ready_callback = Notify;
    *Event = (EFI_EVENT)1;
    return EFI_SUCCESS;
}

static EFI_STATUS locate_protocol_status;
static EFI_STATUS open_protocol_status;
static VOID *returned_interface;

static EFI_STATUS EFIAPI original_locate_protocol(IN EFI_GUID *Protocol, IN VOID *Registration,
                                                   OUT VOID **Interface)
{
    original_calls++;
    seen_protocol = Protocol;
    seen_registration = Registration;
    seen_interface = Interface;
    if (!EFI_ERROR(locate_protocol_status) && Interface != NULL)
        *Interface = returned_interface;
    return locate_protocol_status;
}

static EFI_STATUS EFIAPI original_locate_handle(IN EFI_LOCATE_SEARCH_TYPE SearchType,
                                                 IN EFI_GUID *Protocol, IN VOID *SearchKey,
                                                 IN OUT UINTN *BufferSize, OUT EFI_HANDLE *Buffer)
{
    original_calls++;
    seen_search_type = SearchType;
    seen_protocol = Protocol;
    seen_search_key = SearchKey;
    seen_buffer_size = BufferSize;
    seen_buffer = Buffer;
    return EFI_NOT_FOUND;
}

static EFI_STATUS EFIAPI original_open_protocol(IN EFI_HANDLE Handle, IN EFI_GUID *Protocol,
                                                 OUT VOID **Interface, IN EFI_HANDLE AgentHandle,
                                                 IN EFI_HANDLE ControllerHandle, IN UINT32 Attributes)
{
    original_calls++;
    seen_handle = Handle;
    seen_protocol = Protocol;
    seen_interface = Interface;
    seen_agent = AgentHandle;
    seen_controller = ControllerHandle;
    seen_attributes = Attributes;
    if (!EFI_ERROR(open_protocol_status) && Interface != NULL &&
        (Attributes & EFI_OPEN_PROTOCOL_TEST_PROTOCOL) == 0)
        *Interface = returned_interface;
    return open_protocol_status;
}

static EFI_STATUS EFIAPI original_get_variable(IN CHAR16 *VariableName, IN EFI_GUID *VendorGuid,
                                                OUT UINT32 *Attributes, IN OUT UINTN *DataSize,
                                                OUT VOID *Data)
{
    original_calls++;
    seen_variable_name = VariableName;
    seen_vendor_guid = VendorGuid;
    seen_variable_attributes = Attributes;
    seen_data_size = DataSize;
    seen_data = Data;
    return EFI_NOT_FOUND;
}

static EFI_STATUS EFIAPI original_exit_boot_services(IN EFI_HANDLE ImageHandle, IN UINTN MapKey)
{
    original_calls++;
    seen_image = ImageHandle;
    seen_map_key = MapKey;
    return EFI_SUCCESS;
}

static EFI_BLOCK_IO_PROTOCOL block_a, block_b;
static EFI_MEMORY_ATTRIBUTE_PROTOCOL memory_attributes;
static unsigned read_calls[2], set_memory_calls;
static EFI_BLOCK_IO_PROTOCOL *seen_read_this;
static UINT32 seen_media_id;
static EFI_LBA seen_lba;
static UINTN seen_read_buffer_size;
static VOID *seen_read_buffer;
static EFI_PHYSICAL_ADDRESS seen_set_base;
static UINT64 seen_set_length, seen_set_attributes;
static EFI_STATUS set_memory_status;

static EFI_STATUS record_read_blocks(IN EFI_BLOCK_IO_PROTOCOL *This, IN UINT32 MediaId,
                                     IN EFI_LBA Lba, IN UINTN BufferSize, OUT VOID *Buffer,
                                     IN unsigned Index)
{
    read_calls[Index]++;
    seen_read_this = This;
    seen_media_id = MediaId;
    seen_lba = Lba;
    seen_read_buffer_size = BufferSize;
    seen_read_buffer = Buffer;
    return EFI_DEVICE_ERROR;
}

static EFI_STATUS EFIAPI original_read_blocks_a(IN EFI_BLOCK_IO_PROTOCOL *This, IN UINT32 MediaId,
                                                 IN EFI_LBA Lba, IN UINTN BufferSize, OUT VOID *Buffer)
{
    return record_read_blocks(This, MediaId, Lba, BufferSize, Buffer, 0);
}

static EFI_STATUS EFIAPI original_read_blocks_b(IN EFI_BLOCK_IO_PROTOCOL *This, IN UINT32 MediaId,
                                                 IN EFI_LBA Lba, IN UINTN BufferSize, OUT VOID *Buffer)
{
    return record_read_blocks(This, MediaId, Lba, BufferSize, Buffer, 1);
}

static EFI_STATUS EFIAPI original_set_memory_attributes(IN EFI_MEMORY_ATTRIBUTE_PROTOCOL *This,
                                                         IN EFI_PHYSICAL_ADDRESS BaseAddress,
                                                         IN UINT64 Length, IN UINT64 Attributes)
{
    set_memory_calls++;
    seen_set_base = BaseAddress;
    seen_set_length = Length;
    seen_set_attributes = Attributes;
    return set_memory_status;
}

VOID *EFIAPI CopyMem(OUT VOID *Destination, IN CONST VOID *Source, IN UINTN Length)
{
    return memmove(Destination, Source, Length);
}

BOOLEAN EFIAPI CompareGuid(IN CONST EFI_GUID *Guid1, IN CONST EFI_GUID *Guid2)
{
    return memcmp(Guid1, Guid2, sizeof(*Guid1)) == 0;
}

static void initialize_protocol_fakes(void)
{
    memset(&block_a, 0, sizeof(block_a));
    memset(&block_b, 0, sizeof(block_b));
    memset(&memory_attributes, 0, sizeof(memory_attributes));
    block_a.ReadBlocks = original_read_blocks_a;
    block_b.ReadBlocks = original_read_blocks_b;
    memory_attributes.SetMemoryAttributes = original_set_memory_attributes;
    memset(read_calls, 0, sizeof(read_calls));
    set_memory_calls = 0;
    set_memory_status = EFI_SUCCESS;
}

static UINTN *seen_memory_map_size;
static EFI_MEMORY_DESCRIPTOR *seen_memory_map;
static UINTN *seen_get_map_key;
static UINTN *seen_descriptor_size;
static UINT32 *seen_descriptor_version;
static EFI_ALLOCATE_TYPE seen_allocate_type;
static EFI_MEMORY_TYPE seen_memory_type;
static UINTN seen_pages;
static EFI_PHYSICAL_ADDRESS *seen_memory;
static EFI_PHYSICAL_ADDRESS seen_free_base;

static EFI_STATUS EFIAPI original_get_memory_map(IN OUT UINTN *MemoryMapSize,
                                                  OUT EFI_MEMORY_DESCRIPTOR *MemoryMap,
                                                  OUT UINTN *MapKey, OUT UINTN *DescriptorSize,
                                                  OUT UINT32 *DescriptorVersion)
{
    original_calls++;
    seen_memory_map_size = MemoryMapSize;
    seen_memory_map = MemoryMap;
    seen_get_map_key = MapKey;
    seen_descriptor_size = DescriptorSize;
    seen_descriptor_version = DescriptorVersion;
    *MemoryMapSize = 96;
    *MapKey = 0x123;
    *DescriptorSize = 48;
    *DescriptorVersion = 1;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI original_allocate_pages(IN EFI_ALLOCATE_TYPE Type,
                                                  IN EFI_MEMORY_TYPE MemoryType,
                                                  IN UINTN Pages,
                                                  IN OUT EFI_PHYSICAL_ADDRESS *Memory)
{
    original_calls++;
    seen_allocate_type = Type;
    seen_memory_type = MemoryType;
    seen_pages = Pages;
    seen_memory = Memory;
    return EFI_NOT_FOUND;
}

static EFI_STATUS EFIAPI original_free_pages(IN EFI_PHYSICAL_ADDRESS Memory, IN UINTN Pages)
{
    original_calls++;
    seen_free_base = Memory;
    seen_pages = Pages;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI unrelated_stall(IN UINTN Microseconds)
{
    return EFI_SUCCESS;
}

#include "../OpenBootPkg/Drivers/OpenBootEfiTraceDxe/OpenBootEfiTraceDxe.c"

static void reset_trace(void)
{
    static EFI_BOOT_SERVICES services;
    static EFI_RUNTIME_SERVICES runtime_services;

    memset(&services, 0, sizeof(services));
    memset(&runtime_services, 0, sizeof(runtime_services));
    services.CreateEventEx = create_event_ex;
    services.LocateProtocol = original_locate_protocol;
    services.LocateHandle = original_locate_handle;
    services.OpenProtocol = original_open_protocol;
    services.ExitBootServices = original_exit_boot_services;
    services.GetMemoryMap = original_get_memory_map;
    services.AllocatePages = original_allocate_pages;
    services.FreePages = original_free_pages;
    services.Stall = unrelated_stall;
    runtime_services.GetVariable = original_get_variable;
    static EFI_SYSTEM_TABLE system_table;

    memset(&system_table, 0, sizeof(system_table));
    gBS = &services;
    gRT = &runtime_services;
    gST = &system_table;
    ready_callback = NULL;
    original_calls = 0;
    log_length = 0;
    log_buffer[0] = '\0';
    locate_protocol_status = EFI_NOT_FOUND;
    open_protocol_status = EFI_NOT_FOUND;
    returned_interface = NULL;
    initialize_protocol_fakes();
    mReadBlocksEnabled = FALSE;
    mOriginalSetMemoryAttributes = NULL;
    mOriginalGetMemoryMap = NULL;
    mOriginalAllocatePages = NULL;
    mOriginalFreePages = NULL;
    memset(mBlockIo, 0, sizeof(mBlockIo));
    memset(&seen_protocol, 0, sizeof(seen_protocol));
}

static void install_trace(void)
{
    reset_trace();
    assert(OpenBootEfiTraceInitialize(NULL, NULL) == EFI_SUCCESS);
    assert(ready_callback != NULL);
    ready_callback((EFI_EVENT)1, NULL);
    log_length = 0;
    log_buffer[0] = '\0';
}

static void install_trace_keep_log(void)
{
    assert(OpenBootEfiTraceInitialize(NULL, NULL) == EFI_SUCCESS);
    ready_callback((EFI_EVENT)1, NULL);
}

static void ready_to_boot_installs_each_wrapper_once_and_preserves_originals(void)
{
    EFI_LOCATE_PROTOCOL locate;
    EFI_LOCATE_HANDLE handle;
    EFI_OPEN_PROTOCOL open;
    EFI_GET_VARIABLE get;
    EFI_EXIT_BOOT_SERVICES exit;
    VOID *interface;

    reset_trace();
    locate = gBS->LocateProtocol;
    handle = gBS->LocateHandle;
    open = gBS->OpenProtocol;
    get = gRT->GetVariable;
    exit = gBS->ExitBootServices;
    assert(OpenBootEfiTraceInitialize(NULL, NULL) == EFI_SUCCESS);
    ready_callback((EFI_EVENT)1, NULL);
    assert(gBS->LocateProtocol == TraceLocateProtocol);
    assert(gBS->LocateHandle == TraceLocateHandle);
    assert(gBS->OpenProtocol == TraceOpenProtocol);
    assert(gRT->GetVariable == TraceGetVariable);
    assert(gBS->ExitBootServices == TraceExitBootServices);
    assert(gBS->GetMemoryMap == TraceGetMemoryMap);
    assert(gBS->AllocatePages == TraceAllocatePages);
    assert(gBS->FreePages == TraceFreePages);
    assert(mOriginalLocateProtocol == locate);
    assert(mOriginalLocateHandle == handle);
    assert(mOriginalOpenProtocol == open);
    assert(mOriginalGetVariable == get);
    assert(mOriginalExitBootServices == exit);
    assert(mOriginalGetMemoryMap == original_get_memory_map);
    assert(mOriginalAllocatePages == original_allocate_pages);
    assert(mOriginalFreePages == original_free_pages);
    locate_protocol_status = EFI_SUCCESS;
    returned_interface = &memory_attributes;
    interface = NULL;
    assert(gBS->LocateProtocol(&gEfiMemoryAttributeProtocolGuid, NULL, &interface) == EFI_SUCCESS);
    assert(mOriginalSetMemoryAttributes == original_set_memory_attributes);
    open_protocol_status = EFI_SUCCESS;
    returned_interface = &block_a;
    interface = NULL;
    assert(gBS->OpenProtocol((EFI_HANDLE)0x111, &gEfiBlockIoProtocolGuid, &interface,
                             (EFI_HANDLE)0x44, (EFI_HANDLE)0x55, 0) == EFI_SUCCESS);
    assert(mBlockIo[0].OriginalReadBlocks == original_read_blocks_a);
    locate = gBS->LocateProtocol;
    handle = gBS->LocateHandle;
    open = gBS->OpenProtocol;
    get = gRT->GetVariable;
    exit = gBS->ExitBootServices;
    ready_callback((EFI_EVENT)1, NULL);
    assert(gBS->LocateProtocol == locate);
    assert(gBS->LocateHandle == handle);
    assert(gBS->OpenProtocol == open);
    assert(gRT->GetVariable == get);
    assert(gBS->ExitBootServices == exit);
    assert(gBS->GetMemoryMap == TraceGetMemoryMap);
    assert(gBS->AllocatePages == TraceAllocatePages);
    assert(gBS->FreePages == TraceFreePages);
    assert(mOriginalLocateProtocol == original_locate_protocol);
    assert(mOriginalLocateHandle == original_locate_handle);
    assert(mOriginalOpenProtocol == original_open_protocol);
    assert(mOriginalGetVariable == original_get_variable);
    assert(mOriginalExitBootServices == original_exit_boot_services);
    assert(mOriginalGetMemoryMap == original_get_memory_map);
    assert(mOriginalAllocatePages == original_allocate_pages);
    assert(mOriginalFreePages == original_free_pages);
    assert(mOriginalSetMemoryAttributes == original_set_memory_attributes);
    assert(mBlockIo[0].OriginalReadBlocks == original_read_blocks_a);
    assert(original_calls == 2);
}

static void locate_protocol_forwards_guid_registration_interface_and_status(void)
{
    EFI_GUID guid = {0x12345678, 0x1234, 0x5678, {0x90, 0xab, 0xcd, 0xef, 1, 2, 3, 4}};
    VOID *interface = (VOID *)0x99;

    install_trace();
    assert(gBS->LocateProtocol(&guid, (VOID *)0x11, &interface) == EFI_NOT_FOUND);
    assert(original_calls == 1);
    assert(seen_protocol == &guid);
    assert(seen_registration == (VOID *)0x11);
    assert(seen_interface == &interface);
    assert(strstr(log_buffer, "LocateProtocol") != NULL);
    assert(strstr(log_buffer, "12345678") != NULL);
    assert(strstr(log_buffer, "Not Found") != NULL);
}

static void locate_handle_forwards_all_arguments_and_status(void)
{
    EFI_GUID guid = {0x12345678, 0x1234, 0x5678, {0x90, 0xab, 0xcd, 0xef, 1, 2, 3, 4}};
    EFI_HANDLE handles[2];
    UINTN size = sizeof(handles);

    install_trace();
    assert(gBS->LocateHandle(ByProtocol, &guid, (VOID *)0x22, &size, handles) == EFI_NOT_FOUND);
    assert(original_calls == 1);
    assert(seen_search_type == ByProtocol);
    assert(seen_protocol == &guid);
    assert(seen_search_key == (VOID *)0x22);
    assert(seen_buffer_size == &size);
    assert(seen_buffer == handles);
    assert(strstr(log_buffer, "LocateHandle") != NULL);
    assert(strstr(log_buffer, "Not Found") != NULL);
}

static void open_protocol_forwards_all_six_arguments_and_status(void)
{
    EFI_GUID guid = {0x12345678, 0x1234, 0x5678, {0x90, 0xab, 0xcd, 0xef, 1, 2, 3, 4}};
    VOID *interface = (VOID *)0x99;

    install_trace();
    assert(gBS->OpenProtocol((EFI_HANDLE)0x33, &guid, &interface, (EFI_HANDLE)0x44,
                             (EFI_HANDLE)0x55, 0x66) == EFI_NOT_FOUND);
    assert(original_calls == 1);
    assert(seen_handle == (EFI_HANDLE)0x33);
    assert(seen_protocol == &guid);
    assert(seen_interface == &interface);
    assert(seen_agent == (EFI_HANDLE)0x44);
    assert(seen_controller == (EFI_HANDLE)0x55);
    assert(seen_attributes == 0x66);
    assert(strstr(log_buffer, "OpenProtocol") != NULL);
    assert(strstr(log_buffer, "Not Found") != NULL);
}

static void get_variable_forwards_name_guid_attributes_datasize_data_and_status(void)
{
    EFI_GUID guid = {0x12345678, 0x1234, 0x5678, {0x90, 0xab, 0xcd, 0xef, 1, 2, 3, 4}};
    CHAR16 name[] = L"BootVariable";
    UINT32 attributes = 0;
    UINTN size = 0;
    UINT32 data = 0;

    install_trace();
    assert(gRT->GetVariable(name, &guid, &attributes, &size, &data) == EFI_NOT_FOUND);
    assert(original_calls == 1);
    assert(seen_variable_name == name);
    assert(seen_vendor_guid == &guid);
    assert(seen_variable_attributes == &attributes);
    assert(seen_data_size == &size);
    assert(seen_data == &data);
    assert(strstr(log_buffer, "GetVariable") != NULL);
    assert(strstr(log_buffer, "BootVariable") != NULL);
    assert(strstr(log_buffer, "Not Found") != NULL);
}

static void exit_boot_services_forwards_handle_mapkey_and_logs_entry_and_result(void)
{
    install_trace();
    assert(gBS->ExitBootServices((EFI_HANDLE)0x77, 0x88) == EFI_SUCCESS);
    assert(original_calls == 1);
    assert(seen_image == (EFI_HANDLE)0x77);
    assert(seen_map_key == 0x88);
    assert(strstr(log_buffer, "ExitBootServices") != NULL);
    assert(strstr(log_buffer, "0x88") != NULL || strstr(log_buffer, "136") != NULL);
    assert(strstr(log_buffer, "Success") != NULL);
}

static void get_memory_map_forwards_outputs_and_logs_descriptor_count(void)
{
    EFI_MEMORY_DESCRIPTOR map[2];
    UINTN size = sizeof(map);
    UINTN key = 0;
    UINTN descriptor_size = 0;
    UINT32 version = 0;

    install_trace();
    assert(gBS->GetMemoryMap(&size, map, &key, &descriptor_size, &version) == EFI_SUCCESS);
    assert(original_calls == 1);
    assert(seen_memory_map_size == &size);
    assert(seen_memory_map == map);
    assert(seen_get_map_key == &key);
    assert(seen_descriptor_size == &descriptor_size);
    assert(seen_descriptor_version == &version);
    assert(size == 96 && key == 0x123 && descriptor_size == 48 && version == 1);
    assert(strstr(log_buffer, "GetMemoryMap") != NULL);
    assert(strstr(log_buffer, "key 0x123") != NULL);
    assert(strstr(log_buffer, "descriptors 0x2") != NULL);
    assert(strstr(log_buffer, "Success") != NULL);
}

static void allocate_and_free_pages_forward_arguments_and_results(void)
{
    EFI_PHYSICAL_ADDRESS base = 0x100000;

    install_trace();
    assert(gBS->AllocatePages(AllocateAddress, EfiLoaderData, 7, &base) == EFI_NOT_FOUND);
    assert(base == 0x100000);
    assert(seen_allocate_type == AllocateAddress);
    assert(seen_memory_type == EfiLoaderData);
    assert(seen_pages == 7);
    assert(seen_memory == &base);
    assert(strstr(log_buffer, "AllocatePages type 2 memory type 2 pages 0x7") != NULL);
    assert(strstr(log_buffer, "Not Found") != NULL);
    assert(gBS->FreePages(base, 7) == EFI_SUCCESS);
    assert(original_calls == 2);
    assert(seen_free_base == 0x100000);
    assert(seen_pages == 7);
    assert(strstr(log_buffer, "FreePages base 0x100000 pages 0x7") != NULL);
    assert(strstr(log_buffer, "Success") != NULL);
}

static void test_protocol_open_does_not_wrap_block_io(void)
{
    VOID *interface = &block_a;

    install_trace();
    open_protocol_status = EFI_SUCCESS;
    returned_interface = &block_a;
    assert(gBS->OpenProtocol((EFI_HANDLE)0x111, &gEfiBlockIoProtocolGuid, &interface,
                             (EFI_HANDLE)0x44, (EFI_HANDLE)0x55,
                             EFI_OPEN_PROTOCOL_TEST_PROTOCOL) == EFI_SUCCESS);
    assert(interface == &block_a);
    assert(block_a.ReadBlocks == original_read_blocks_a);
    assert(mBlockIo[0].Interface == NULL);
}

static void open_block_io(IN EFI_HANDLE Handle, IN EFI_BLOCK_IO_PROTOCOL *Block)
{
    VOID *interface = NULL;

    open_protocol_status = EFI_SUCCESS;
    returned_interface = Block;
    assert(gBS->OpenProtocol(Handle, &gEfiBlockIoProtocolGuid, &interface,
                             (EFI_HANDLE)0x44, (EFI_HANDLE)0x55, 0) == EFI_SUCCESS);
    assert(interface == Block);
}

static void locate_memory_attribute(void)
{
    VOID *interface = NULL;

    locate_protocol_status = EFI_SUCCESS;
    returned_interface = &memory_attributes;
    assert(gBS->LocateProtocol(&gEfiMemoryAttributeProtocolGuid, NULL, &interface) == EFI_SUCCESS);
    assert(interface == &memory_attributes);
}

static void block_io_open_wraps_each_interface_once(void)
{
    install_trace();
    open_block_io((EFI_HANDLE)0x111, &block_a);
    assert(block_a.ReadBlocks == TraceReadBlocks);
    assert(mBlockIo[0].Handle == (EFI_HANDLE)0x111);
    assert(mBlockIo[0].Interface == &block_a);
    assert(mBlockIo[0].OriginalReadBlocks == original_read_blocks_a);
    open_block_io((EFI_HANDLE)0x111, &block_a);
    assert(mBlockIo[0].OriginalReadBlocks == original_read_blocks_a);
    assert(mBlockIo[1].Interface == NULL);
    open_block_io((EFI_HANDLE)0x222, &block_b);
    assert(block_b.ReadBlocks == TraceReadBlocks);
    assert(mBlockIo[1].Handle == (EFI_HANDLE)0x222);
    assert(mBlockIo[1].Interface == &block_b);
    assert(mBlockIo[1].OriginalReadBlocks == original_read_blocks_b);
}

static void read_blocks_arming_and_argument_fidelity(void)
{
    UINT8 data[4];

    install_trace();
    open_block_io((EFI_HANDLE)0x111, &block_a);
    locate_memory_attribute();
    assert(block_a.ReadBlocks(&block_a, 7, 0x1234, 0x2000, data) == EFI_DEVICE_ERROR);
    assert(read_calls[0] == 1);
    assert(strstr(log_buffer, "ReadBlocks") == NULL);
    assert(memory_attributes.SetMemoryAttributes(&memory_attributes, 0x1000, SIZE_1MB, 0x26000) == EFI_SUCCESS);
    assert(!mReadBlocksEnabled);
    assert(memory_attributes.SetMemoryAttributes(&memory_attributes, 0x2000, SIZE_2MB, 0x26000) == EFI_SUCCESS);
    assert(mReadBlocksEnabled);
    assert(seen_set_base == 0x2000);
    assert(seen_set_length == SIZE_2MB);
    assert(seen_set_attributes == 0x26000);
    assert(set_memory_calls == 2);
    assert(block_a.ReadBlocks(&block_a, 7, 0x1234, 0x2000, data) == EFI_DEVICE_ERROR);
    assert(read_calls[0] == 2);
    assert(seen_read_this == &block_a);
    assert(seen_media_id == 7);
    assert(seen_lba == 0x1234);
    assert(seen_read_buffer_size == 0x2000);
    assert(seen_read_buffer == data);
    assert(strstr(log_buffer, "ReadBlocks") != NULL);
    assert(strstr(log_buffer, "handle 0x111") != NULL);
    assert(strstr(log_buffer, "LBA 0x1234") != NULL);
    assert(strstr(log_buffer, "bytes 0x2000") != NULL);
    assert(strstr(log_buffer, "Device Error") != NULL);
}

static void failed_large_set_memory_attributes_does_not_arm(void)
{
    UINT8 data[4];

    install_trace();
    open_block_io((EFI_HANDLE)0x111, &block_a);
    locate_memory_attribute();
    set_memory_status = EFI_UNSUPPORTED;
    assert(memory_attributes.SetMemoryAttributes(&memory_attributes, 0x2000, SIZE_2MB, 0x26000) == EFI_UNSUPPORTED);
    assert(!mReadBlocksEnabled);
    assert(seen_set_base == 0x2000);
    assert(seen_set_length == SIZE_2MB);
    assert(seen_set_attributes == 0x26000);
    assert(set_memory_calls == 1);
    assert(block_a.ReadBlocks(&block_a, 7, 0x1234, 0x2000, data) == EFI_DEVICE_ERROR);
    assert(strstr(log_buffer, "ReadBlocks") == NULL);
}

static void unwrapped_services_produce_no_trace_lines(void)
{
    install_trace();
    gBS->Stall(1);
    assert(log_buffer[0] == '\0');
}

/* ACPI fixture: RSDP -> XSDT -> {FACP -> DSDT, APIC with a broken checksum}. */
static struct {
    EFI_ACPI_6_5_ROOT_SYSTEM_DESCRIPTION_POINTER rsdp;
    UINT8 xsdt[sizeof(EFI_ACPI_DESCRIPTION_HEADER) + 2 * sizeof(UINT64)];
    EFI_ACPI_6_5_FIXED_ACPI_DESCRIPTION_TABLE fadt;
    EFI_ACPI_DESCRIPTION_HEADER dsdt;
    EFI_ACPI_DESCRIPTION_HEADER apic;
} acpi;
static EFI_CONFIGURATION_TABLE config_tables[2];
static EFI_GUID unrelated_guid = { 0x12345678, 0x9abc, 0xdef0, { 0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef } };

static UINT8 sum8(const void *data, UINTN length)
{
    const UINT8 *bytes = data;
    UINT8 sum = 0;

    while (length-- != 0) sum = (UINT8)(sum + *bytes++);
    return sum;
}

static void header(EFI_ACPI_DESCRIPTION_HEADER *table, UINT32 signature, UINT32 length, UINT8 revision)
{
    table->Signature = signature;
    table->Length = length;
    table->Revision = revision;
    table->Checksum = 0;
    table->Checksum = (UINT8)(0U - sum8(table, length));
}

static void build_acpi_fixture(void)
{
    EFI_ACPI_DESCRIPTION_HEADER *xsdt = (EFI_ACPI_DESCRIPTION_HEADER *)acpi.xsdt;
    UINT64 entries[2] = { (UINT64)(UINTN)&acpi.fadt, (UINT64)(UINTN)&acpi.apic };

    memset(&acpi, 0, sizeof(acpi));
    header(&acpi.dsdt, EFI_ACPI_6_5_DIFFERENTIATED_SYSTEM_DESCRIPTION_TABLE_SIGNATURE, sizeof(acpi.dsdt), 2);
    acpi.fadt.Flags = EFI_ACPI_6_5_HW_REDUCED_ACPI;
    acpi.fadt.ArmBootArch = EFI_ACPI_6_5_ARM_PSCI_COMPLIANT | EFI_ACPI_6_5_ARM_PSCI_USE_HVC;
    acpi.fadt.MinorVersion = 5;
    acpi.fadt.XDsdt = (UINT64)(UINTN)&acpi.dsdt;
    header(&acpi.fadt.Header, EFI_ACPI_6_5_FIXED_ACPI_DESCRIPTION_TABLE_SIGNATURE, sizeof(acpi.fadt), 6);
    header(&acpi.apic, EFI_ACPI_6_5_MULTIPLE_APIC_DESCRIPTION_TABLE_SIGNATURE, sizeof(acpi.apic), 5);
    acpi.apic.OemRevision ^= 1;  /* checksum no longer sums to zero */
    memcpy(acpi.xsdt + sizeof(EFI_ACPI_DESCRIPTION_HEADER), entries, sizeof(entries));
    header(xsdt, EFI_ACPI_6_5_EXTENDED_SYSTEM_DESCRIPTION_TABLE_SIGNATURE, sizeof(acpi.xsdt), 1);
    acpi.rsdp.Signature = EFI_ACPI_6_5_ROOT_SYSTEM_DESCRIPTION_POINTER_SIGNATURE;
    acpi.rsdp.Revision = 2;
    acpi.rsdp.Length = sizeof(acpi.rsdp);
    acpi.rsdp.XsdtAddress = (UINT64)(UINTN)acpi.xsdt;
    acpi.rsdp.Checksum = (UINT8)(0U - sum8(&acpi.rsdp, 20));
    acpi.rsdp.ExtendedChecksum = (UINT8)(0U - sum8(&acpi.rsdp, sizeof(acpi.rsdp)));
    config_tables[0].VendorGuid = unrelated_guid;
    config_tables[0].VendorTable = (VOID *)0x1234000;
    config_tables[1].VendorGuid = gEfiAcpiTableGuid;
    config_tables[1].VendorTable = &acpi.rsdp;
    gST->NumberOfTableEntries = 2;
    gST->ConfigurationTable = config_tables;
}

static void expect_line(const char *line)
{
    if (strstr(log_buffer, line) == NULL) {
        fprintf(stderr, "missing trace line: %s\n--- log ---\n%s", line, log_buffer);
        assert(0);
    }
}

static void ready_to_boot_dumps_configuration_and_acpi_tables(void)
{
    char line[256];

    reset_trace();
    build_acpi_fixture();
    assert(OpenBootEfiTraceInitialize(NULL, NULL) == EFI_SUCCESS);
    ready_callback((EFI_EVENT)1, NULL);
    expect_line("OpenBoot EFI trace: ConfigTable count 2\n");
    expect_line("OpenBoot EFI trace: ConfigTable 0 guid 12345678-9ABC-DEF0-0123-456789ABCDEF at 0x1234000\n");
    snprintf(line, sizeof(line),
             "OpenBoot EFI trace: ConfigTable 1 guid 8868E871-E4F1-11D3-BC22-0080C73C8881 at 0x%lx\n",
             (unsigned long)(UINTN)&acpi.rsdp);
    expect_line(line);
    snprintf(line, sizeof(line),
             "OpenBoot EFI trace: RSDP rev 2 rsdt 0x0 xsdt 0x%lx len 36 sum 0x0 ext sum 0x0\n",
             (unsigned long)(UINTN)acpi.xsdt);
    expect_line(line);
    snprintf(line, sizeof(line), "OpenBoot EFI trace: ACPI XSDT rev 1 len 52 at 0x%lx sum 0x0 entries 2\n",
             (unsigned long)(UINTN)acpi.xsdt);
    expect_line(line);
    snprintf(line, sizeof(line), "OpenBoot EFI trace: ACPI FACP rev 6 len 276 at 0x%lx sum 0x0\n",
             (unsigned long)(UINTN)&acpi.fadt);
    expect_line(line);
    snprintf(line, sizeof(line),
             "OpenBoot EFI trace: FADT flags 0x100000 arm boot arch 0x3 minor 5 dsdt 0x0 x_dsdt 0x%lx "
             "facs 0x0 x_facs 0x0 hypervisor 0x0\n",
             (unsigned long)(UINTN)&acpi.dsdt);
    expect_line(line);
    snprintf(line, sizeof(line), "OpenBoot EFI trace: ACPI DSDT rev 2 len 36 at 0x%lx sum 0x0\n",
             (unsigned long)(UINTN)&acpi.dsdt);
    expect_line(line);
    snprintf(line, sizeof(line), "OpenBoot EFI trace: ACPI APIC rev 5 len 36 at 0x%lx sum 0x1\n",
             (unsigned long)(UINTN)&acpi.apic);
    expect_line(line);

    /* A second ReadyToBoot neither re-wraps nor dumps again. */
    log_length = 0;
    log_buffer[0] = '\0';
    ready_callback((EFI_EVENT)1, NULL);
    assert(log_buffer[0] == '\0');
}

static void broken_rsdp_and_short_tables_are_reported_not_walked(void)
{
    EFI_ACPI_DESCRIPTION_HEADER *xsdt = (EFI_ACPI_DESCRIPTION_HEADER *)acpi.xsdt;
    char line[256];

    reset_trace();
    build_acpi_fixture();
    acpi.rsdp.Signature ^= 1;
    install_trace_keep_log();
    expect_line("OpenBoot EFI trace: RSDP bad signature\n");
    assert(strstr(log_buffer, "ACPI XSDT") == NULL);

    reset_trace();
    build_acpi_fixture();
    acpi.rsdp.XsdtAddress = 0;
    install_trace_keep_log();
    expect_line("OpenBoot EFI trace: RSDP no XSDT\n");
    assert(strstr(log_buffer, "ACPI XSDT") == NULL);

    reset_trace();
    build_acpi_fixture();
    xsdt->Length = 8;
    install_trace_keep_log();
    snprintf(line, sizeof(line), "OpenBoot EFI trace: ACPI XSDT rev 1 len 8 at 0x%lx bad length\n",
             (unsigned long)(UINTN)acpi.xsdt);
    expect_line(line);
    assert(strstr(log_buffer, "ACPI FACP") == NULL);
}

int main(void)
{
    ready_to_boot_installs_each_wrapper_once_and_preserves_originals();
    locate_protocol_forwards_guid_registration_interface_and_status();
    locate_handle_forwards_all_arguments_and_status();
    open_protocol_forwards_all_six_arguments_and_status();
    get_variable_forwards_name_guid_attributes_datasize_data_and_status();
    exit_boot_services_forwards_handle_mapkey_and_logs_entry_and_result();
    get_memory_map_forwards_outputs_and_logs_descriptor_count();
    allocate_and_free_pages_forward_arguments_and_results();
    test_protocol_open_does_not_wrap_block_io();
    block_io_open_wraps_each_interface_once();
    read_blocks_arming_and_argument_fidelity();
    failed_large_set_memory_attributes_does_not_arm();
    unwrapped_services_produce_no_trace_lines();
    ready_to_boot_dumps_configuration_and_acpi_tables();
    broken_rsdp_and_short_tables_are_reported_not_walked();
    puts("OpenBoot EFI trace tests OK");
    return 0;
}
