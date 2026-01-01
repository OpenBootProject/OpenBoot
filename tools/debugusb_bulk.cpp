// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/usb/IOUSBLib.h>
#include <stdio.h>
#include <string.h>

static int prop_int(io_service_t svc, const char *key, unsigned *value) {
    CFTypeRef ref = IORegistryEntryCreateCFProperty(svc, CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8), kCFAllocatorDefault, 0);
    if (!ref) return 0;
    CFNumberRef num = (CFNumberRef)ref;
    int ok = CFNumberGetValue(num, kCFNumberIntType, value);
    CFRelease(ref);
    return ok;
}

static int is_debug_interface(io_service_t svc) {
    io_service_t parent = 0;
    if (IORegistryEntryGetParentEntry(svc, "IOService", &parent) != KERN_SUCCESS || !parent)
        return 0;
    unsigned vid = 0, pid = 0;
    prop_int(parent, "idVendor", &vid);
    prop_int(parent, "idProduct", &pid);
    IOObjectRelease(parent);
    return vid == 0x05ac && pid == 0x1881;
}

int main() {
    io_iterator_t it = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOUSBHostInterface"), &it) != KERN_SUCCESS)
        return 1;
    io_service_t svc = 0;
    while ((svc = IOIteratorNext(it))) {
        if (is_debug_interface(svc)) break;
        IOObjectRelease(svc);
        svc = 0;
    }
    IOObjectRelease(it);
    if (!svc) { fprintf(stderr, "Debug USB interface not found\n"); return 2; }

    IOCFPlugInInterface **plug = NULL;
    SInt32 score = 0;
    IOReturn kr = IOCreatePlugInInterfaceForService(svc, kIOUSBInterfaceUserClientTypeID,
                                                   kIOCFPlugInInterfaceID, &plug, &score);
    if (kr != kIOReturnSuccess || !plug) { fprintf(stderr, "plugin: %08x\n", kr); return 3; }
    IOUSBInterfaceInterface197 **iface = NULL;
    HRESULT hr = (*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID197),
                                         (void **)&iface);
    (*plug)->Release(plug);
    if (hr != S_OK || !iface) { fprintf(stderr, "QueryInterface: %08x\n", hr); return 4; }

    kr = (*iface)->USBInterfaceOpen(iface);
    if (kr != kIOReturnSuccess) {
        fprintf(stderr, "USBInterfaceOpen failed: %08x\n", kr);
        (*iface)->Release(iface);
        return 5;
    }
    printf("Interface opened\n");

    UInt32 vdm = 0x05ac8010; // GetActionList, read-only
    kr = (*iface)->WritePipeTO(iface, 1, &vdm, sizeof(vdm), 1000, 1000);
    printf("WritePipeTO ep 01 (GetActionList): kr=%08x\n", kr);

    const UInt8 endpoints[] = {0, 2, 4, 6};
    for (int e = 0; e < 4; e++) {
        unsigned char buf[512];
        memset(buf, 0, sizeof(buf));
        UInt32 size = sizeof(buf);
        kr = (*iface)->ReadPipeTO(iface, endpoints[e], buf, &size, 1000, 1000);
        printf("ReadPipeTO ep %02x: kr=%08x size=%u\n", endpoints[e], kr, size);
        UInt32 limit = size > 64 ? 64 : size;
        for (UInt32 i = 0; i < limit; i++)
            printf("%02x%s", buf[i], (i + 1) % 16 ? " " : "\n");
        if (limit % 16) printf("\n");
        if (size) {
            printf("ASCII: ");
            for (UInt32 i = 0; i < limit; i++) {
                unsigned char c = buf[i];
                printf("%c", c >= 0x20 && c < 0x7f ? c : '.');
            }
            printf("\n");
        }
    }

    (*iface)->USBInterfaceClose(iface);
    (*iface)->Release(iface);
    return 0;
}
