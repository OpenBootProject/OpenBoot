/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "kdvuart.h"
#include "edk2_handoff.h"
#include "edk2_usbpt.h"
#include "agx_ext.h"
#ifdef EDK2_HANDOFF_TB
#include "tbsvc/tbsvc_irq.h"
#endif
#include <Library/OpenBootPMURtcLib.h>
#include <OpenBootLoaderPath.h>
#include "psci.h"
#include "devtopo.h"
#include "edid.h"
#include "el2_guest_cfg.h"
#include "cpuspeed.h"
#include "dbg/dbg_region.h"
#include <string.h>
#include <stdio.h>

extern int boot_cpu_idx;
extern u64 smp_get_release_addr(int cpu);
extern u64 smp_get_mpidr(int cpu);
extern UINT32 read32(UINT64 address);

#define ADT_MAX_DEPTH 64
#define ADT_MAX_REG 16
#define HANDOFF_ERROR OPENBOOT_STORAGE_BAD_ARGUMENT
#define HANDOFF_MISSING OPENBOOT_STORAGE_UNSUPPORTED

typedef struct {
    CONST UINT8 *Blob;
    UINTN Size;
    UINT32 Start;
    UINT32 Offset;
} ADT_NODE;

static UINT32 adt_read32(CONST VOID *pointer)
{
    CONST UINT8 *p = pointer;
    return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) |
           ((UINT32)p[3] << 24);
}

static UINT64 adt_read64(CONST VOID *pointer)
{
    return (UINT64)adt_read32(pointer) | ((UINT64)adt_read32(pointer + 4) << 32);
}

static bool adt_range(UINTN size, UINTN offset, UINTN length)
{
    return (offset <= size) && (length <= size - offset);
}

static bool adt_node(ADT_NODE *node, UINT32 *property_count, UINT32 *child_count)
{
    if (!adt_range(node->Size, node->Offset, 8)) {
        fprintf(stderr, "node header out of range %u\n", node->Offset);
        return false;
    }
    *property_count = adt_read32(node->Blob + node->Offset);
    *child_count = adt_read32(node->Blob + node->Offset + 4);
    node->Offset += 8;
    if ((*property_count >= 0x10000) || (*child_count >= 0x10000)) {
        fprintf(stderr, "node counts out of range %u %u %u\n", node->Offset, *property_count, *child_count);
        return false;
    }
    return true;
}

static bool adt_property(ADT_NODE *node, char *name, CONST UINT8 **value, UINT32 *length)
{
    UINT32 size;
    if (!adt_range(node->Size, node->Offset, 36)) {
        fprintf(stderr, "property header out of range %u\n", node->Offset);
        return false;
    }
    memcpy(name, node->Blob + node->Offset, 32);
    size = adt_read32(node->Blob + node->Offset + 32) & 0x7fffffff;
    node->Offset += 36;
    if (!adt_range(node->Size, node->Offset, size)) {
        fprintf(stderr, "property value out of range %u size %x\n", node->Offset, size);
        return false;
    }
    *value = node->Blob + node->Offset;
    *length = size;
    node->Offset += (size + 3) & ~3U;
    return node->Offset <= node->Size;
}

static bool adt_get_child_count(ADT_NODE *node, UINT32 *count)
{
    UINT32 properties;
    if (!adt_node(node, &properties, count))
        return false;
    return true;
}

static bool adt_get_property(ADT_NODE *node, CONST char *wanted, CONST UINT8 **value,
                             UINT32 *length);

static bool adt_skip(ADT_NODE *node, UINTN depth);

static bool adt_skip_children(ADT_NODE *node, UINT32 children, UINTN depth)
{
    while (children--) {
        if (!adt_skip(node, depth + 1))
            return false;
    }
    return true;
}

static bool adt_skip(ADT_NODE *node, UINTN depth)
{
    UINT32 properties, children;
    char name[32];
    CONST UINT8 *value;
    UINT32 length;
    if ((depth > ADT_MAX_DEPTH) || !adt_node(node, &properties, &children))
        return false;
    while (properties--) {
        if (!adt_property(node, name, &value, &length))
            return false;
    }
    while (children--) {
        if (!adt_skip(node, depth + 1))
            return false;
    }
    return true;
}

static bool adt_named_child(ADT_NODE *node, CONST char *name, ADT_NODE *child)
{
    UINT32 properties, children;
    CONST UINT8 *value;
    UINT32 length;
    if (!adt_node(node, &properties, &children))
        return false;
    while (properties--) {
        char property_name[32];
        if (!adt_property(node, property_name, &value, &length))
            return false;
    }
    while (children--) {
        ADT_NODE candidate = *node;
        UINT32 candidate_offset = candidate.Offset;
        UINT32 candidate_properties, candidate_children;
        bool found = false;
        if (!adt_node(&candidate, &candidate_properties, &candidate_children))
            return false;
        while (candidate_properties--) {
            char property_name[32];
            if (!adt_property(&candidate, property_name, &value, &length))
                return false;
            if (!strcmp(property_name, "name") && (length <= 31)) {
                char node_name[32];
                memcpy(node_name, value, length);
                node_name[length] = 0;
                found = !strcmp(node_name, name);
            }
        }
        if (found) {
            candidate.Start = candidate_offset;
            candidate.Offset = candidate_offset;
            *child = candidate;
            return true;
        }
        if (!adt_skip_children(&candidate, candidate_children, 0))
            return false;
        *node = candidate;
    }
    return false;
}

static bool adt_find(ADT_NODE *root, CONST char *path, ADT_NODE *result)
{
    char component[32];
    ADT_NODE current = *root;
    while (*path == '/')
        path++;
    while (*path) {
        UINTN length = 0;
        while (path[length] && (path[length] != '/')) {
            if (length == 31)
                return false;
            component[length] = path[length];
            length++;
        }
        component[length] = 0;
        if (!adt_named_child(&current, component, &current))
            return false;
        path += length;
        while (*path == '/')
            path++;
    }
    *result = current;
    return true;
}

static bool adt_get_property(ADT_NODE *node, CONST char *wanted, CONST UINT8 **value,
                             UINT32 *length)
{
    UINT32 properties, children;
    char name[32];
    ADT_NODE scan = *node;
    scan.Offset = scan.Start;
    if (!adt_node(&scan, &properties, &children))
        return false;
    while (properties--) {
        if (!adt_property(&scan, name, value, length))
            return false;
        if (!strcmp(name, wanted))
            return true;
    }
    return false;
}

static bool adt_get_reg(ADT_NODE *node, UINTN index, UINT64 *address, UINT64 *size)
{
    CONST UINT8 *value;
    UINT32 length;
    if (!adt_get_property(node, "reg", &value, &length))
        return false;
    if ((length % 16) == 0) {
        if (index >= length / 16)
            return false;
        *address = adt_read64(value + index * 16);
        if (size)
            *size = adt_read64(value + index * 16 + 8);
        return true;
    }
    if ((length % 8) == 0) {
        if (index >= length / 8)
            return false;
        *address = adt_read32(value + index * 8);
        if (size)
            *size = adt_read32(value + index * 8 + 4);
        return true;
    }
    return false;
}

static bool adt_get_u32(ADT_NODE *node, CONST char *name, UINT32 *result)
{
    CONST UINT8 *value;
    UINT32 length;
    if (!adt_get_property(node, name, &value, &length) || (length != 4))
        return false;
    *result = adt_read32(value);
    return true;
}

static bool adt_get_u64(ADT_NODE *node, CONST char *name, UINT64 *result)
{
    CONST UINT8 *value;
    UINT32 length;
    if (!adt_get_property(node, name, &value, &length) || (length < 8))
        return false;
    *result = adt_read64(value);
    return true;
}

static bool adt_get_two_u32(ADT_NODE *node, CONST char *name, UINT32 *first,
                            UINT32 *second)
{
    CONST UINT8 *value;
    UINT32 length;
    if (!adt_get_property(node, name, &value, &length) || (length != 8))
        return false;
    *first = adt_read32(value);
    *second = adt_read32(value + 4);
    return true;
}

static UINT64 adt_cpu_address(UINT64 address)
{
    return address + 0x200000000ULL;
}

static bool adt_cpu_reg(ADT_NODE *node, UINTN index, UINT64 *address, UINT64 *size)
{
    if (!adt_get_reg(node, index, address, size))
        return false;
    *address = adt_cpu_address(*address);
    return true;
}

static UINT32 handoff_crc_update(UINT32 crc, CONST UINT8 *data, UINTN size)
{
    UINTN index, bit;
    for (index = 0; index < size; index++) {
        crc ^= data[index];
        for (bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1U)));
    }
    return ~crc;
}

/* the CRC of the whole handoff: the core up to the field, then everything behind the core */
static void handoff_seal(OPENBOOT_UEFI_HANDOFF *core)
{
    core->HandoffCrc32 = 0;
    core->HandoffCrc32 = handoff_crc_update(~0U, (CONST UINT8 *)core, OFFSET_OF(OPENBOOT_UEFI_HANDOFF, HandoffCrc32));
    core->HandoffCrc32 = handoff_crc_update(core->HandoffCrc32, (CONST UINT8 *)(core + 1), core->TotalSize - sizeof(*core));
}

static bool emit(VOID *output, UINTN capacity, UINTN *offset, CONST VOID *record, UINTN size)
{
    if (((size & 7) != 0) || !adt_range(capacity, *offset, size))
        return false;
    memcpy(output + *offset, record, size);
    *offset += size;
    return true;
}

/* Reads usb-drd<port> and its DART into the XHCI record. DartBase is reg[1]: the instance the debug core and the USB1 host program. */
static bool usb_port_read(ADT_NODE *root, UINT32 port, OPENBOOT_XHCI_EXTENSION *extension)
{
    ADT_NODE node, dart, mapper;
    char path[48];
    snprintf(path, sizeof(path), "arm-io/usb-drd%u", (unsigned)port);
    if (!adt_find(root, path, &node) ||
        !adt_cpu_reg(&node, 0, &extension->ControllerBase, &extension->ControllerSize)) {
        fprintf(stderr, "read %s reg failed\n", path);
        return false;
    }
    snprintf(path, sizeof(path), "arm-io/dart-usb%u", (unsigned)port);
    if (!adt_find(root, path, &dart) ||
        !adt_cpu_reg(&dart, 1, &extension->DartBase, NULL) ||
        !adt_get_u64(&dart, "vm-base", &extension->DartVmBase)) {
        fprintf(stderr, "read %s failed\n", path);
        return false;
    }
    snprintf(path, sizeof(path), "arm-io/dart-usb%u/mapper-usb%u", (unsigned)port, (unsigned)port);
    if (!adt_find(root, path, &mapper) || !adt_get_u32(&mapper, "reg", &extension->DartSid)) {
        fprintf(stderr, "read %s reg failed\n", path);
        return false;
    }
    return true;
}

/* A port is described to UEFI when the layout lists it, it is not the debug port and the ADT has its node. */
static bool xhci_port_described(ADT_NODE *root, CONST EDK2_HANDOFF_LAYOUT *layout, UINT32 port)
{
    ADT_NODE node;
    char path[48];
    if (!(layout->XhciPorts & (1U << port)))
        return false;
    if ((layout->Flags & EDK2_HANDOFF_LAYOUT_DEBUG) && (port == layout->DebugPort))
        return false;
    snprintf(path, sizeof(path), "arm-io/usb-drd%u", (unsigned)port);
    return adt_find(root, path, &node);
}

static bool usbpt_wanted(CONST EDK2_HANDOFF_LAYOUT *layout)
{
    return (layout->Flags & EDK2_HANDOFF_LAYOUT_USBPT) != 0;
}

static bool produce_xhci(ADT_NODE *root, CONST EDK2_HANDOFF_LAYOUT *layout,
                         VOID *output, UINTN capacity, UINTN *offset)
{
    for (UINT32 port = 0; port < 8; port++) {
        OPENBOOT_XHCI_EXTENSION extension = {0};
        if (!xhci_port_described(root, layout, port))
            continue;
        if (!usb_port_read(root, port, &extension))
            return false;
        extension.Header.Type = OPENBOOT_EXT_XHCI;
        extension.Header.Size = sizeof(extension);
        extension.ConfigBase = extension.ControllerBase;
        extension.ConfigSize = extension.ControllerSize;
        if (usbpt_wanted(layout) && (layout->UsbptPorts & (1U << port)))
            extension.Flags |= OPENBOOT_XHCI_EL2_DART;
        if (!emit(output, capacity, offset, &extension, sizeof(extension)))
            return false;
    }
    return true;
}

static bool produce_nvme(ADT_NODE *root, CONST EDK2_HANDOFF_LAYOUT *layout,
                         VOID *output, UINTN capacity, UINTN *offset)
{
    ADT_NODE node, sart;
    OPENBOOT_NVME_EXTENSION extension = {0};
    /* NVME_MED: EL2 owns the real ANS and the guest gets the vANS record instead (produce_vans); the real one is never described */
    if (layout->Flags & EDK2_HANDOFF_LAYOUT_VANS)
        return true;
    if (!adt_find(root, "arm-io/ans", &node) ||
        !adt_find(root, "arm-io/sart-ans", &sart) ||
        !adt_cpu_reg(&node, 9, &extension.NvmeBase, &extension.NvmeSize) ||
        !adt_cpu_reg(&node, 0, &extension.AscBase, &extension.AscSize) ||
        !adt_cpu_reg(&sart, 0, &extension.SartBase, &extension.SartSize))
        return false;
    extension.Header.Type = OPENBOOT_EXT_NVME;
    extension.Header.Size = sizeof(extension);
    /* ANS_NATIVE: the guest drives the controller; only under OpenBoot's EL2, which serves the info page (the validator's rule) */
    if ((layout->NvmeFlags & ~OPENBOOT_NVME_F_KNOWN) ||
        (layout->NvmeFlags && (!(layout->NvmeFlags & OPENBOOT_NVME_F_NATIVE) || !(layout->Flags & EDK2_HANDOFF_LAYOUT_EL2))))
        return false;
    extension.Flags = layout->NvmeFlags;
    extension.SartVersion = 4;
    extension.SartEntries = 16;
    extension.QueueEntries = 64;
    if (!adt_get_u32(&node, "nvme-queue-entries", &extension.QueueEntries))
        extension.QueueEntries = 64;
    if (extension.QueueEntries > 64)
        extension.QueueEntries = 64;
    if ((extension.QueueEntries < 2) ||
        (extension.QueueEntries & (extension.QueueEntries - 1)))
        return false;
    if (layout->FirmwarePairCount > 3)
        return false;
    extension.FirmwarePairCount = layout->FirmwarePairCount;
    if (extension.FirmwarePairCount) {
        if (!layout->FirmwarePairs)
            return false;
        memcpy(extension.FirmwarePairs, layout->FirmwarePairs,
               extension.FirmwarePairCount * sizeof(extension.FirmwarePairs[0]));
    }
    return emit(output, capacity, offset, &extension, sizeof(extension));
}

/*
 * OpenBoot-defined ADT property on the primary abbey PMU carrying the UTC
 * calendar zero of the PMU clock offset, in seconds. The observation zero point is
 * UNRESOLVED (SMC analysis), so no in-tree ADT carries this property and
 * the epoch path stays disabled until a proven source supplies it.
 */
#define OPENBOOT_RTC_CALENDAR_ZERO_PROPERTY  "openboot,rtc-calendar-zero"

/* The EL2 reader's assertion that the clock offset counts from the Unix epoch (design-rtc.md, [I]). */
static bool unix_zero(CONST EDK2_HANDOFF_LAYOUT *layout, UINT64 *calendar_zero)
{
    if (!(layout->Flags & EDK2_HANDOFF_LAYOUT_PMU_RTC_UNIX))
        return false;
    *calendar_zero = 0;
    return true;
}

static bool produce_rtc(ADT_NODE *root, CONST EDK2_HANDOFF_LAYOUT *layout,
                        VOID *output, UINTN capacity, UINTN *offset)
{
    ADT_NODE node;
    OPENBOOT_RTC_EXTENSION extension = {0};
    if (!adt_find(root, "cpus/cpu0", &node) ||
        !adt_get_u64(&node, "timebase-frequency", &extension.CounterFrequency))
        return false;
    extension.Header.Type = OPENBOOT_EXT_RTC;
    extension.Header.Size = sizeof(extension);
    extension.CounterValue = layout->RtcCounterValue;

    /*
     * EpochSeconds is emitted only when the whole documented chain is
     * present on this machine; any missing link fails closed and leaves
     * OPENBOOT_RTC_EPOCH_VALID clear (the previous behavior):
     *  - the caller hands in a validated PMU reading (the stage-1 producer
     *    has no SPMI transport of its own yet);
     *  - the primary abbey PMU carries the proven register layout
     *    (info-rtc = 0x2002, info-clock_offset = {0x2100, count 6});
     *  - an explicit calendar-zero ADT property names the UTC base. The
     *    calendar zero is UNRESOLVED in the observation, so this property is the
     *    only accepted source and it must be backed by evidence.
     */
    if (layout->Flags & EDK2_HANDOFF_LAYOUT_PMU_RTC_VALID) {
        UINT32 rtc_base, offset_base, offset_count;
        UINT64 calendar_zero;
        if (adt_find(root, "arm-io/nub-spmi0/spmi-abbeyL1", &node) &&
            adt_get_u32(&node, "info-rtc", &rtc_base) && (rtc_base == 0x2002) &&
            adt_get_two_u32(&node, "info-clock_offset", &offset_base,
                            &offset_count) &&
            (offset_base == 0x2100) && (offset_count == 6) &&
            (adt_get_u64(&node, OPENBOOT_RTC_CALENDAR_ZERO_PROPERTY,
                         &calendar_zero) ||
             unix_zero(layout, &calendar_zero))) {
            OPENBOOT_PMU_RTC_EPOCH_INPUT input = {
                .UpcountTicks = layout->RtcUpcountTicks,
                .OffsetTicks = layout->RtcOffsetTicks,
                .CalendarZero = (INT64)calendar_zero,
            };
            UINT64 epoch;
            if (PmuRtcComputeEpochSeconds(&input, &epoch) == EFI_SUCCESS) {
                extension.EpochSeconds = epoch;
                extension.Flags |= OPENBOOT_RTC_EPOCH_VALID;
            }
        }
    }
    return emit(output, capacity, offset, &extension, sizeof(extension));
}

static bool produce_nvstore(ADT_NODE *root, VOID *output, UINTN capacity, UINTN *offset)
{
    ADT_NODE node;
    OPENBOOT_NVSTORE_EXTENSION extension = {0};
    UINT64 anvram_base, anvram_size;
    UINT32 nclk_hz, period_ns, spi_clock_hz;
    if (!adt_find(root, "arm-io/qspi", &node) ||
        !adt_cpu_reg(&node, 0, &extension.ControllerPBase, NULL) ||
        !adt_cpu_reg(&node, 1, &extension.ControllerCBase, NULL) ||
        !adt_find(root, "arm-io/qspi/spinor/anvram", &node) ||
        !adt_get_reg(&node, 0, &anvram_base, &anvram_size) ||
        (anvram_size < 0x21000))
        return false;
    extension.Header.Type = OPENBOOT_EXT_NVSTORE;
    extension.Header.Size = sizeof(extension);
    extension.VariableBase = anvram_base;
    extension.VariableSize = 0x10000;
    extension.FtwWorkingBase = extension.VariableBase + extension.VariableSize;
    extension.FtwWorkingSize = 0x1000;
    extension.FtwSpareBase = extension.FtwWorkingBase + extension.FtwWorkingSize;
    extension.FtwSpareSize = 0x10000;
    extension.EraseSize = 0x1000;
    extension.JedecId = 0xC88317;
    extension.SectorCount = 2048;
    extension.PageSize = 256;
    extension.BlockEraseSize = 0x10000;
    if (edk2_nvstore_clocks_from_adt(root->Blob, root->Size, &nclk_hz,
                                     &period_ns, &spi_clock_hz)) {
        extension.NclkHz = nclk_hz;
        extension.SpiClockPeriodNs = period_ns;
        extension.SpiClockHz = spi_clock_hz;
        extension.Flags |= OPENBOOT_NVSTORE_CLOCK_CONFIGURED;
    }
    return emit(output, capacity, offset, &extension, sizeof(extension));
}

// INFERRED (see uefi/notes/qspi-clocks.md): base of the arm-io clock-id
// space covered by the clock-frequencies table. 0x100 is the only base that
// maps every named entry onto a real device family (qspi 0x1b8, SPI 0x1c0-0x1c6,
// uart 0x1c9); 0x184 is the documented runner-up candidate.
#define ADT_CLOCK_ID_BASE 0x100U
#define ADT_NCLK_MARKER 2U

bool edk2_nvstore_clocks_from_adt(CONST VOID *Adt, UINTN AdtSize,
                                  UINT32 *NclkHz, UINT32 *SpiClockPeriodNs,
                                  UINT32 *SpiClockHz)
{
    ADT_NODE root = {(CONST UINT8 *)Adt, AdtSize, 0, 0};
    ADT_NODE arm_io, qspi, spinor;
    CONST UINT8 *freqs, *markers, *ids, *reg;
    UINT32 freq_len, marker_len, id_len, reg_len;
    UINT32 nclk_hz = 0, period_ns = 0;

    if ((NclkHz == NULL) || (SpiClockPeriodNs == NULL) || (SpiClockHz == NULL))
        return false;
    *NclkHz = 0;
    *SpiClockPeriodNs = 0;
    *SpiClockHz = 0;
    if (!adt_find(&root, "arm-io", &arm_io) ||
        !adt_get_property(&arm_io, "clock-frequencies", &freqs, &freq_len) ||
        !adt_get_property(&arm_io, "clock-frequencies-nclk", &markers, &marker_len) ||
        !adt_find(&root, "arm-io/qspi", &qspi) ||
        !adt_get_property(&qspi, "clock-ids", &ids, &id_len) ||
        !adt_find(&root, "arm-io/qspi/spinor", &spinor) ||
        !adt_get_property(&spinor, "reg", &reg, &reg_len) || (reg_len < 0x20))
        return false;
    if (((freq_len & 3) != 0) || ((marker_len & 3) != 0) || ((id_len & 3) != 0) ||
        (freq_len == 0) || (marker_len < freq_len))
        return false;
    // AppleARMIO::getClockFrequency: first clock-id whose (id - base) index
    // hits an entry the clock-frequencies-nclk table marks as nclk (2).
    for (UINT32 index = 0; index < id_len / 4; index++) {
        UINT32 id = adt_read32(ids + index * 4);
        UINT32 entry;
        if (id < ADT_CLOCK_ID_BASE)
            continue;
        entry = id - ADT_CLOCK_ID_BASE;
        if ((entry >= freq_len / 4) || (adt_read32(markers + entry * 4) != ADT_NCLK_MARKER))
            continue;
        nclk_hz = adt_read32(freqs + entry * 4);
        break;
    }
    // the vendor SPI driver copies the 32-byte spinor reg into the
    // SPI config; the controller treats config+4 (word0 byte 4) as the
    // SCLK target period in nanoseconds.
    period_ns = reg[4];
    if (nclk_hz && period_ns) {
        UINT32 spi_clock_hz = (UINT32)(1000000000ULL / period_ns);
        if (!OpenBootNvStoreClocksValid(nclk_hz, period_ns, spi_clock_hz))
            return false;
        *NclkHz = nclk_hz;
        *SpiClockPeriodNs = period_ns;
        *SpiClockHz = spi_clock_hz;
        return true;
    }
    return false;
}

static bool produce_smp(ADT_NODE *root, CONST EDK2_HANDOFF_LAYOUT *layout,
                        VOID *output, UINTN capacity, UINTN *offset)
{
    ADT_NODE node;
    OPENBOOT_SMP_EXTENSION extension = {0};
    UINT32 reg;
    if (!adt_find(root, "cpus", &node))
        return false;
    if (!adt_get_child_count(&node, &extension.CpuCount))
        return false;
    if ((extension.CpuCount == 0) || (extension.CpuCount > 18))
        return false;
    if ((layout->Flags & EDK2_HANDOFF_LAYOUT_DEBUG) && (layout->DebugCpuIndex != -1)) {
        if (layout->DebugCpuIndex != (INT32)extension.CpuCount - 1)
            return false;
        extension.CpuCount--;
    }
    /* The guest gets the alive prefix below the held cores (the caller's smp_guest_cpus), not every non-debug core. */
    if ((layout->GuestCpuCount == 0) || (layout->GuestCpuCount > extension.CpuCount))
        return false;
    /* The service core is held like the debug core: a list that reaches it would hand it to the guest (PSCI, MADT, vGIC follow this
     * count). Exit path: when it is released, ServiceCpuIndex is -1 and the prefix grows, nothing renumbers. */
    if ((layout->ServiceCpuIndex >= 0) && ((UINT32)layout->ServiceCpuIndex < layout->GuestCpuCount))
        return false;
    extension.CpuCount = layout->GuestCpuCount;
    extension.Header.Type = OPENBOOT_EXT_SMP;
    extension.Header.Size = sizeof(extension);
    extension.BootCpuIndex = boot_cpu_idx;
    if (extension.BootCpuIndex >= extension.CpuCount)
        return false;
    for (UINTN cpu = 0; cpu < extension.CpuCount; cpu++) {
        char path[32];
        snprintf(path, sizeof(path), "cpus/cpu%u", (unsigned)cpu);
        if (!adt_find(root, path, &node))
            return false;
        if (!adt_get_u32(&node, "reg", &reg) ||
            !adt_get_u64(&node, "cpu-impl-reg", &extension.Cpus[cpu].ImplReg))
            return false;
        /* The architectural MPIDR the guest matches redistributors against comes from the
         * started core's spin-table entry, never from the ADT "reg" (an index, 0/1/2, which
         * cannot match any real MPIDR and strands the OS's redistributor walk). A core with no
         * entry has not started: fail rather than publish a wrong value. */
        extension.Cpus[cpu].Mpidr = smp_get_mpidr(cpu);
        if (!extension.Cpus[cpu].Mpidr)
            return false;
        extension.Cpus[cpu].ReleaseAddress = smp_get_release_addr(cpu);
        if (!extension.Cpus[cpu].ReleaseAddress)
            return false;
    }
    return emit(output, capacity, offset, &extension, sizeof(extension));
}

/*
 * OPENBOOT_EXT_CPUSPEED (type 19): the numbers behind the CPU speed and name Windows shows (SMBIOS Type 4/Type 7 in the firmware).
 * Cluster ids and the guest CPU to cluster map come from cpus/cpuN (cluster-id, l2-cache-size, cluster-type); a cluster's p-state
 * table is /arm-io/pmgr voltage-states<D>-sram where D is the perf-domain id that pmgr `acc-clusters` pairs with the cluster (8-byte
 * entries, D in byte 0, cluster id in byte 1: 0x16/0x117/0x205 on T6050 for clusters 0/1/2, the domains MCPU0/MCPU1/PCPU). The
 * boot speed is the table row the cluster's PSC word names (layout CpuSpeedPsc, read by the caller under a fault guard); the maximum
 * is the table's top state. A
 * cluster with no table, no read or a PSC word that names no row is published as unknown, not guessed. Returns false only when the
 * record could not be written (output full); an ADT that does not describe the clusters omits the record and returns true.
 */
static bool cpuspeed_read_cpus(ADT_NODE *root, UINT32 cpus, OPENBOOT_CPUSPEED_EXTENSION *record)
{
    bool set[OPENBOOT_CPUSPEED_MAX_CLUSTERS] = {false};
    UINT32 highest = 0;
    for (UINT32 cpu = 0; cpu < cpus; cpu++) {
        char path[32];
        ADT_NODE node;
        CONST UINT8 *type;
        UINT32 type_length, id, l2, flags;
        OPENBOOT_CPUSPEED_CLUSTER *cluster;
        snprintf(path, sizeof(path), "cpus/cpu%u", (unsigned)cpu);
        if (!adt_find(root, path, &node) || !adt_get_u32(&node, "cluster-id", &id) ||
            !adt_get_u32(&node, "l2-cache-size", &l2) ||
            !adt_get_property(&node, "cluster-type", &type, &type_length) || (type_length == 0))
            return false;
        if ((id >= OPENBOOT_CPUSPEED_MAX_CLUSTERS) || (l2 == 0))
            return false;
        flags = (type[0] == 'P') ? OPENBOOT_CPUSPEED_CL_P : 0;
        cluster = &record->Clusters[id];
        if (set[id]) {
            if ((cluster->L2CacheSize != l2) || ((cluster->Flags & OPENBOOT_CPUSPEED_CL_P) != flags))
                return false;
        } else {
            cluster->ClusterId = id;
            cluster->Flags = flags;
            cluster->L2CacheSize = l2;
            set[id] = true;
        }
        cluster->CpuCount++;
        record->CpuCluster[cpu] = (UINT8)id;
        if (id > highest)
            highest = id;
    }
    for (UINT32 id = 0; id <= highest; id++) {
        if (!set[id])
            return false; // cluster ids must be dense from 0
    }
    record->ClusterCount = highest + 1;
    return true;
}

/* The cluster's table into khz[]; returns its row count, 0 when pmgr does not pair the cluster with a table or the table is not
 * 8-byte rows of strictly increasing kHz. */
static UINT32 cpuspeed_read_table(ADT_NODE *pmgr, UINT32 cluster, UINT32 *khz)
{
    CONST UINT8 *acc, *value;
    UINT32 acc_length, length, domain = 0, found = 0, n;
    char name[40];
    if (!adt_get_property(pmgr, "acc-clusters", &acc, &acc_length) || (acc_length == 0) || ((acc_length % 8) != 0))
        return 0;
    for (UINT32 entry = 0; entry < acc_length / 8; entry++) {
        UINT32 v = adt_read32(acc + entry * 8);
        if (((v >> 8) & 0xff) == cluster) {
            domain = v & 0xff;
            found++;
        }
    }
    if (found != 1)
        return 0;
    snprintf(name, sizeof(name), "voltage-states%u-sram", (unsigned)domain);
    if (!adt_get_property(pmgr, name, &value, &length) || (length == 0) || ((length % 8) != 0))
        return 0;
    n = length / 8;
    if (n > CPUSPEED_MAX_STATES)
        return 0;
    for (UINT32 i = 0; i < n; i++)
        khz[i] = adt_read32(value + i * 8);
    return cpuspeed_table_ok(khz, n) ? n : 0;
}

static bool produce_cpuspeed(ADT_NODE *root, CONST EDK2_HANDOFF_LAYOUT *layout,
                             VOID *output, UINTN capacity, UINTN *offset)
{
    OPENBOOT_CPUSPEED_EXTENSION record = {0};
    ADT_NODE pmgr;
    CONST UINT8 *platform = NULL;
    UINT32 platform_length = 0, cpus = layout->GuestCpuCount;
    if (!(layout->Flags & EDK2_HANDOFF_LAYOUT_CPUSPEED))
        return true;
    if ((cpus == 0) || (cpus > sizeof(record.CpuCluster)))
        return true;
    record.Header.Type = OPENBOOT_EXT_CPUSPEED;
    record.Header.Size = sizeof(record);
    record.Version = OPENBOOT_CPUSPEED_VERSION;
    record.CpuCount = cpus;
    if (!cpuspeed_read_cpus(root, cpus, &record))
        return true;
    if (!adt_get_property(root, "platform-name", &platform, &platform_length))
        platform = NULL;
    cpuspeed_name((CONST char *)platform, platform_length, (char *)record.Name, sizeof(record.Name));
    if (!adt_find(root, "arm-io/pmgr", &pmgr))
        pmgr.Blob = NULL;
    for (UINT32 id = 0; id < record.ClusterCount; id++) {
        OPENBOOT_CPUSPEED_CLUSTER *cluster = &record.Clusters[id];
        struct cpuspeed_out out;
        UINT32 khz[CPUSPEED_MAX_STATES];
        UINT32 n = pmgr.Blob ? cpuspeed_read_table(&pmgr, id, khz) : 0;
        bool psc_ok = (id < EDK2_HANDOFF_CPUSPEED_CLUSTERS) && ((layout->CpuSpeedPscValid >> id) & 1);
        cpuspeed_resolve(psc_ok, psc_ok ? layout->CpuSpeedPsc[id] : 0, khz, n, &out);
        cluster->Flags |= out.flags;
        cluster->BootMhz = out.boot_mhz;
        cluster->MaxMhz = out.max_mhz;
        cluster->PstateIndex = out.index;
        cluster->PscRaw = out.psc_raw;
    }
    return emit(output, capacity, offset, &record, sizeof(record));
}

/*
 * OPENBOOT_EXT_CPUPERF from the ADT (D§6.5). Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2
 * (ACPI CPPC with EL2-backed registers), later a native Windows driver.
 *
 * The cpus/cpuN cluster-id, cluster-type and l2-cache-size properties and the /arm-io/pmgr table names below are PROVEN to exist with
 * these values in <repo>/out/adt.runtime.bin (read 2026-11-11). Which voltage-statesN-sram table belongs
 * to which cluster ID is INFERRED-M (recon-t6050-pstate.md Q1, Q6): the record is therefore built only when the table has the T6050
 * length and first row and the cluster-type of the cluster agrees with the table (P only for voltage-states5-sram), and a mismatch
 * omits the record instead of trusting the mapping. Stage 2 fields (Flags, CppcBase, CppcSize)
 * stay 0.
 *
 * Returns false only when the record could not be written (output full); every ADT mismatch leaves no record and returns true.
 */
#define CPUPERF_ADT_CLUSTERS 3U

typedef struct {
    CONST char *Table;       // /arm-io/pmgr property, indexed by cluster ID
    UINT32 StateCount;       // rows, 8 bytes each
    UINT32 FirstKhz;         // first little-endian u32 of row 0
    UINT32 Flags;            // expected OPENBOOT_CPUPERF_CL_P bit of the cluster that gets the table (cluster-type 'P' <-> the P table)
} CPUPERF_ADT_TABLE;

static CONST CPUPERF_ADT_TABLE cpuperf_adt_table[CPUPERF_ADT_CLUSTERS] = {
    {"voltage-states22-sram", 15, 1344000, 0},
    {"voltage-states23-sram", 15, 1344000, 0},
    {"voltage-states5-sram", 20, 1308000, OPENBOOT_CPUPERF_CL_P},
};

static bool cpuperf_read_cpus(ADT_NODE *root, UINT32 cpus, OPENBOOT_CPUPERF_EXTENSION *record)
{
    bool set[OPENBOOT_CPUPERF_MAX_CLUSTERS] = {false};
    UINT32 highest = 0;
    for (UINT32 cpu = 0; cpu < cpus; cpu++) {
        char path[32];
        ADT_NODE node;
        CONST UINT8 *type;
        UINT32 type_length, id, l2, flags;
        OPENBOOT_CPUPERF_CLUSTER *cluster;
        snprintf(path, sizeof(path), "cpus/cpu%u", (unsigned)cpu);
        if (!adt_find(root, path, &node) || !adt_get_u32(&node, "cluster-id", &id) ||
            !adt_get_u32(&node, "l2-cache-size", &l2) ||
            !adt_get_property(&node, "cluster-type", &type, &type_length) || (type_length == 0))
            return false;
        // At most 4 clusters fit the record; only IDs 0..2 have a known table (cluster 3 would have none).
        if ((id >= CPUPERF_ADT_CLUSTERS) || (l2 == 0))
            return false;
        flags = (type[0] == 'P') ? OPENBOOT_CPUPERF_CL_P : 0;
        cluster = &record->Clusters[id];
        if (set[id]) {
            if ((cluster->L2CacheSize != l2) || (cluster->Flags != flags))
                return false;
        } else {
            cluster->ClusterId = id;
            cluster->Flags = flags;
            cluster->L2CacheSize = l2;
            set[id] = true;
        }
        record->CpuCluster[cpu] = (UINT8)id;
        if (id > highest)
            highest = id;
    }
    for (UINT32 id = 0; id <= highest; id++) {
        if (!set[id])
            return false;                 // cluster IDs must be dense from 0
    }
    record->ClusterCount = highest + 1;
    return true;
}

static bool cpuperf_read_table(ADT_NODE *pmgr, UINT32 id, OPENBOOT_CPUPERF_CLUSTER *cluster, UINT32 ceiling_override)
{
    CONST CPUPERF_ADT_TABLE *want = &cpuperf_adt_table[id];
    CONST UINT8 *value;
    UINT32 length;
    if (!adt_get_property(pmgr, want->Table, &value, &length) || (length != want->StateCount * 8))
        return false;
    // The table-to-cluster mapping is INFERRED-M; the cluster-type read from the cpus nodes (PROVEN property) must agree with it,
    // else a P cluster with the M table (or the reverse) would be described to the PPTT and the stage-2 _CPC (T16 review S1).
    if (cluster->Flags != want->Flags)
        return false;
    if (adt_read32(value) != want->FirstKhz)
        return false;
    for (UINT32 state = 0; state < want->StateCount; state++) {
        UINT32 khz = adt_read32(value + state * 8);
        // The validator needs a strictly increasing, nonzero table; refuse here so a bad table cannot fail the whole handoff.
        if ((khz == 0) || ((state > 0) && (khz <= cluster->StateKhz[state - 1])))
            return false;
        cluster->StateKhz[state] = khz;
    }
    cluster->StateCount = want->StateCount;
    cluster->CeilingIndex = ceiling_override ? ceiling_override : CPUPERF_HANDOFF_CEIL_IDX;
    if (cluster->CeilingIndex >= cluster->StateCount)
        return false;
    return true;
}

static bool produce_cpuperf(ADT_NODE *root, CONST EDK2_HANDOFF_LAYOUT *layout,
                            VOID *output, UINTN capacity, UINTN *offset)
{
    OPENBOOT_CPUPERF_EXTENSION record = {0};
    ADT_NODE pmgr;
    UINT32 cpus = layout->GuestCpuCount;
    if ((cpus == 0) || (cpus > sizeof(record.CpuCluster)))
        return true;
    record.Header.Type = OPENBOOT_EXT_CPUPERF;
    record.Header.Size = sizeof(record);
    record.Version = OPENBOOT_CPUPERF_VERSION;
    record.CpuCount = cpus;
    if (!cpuperf_read_cpus(root, cpus, &record) || !adt_find(root, "arm-io/pmgr", &pmgr))
        return true;
    for (UINT32 id = 0; id < record.ClusterCount; id++) {
        // CPUPERF_CPPC: _CPC Highest = Nominal = the table state the cluster is advertised up to (M 14, P 18; the P table's 4608 MHz state
        // never took effect on hardware), and the stage-2 window of cppc_model.h is declared.
        UINT32 top = 0;
        if (layout->Flags & EDK2_HANDOFF_LAYOUT_CPPC)
            top = (record.Clusters[id].Flags & OPENBOOT_CPUPERF_CL_P) ? CPPC_HANDOFF_MAX_IDX_P : CPPC_HANDOFF_MAX_IDX_M;
        if (!cpuperf_read_table(&pmgr, id, &record.Clusters[id], top))
            return true;
    }
    if (layout->Flags & EDK2_HANDOFF_LAYOUT_CPPC) {
        record.Flags |= OPENBOOT_CPUPERF_CPPC_VALID;
        record.CppcBase = CPPC_HANDOFF_WIN_BASE;
        record.CppcSize = CPPC_HANDOFF_WIN_SIZE;
    }
    return emit(output, capacity, offset, &record, sizeof(record));
}

bool edk2_handoff_aic_base(CONST VOID *Adt, UINTN AdtSize, UINT64 *Base, UINT64 *Size)
{
    ADT_NODE root = {(CONST UINT8 *)Adt, AdtSize, 0, 0};
    ADT_NODE node;
    UINT64 base, size;
    if (!Adt || !Base || !adt_find(&root, "arm-io/aic", &node) || !adt_cpu_reg(&node, 0, &base, &size))
        return false;
    *Base = base;
    if (Size)
        *Size = size;
    return true;
}

static bool produce_aic(ADT_NODE *root, OPENBOOT_UEFI_HANDOFF *core,
                        VOID *output, UINTN capacity, UINTN *offset)
{
    ADT_NODE node, cpu;
    OPENBOOT_AIC_EXTENSION extension = {0};
    UINT32 main_cpus;
    struct dl_topology topology;
    if (!adt_find(root, "arm-io/aic", &node) ||
        !adt_cpu_reg(&node, 0, &core->AicBase, &core->AicSize) ||
        !adt_get_u64(&node, "aic-iack-offset", &core->AicIackOffset) ||
        !adt_get_u32(&node, "aic-rev", &extension.Revision) ||
        !adt_get_u64(&node, "aic-die-offset-stride", &extension.DieOffsetStride) ||
        !adt_get_u64(&node, "aic-soc-offset-stride", &extension.SocOffsetStride) ||
        !adt_get_u32(&node, "#main-cpus", &main_cpus))
        return false;
    extension.Header.Type = OPENBOOT_EXT_AIC;
    extension.Header.Size = sizeof(extension);
    extension.VectorCount = main_cpus;
    /* The vector count is the ADT's #main-cpus, bounded by the record's array (the ABI holds 18); it was refused unless 18 (device-config C2). */
    if (extension.VectorCount == 0 || extension.VectorCount > sizeof(extension.Vectors) / sizeof(extension.Vectors[0]))
        return false;
    dl_topo_init(&topology);
    for (UINTN index = 0; index < extension.VectorCount; index++) {
        char path[32];
        UINT32 vector, reg;
        snprintf(path, sizeof(path), "cpus/cpu%u", (unsigned)index);
        if (!adt_find(root, path, &cpu) ||
            !adt_get_u32(&cpu, "interrupts", &vector) ||
            !adt_get_u32(&cpu, "reg", &reg))
            return false;
        extension.Vectors[index] = vector;
        if (dl_topo_add(&topology, reg) != DL_OK)
            return false;
    }
    /* The cluster count is derived from the cpus' reg (cluster = reg >> 8, dense from 0), no longer required to be 3. */
    if (dl_topo_finish(&topology) != DL_OK)
        return false;
    extension.ClusterCount = topology.cluster_count;
    extension.Cap0 = read32(core->AicBase + 4);
    extension.MaxNumIrq = read32(core->AicBase + 0xc);
    extension.IrqCount = extension.Cap0 & 0xffff;
    if (!extension.IrqCount || !(extension.MaxNumIrq & 0xffff))
        return false;
    //
    // TimerVector/TimerFlags stay zero: the observation does not source any AIC timer
    // vector (the purpose of the per-core vectors 69..148 is UNRESOLVED and
    // the generic timer is FIQ-class, not an AIC line). OPENBOOT_AIC_TIMER_VALID
    // may be set only after a read-only measurement confirms which
    // per-core vector the non-secure EL1 physical timer raises; see
    // uefi/notes/timer-gtdt.md for the exact procedure. Until then no GTDT
    // is published and behavior is unchanged.
    //
    extension.TimerVector = 0;
    extension.TimerFlags = 0;
    core->AicIrqsPerDie = extension.IrqCount;
    core->AicDieCount = 1;
    core->AicMaskSetOffset = 0x14400;
    core->AicMaskClearOffset = 0x14600;
    core->AicMaskSetStride = 0x4a00;
    core->AicMaskClearStride = 0x4a00;
    core->AicGlobalConfigOffset = 0x14;
    core->Flags |= OPENBOOT_HANDOFF_HAS_AIC;
    return emit(output, capacity, offset, &extension, sizeof(extension));
}

static bool produce_debug(ADT_NODE *root, CONST OPENBOOT_UEFI_HANDOFF *core,
                          CONST EDK2_HANDOFF_LAYOUT *layout,
                          VOID *output, UINTN capacity, UINTN *offset)
{
    ADT_NODE node;
    OPENBOOT_XHCI_EXTENSION usb = {0};
    OPENBOOT_DEBUG_EXTENSION extension = {0};
    char path[32];
    UINT32 reg;
    if (!(layout->Flags & EDK2_HANDOFF_LAYOUT_DEBUG))
        return true;
    /* The measured MPIDR, not the ADT "reg" (an index): the guest's list is checked against this value. No debug core (DebugCpuIndex -1): none, and the
     * record says so with 0. */
    if ((layout->DebugCpuIndex == -1) != (layout->DebugCpuMpidr == 0))
        return false;
    if (!layout->DebugRangeCount || (layout->DebugRangeCount > OPENBOOT_DEBUG_MAX_RANGES))
        return false;
    if (layout->DebugCpuIndex != -1) {
        snprintf(path, sizeof(path), "cpus/cpu%u", (unsigned)layout->DebugCpuIndex);
        if (!adt_find(root, path, &node) || !adt_get_u32(&node, "reg", &reg))
            return false;
    }
    if (!usb_port_read(root, layout->DebugPort, &usb))
        return false;
    for (UINT32 index = 0; index < layout->DebugRangeCount; index++) {
        CONST OPENBOOT_DEBUG_RANGE *range = &layout->DebugRanges[index];
        CONST char *with = NULL;
        if (dbg_ranges_overlap(range->Base, range->Size, core->SystemMemoryBase, core->SystemMemorySize))
            with = "SystemMemory";
        else if ((core->Flags & OPENBOOT_HANDOFF_HAS_FRAME_BUFFER) &&
                 dbg_ranges_overlap(range->Base, range->Size, core->FrameBufferBase, core->FrameBufferSize))
            with = "the frame buffer";
        else if ((core->Flags & OPENBOOT_HANDOFF_HAS_AIC) &&
                 dbg_ranges_overlap(range->Base, range->Size, core->AicBase, core->AicSize))
            with = "the AIC";
        if (with) {
            fprintf(stderr, "producer debug: range %u overlaps %s\n", (unsigned)index, with);
            return false;
        }
        extension.Ranges[index] = *range;
    }
    extension.Header.Type = OPENBOOT_EXT_DEBUG;
    extension.Header.Size = sizeof(extension);
    extension.CpuMpidr = layout->DebugCpuMpidr;
    extension.ControllerBase = usb.ControllerBase;
    extension.DartBase = usb.DartBase;
    extension.RangeCount = layout->DebugRangeCount;
    return emit(output, capacity, offset, &extension, sizeof(extension));
}

static bool produce_el2(CONST OPENBOOT_UEFI_HANDOFF *core, CONST EDK2_HANDOFF_LAYOUT *layout,
                        VOID *output, UINTN capacity, UINTN *offset)
{
    OPENBOOT_EL2_EXTENSION extension = {0};
    if (!(layout->Flags & EDK2_HANDOFF_LAYOUT_EL2))
        return true;
    if (core->PsciConduit != OPENBOOT_PSCI_CONDUIT_HVC)
        return false;
    extension.Header.Type = OPENBOOT_EXT_EL2;
    extension.Header.Size = sizeof(extension);
    extension.Version = OPENBOOT_EL2_VERSION;
    extension.Flags = layout->El2Flags;
    extension.FiqDoneFid = EL2_HVC_FID_FIQ_DONE;
    return emit(output, capacity, offset, &extension, sizeof(extension));
}

static bool produce_vxhci(CONST OPENBOOT_UEFI_HANDOFF *core, CONST EDK2_HANDOFF_LAYOUT *layout,
                          VOID *output, UINTN capacity, UINTN *offset)
{
    OPENBOOT_VXHCI_EXTENSION extension = {0};
    UINT64 base = layout->VxhciBase;
    if ((layout->Flags & (EDK2_HANDOFF_LAYOUT_EL2 | EDK2_HANDOFF_LAYOUT_VXHCI)) !=
        (EDK2_HANDOFF_LAYOUT_EL2 | EDK2_HANDOFF_LAYOUT_VXHCI))
        return true;
    /* The same rules as OpenBootHandoffValidate: a window the guest could not use is a build failure. */
    if (core->PsciConduit != OPENBOOT_PSCI_CONDUIT_HVC || base == 0 || (base & 0xFFFF) != 0 ||
        layout->VxhciIntid < 32 || layout->VxhciIntid > 1019)
        return false;
    if (base < core->SystemMemoryBase + core->SystemMemorySize && core->SystemMemoryBase < base + 0x10000ULL)
        return false;
    extension.Header.Type = OPENBOOT_EXT_VXHCI;
    extension.Header.Size = sizeof(extension);
    extension.Version = OPENBOOT_VXHCI_VERSION;
    extension.Intid = layout->VxhciIntid;
    extension.Base = base;
    extension.Size = 0x10000ULL;
    return emit(output, capacity, offset, &extension, sizeof(extension));
}

#ifdef EDK2_HANDOFF_WLAN /* WLAN_BOOT images (openboot/Makefile) only: the probe image's layout has no room for it */
static bool produce_wlan(CONST OPENBOOT_UEFI_HANDOFF *core, CONST EDK2_HANDOFF_LAYOUT *layout,
                         VOID *output, UINTN capacity, UINTN *offset)
{
    OPENBOOT_WLAN_EXTENSION extension = {0};
    UINT64 base = layout->WlanEcamBase, bar = layout->WlanBarBase, size = layout->WlanBarSize;
    if (!(layout->Flags & EDK2_HANDOFF_LAYOUT_WLAN))
        return true;
    /* The same rules as OpenBootHandoffValidate: a window the guest could not use is a build failure. */
    if (!(layout->Flags & EDK2_HANDOFF_LAYOUT_EL2) || core->PsciConduit != OPENBOOT_PSCI_CONDUIT_HVC || base == 0 ||
        (base & (OPENBOOT_WLAN_ECAM_SIZE - 1)) != 0 || size < 16 || (size & (size - 1)) != 0 || (bar & (size - 1)) != 0 || bar == 0 ||
        layout->WlanHvcFid == 0 || OPENBOOT_WLAN_MSI_SPI_BASE + (UINT64)layout->WlanMsiSpiCount > OPENBOOT_WLAN_MSI_SPI_END)
        return false;
    if (base < core->SystemMemoryBase + core->SystemMemorySize && core->SystemMemoryBase < base + OPENBOOT_WLAN_ECAM_SIZE)
        return false;
    extension.Header.Type = OPENBOOT_EXT_WLAN;
    extension.Header.Size = sizeof(extension);
    extension.Version = OPENBOOT_WLAN_VERSION;
    /* a WLAN_BOOT image always serves the GICv2m frame above the ECAM window (wlan_boot.h WLAN_BOOT_MSI_*) */
    extension.Flags = (layout->WlanHasBdAddr ? OPENBOOT_WLAN_HAS_BDADDR : 0) | OPENBOOT_WLAN_HAS_MSI_FRAME | (layout->WlanPinRequired ? OPENBOOT_WLAN_PIN_REQUIRED : 0);
    extension.EcamBase = base;
    extension.EcamSize = OPENBOOT_WLAN_ECAM_SIZE;
    extension.HvcFid = layout->WlanHvcFid;
    extension.BarBase = bar;
    extension.BarSize = size;
    extension.DmaOffset = layout->WlanDmaOffset;
    /* the frame's size: 0 for the 32-SPI frame, so the record of such an image is the one an FD that predates the field takes */
    extension.MsiSpiCount = layout->WlanMsiSpiCount == OPENBOOT_WLAN_MSI_SPI_COUNT ? 0 : layout->WlanMsiSpiCount;
    if (layout->WlanHasBdAddr)
        memcpy(extension.BdAddr, layout->WlanBdAddr, sizeof(extension.BdAddr));
    if (layout->WlanN1Size) {
        static const UINT8 zero[16] = {0};

        if (!memcmp(layout->WlanEspGuid, zero, 16))
            return false; /* a pin without its ESP: the slot parser refuses this too */
        extension.N1Size = layout->WlanN1Size;
        memcpy(extension.N1Pin, layout->WlanN1Pin, sizeof(extension.N1Pin));
        memcpy(&extension.EspGuid, layout->WlanEspGuid, 16);
    }
    return emit(output, capacity, offset, &extension, sizeof(extension));
}
#endif

static bool produce_vans(CONST OPENBOOT_UEFI_HANDOFF *core, CONST EDK2_HANDOFF_LAYOUT *layout,
                         VOID *output, UINTN capacity, UINTN *offset)
{
    OPENBOOT_VANS_EXTENSION extension = {0};
    UINT64 base = layout->VansBase;
    if (!(layout->Flags & EDK2_HANDOFF_LAYOUT_VANS))
        return true;
    /* The same rules as OpenBootHandoffValidate: a window the guest could not use is a build failure. */
    if (!(layout->Flags & EDK2_HANDOFF_LAYOUT_EL2) || core->PsciConduit != OPENBOOT_PSCI_CONDUIT_HVC || base == 0 ||
        (base & 0xFFF) != 0 || layout->VansIntid < 32 || layout->VansIntid > 1019 || layout->VansCca > 1)
        return false;
    if (base < core->SystemMemoryBase + core->SystemMemorySize && core->SystemMemoryBase < base + OPENBOOT_VANS_SIZE)
        return false;
    extension.Header.Type = OPENBOOT_EXT_VANS;
    extension.Header.Size = sizeof(extension);
    extension.Base = base;
    extension.Size = OPENBOOT_VANS_SIZE;
    extension.Intid = layout->VansIntid;
    extension.Cca = layout->VansCca;
    return emit(output, capacity, offset, &extension, sizeof(extension));
}

static bool produce_usbpt(ADT_NODE *root, CONST OPENBOOT_UEFI_HANDOFF *core, CONST EDK2_HANDOFF_LAYOUT *layout,
                           VOID *output, UINTN capacity, UINTN *offset)
{
    if (!usbpt_wanted(layout))
        return true;
    /* The same rules as OpenBootHandoffValidate: a record the guest could not use is a build failure. */
    if (!(layout->Flags & EDK2_HANDOFF_LAYOUT_EL2) || core->PsciConduit != OPENBOOT_PSCI_CONDUIT_HVC ||
        (layout->UsbptPorts & ~0xFFU) != 0 || layout->UsbptCca > 1 || layout->UsbptHid > 1)
        return false;
    for (UINT32 port = 0; port < 8; port++) {
        OPENBOOT_XHCI_EXTENSION xhci = {0};
        OPENBOOT_USBPT_EXTENSION extension = {0};
        UINT32 intid = layout->UsbptIntid[port];
        if (!(layout->UsbptPorts & (1U << port)))
            continue;
        /* 96 and 97 are the vxhci and vANS lines */
        if (!xhci_port_described(root, layout, port) || !usb_port_read(root, port, &xhci) ||
            intid < 32 || intid > 1019 || intid == 96 || intid == 97)
            return false;
        extension.Header.Type = OPENBOOT_EXT_USBPT;
        extension.Header.Size = sizeof(extension);
        extension.Version = OPENBOOT_USBPT_VERSION;
        extension.Kind = OPENBOOT_USBPT_KIND_XHCI;
        extension.Port = port;
        extension.Intid = intid;
        extension.Base = xhci.ControllerBase;
        extension.Size = xhci.ControllerSize;
        extension.Cca = layout->UsbptCca;
        extension.Hid = layout->UsbptHid;
        if (layout->UsbptUninit & (1U << port))
            extension.Flags |= OPENBOOT_USBPT_F_UNINIT;
        if (!emit(output, capacity, offset, &extension, sizeof(extension)))
            return false;
    }
    return true;
}

/* The two Kind 1 (MTP) records of obhid, the same rules as OpenBootHandoffValidate (HandoffMtpRecordValid): a pair the guest could not
 * use is a build failure. None when no window is given. Intid 96 and 97 are the vxhci and vANS lines (as for Kind 0). */
static bool produce_mtp(CONST OPENBOOT_UEFI_HANDOFF *core, CONST EDK2_HANDOFF_LAYOUT *layout,
                        VOID *output, UINTN capacity, UINTN *offset)
{
    CONST UINT64 end_max = 0x10000000000ULL; /* 2^40, the validator's OPENBOOT_USBPT_MTP_END_MAX */
    OPENBOOT_USBPT_EXTENSION record;

    if (!layout->MtpSize[0] && !layout->MtpSize[1])
        return true;
    if (!(layout->Flags & EDK2_HANDOFF_LAYOUT_EL2) || core->PsciConduit != OPENBOOT_PSCI_CONDUIT_HVC)
        return false;
    for (UINT32 port = 0; port < 2; port++) {
        UINT64 base = layout->MtpBase[port], size = layout->MtpSize[port];

        if (base == 0 || size == 0 || ((base | size) & 0xFFF) != 0 || size > end_max || base > end_max - size)
            return false;
    }
    if ((layout->MtpIntid != 0 && (layout->MtpIntid < 32 || layout->MtpIntid > 1019 || layout->MtpIntid == 96 || layout->MtpIntid == 97)) ||
        (layout->MtpFlags & ~(UINT32)(OPENBOOT_USBPT_MTP_KBD_READY | OPENBOOT_USBPT_MTP_TP_LOADED | OPENBOOT_USBPT_MTP_DEBUG_LINK)) != 0)
        return false;
    for (UINT32 port = 0; port < 2; port++) {
        edk2_usbpt_mtp_fill(&record, port, layout->MtpBase[port], layout->MtpSize[port], port == 0 ? layout->MtpIntid : 0,
                            port == 0 ? layout->MtpFlags : 0);
        if (!emit(output, capacity, offset, &record, sizeof(record)))
            return false;
    }
    return true;
}

static bool produce_bootpolicy(CONST OPENBOOT_UEFI_HANDOFF *core, CONST EDK2_HANDOFF_LAYOUT *layout, VOID *output, UINTN capacity, UINTN *offset)
{
    OPENBOOT_BOOTPOLICY_EXTENSION extension = {0};
    if (!(layout->Flags & EDK2_HANDOFF_LAYOUT_BOOTPOLICY))
        return true;
    /* The firmware reports a boot that could not start with an HVC to EL2 (OPENBOOT_HVC_FID_BOOT_FAIL): no EL2, no record. INTERNAL offers
     * only the ESP of the vANS window (or of a NATIVE launch's firmware driver), so without either nothing could start. */
    if (layout->BootTarget > OPENBOOT_BOOT_TARGET_MENU || !(layout->Flags & EDK2_HANDOFF_LAYOUT_EL2) ||
        core->PsciConduit != OPENBOOT_PSCI_CONDUIT_HVC ||
        (layout->BootTarget == OPENBOOT_BOOT_TARGET_INTERNAL && !(layout->Flags & EDK2_HANDOFF_LAYOUT_VANS) && !(layout->NvmeFlags & OPENBOOT_NVME_F_NATIVE)))
        return false;
    extension.Header.Type = OPENBOOT_EXT_BOOTPOLICY;
    extension.Header.Size = sizeof(extension);
    extension.Version = OPENBOOT_BOOTPOLICY_VERSION;
    extension.Target = layout->BootTarget;
    memcpy(&extension.EspGuid, layout->BootEspGuid, sizeof(extension.EspGuid));
    /* the validator's rule: INTERNAL names an ESP. The ESP of the internal Windows is found in this boot's slot-derived window, which is decided after the handoff is
     * built: with EDK2_HANDOFF_LAYOUT_BOOT_ESP_PENDING the record is written with a zero GUID and edk2_handoff_set_boot_esp fills it (or downgrades the target to AUTO)
     * before the launch; a handoff that was never patched is refused by the validator. */
    if (extension.Target == OPENBOOT_BOOT_TARGET_INTERNAL) {
        static const UINT8 zero[sizeof(extension.EspGuid)];

        if (!memcmp(&extension.EspGuid, zero, sizeof(zero)) && !(layout->Flags & EDK2_HANDOFF_LAYOUT_BOOT_ESP_PENDING))
            return false;
    }
    /* the loader path of the chosen entry: validated here as the firmware's handoff validator will (it needs a named volume and a target that starts one) */
    if (layout->BootLoader[0]) {
        UINTN length = 0;

        while (length < sizeof(layout->BootLoader) && layout->BootLoader[length])
            length++;
        if (length >= sizeof(extension.LoaderPath) || !OpenBootLoaderPathValid(layout->BootLoader, (unsigned)length) ||
            extension.Target == OPENBOOT_BOOT_TARGET_MENU ||
            (!memcmp(&extension.EspGuid, (const UINT8[16]){0}, sizeof(extension.EspGuid)) &&
             !(extension.Target == OPENBOOT_BOOT_TARGET_INTERNAL && (layout->Flags & EDK2_HANDOFF_LAYOUT_BOOT_ESP_PENDING))))
            return false;
        memcpy(extension.LoaderPath, layout->BootLoader, length);
        extension.Flags |= OPENBOOT_BOOTPOLICY_F_LOADER;
    }
    return emit(output, capacity, offset, &extension, sizeof(extension));
}
/*
 * OPENBOOT_EXT_AGX (type 18) from the ADT (design 8.3; S1-A). Only with EDK2_HANDOFF_LAYOUT_AGX (the AGX_EXT image): without the
 * flag no record is written, because the validator of an older FD refuses an unknown extension type. The /arm-io/sgx node and the
 * gfx-* property names are PROVEN (recon-el2-gpu.md:38, ioreg:12247-12307; HWQ-A9 on the 2026-11-04 runtime ADT); a missing node
 * or property omits the record (the GPU is not published), a misaligned value fails the build loudly rather than publishing a
 * record the _DSM consumer would read garbage from. Entry 8 (rtkit-private-vm) is a VA and is copied as is.
 */
static bool produce_agx(ADT_NODE *root, CONST EDK2_HANDOFF_LAYOUT *layout,
                        VOID *output, UINTN capacity, UINTN *offset)
{
    static const char *const prop[OPENBOOT_AGX_REGIONS][2] = {
        { "gfx-handoff-base",              "gfx-handoff-size"              },
        { "gfx-shared-region-base",        "gfx-shared-region-size"        },
        { "gfx-shared-l2-region-base",     "gfx-shared-l2-region-size"     },
        { "gpu-region-base",               "gpu-region-size"               },
        { "gfx-data-base",                 "gfx-data-size"                 },
        { "gfx-data-shared-ro-base",       "gfx-data-shared-ro-size"       },
        { "gfx-data-shared-rw-base",       "gfx-data-shared-rw-size"       },
        { "gfx1-data-base",                "gfx1-data-size"                },
        { "rtkit-private-vm-region-base",  "rtkit-private-vm-region-size"  },
    };
    OPENBOOT_AGX_EXTENSION record;
    ADT_NODE sgx;
    UINT64 base[OPENBOOT_AGX_REGIONS] = {0}, size[OPENBOOT_AGX_REGIONS] = {0};

    if (!(layout->Flags & EDK2_HANDOFF_LAYOUT_AGX))
        return true;
    if (!adt_find(root, "arm-io/sgx", &sgx))
        return true; /* no GPU node: the record, the SSDT and the reservations stay absent */
    for (UINTN i = 0; i < OPENBOOT_AGX_REGIONS; i++) {
        bool have_base = adt_get_u64(&sgx, prop[i][0], &base[i]);
        bool have_size = adt_get_u64(&sgx, prop[i][1], &size[i]);
        if (have_base != have_size)
            return false; /* half a pair is an ADT shape error: fail the build, publish nothing */
    }
    if (layout->AgxPersistSize != 0) {
        /* slot 6 = gfx-data-shared-rw: absent on this ADT; a machine that has it keeps the old behaviour (no persistent pool, the driver boots every time) */
        if (base[6] != 0 || size[6] != 0)
            fprintf(stderr, "producer agx: slot 6 is used by the ADT, no persistent pool\n");
        else {
            base[6] = layout->AgxPersistBase;
            size[6] = layout->AgxPersistSize;
        }
    }
    if (agx_ext_fill(&record, base, size, OPENBOOT_AGX_FLAG_REGIONS_FROM_ADT) != 0) {
        fprintf(stderr, "producer agx: the ADT gfx-* regions are misaligned\n");
        return false;
    }
    return emit(output, capacity, offset, &record, sizeof(record));
}

/*
 * OPENBOOT_EXT_AGX_GUEST (type 29), task H. Only with EDK2_HANDOFF_LAYOUT_AGX and _AGX_GUEST (the AGX_GUEST image). The gfx1 shared-ro pair is
 * read from the same /arm-io/sgx node as the type-18 record (a missing pair is not an error: the node then has no `_DSM` function 2; half a pair
 * fails the build like produce_agx; a misaligned value fails it too), the four gfx1-asc INTIDs ride with _AGX_GUEST_FW1. No pair and no INTIDs:
 * no record.
 */
static bool produce_agx_guest(ADT_NODE *root, CONST EDK2_HANDOFF_LAYOUT *layout,
                              VOID *output, UINTN capacity, UINTN *offset)
{
    OPENBOOT_AGX_GUEST_EXTENSION record;
    ADT_NODE sgx;
    UINT64 base = 0, size = 0;
    bool have_base, have_size;
    int rc;

    if (!(layout->Flags & EDK2_HANDOFF_LAYOUT_AGX_GUEST))
        return true;
    if (!(layout->Flags & EDK2_HANDOFF_LAYOUT_AGX))
        return false; /* the node the record adds to does not exist: a build error, not a silent omission */
    if (!adt_find(root, "arm-io/sgx", &sgx))
        return true; /* no GPU node: no type-18 record either */
    have_base = adt_get_u64(&sgx, "gfx1-data-shared-ro-base", &base);
    have_size = adt_get_u64(&sgx, "gfx1-data-shared-ro-size", &size);
    if (have_base != have_size)
        return false;
#ifdef EDK2_HANDOFF_DCP_FLIP /* OB_DCP_FLIP=1 images (openboot/Makefile) */
    /* dcp_flip.h DCPF_INTID; display stage 2B: GPU0's _CRS gets the flip-event SPI (DISPLAY.md 7.2) */
    rc = agx_guest_ext_fill(&record, have_base && size, base, size, !!(layout->Flags & EDK2_HANDOFF_LAYOUT_AGX_GUEST_FW1), 148u);
#else
    rc = agx_guest_ext_fill(&record, have_base && size, base, size, !!(layout->Flags & EDK2_HANDOFF_LAYOUT_AGX_GUEST_FW1));
#endif
    if (rc == AGX_GUEST_EXT_NOTHING)
        return true;
    if (rc != 0) {
        fprintf(stderr, "producer agx guest: gfx1-data-shared-ro is misaligned\n");
        return false;
    }
    return emit(output, capacity, offset, &record, sizeof(record));
}

/*
 * OPENBOOT_EXT_SMCTELEM (type 30), SMC_TELEM images only (EDK2_HANDOFF_LAYOUT_SMCTELEM): the window of smc_telem.h that EL2 serves. The window must not intersect the system memory
 * (it is above DRAM, nothing maps it: every guest access faults to EL2); an intersecting window is a build error, not a silent omission.
 */
static bool produce_smctelem(CONST OPENBOOT_UEFI_HANDOFF *core, CONST EDK2_HANDOFF_LAYOUT *layout, VOID *output, UINTN capacity, UINTN *offset)
{
    OPENBOOT_SMCTELEM_EXTENSION extension = {0};

    if (!(layout->Flags & EDK2_HANDOFF_LAYOUT_SMCTELEM))
        return true;
    if (SMCT_HANDOFF_WIN_BASE < core->SystemMemoryBase + core->SystemMemorySize && core->SystemMemoryBase < SMCT_HANDOFF_WIN_BASE + SMCT_HANDOFF_WIN_SIZE)
        return false;
    extension.Header.Type = OPENBOOT_EXT_SMCTELEM;
    extension.Header.Size = sizeof(extension);
    extension.Version = OPENBOOT_SMCTELEM_VERSION;
    extension.PageVersion = 1; /* smc_telem.h SMCT_VERSION (this file is shared with the host-built FD tests and cannot include it; uefi_launch.c asserts the window, the page version rides the EL2 build) */
    extension.Base = SMCT_HANDOFF_WIN_BASE;
    extension.Size = SMCT_HANDOFF_WIN_SIZE;
    return emit(output, capacity, offset, &extension, sizeof(extension));
}

#ifdef EDK2_HANDOFF_TB
_Static_assert(TBIRQ_F_PRESENT == OPENBOOT_TB_P_PRESENT && TBIRQ_F_ENABLED == OPENBOOT_TB_P_ENABLED && TBIRQ_F_NHI_FWD == OPENBOOT_TB_P_NHI_FWD &&
                   TBIRQ_F_HPM_EV == OPENBOOT_TB_P_HPM_EV && TBIRQ_F_PCIE == OPENBOOT_TB_P_PCIE && TBIRQ_F_DP_EV == OPENBOOT_TB_P_DP_EV && TBIRQ_NPORTS == OPENBOOT_TB_PORTS,
               "the record's port flags are the plan's");

static int tb_irqs(void *ctx, const char *path, uint32_t *out, unsigned max)
{
    ADT_NODE node;
    CONST UINT8 *value;
    UINT32 length;
    unsigned n, i;

    if (!adt_find((ADT_NODE *)ctx, path, &node) || !adt_get_property(&node, "interrupts", &value, &length) || length % 4)
        return -1;
    n = length / 4;
    for (i = 0; i < n && i < max; i++)
        out[i] = adt_read32(value + 4 * i);
    return (int)n;
}

/* The record from the plan, the same function EL2's rows come from (tbsvc_irq_el2.c compares the two before it adds a row). */
void edk2_handoff_tb_fill(CONST struct tbirq_plan *plan, OPENBOOT_TB_EXTENSION *record)
{
    memset(record, 0, sizeof *record);
    record->Header.Type = OPENBOOT_EXT_THUNDERBOLT;
    record->Header.Size = sizeof(*record);
    record->Version = OPENBOOT_TB_VERSION;
    record->PortCount = OPENBOOT_TB_PORTS;
    for (UINTN i = 0; i < OPENBOOT_TB_PORTS; i++) {
        record->Port[i].Port = plan->p[i].port;
        record->Port[i].Flags = plan->p[i].flags;
        record->Port[i].AcioLines = plan->p[i].n_acio;
        record->Port[i].CpuLines = plan->p[i].n_cpu;
        record->Port[i].DartLines = plan->p[i].n_dart;
        record->Port[i].IntidBase = plan->p[i].intid_base;
        record->Port[i].HpmIntid = plan->p[i].hpm_intid;
        record->Port[i].DpIntid = plan->p[i].dp_intid;
    }
}

/* OPENBOOT_EXT_THUNDERBOLT (type 23), TB_SVC_PWR images (EDK2_HANDOFF_LAYOUT_TB): from the ADT alone. A tree without any acio node gets no record (no SSDT). */
static bool produce_tb(ADT_NODE *root, CONST EDK2_HANDOFF_LAYOUT *layout, VOID *output, UINTN capacity, UINTN *offset)
{
    struct tbirq_port_in in[TBIRQ_NPORTS];
    static struct tbirq_plan plan;
    OPENBOOT_TB_EXTENSION record;

    if (!(layout->Flags & EDK2_HANDOFF_LAYOUT_TB))
        return true;
    tbirq_fill(in, tb_irqs, root);
    tbirq_dp_policy(in);
    if (!in[0].present && !in[1].present && !in[2].present)
        return true;
    if (tbirq_plan_build(in, &plan) != TBIRQ_OK)
        return false;
    edk2_handoff_tb_fill(&plan, &record);
    return emit(output, capacity, offset, &record, sizeof(record));
}

#endif

static bool produce_secboot(CONST OPENBOOT_UEFI_HANDOFF *core, CONST EDK2_HANDOFF_LAYOUT *layout, VOID *output, UINTN capacity, UINTN *offset)
{
    OPENBOOT_SECBOOT_EXTENSION extension = {0};
    (void)core;
    if (!(layout->Flags & EDK2_HANDOFF_LAYOUT_SECBOOT))
        return true;
    /* one-shot volatile: the request exists only in this handoff image; the DXE provisioning re-derives
     * the trust set from the FD on every enabled boot and the validator refuses a record it cannot read */
    extension.Header.Type = OPENBOOT_EXT_SECBOOT;
    extension.Header.Size = sizeof(extension);
    extension.Version = OPENBOOT_SECBOOT_VERSION;
    extension.Request = OPENBOOT_SECBOOT_REQ_ON;
    return emit(output, capacity, offset, &extension, sizeof(extension));
}

static bool produce_serial(ADT_NODE *root, CONST EDK2_HANDOFF_LAYOUT *layout, VOID *output, UINTN capacity, UINTN *offset)
{
    ADT_NODE chosen, uart, dock;
    OPENBOOT_SERIAL_EXTENSION extension = {0};
    CONST UINT8 *stdout_path;
    UINT32 length;
    bool use_dock = false;
    if (layout->Flags & EDK2_HANDOFF_LAYOUT_KDVUART) {
        /* KD_VUART: the record names the guest's virtual debug UART, not a console of the SoC (the console record had no consumer but the Samsung DBG2) */
        extension.UartBase = KDV_BASE;
        extension.UartIrq = 0;
        extension.Flags = (layout->Flags & EDK2_HANDOFF_LAYOUT_KDVUART_SBSA) ? OPENBOOT_SERIAL_VUART_SBSA : OPENBOOT_SERIAL_VUART_PL011;
        extension.Header.Type = OPENBOOT_EXT_SERIAL;
        extension.Header.Size = sizeof(extension);
        return emit(output, capacity, offset, &extension, sizeof(extension));
    }
    if (adt_find(root, "chosen", &chosen) &&
        adt_get_property(&chosen, "stdout-path", &stdout_path, &length) && length) {
        CONST char *needle = "dockchannel-uart";
        for (UINTN index = 0; index + 16 <= length; index++) {
            if (!memcmp(stdout_path + index, needle, 16)) {
                use_dock = true;
                break;
            }
        }
    }
    if (use_dock) {
        if (!adt_find(root, "arm-io/dockchannel-uart", &dock) ||
            !adt_cpu_reg(&dock, 0, &extension.UartBase, NULL) ||
            !adt_get_u32(&dock, "interrupts", &extension.UartIrq))
            return false;
        extension.Flags = OPENBOOT_SERIAL_DOCKCHANNEL;
    } else {
        if (!adt_find(root, "arm-io/uart0", &uart) ||
            !adt_cpu_reg(&uart, 0, &extension.UartBase, NULL) ||
            !adt_get_u32(&uart, "interrupts", &extension.UartIrq))
            return false;
        extension.Flags = OPENBOOT_SERIAL_SAMSUNG;
    }
    extension.Header.Type = OPENBOOT_EXT_SERIAL;
    extension.Header.Size = sizeof(extension);
    return emit(output, capacity, offset, &extension, sizeof(extension));
}

UINT32 edk2_display_ppi(CONST VOID *Adt, UINTN AdtSize, bool *FromAdt)
{
    ADT_NODE root = {(CONST UINT8 *)Adt, AdtSize, 0, 0};
    ADT_NODE disp;
    UINT32 bits, milli;
    *FromAdt = false;
    if (!Adt || !adt_find(&root, "arm-io/disp0", &disp) || !adt_get_u32(&disp, "dot-pitch-float", &bits))
        return EDID_PPI_FALLBACK_MILLI;
    milli = edid_f32_to_milli(bits);
    if (!milli)
        return EDID_PPI_FALLBACK_MILLI;
    *FromAdt = true;
    return milli;
}

static CONST VOID *handoff_record(CONST VOID *Handoff, UINT32 type, UINTN size)
{
    CONST OPENBOOT_UEFI_HANDOFF *core = Handoff;
    UINTN offset;
    if (!core || core->TotalSize < core->HeaderSize || core->TotalSize > OPENBOOT_HANDOFF_MAX_TOTAL_SIZE)
        return NULL;
    offset = core->HeaderSize;
    while (offset + sizeof(OPENBOOT_EXTENSION_HEADER) <= core->TotalSize) {
        CONST OPENBOOT_EXTENSION_HEADER *header = (CONST VOID *)((CONST UINT8 *)Handoff + offset);
        if (header->Size < sizeof(*header) || header->Size > core->TotalSize - offset)
            return NULL;
        if (header->Type == type)
            return header->Size == size ? (CONST VOID *)header : NULL;
        offset += header->Size;
    }
    return NULL;
}

CONST OPENBOOT_DISPLAY_EXTENSION *edk2_handoff_display(CONST VOID *Handoff)
{
    return handoff_record(Handoff, OPENBOOT_EXT_DISPLAY, sizeof(OPENBOOT_DISPLAY_EXTENSION));
}

CONST OPENBOOT_AGX_EXTENSION *edk2_handoff_agx(CONST VOID *Handoff)
{
    return handoff_record(Handoff, OPENBOOT_EXT_AGX, sizeof(OPENBOOT_AGX_EXTENSION));
}

CONST OPENBOOT_AGX_GUEST_EXTENSION *edk2_handoff_agx_guest(CONST VOID *Handoff)
{
    return handoff_record(Handoff, OPENBOOT_EXT_AGX_GUEST, sizeof(OPENBOOT_AGX_GUEST_EXTENSION));
}

CONST OPENBOOT_SMCTELEM_EXTENSION *edk2_handoff_smctelem(CONST VOID *Handoff)
{
    return handoff_record(Handoff, OPENBOOT_EXT_SMCTELEM, sizeof(OPENBOOT_SMCTELEM_EXTENSION));
}

#ifdef EDK2_HANDOFF_TB
CONST OPENBOOT_TB_EXTENSION *edk2_handoff_tb(CONST VOID *Handoff)
{
    return handoff_record(Handoff, OPENBOOT_EXT_THUNDERBOLT, sizeof(OPENBOOT_TB_EXTENSION));
}
#endif

CONST OPENBOOT_RTC_EXTENSION *edk2_handoff_rtc(CONST VOID *Handoff)
{
    return handoff_record(Handoff, OPENBOOT_EXT_RTC, sizeof(OPENBOOT_RTC_EXTENSION));
}

// The panel's EDID from the published GOP geometry. No frame buffer, or a geometry the EDID cannot encode: no record.
static bool produce_display(ADT_NODE *root, CONST OPENBOOT_UEFI_HANDOFF *core, VOID *output, UINTN capacity,
                            UINTN *offset)
{
    OPENBOOT_DISPLAY_EXTENSION extension = {0};
    bool from_adt;
    UINT32 milli;
    if (!(core->Flags & OPENBOOT_HANDOFF_HAS_FRAME_BUFFER))
        return true;
    milli = edk2_display_ppi(root->Blob, root->Size, &from_adt);
    if (!edid_build(extension.Edid, core->FrameBufferWidth, core->FrameBufferHeight, milli))
        return true;
    extension.Header.Type = OPENBOOT_EXT_DISPLAY;
    extension.Header.Size = sizeof(extension);
    extension.Version = OPENBOOT_DISPLAY_VERSION;
    extension.Flags = from_adt ? OPENBOOT_DISPLAY_PPI_FROM_ADT : 0;
    extension.MilliPpi = milli;
    extension.WidthMm = edid_mm(core->FrameBufferWidth, milli);
    extension.HeightMm = edid_mm(core->FrameBufferHeight, milli);
    return emit(output, capacity, offset, &extension, sizeof(extension));
}

static bool produce_runtime(CONST EDK2_HANDOFF_LAYOUT *layout,
                            VOID *output, UINTN capacity, UINTN *offset)
{
    OPENBOOT_RUNTIME_EXTENSION extension = {0};
    if (!layout->RuntimeDescriptorCount || !layout->RuntimeDescriptors ||
        (layout->RuntimeDescriptorCount > 32))
        return false;
    extension.Header.Type = OPENBOOT_EXT_RUNTIME;
    extension.Header.Size = sizeof(extension) +
        layout->RuntimeDescriptorCount * sizeof(OPENBOOT_RUNTIME_DESCRIPTOR);
    extension.DescriptorCount = layout->RuntimeDescriptorCount;
    if (!emit(output, capacity, offset, &extension, sizeof(extension)))
        return false;
    return emit(output, capacity, offset, layout->RuntimeDescriptors,
                layout->RuntimeDescriptorCount * sizeof(OPENBOOT_RUNTIME_DESCRIPTOR));
}

UINT64 edk2_fb_shadow_base(UINT64 WindowBase, UINT64 WindowSize, UINT64 Width, UINT64 Height)
{
    UINT64 size = (Width * 4 * Height + 0xfff) & ~0xfffULL;

    if (!Width || !Height || Width % 16 || size > WindowSize / 4 || (WindowBase + WindowSize) & 0x1fffff)
        return 0;
    return (WindowBase + WindowSize - size) & ~0x1fffffULL;
}

VOID edk2_fb_publish(OPENBOOT_UEFI_HANDOFF *Core, UINT64 Base, UINT64 Stride, UINT64 Width,
                     UINT64 Height, UINT64 Depth, UINT64 Shadow)
{
    Core->FrameBufferBase = Shadow ? Shadow : Base;
    Core->FrameBufferStride = (UINT32)(Shadow ? Width * 4 : Stride);
    Core->FrameBufferSize = ((UINT64)Core->FrameBufferStride * Height + 0xfff) & ~0xfffULL;
    Core->FrameBufferWidth = (UINT32)Width;
    Core->FrameBufferHeight = (UINT32)Height;
    /* the upper bits of Depth carry flags, as in fb.c (FB_DEPTH_MASK) */
    if (!Shadow && (Depth & 0xff) == 30) {
        Core->PixelFormat = 2; /* PixelBitMask over x2r10g10b10 */
        Core->RedMask = 0x3ff00000;
        Core->GreenMask = 0x000ffc00;
        Core->BlueMask = 0x000003ff;
    } else {
        Core->PixelFormat = 1; /* PixelBlueGreenRedReserved8BitPerColor: the masks stay 0 */
    }
    Core->Flags |= OPENBOOT_HANDOFF_HAS_FRAME_BUFFER;
}

enum edk2_gop_path edk2_gop_path(bool zc_enabled, bool zc_swapped, bool converter_available, bool depth30,
                                 UINT64 buffer)
{
    if (zc_enabled && zc_swapped && buffer)
        return GOP_ZERO_COPY;
    if (converter_available && depth30 && buffer)
        return GOP_SHADOW_CONVERTER;
    return GOP_NATIVE30;
}

UINT64 edk2_gop_buffer(bool Wanted, CONST EDK2_ZC_CACHE *Cache, UINT64 WindowBase, UINT64 WindowSize,
                       UINT64 Width, UINT64 Height)
{
    if (!Wanted && !Cache->Ran)
        return 0;
    return edk2_fb_shadow_base(WindowBase, WindowSize, Width, Height);
}

bool edk2_zc_mode_ok(CONST EDK2_ZC_CACHE *Cache, bool El1)
{
    return El1 || !Cache->Swapped;
}

INT32 edk2_zc_run_status(INT32 Rc, bool Swapped, UINT64 ResultFb, UINT64 Fb)
{
    return Rc == 0 && Swapped && ResultFb == Fb ? 0 : -1;
}

bool edk2_zc_s2_plan(UINT64 ZcBuffer, UINT64 WindowTop, UINT64 PoolBase, UINT64 PoolSize, EDK2_ZC_S2 *Out)
{
    *Out = (EDK2_ZC_S2){0, 0, 0, 0};
    if (!ZcBuffer && !PoolSize)
        return false;
    Out->FbBase = ZcBuffer;
    Out->FbSize = ZcBuffer ? WindowTop - ZcBuffer : 0;
    Out->PoolBase = PoolBase;
    Out->PoolSize = PoolSize;
    return true;
}

bool edk2_zc_s2_shape_ok(CONST EDK2_ZC_S2 *R)
{
    CONST UINT64 Mask = (2ULL << 20) - 1;

    return R->PoolSize && !((R->FbBase | R->FbSize | R->PoolBase | R->PoolSize) & Mask) &&
           (R->FbBase != 0) == (R->FbSize != 0);
}

INT32 edk2_zc_swap(EDK2_ZC_CACHE *Cache, EDK2_ZC_RUN Run, UINT64 Buffer, UINT32 Width, UINT32 Height,
                   bool *RanNow)
{
    *RanNow = false;
    if (!Cache->Ran) {
        Cache->Ran = true;
        *RanNow = true;
        Cache->Buffer = Buffer;
        Cache->Swapped = Run(Buffer, Width, Height, Width * 4) == 0;
    }
    if (Cache->Swapped && Cache->Buffer != Buffer)
        return -1;
    return Cache->Swapped ? 1 : 0;
}

INT32 edk2_handoff_build(CONST VOID *Adt, UINTN AdtSize,
                         CONST EDK2_HANDOFF_LAYOUT *Layout,
                         VOID *Output, UINTN OutputCapacity)
{
    ADT_NODE root = {(CONST UINT8 *)Adt, AdtSize, 0, 0};
    OPENBOOT_UEFI_HANDOFF *core;
    UINTN offset;
    UINTN runtime_size;

    if (!Adt || !Layout || !Output || (Layout->Version != EDK2_HANDOFF_PRODUCER_VERSION) ||
        (Layout->Size != sizeof(*Layout)) || (OutputCapacity < sizeof(*core)))
        return HANDOFF_ERROR;
    memset(Output, 0, OutputCapacity);
    core = Output;
    memcpy(core, &Layout->Core, sizeof(*core));
    core->PsciConduit = psci_conduit();
    core->PsciVersion = psci_version();
    if (core->PsciConduit != OPENBOOT_PSCI_CONDUIT_NONE)
        core->Flags |= OPENBOOT_HANDOFF_HAS_PSCI;
    core->Signature = OPENBOOT_UEFI_HANDOFF_SIGNATURE;
    core->Version = OPENBOOT_UEFI_HANDOFF_VERSION;
    core->HeaderSize = sizeof(*core);
    core->TotalSize = sizeof(*core);
    offset = sizeof(*core);
    if (!produce_xhci(&root, Layout, Output, OutputCapacity, &offset)) {
        fprintf(stderr, "producer xhci failed\n");
        return HANDOFF_MISSING;
    }
    if (!produce_usbpt(&root, core, Layout, Output, OutputCapacity, &offset)) {
        fprintf(stderr, "producer usbpt failed\n");
        return HANDOFF_ERROR;
    }
    if (!produce_mtp(core, Layout, Output, OutputCapacity, &offset)) {
        fprintf(stderr, "producer mtp failed\n");
        return HANDOFF_ERROR;
    }
    if (!produce_nvme(&root, Layout, Output, OutputCapacity, &offset)) {
        fprintf(stderr, "producer nvme failed\n");
        return HANDOFF_MISSING;
    }
    if (!produce_rtc(&root, Layout, Output, OutputCapacity, &offset)) {
        fprintf(stderr, "producer rtc failed\n");
        return HANDOFF_MISSING;
    }
    if (!produce_nvstore(&root, Output, OutputCapacity, &offset)) {
        fprintf(stderr, "producer nvstore failed\n");
        return HANDOFF_MISSING;
    }
    if (!produce_smp(&root, Layout, Output, OutputCapacity, &offset)) {
        fprintf(stderr, "producer smp failed\n");
        return HANDOFF_MISSING;
    }
    if (!produce_cpuspeed(&root, Layout, Output, OutputCapacity, &offset)) {
        fprintf(stderr, "producer cpuspeed failed\n");
        return HANDOFF_ERROR;
    }
    if ((Layout->Flags & EDK2_HANDOFF_LAYOUT_CPUPERF) &&
        !produce_cpuperf(&root, Layout, Output, OutputCapacity, &offset)) {
        fprintf(stderr, "producer cpuperf failed\n");
        return HANDOFF_ERROR;
    }
    if (!produce_aic(&root, core, Output, OutputCapacity, &offset)) {
        fprintf(stderr, "producer aic failed\n");
        return HANDOFF_MISSING;
    }
    if (!produce_debug(&root, core, Layout, Output, OutputCapacity, &offset)) {
        fprintf(stderr, "producer debug failed\n");
        return HANDOFF_ERROR;
    }
    if (!produce_el2(core, Layout, Output, OutputCapacity, &offset)) {
        fprintf(stderr, "producer el2 failed\n");
        return HANDOFF_ERROR;
    }
    if (!produce_vxhci(core, Layout, Output, OutputCapacity, &offset)) {
        fprintf(stderr, "producer vxhci failed\n");
        return HANDOFF_ERROR;
    }
    if (!produce_vans(core, Layout, Output, OutputCapacity, &offset)) {
        fprintf(stderr, "producer vans failed\n");
        return HANDOFF_ERROR;
    }
#ifdef EDK2_HANDOFF_WLAN
    if (!produce_wlan(core, Layout, Output, OutputCapacity, &offset)) {
        fprintf(stderr, "producer wlan failed\n");
        return HANDOFF_ERROR;
    }
#endif
    if (!produce_bootpolicy(core, Layout, Output, OutputCapacity, &offset)) {
        fprintf(stderr, "producer bootpolicy failed\n");
        return HANDOFF_ERROR;
    }
    if (!produce_secboot(core, Layout, Output, OutputCapacity, &offset)) {
        fprintf(stderr, "producer secboot failed\n");
        return HANDOFF_ERROR;
    }
    if (!produce_agx(&root, Layout, Output, OutputCapacity, &offset)) {
        fprintf(stderr, "producer agx failed\n");
        return HANDOFF_ERROR;
    }
    if (!produce_agx_guest(&root, Layout, Output, OutputCapacity, &offset)) {
        fprintf(stderr, "producer agx guest failed\n");
        return HANDOFF_ERROR;
    }
    if (!produce_smctelem(core, Layout, Output, OutputCapacity, &offset)) {
        fprintf(stderr, "producer smctelem failed\n");
        return HANDOFF_ERROR;
    }
#ifdef EDK2_HANDOFF_TB
    if (!produce_tb(&root, Layout, Output, OutputCapacity, &offset)) {
        fprintf(stderr, "producer tb failed\n");
        return HANDOFF_ERROR;
    }
#endif
    if (!produce_serial(&root, Layout, Output, OutputCapacity, &offset)) {
        fprintf(stderr, "producer serial failed\n");
        return HANDOFF_MISSING;
    }
    if (!produce_display(&root, core, Output, OutputCapacity, &offset)) {
        fprintf(stderr, "producer display failed\n");
        return HANDOFF_ERROR;
    }
    runtime_size = sizeof(OPENBOOT_RUNTIME_EXTENSION) +
        Layout->RuntimeDescriptorCount * sizeof(OPENBOOT_RUNTIME_DESCRIPTOR);
    if (!adt_range(OutputCapacity, offset, runtime_size))
        return HANDOFF_ERROR;
    core->TotalSize = offset + runtime_size;
    if (!produce_runtime(Layout, Output, OutputCapacity, &offset))
        return HANDOFF_ERROR;
    if (offset != core->TotalSize)
        return HANDOFF_ERROR;
    handoff_seal(core);
    return 0;
}

bool edk2_handoff_set_boot_esp(VOID *handoff, CONST UINT8 esp[16])
{
    OPENBOOT_UEFI_HANDOFF *core = handoff;
    static const UINT8 zero[16];
    UINTN offset = sizeof(*core);

    if (!core || core->TotalSize < sizeof(*core) || core->TotalSize > OPENBOOT_HANDOFF_MAX_TOTAL_SIZE)
        return false;
    while (offset + sizeof(OPENBOOT_EXTENSION_HEADER) <= core->TotalSize) {
        OPENBOOT_EXTENSION_HEADER *header = (OPENBOOT_EXTENSION_HEADER *)((UINT8 *)core + offset);

        if (header->Size < sizeof(*header) || (header->Size & 7) || header->Size > core->TotalSize - offset)
            return false;
        if (header->Type == OPENBOOT_EXT_BOOTPOLICY) {
            OPENBOOT_BOOTPOLICY_EXTENSION *policy = (OPENBOOT_BOOTPOLICY_EXTENSION *)header;

            if (header->Size != sizeof(*policy) || policy->Target != OPENBOOT_BOOT_TARGET_INTERNAL || memcmp(&policy->EspGuid, zero, sizeof(zero)))
                return false; /* not a pending record: nothing to fill */
            if (esp && memcmp(esp, zero, sizeof(zero))) {
                memcpy(&policy->EspGuid, esp, sizeof(policy->EspGuid));
            } else { /* no ESP in this boot's window: nothing names an internal volume, the firmware ranks as for AUTO, with no loader path (it needs a named volume) */
                policy->Target = OPENBOOT_BOOT_TARGET_AUTO;
                policy->Flags &= ~OPENBOOT_BOOTPOLICY_F_LOADER;
                memset(policy->LoaderPath, 0, sizeof(policy->LoaderPath));
            }
            handoff_seal(core);
            return true;
        }
        offset += header->Size;
    }
    return false;
}
