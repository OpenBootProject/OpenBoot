// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/usb/IOUSBLib.h>
#include <stdio.h>
#include <string.h>

static void hex(CFNumberRef n, unsigned *v) { *v = 0; if (n) CFNumberGetValue(n, kCFNumberIntType, v); }

int main() {
    CFMutableDictionaryRef match = IOServiceMatching("IOUSBHostDevice");
    if (!match) return 1;
    int vid = 0x05ac, pid = 0x1881;
    CFNumberRef nv = CFNumberCreate(NULL, kCFNumberIntType, &vid);
    CFNumberRef np = CFNumberCreate(NULL, kCFNumberIntType, &pid);
    CFDictionarySetValue(match, CFSTR("idVendor"), nv);
    CFDictionarySetValue(match, CFSTR("idProduct"), np);
    CFRelease(nv); CFRelease(np);

    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, match);
    if (!svc) { fprintf(stderr, "Debug USB not found\n"); return 2; }
    io_name_t className;
    if (IOObjectGetClass(svc, className) == KERN_SUCCESS)
        printf("Service: %s\n", className);

    IOCFPlugInInterface **plug = NULL;
    SInt32 score = 0;
    IOReturn kr = IOCreatePlugInInterfaceForService(svc, kIOUSBDeviceUserClientTypeID,
                                                   kIOCFPlugInInterfaceID, &plug, &score);
    if (kr != kIOReturnSuccess || !plug) { fprintf(stderr, "plugin: %08x\n", kr); return 3; }
    IOUSBDeviceInterface197 **dev = NULL;
    HRESULT hr = (*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID197),
                                         (void **)&dev);
    (*plug)->Release(plug);
    if (hr != S_OK || !dev) { fprintf(stderr, "QueryInterface: %08x\n", hr); return 4; }

    kr = (*dev)->USBDeviceOpen(dev);
    if (kr != kIOReturnSuccess) {
        fprintf(stderr, "USBDeviceOpen failed: %08x (exclusive owner?)\n", kr);
        (*dev)->Release(dev);
        return 5;
    }
    UInt16 v = 0, p = 0;
    (*dev)->GetDeviceVendor(dev, &v);
    (*dev)->GetDeviceProduct(dev, &p);
    printf("Opened %04x:%04x\n", v, p);

    unsigned char data[18];
    memset(data, 0, sizeof(data));
    IOUSBDevRequest req;
    memset(&req, 0, sizeof(req));
    req.bmRequestType = 0x80;
    req.bRequest = 6; // GET_DESCRIPTOR
    req.wValue = 0x0100; // DEVICE descriptor
    req.wIndex = 0;
    req.wLength = sizeof(data);
    req.pData = data;
    kr = (*dev)->DeviceRequest(dev, &req);
    printf("GET_DESCRIPTOR: kr=%08x, wLenDone=%u\n", kr, req.wLenDone);
    for (UInt32 i = 0; i < req.wLenDone; i++) printf("%02x%s", data[i], i + 1 == req.wLenDone ? "\n" : " ");

    unsigned char cfg[512];
    memset(cfg, 0, sizeof(cfg));
    memset(&req, 0, sizeof(req));
    req.bmRequestType = 0x80;
    req.bRequest = 6;
    req.wValue = 0x0200; // CONFIGURATION descriptor
    req.wIndex = 0;
    req.wLength = 9;
    req.pData = cfg;
    kr = (*dev)->DeviceRequest(dev, &req);
    printf("GET_CONFIG(header): kr=%08x, wLenDone=%u\n", kr, req.wLenDone);
    if (kr == kIOReturnSuccess && req.wLenDone == 9) {
        UInt16 total = cfg[2] | (cfg[3] << 8);
        if (total > sizeof(cfg)) total = sizeof(cfg);
        memset(&req, 0, sizeof(req));
        req.bmRequestType = 0x80;
        req.bRequest = 6;
        req.wValue = 0x0200;
        req.wIndex = 0;
        req.wLength = total;
        req.pData = cfg;
        kr = (*dev)->DeviceRequest(dev, &req);
        printf("GET_CONFIG(full): kr=%08x, wLenDone=%u\n", kr, req.wLenDone);
        for (UInt32 i = 0; i < req.wLenDone; i++)
            printf("%02x%s", cfg[i], (i + 1) % 16 ? " " : "\n");
        if (req.wLenDone % 16) printf("\n");
    }

    (*dev)->USBDeviceClose(dev);
    (*dev)->Release(dev);
    return kr == kIOReturnSuccess ? 0 : 6;
}
