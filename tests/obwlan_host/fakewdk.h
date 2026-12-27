/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* What win/network/obwlan-n1/kmdf/obwlan.cpp needs of the kernel, KMDF, NetAdapterCx, WiFiCx and the WDI TLV library, as far as the host simulation (test_sim.cpp) goes: the types with
 * the members the driver uses, and functions on a simulated clock. Own declarations from the public documentation and from what the driver names; the numbers of enumerators are
 * free unless the driver compares them. run.sh puts empty files with the names of the real headers on the include path. Needs -fshort-wchar. One thread: what would block
 * on a lock of its own is an assertion. */
#ifndef FAKEWDK_H
#define FAKEWDK_H
#include <assert.h>
#include <initializer_list>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define __cdecl
#define _In_
#define VOID void
#define TRUE 1
#define FALSE 0
typedef uint8_t BOOLEAN, UCHAR, UINT8, KIRQL, *PUCHAR;
typedef char CHAR, *PSTR;
typedef uint16_t USHORT, UINT16;
typedef uint32_t ULONG, UINT32, UINT, DWORD, *PULONG;
typedef int32_t LONG, NTSTATUS, NDIS_STATUS;
typedef int64_t LONGLONG;
typedef unsigned long long ULONGLONG; /* as the formats of the driver want it */
typedef uintptr_t ULONG_PTR;
typedef wchar_t WCHAR, *PWSTR;
typedef const wchar_t *PCWSTR;
typedef void *PVOID, *HANDLE;
typedef union { LONGLONG QuadPart; } LARGE_INTEGER, PHYSICAL_ADDRESS;
typedef struct { int d; } GUID, *PDRIVER_OBJECT;
typedef struct { USHORT Length, MaximumLength; PWSTR Buffer; } UNICODE_STRING, *PUNICODE_STRING;
#define NT_SUCCESS(s) ((NTSTATUS)(s) >= 0)
#define ST_(x) ((NTSTATUS)(x))
#define STATUS_SUCCESS ST_(0)
#define STATUS_UNSUCCESSFUL ST_(0xc0000001u)
#define STATUS_TIMEOUT ST_(0x102)
#define STATUS_INVALID_PARAMETER ST_(0xc000000du)
#define STATUS_OBJECT_NAME_NOT_FOUND ST_(0xc0000034u)
#define STATUS_INSUFFICIENT_RESOURCES ST_(0xc000009au)
#define STATUS_DEVICE_NOT_READY ST_(0xc00000a3u)
#define STATUS_IO_TIMEOUT ST_(0xc00000b5u)
#define STATUS_NOT_SUPPORTED ST_(0xc00000bbu)
#define STATUS_DEVICE_CONFIGURATION_ERROR ST_(0xc0000182u)
#define STATUS_DEVICE_PROTOCOL_ERROR ST_(0xc0000186u)
#define STATUS_NOT_FOUND ST_(0xc0000225u)
#define STATUS_DEVICE_BUSY ST_(0x80000011u)
#define STATUS_NDIS_REQUEST_ABORTED ST_(0xc023000cu)
#define NDIS_STATUS_SUCCESS 0
#define UNREFERENCED_PARAMETER(x) (void)(x)
#define ARRAYSIZE(a) (sizeof(a) / sizeof((a)[0]))
#define PAGE_SIZE 4096u
#define DECLARE_CONST_UNICODE_STRING(n, s) \
    static const WCHAR n##_b[] = s;        \
    const UNICODE_STRING n = {sizeof n##_b - 2, sizeof n##_b, (PWSTR)n##_b}
#define RtlCopyMemory memcpy
#define RtlZeroMemory(p, n) memset(p, 0, n)
#define RtlSecureZeroMemory(p, n) memset(p, 0, n)
#define RtlFillMemory(p, n, v) memset(p, v, n)

/* ---- the simulation (test_sim.cpp) ---- */
extern ULONGLONG g_now;       /* 100 ns since the boot */
extern int g_irql, g_holds;   /* spin locks held; wait locks held */
void sim_wait(ULONGLONG t100, BOOLEAN *event); /* time passes inside a wait: the firmware works, interrupts are taken, nothing at PASSIVE_LEVEL runs */
ULONG sim_rd(ULONG off);
void sim_wr(ULONG off, ULONG v);

/* ---- strings: Windows' printf as far as the driver uses it: %lu is 32 bits, %S in a wide format is a narrow string ---- */
inline void fk_fmt(char *o, size_t cap, const char *f)
{
    size_t n = 0;

    for (; *f && n + 1 < cap; f++) {
        if (*f == 'l' && f[1] != 'l' && (n == 0 || o[n - 1] != 'l') && n) { /* a single l of a conversion */
            size_t k = n;

            while (k && ((o[k - 1] >= '0' && o[k - 1] <= '9') || o[k - 1] == '.' || o[k - 1] == '-' || o[k - 1] == '*'))
                k--;
            if (k && o[k - 1] == '%')
                continue;
        }
        o[n++] = *f;
    }
    o[n] = 0;
}
inline NTSTATUS RtlStringCbVPrintfA(char *o, size_t cap, const char *f, va_list ap)
{
    char b[2048];

    fk_fmt(b, sizeof b, strstr(f, "%ws") ? "(a wide string)" : f);
    vsnprintf(o, cap, b, ap);
    return 0;
}
inline NTSTATUS RtlStringCbPrintfA(char *o, size_t cap, const char *f, ...)
{
    va_list ap;

    va_start(ap, f);
    RtlStringCbVPrintfA(o, cap, f, ap);
    va_end(ap);
    return 0;
}
inline NTSTATUS RtlStringCbPrintfExA(char *o, size_t cap, char **end, size_t *rem, ULONG, const char *f, ...)
{
    va_list ap;

    va_start(ap, f);
    RtlStringCbVPrintfA(o, cap, f, ap);
    va_end(ap);
    *end = o + strlen(o);
    *rem = cap - strlen(o);
    return 0;
}
inline NTSTATUS RtlStringCbPrintfW(WCHAR *o, size_t cap, const WCHAR *f, ...)
{
    char nf[2048], b[2048];
    size_t i;
    va_list ap;

    for (i = 0; f[i] && i + 1 < sizeof nf; i++)
        nf[i] = f[i] == 'S' && i && f[i - 1] == '%' ? 's' : (char)f[i];
    nf[i] = 0;
    va_start(ap, f);
    RtlStringCbVPrintfA(b, sizeof b, nf, ap);
    va_end(ap);
    for (i = 0; b[i] && 2 * i + 2 < cap; i++)
        o[i] = (WCHAR)b[i];
    o[i] = 0;
    return 0;
}
inline NTSTATUS RtlStringCbCopyA(char *o, size_t cap, const char *s) { snprintf(o, cap, "%s", s); return 0; }
inline VOID RtlInitUnicodeString(UNICODE_STRING *u, PCWSTR s)
{
    size_t n = 0;

    while (s[n])
        n++;
    u->Length = (USHORT)(2 * n);
    u->MaximumLength = (USHORT)(2 * n + 2);
    u->Buffer = (PWSTR)s;
}
inline size_t RtlCompareMemory(const void *a, const void *b, size_t n)
{
    size_t i;

    for (i = 0; i < n && ((const u_int8_t *)a)[i] == ((const u_int8_t *)b)[i]; i++)
        ;
    return i;
}

/* ---- the kernel ---- */
typedef int KSPIN_LOCK;
typedef struct { BOOLEAN set; } KEVENT;
enum { SynchronizationEvent, Executive, KernelMode, IO_NO_INCREMENT = 0 };
inline VOID KeInitializeSpinLock(KSPIN_LOCK *l) { *l = 0; }
inline VOID KeAcquireSpinLock(KSPIN_LOCK *l, KIRQL *i) { assert(!*l); *l = 1; *i = (KIRQL)g_irql++; }
inline VOID KeReleaseSpinLock(KSPIN_LOCK *l, KIRQL i) { assert(*l); *l = 0; g_irql--; assert(i == g_irql); }
#define KeMemoryBarrier() __sync_synchronize()
#define InterlockedIncrement(p) (++*(p))
inline LONG InterlockedExchange(volatile LONG *p, LONG v) { LONG o = *p; *p = v; return o; }
inline VOID KeInitializeEvent(KEVENT *e, int, BOOLEAN s) { e->set = s; }
inline LONG KeSetEvent(KEVENT *e, int, BOOLEAN) { e->set = 1; return 0; }
inline ULONGLONG KeQueryInterruptTime() { return g_now; }
inline NTSTATUS KeWaitForSingleObject(KEVENT *e, int, int, BOOLEAN, LARGE_INTEGER *t)
{
    assert(!g_irql);
    if (!e->set)
        sim_wait((ULONGLONG)-t->QuadPart, &e->set);
    if (!e->set)
        return STATUS_TIMEOUT;
    e->set = 0;
    return STATUS_SUCCESS;
}
inline NTSTATUS KeDelayExecutionThread(int, BOOLEAN, LARGE_INTEGER *t) { assert(!g_irql); sim_wait((ULONGLONG)-t->QuadPart, NULL); return 0; }
inline LARGE_INTEGER KeQueryPerformanceCounter(LARGE_INTEGER *f) { LARGE_INTEGER c; f->QuadPart = 24000000; c.QuadPart = (LONGLONG)(g_now / 10 * 24); return c; }
inline VOID KeQuerySystemTimePrecise(LARGE_INTEGER *t) { t->QuadPart = (LONGLONG)g_now; }
typedef struct { short Year, Month, Day, Hour, Minute, Second; } TIME_FIELDS;
inline VOID RtlTimeToTimeFields(LARGE_INTEGER *t, TIME_FIELDS *f)
{
    LONGLONG s = t->QuadPart / 10000000;

    f->Year = 2026;
    f->Month = 12;
    f->Day = (short)(1 + s / 86400 % 30);
    f->Hour = (short)(s / 3600 % 24);
    f->Minute = (short)(s / 60 % 60);
    f->Second = (short)(s % 60);
}
#define POOL_FLAG_NON_PAGED 0
#define NonPagedPoolNx 0
inline void *ExAllocatePool2(ULONG, size_t n, ULONG) { return calloc(1, n); }
inline VOID ExFreePool(void *p) { free(p); }
enum { MmCached, PAGE_READWRITE = 0, PAGE_NOCACHE = 0 };
void *MmAllocateContiguousMemorySpecifyCache(size_t n, PHYSICAL_ADDRESS lo, PHYSICAL_ADDRESS hi, PHYSICAL_ADDRESS bound, int);
PHYSICAL_ADDRESS MmGetPhysicalAddress(PVOID p);
BOOLEAN MmIsAddressValid(PVOID p);
void *MmMapIoSpaceEx(PHYSICAL_ADDRESS a, size_t n, ULONG);
inline VOID MmUnmapIoSpace(PVOID, size_t) {}
extern ULONG g_barMem[];
inline ULONG READ_REGISTER_ULONG(PULONG p) { return sim_rd((ULONG)((u_int8_t *)p - (u_int8_t *)g_barMem)); }
inline VOID WRITE_REGISTER_ULONG(PULONG p, ULONG v) { sim_wr((ULONG)((u_int8_t *)p - (u_int8_t *)g_barMem), v); }
inline NTSTATUS ZwFlushKey(HANDLE) { return 0; }
#define BCRYPT_USE_SYSTEM_PREFERRED_RNG 2
inline NTSTATUS BCryptGenRandom(PVOID, u_int8_t *p, ULONG n, ULONG) { while (n--) *p++ = (u_int8_t)rand(); return 0; }

/* ---- the bus ---- */
#define PCI_WHICHSPACE_CONFIG 0
typedef struct { PVOID Context; VOID (*InterfaceDereference)(PVOID); ULONG (*SetBusData)(PVOID, ULONG, PVOID, ULONG, ULONG); ULONG (*GetBusData)(PVOID, ULONG, PVOID, ULONG, ULONG); } BUS_INTERFACE_STANDARD;
typedef void *PINTERFACE;
static const GUID GUID_BUS_INTERFACE_STANDARD = {1};
enum { CmResourceTypeMemory = 3, CmResourceTypeInterrupt = 2, CM_RESOURCE_INTERRUPT_MESSAGE = 2 };
typedef struct {
    int Type, Flags;
    struct { struct { PHYSICAL_ADDRESS Start; ULONG Length; } Memory; struct { struct { ULONG MessageCount; } Raw; struct { ULONG Level, Vector; } Translated; } MessageInterrupt; } u;
} CM_PARTIAL_RESOURCE_DESCRIPTOR, *PCM_PARTIAL_RESOURCE_DESCRIPTOR;
typedef struct { CM_PARTIAL_RESOURCE_DESCRIPTOR d[2]; } *WDFCMRESLIST;
inline ULONG WdfCmResourceListGetCount(WDFCMRESLIST) { return 2; }
inline PCM_PARTIAL_RESOURCE_DESCRIPTOR WdfCmResourceListGetDescriptor(WDFCMRESLIST l, ULONG i) { return &l->d[i]; }

/* ---- KMDF: every handle is an object ---- */
typedef struct FkObj *WDFOBJECT, *WDFDEVICE, *WDFDRIVER, *WDFTIMER, *WDFWORKITEM, *WDFWAITLOCK, *WDFINTERRUPT, *WDFKEY, *WDFMEMORY, *NETADAPTER, *NETPACKETQUEUE;
struct FkObj {
    int kind;
    void *ctx;
    WDFOBJECT parent;
    VOID (*fn)(WDFOBJECT);      /* a timer's or a work item's callback */
    BOOLEAN armed, held;
    ULONGLONG due;
    char key[128];              /* a registry key's path */
    void *mem;
};
typedef struct { size_t ctx; WDFOBJECT ParentObject; VOID (*EvtCleanupCallback)(WDFOBJECT); VOID (*EvtDestroyCallback)(WDFOBJECT); int ExecutionLevel; } WDF_OBJECT_ATTRIBUTES;
enum { WdfExecutionLevelPassive = 1, WdfExecutionLevelDispatch, WdfTrue = 1 };
#define WDF_NO_OBJECT_ATTRIBUTES ((WDF_OBJECT_ATTRIBUTES *)0)
#define WDF_NO_HANDLE ((WDFDRIVER *)0)
#define WDF_OBJECT_ATTRIBUTES_INIT(a) memset(a, 0, sizeof *(a))
#define WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(a, T) (memset(a, 0, sizeof *(a)), (a)->ctx = sizeof(T))
#define WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(T, get) static inline T *get(WDFOBJECT h) { return (T *)h->ctx; }
WDFOBJECT fk_new(int kind, const WDF_OBJECT_ATTRIBUTES *a);
typedef enum { WdfPowerDeviceD0 = 1, WdfPowerDeviceD3Final = 5 } WDF_POWER_DEVICE_STATE;
typedef struct FkInit *PWDFDEVICE_INIT;
typedef NTSTATUS EVT_WDF_DRIVER_DEVICE_ADD(WDFDRIVER, PWDFDEVICE_INIT);
typedef NTSTATUS EVT_WDF_DEVICE_PREPARE_HARDWARE(WDFDEVICE, WDFCMRESLIST, WDFCMRESLIST);
typedef NTSTATUS EVT_WDF_DEVICE_RELEASE_HARDWARE(WDFDEVICE, WDFCMRESLIST);
typedef NTSTATUS EVT_WDF_DEVICE_D0_ENTRY(WDFDEVICE, WDF_POWER_DEVICE_STATE);
typedef NTSTATUS EVT_WDF_DEVICE_D0_EXIT(WDFDEVICE, WDF_POWER_DEVICE_STATE);
typedef VOID EVT_WDF_TIMER(WDFTIMER);
typedef VOID EVT_WDF_WORKITEM(WDFWORKITEM);
typedef BOOLEAN EVT_WDF_INTERRUPT_ISR(WDFINTERRUPT, ULONG);
typedef VOID EVT_WDF_INTERRUPT_DPC(WDFINTERRUPT, WDFOBJECT);
typedef VOID EVT_WDF_OBJECT_CONTEXT_DESTROY(WDFOBJECT);
typedef VOID EVT_WDF_OBJECT_CONTEXT_CLEANUP(WDFOBJECT);
typedef NTSTATUS DRIVER_INITIALIZE(PDRIVER_OBJECT, PUNICODE_STRING);
typedef struct { EVT_WDF_DEVICE_PREPARE_HARDWARE *EvtDevicePrepareHardware; EVT_WDF_DEVICE_RELEASE_HARDWARE *EvtDeviceReleaseHardware; EVT_WDF_DEVICE_D0_ENTRY *EvtDeviceD0Entry;
                 EVT_WDF_DEVICE_D0_EXIT *EvtDeviceD0Exit; } WDF_PNPPOWER_EVENT_CALLBACKS;
#define WDF_PNPPOWER_EVENT_CALLBACKS_INIT(p) memset(p, 0, sizeof *(p))
inline VOID WdfDeviceInitSetPnpPowerEventCallbacks(PWDFDEVICE_INIT, WDF_PNPPOWER_EVENT_CALLBACKS *) {}
NTSTATUS WdfDeviceCreate(PWDFDEVICE_INIT *, WDF_OBJECT_ATTRIBUTES *, WDFDEVICE *);
typedef struct { EVT_WDF_DRIVER_DEVICE_ADD *add; } WDF_DRIVER_CONFIG;
inline VOID WDF_DRIVER_CONFIG_INIT(WDF_DRIVER_CONFIG *c, EVT_WDF_DRIVER_DEVICE_ADD *a) { c->add = a; }
inline NTSTATUS WdfDriverCreate(PDRIVER_OBJECT, PUNICODE_STRING, WDF_OBJECT_ATTRIBUTES *, WDF_DRIVER_CONFIG *, WDFDRIVER *) { return 0; }
typedef struct { EVT_WDF_TIMER *fn; BOOLEAN AutomaticSerialization; int UseHighResolutionTimer; } WDF_TIMER_CONFIG;
inline VOID WDF_TIMER_CONFIG_INIT(WDF_TIMER_CONFIG *c, EVT_WDF_TIMER *f) { memset(c, 0, sizeof *c); c->fn = f; }
inline NTSTATUS WdfTimerCreate(WDF_TIMER_CONFIG *c, WDF_OBJECT_ATTRIBUTES *a, WDFTIMER *t) { *t = fk_new('t', a); (*t)->fn = c->fn; return 0; }
#define WDF_REL_TIMEOUT_IN_MS(ms) (-(LONGLONG)(ms) * 10000)
inline BOOLEAN WdfTimerStart(WDFTIMER t, LONGLONG due) { t->armed = 1; t->due = g_now + (ULONGLONG)-due; return 0; }
inline BOOLEAN WdfTimerStop(WDFTIMER t, BOOLEAN) { t->armed = 0; return 0; }
inline WDFOBJECT WdfTimerGetParentObject(WDFTIMER t) { return t->parent; }
typedef struct { EVT_WDF_WORKITEM *fn; BOOLEAN AutomaticSerialization; } WDF_WORKITEM_CONFIG;
inline VOID WDF_WORKITEM_CONFIG_INIT(WDF_WORKITEM_CONFIG *c, EVT_WDF_WORKITEM *f) { c->fn = f; }
inline NTSTATUS WdfWorkItemCreate(WDF_WORKITEM_CONFIG *c, WDF_OBJECT_ATTRIBUTES *a, WDFWORKITEM *w) { *w = fk_new('w', a); (*w)->fn = c->fn; return 0; }
inline VOID WdfWorkItemEnqueue(WDFWORKITEM w) { w->armed = 1; }
VOID WdfWorkItemFlush(WDFWORKITEM w);
inline WDFOBJECT WdfWorkItemGetParentObject(WDFWORKITEM w) { return w->parent; }
inline NTSTATUS WdfWaitLockCreate(WDF_OBJECT_ATTRIBUTES *a, WDFWAITLOCK *l) { *l = fk_new('l', a); return 0; }
inline NTSTATUS WdfWaitLockAcquire(WDFWAITLOCK l, PVOID) { assert(!l->held && !g_irql); l->held = 1; g_holds++; return 0; } /* held already: this thread would wait for itself */
inline VOID WdfWaitLockRelease(WDFWAITLOCK l) { assert(l->held); l->held = 0; g_holds--; }
typedef struct { int d; } WDF_INTERRUPT_CONFIG;
inline VOID WDF_INTERRUPT_CONFIG_INIT(WDF_INTERRUPT_CONFIG *, EVT_WDF_INTERRUPT_ISR *, EVT_WDF_INTERRUPT_DPC *) {}
inline NTSTATUS WdfInterruptCreate(WDFDEVICE d, WDF_INTERRUPT_CONFIG *, WDF_OBJECT_ATTRIBUTES *, WDFINTERRUPT *i) { *i = fk_new('i', NULL); (*i)->parent = d; return 0; }
inline WDFDEVICE WdfInterruptGetDevice(WDFINTERRUPT i) { return i->parent; }
inline BOOLEAN WdfInterruptQueueDpcForIsr(WDFINTERRUPT i) { i->armed = 1; return 1; }
enum WDF_DEVICE_FAILED_ACTION { WdfDeviceFailedAttemptRestart = 1 };
enum POWER_ACTION { PowerActionNone };
inline POWER_ACTION WdfDeviceGetSystemPowerAction(WDFDEVICE) { return PowerActionNone; }
VOID WdfDeviceSetFailed(WDFDEVICE, int);
NTSTATUS WdfFdoQueryForInterface(WDFDEVICE, const GUID *, PINTERFACE, USHORT, USHORT, PVOID);
inline NTSTATUS WdfMemoryCreate(WDF_OBJECT_ATTRIBUTES *, int, ULONG, size_t n, WDFMEMORY *m, PVOID *p) { *m = fk_new('m', NULL); (*m)->mem = *p = calloc(1, n ? n : 1); return 0; }
VOID WdfObjectDelete(WDFOBJECT);

/* ---- the registry ---- */
enum { PLUGPLAY_REGKEY_DEVICE = 1, PLUGPLAY_REGKEY_DRIVER, KEY_READ = 1, KEY_WRITE = 2, KEY_SET_VALUE = 2, KEY_QUERY_VALUE = 1, REG_OPTION_NON_VOLATILE = 0, REG_OPTION_VOLATILE = 1, REG_SZ = 1,
       REG_BINARY = 3, REG_DWORD = 4 };
NTSTATUS WdfDeviceOpenRegistryKey(WDFDEVICE, ULONG which, ULONG access, WDF_OBJECT_ATTRIBUTES *, WDFKEY *);
NTSTATUS WdfRegistryCreateKey(WDFKEY, const UNICODE_STRING *, ULONG, ULONG options, ULONG *, WDF_OBJECT_ATTRIBUTES *, WDFKEY *);
NTSTATUS WdfRegistryOpenKey(WDFKEY, const UNICODE_STRING *, ULONG, WDF_OBJECT_ATTRIBUTES *, WDFKEY *);
VOID WdfRegistryClose(WDFKEY);
NTSTATUS WdfRegistryQueryValue(WDFKEY, const UNICODE_STRING *, ULONG n, PVOID p, ULONG *got, ULONG *type);
NTSTATUS WdfRegistryAssignValue(WDFKEY, const UNICODE_STRING *, ULONG type, ULONG n, const void *p);
inline NTSTATUS WdfRegistryQueryULong(WDFKEY k, const UNICODE_STRING *n, ULONG *v)
{
    ULONG x, got = 0, type = 0;
    NTSTATUS s = WdfRegistryQueryValue(k, n, 4, &x, &got, &type);

    if (!NT_SUCCESS(s) || type != REG_DWORD)
        return STATUS_OBJECT_NAME_NOT_FOUND;
    *v = x;
    return 0;
}
inline NTSTATUS WdfRegistryAssignULong(WDFKEY k, const UNICODE_STRING *n, ULONG v) { return WdfRegistryAssignValue(k, n, REG_DWORD, 4, &v); }
inline NTSTATUS WdfRegistryAssignUnicodeString(WDFKEY k, const UNICODE_STRING *n, const UNICODE_STRING *v) { return WdfRegistryAssignValue(k, n, REG_SZ, v->Length, v->Buffer); }
inline NTSTATUS WdfRegistryQueryUnicodeString(WDFKEY k, const UNICODE_STRING *n, USHORT *, UNICODE_STRING *v)
{
    ULONG got = 0, type = 0;
    NTSTATUS s = WdfRegistryQueryValue(k, n, v->MaximumLength, v->Buffer, &got, &type);

    if (!NT_SUCCESS(s) || type != REG_SZ)
        return STATUS_OBJECT_NAME_NOT_FOUND;
    v->Length = (USHORT)got;
    return 0;
}
inline HANDLE WdfRegistryWdmGetHandle(WDFKEY k) { return k; }

/* ---- NetAdapterCx ---- */
typedef struct { int d; } NETADAPTER_INIT, NETTXQUEUE_INIT, NETRXQUEUE_INIT, WIFIDIRECT_DEVICE_INIT, NET_ADAPTER_LINK_STATE, NET_ADAPTER_LINK_LAYER_CAPABILITIES, NET_ADAPTER_LINK_LAYER_ADDRESS,
    NET_EXTENSION, NET_EXTENSION_QUERY;
typedef struct { ULONG BeginIndex, EndIndex; } NET_RING;
typedef struct { NET_RING p, f; } NET_RING_COLLECTION;
typedef struct { ULONG FragmentIndex, FragmentCount; BOOLEAN Ignore; int Layout; } NET_PACKET;
typedef struct { ULONGLONG ValidLength, Offset, Capacity; } NET_FRAGMENT;
typedef struct { PVOID VirtualAddress; } NET_FRAGMENT_VIRTUAL_ADDRESS;
typedef struct { ULONG FragmentRingNumberOfElementsHint; } NET_ADAPTER_TX_CAPABILITIES, NET_ADAPTER_RX_CAPABILITIES;
typedef NTSTATUS EVT_NET_ADAPTER_CREATE_TXQUEUE(NETADAPTER, NETTXQUEUE_INIT *);
typedef NTSTATUS EVT_NET_ADAPTER_CREATE_RXQUEUE(NETADAPTER, NETRXQUEUE_INIT *);
typedef VOID EVT_PACKET_QUEUE_ADVANCE(NETPACKETQUEUE);
typedef VOID EVT_PACKET_QUEUE_SET_NOTIFICATION_ENABLED(NETPACKETQUEUE, BOOLEAN);
typedef VOID EVT_PACKET_QUEUE_CANCEL(NETPACKETQUEUE);
typedef struct { int d; } NET_PACKET_QUEUE_CONFIG, NET_ADAPTER_DATAPATH_CALLBACKS;
enum { MediaConnectStateConnected, MediaDuplexStateFull, NetAdapterPauseFunctionTypeUnsupported, NetAdapterAutoNegotiationFlagNone, NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_VERSION_1, NetExtensionTypeFragment };
#define NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_NAME L"va"
#define NET_ADAPTER_LINK_STATE_INIT(...) ((void)0)
#define NET_ADAPTER_LINK_STATE_INIT_DISCONNECTED(...) ((void)0)
#define NET_ADAPTER_DATAPATH_CALLBACKS_INIT(...) ((void)0)
#define NET_ADAPTER_LINK_LAYER_CAPABILITIES_INIT(...) ((void)0)
#define NET_ADAPTER_LINK_LAYER_ADDRESS_INIT(...) ((void)0)
#define NET_ADAPTER_TX_CAPABILITIES_INIT(...) ((void)0)
#define NET_ADAPTER_RX_CAPABILITIES_INIT_SYSTEM_MANAGED(...) ((void)0)
#define NET_PACKET_QUEUE_CONFIG_INIT(...) ((void)0)
#define NET_EXTENSION_QUERY_INIT(...) ((void)0)
#define NetAdapterInitSetDatapathCallbacks(...) ((void)0)
#define NetAdapterSetLinkLayerCapabilities(...) ((void)0)
#define NetAdapterSetLinkLayerMtuSize(...) ((void)0)
#define NetAdapterSetPermanentLinkLayerAddress(...) ((void)0)
#define NetAdapterSetCurrentLinkLayerAddress(...) ((void)0)
#define NetAdapterSetDataPathCapabilities(...) ((void)0)
#define NetAdapterSetLinkState(...) ((void)0)
#define NetTxQueueGetExtension(...) ((void)0)
#define NetRxQueueGetExtension(...) ((void)0)
#define NetRxQueueNotifyMoreReceivedPacketsAvailable(q) ((void)(q))
#define NetTxQueueNotifyMoreCompletedPacketsAvailable(q) ((void)(q))
inline NTSTATUS NetDeviceInitConfig(PWDFDEVICE_INIT) { return 0; }
inline NTSTATUS NetAdapterCreate(NETADAPTER_INIT *, WDF_OBJECT_ATTRIBUTES *a, NETADAPTER *o) { *o = fk_new('a', a); return 0; }
inline NTSTATUS NetAdapterStart(NETADAPTER) { return 0; }
inline NTSTATUS NetTxQueueCreate(NETTXQUEUE_INIT *, WDF_OBJECT_ATTRIBUTES *a, NET_PACKET_QUEUE_CONFIG *, NETPACKETQUEUE *q) { *q = fk_new('q', a); return 0; }
inline NTSTATUS NetRxQueueCreate(NETRXQUEUE_INIT *, WDF_OBJECT_ATTRIBUTES *a, NET_PACKET_QUEUE_CONFIG *, NETPACKETQUEUE *q) { *q = fk_new('q', a); return 0; }
inline NET_RING_COLLECTION const *NetTxQueueGetRingCollection(NETPACKETQUEUE q) { return (NET_RING_COLLECTION const *)q->mem; }
inline NET_RING_COLLECTION const *NetRxQueueGetRingCollection(NETPACKETQUEUE q) { return (NET_RING_COLLECTION const *)q->mem; }
inline NET_RING *NetRingCollectionGetPacketRing(NET_RING_COLLECTION const *c) { return (NET_RING *)&c->p; }
inline NET_RING *NetRingCollectionGetFragmentRing(NET_RING_COLLECTION const *c) { return (NET_RING *)&c->f; }
inline UINT32 NetRingIncrementIndex(NET_RING *, UINT32 i) { return (i + 1) & 1023u; }
inline NET_PACKET *NetRingGetPacketAtIndex(NET_RING *, UINT32) { return NULL; } /* the simulation moves no packets through Windows' rings */
inline NET_FRAGMENT *NetRingGetFragmentAtIndex(NET_RING *, UINT32) { return NULL; }
inline NET_FRAGMENT_VIRTUAL_ADDRESS *NetExtensionGetFragmentVirtualAddress(const NET_EXTENSION *, UINT32) { return NULL; }

/* ---- WiFiCx and WDI ---- */
struct FkReq { UINT16 id; UINT len, cap; BOOLEAN done, busy; NTSTATUS st; u_int8_t b[600]; };
typedef struct FkReq *WIFIREQUEST;
typedef VOID EVT_WIFI_DEVICE_SEND_COMMAND(WDFDEVICE, WIFIREQUEST);
typedef NTSTATUS EVT_WIFI_DEVICE_CREATE_ADAPTER(WDFDEVICE, NETADAPTER_INIT *);
typedef NTSTATUS EVT_WIFI_DEVICE_CREATE_WIFIDIRECTDEVICE(WDFDEVICE, WIFIDIRECT_DEVICE_INIT *);
typedef struct { int d; } WIFI_DEVICE_CONFIG;
enum { WDI_VERSION_LATEST, WIFI_ADAPTER_EXTENSIBLE_STATION };
inline VOID WIFI_DEVICE_CONFIG_INIT(WIFI_DEVICE_CONFIG *, int, EVT_WIFI_DEVICE_SEND_COMMAND *, EVT_WIFI_DEVICE_CREATE_ADAPTER *, EVT_WIFI_DEVICE_CREATE_WIFIDIRECTDEVICE *) {}
inline NTSTATUS WifiDeviceInitConfig(PWDFDEVICE_INIT) { return 0; }
inline NTSTATUS WifiDeviceInitialize(WDFDEVICE, WIFI_DEVICE_CONFIG *) { return 0; }
inline ULONG WifiDeviceGetOsWdiVersion(WDFDEVICE) { return 0; }
inline int WifiAdapterInitGetType(NETADAPTER_INIT *) { return WIFI_ADAPTER_EXTENSIBLE_STATION; }
inline NTSTATUS WifiAdapterInitialize(NETADAPTER) { return 0; }
inline ULONG WifiAdapterGetPortId(NETADAPTER) { return 0; }
inline void *WifiRequestGetInOutBuffer(WIFIREQUEST r, UINT *in, UINT *out) { *in = r->len; *out = r->cap; return r->b; }
inline UINT16 WifiRequestGetMessageId(WIFIREQUEST r) { return r->id; }
inline VOID WifiRequestComplete(WIFIREQUEST r, NTSTATUS s, UINT) { assert(!r->done); r->done = 1; r->st = s; }
VOID WifiDeviceReceiveIndication(WDFDEVICE, UINT16 id, WDFMEMORY);
enum { WDI_TASK_SCAN = 1, WDI_TASK_CONNECT, WDI_TASK_DISCONNECT, WDI_TASK_SET_RADIO_STATE, WDI_TASK_DOT11_RESET, WDI_ABORT_TASK, WDI_IHV_REQUEST, WDI_SET_ADD_CIPHER_KEYS, WDI_SET_DELETE_CIPHER_KEYS,
       WDI_SET_DEFAULT_KEY_ID, WDI_SET_ADAPTER_CONFIGURATION, WDI_SET_RECEIVE_PACKET_FILTER, WDI_SET_MULTICAST_LIST, WDI_SET_PRIVACY_EXEMPTION_LIST, WDI_SET_CONNECTION_QUALITY, WDI_SET_FLUSH_BSS_ENTRY,
       WDI_GET_BSS_ENTRY_LIST, WDI_SET_END_DWELL_TIME, WDI_SET_ADVERTISEMENT_INFORMATION, WDI_INDICATION_SCAN_COMPLETE, WDI_INDICATION_BSS_ENTRY_LIST, WDI_INDICATION_ASSOCIATION_RESULT,
       WDI_INDICATION_LINK_STATE_CHANGE, WDI_INDICATION_DISASSOCIATION, WDI_INDICATION_IHV_EVENT, WDI_INDICATION_CONNECT_COMPLETE, WDI_INDICATION_DISCONNECT_COMPLETE, WDI_INDICATION_RADIO_STATUS,
       WDI_INDICATION_SET_RADIO_STATE_COMPLETE, WDI_INDICATION_DOT11_RESET_COMPLETE, WDI_INDICATION_FIRMWARE_STALLED };
typedef enum { WDI_ASSOC_STATUS_SUCCESS, WDI_ASSOC_STATUS_FAILURE, WDI_ASSOC_STATUS_ABORTED, WDI_ASSOC_STATUS_ASSOC_EXCHANGE_FAILURE, WDI_ASSOC_STATUS_AUTH_EXCHANGE_FAILURE, WDI_ASSOC_STATUS_NO_ASSOC_RESPONSE,
               WDI_ASSOC_STATUS_PEER_DEAUTHENTICATED, WDI_ASSOC_STATUS_DISASSOCIATE_NOT_VISIBLE, WDI_ASSOC_STATUS_DISASSOCIATED_BY_HOST } WDI_ASSOC_STATUS;
typedef enum { WDI_PHY_TYPE_OFDM = 4, WDI_PHY_TYPE_ERP = 6, WDI_PHY_TYPE_HT, WDI_PHY_TYPE_VHT, WDI_PHY_TYPE_HE = 10, WDI_PHY_TYPE_EHT } WDI_PHY_TYPE;
typedef enum { WDI_AUTH_ALGO_UNKNOWN, WDI_AUTH_ALGO_80211_OPEN, WDI_AUTH_ALGO_RSNA_PSK = 7, WDI_AUTH_ALGO_WPA3_SAE = 9 } WDI_AUTH_ALGORITHM;
typedef enum { WDI_CIPHER_ALGO_NONE, WDI_CIPHER_ALGO_TKIP = 2, WDI_CIPHER_ALGO_CCMP = 4, WDI_CIPHER_ALGO_BIP = 6 } WDI_CIPHER_ALGORITHM;
typedef int WDI_BAND_ID;
enum { WDI_DS_UNKNOWN };
typedef struct { ULONGLONG a; ULONG v; } TLV_CONTEXT;
template <class T> struct FkArr { ULONG ElementCount; T *pElements; VOID SimpleAssign(T *p, ULONG n) { pElements = p; ElementCount = n; } };
typedef FkArr<u_int8_t> WDI_BYTE_BLOB;
typedef struct { u_int8_t Address[6]; } WDI_MAC_ADDRESS;
typedef struct {
    WDI_MAC_ADDRESS BSSID;
    struct { BOOLEAN ProbeResponseFrame_IsPresent, BSSSelectionParameters_IsPresent; } Optional;
    WDI_BYTE_BLOB ProbeResponseFrame, BeaconFrame;
    struct { ULONG ChannelNumber; WDI_BAND_ID BandId; } ChannelInfo;
    struct { int RSSI; ULONG LinkQuality; } SignalInfo;
    struct { ULONG SelectionFlags; } BSSSelectionParameters;
} WDI_CONNECT_BSS_ENTRY_CONTAINER;
typedef struct {
    struct { FkArr<WDI_BYTE_BLOB> SSIDList; FkArr<WDI_AUTH_ALGORITHM> AuthenticationAlgorithms; FkArr<WDI_CIPHER_ALGORITHM> UnicastCipherAlgorithms; struct { BOOLEAN MFPEnabled; } ConnectionSettings; } ConnectParameters;
    FkArr<WDI_CONNECT_BSS_ENTRY_CONTAINER> PreferredBSSEntryList;
} WDI_TASK_CONNECT_PARAMETERS;
extern WDI_TASK_CONNECT_PARAMETERS g_connect; /* the parsed form of the connect task the simulated Windows sends */
inline NDIS_STATUS ParseWdiTaskConnectToIhv(ULONG, const u_int8_t *, TLV_CONTEXT *, WDI_TASK_CONNECT_PARAMETERS *p) { *p = g_connect; return 0; }
inline VOID CleanupParsedWdiTaskConnectToIhv(WDI_TASK_CONNECT_PARAMETERS *) {}
struct WDI_ASSOCIATION_RESULT_CONTAINER {
    WDI_MAC_ADDRESS BSSID;
    struct { WDI_ASSOC_STATUS AssociationStatus; ULONG StatusCode; WDI_AUTH_ALGORITHM AuthAlgorithm; WDI_CIPHER_ALGORITHM UnicastCipherAlgorithm, MulticastDataCipherAlgorithm, MulticastMgmtCipherAlgorithm; int DSInfo; WDI_BAND_ID BandID; } AssociationResultParameters;
    struct { ULONG AssociationRequestFrame_IsPresent : 1, AssociationResponseFrame_IsPresent : 1, BeaconProbeResponse_IsPresent : 1; } Optional;
    WDI_BYTE_BLOB AssociationRequestFrame, AssociationResponseFrame, BeaconProbeResponse;
    FkArr<WDI_PHY_TYPE> ActivePhyTypeList;
    WDI_ASSOCIATION_RESULT_CONTAINER() { memset((void *)this, 0, sizeof *this); }
};
typedef struct { FkArr<WDI_ASSOCIATION_RESULT_CONTAINER> AssociationResults; } WDI_INDICATION_ASSOCIATION_RESULT_LIST;
struct WDI_LINK_INFO_CONTAINER { WDI_MAC_ADDRESS LocalLinkMACAddress, PeerLinkMACAddress; ULONG ChannelNumber; WDI_BAND_ID BandId; int RSSI; ULONG Bandwidth; };
typedef struct { struct { WDI_MAC_ADDRESS PeerMACAddress; ULONG TxLinkSpeed, RxLinkSpeed; UINT8 LinkQuality; } LinkStateChangeParameters; FkArr<WDI_LINK_INFO_CONTAINER> LinkInfo; } WDI_INDICATION_LINK_STATE_CHANGE_PARAMETERS;
typedef struct { struct { WDI_MAC_ADDRESS MacAddress; WDI_ASSOC_STATUS DisassociationWABIReason; } DisconnectIndicationParameters; } WDI_INDICATION_DISASSOCIATION_PARAMETERS;
VOID sim_assoc(const WDI_ASSOCIATION_RESULT_CONTAINER *r);
inline NDIS_STATUS fk_gen(ULONG *n, UINT8 **o) { *n = 4; *o = (UINT8 *)calloc(1, 4); return 0; }
inline NDIS_STATUS GenerateWdiIndicationAssociationResultFromIhv(WDI_INDICATION_ASSOCIATION_RESULT_LIST *l, ULONG, TLV_CONTEXT *, ULONG *n, UINT8 **o) { sim_assoc(l->AssociationResults.pElements); return fk_gen(n, o); }
inline NDIS_STATUS GenerateWdiIndicationLinkStateChangeFromIhv(WDI_INDICATION_LINK_STATE_CHANGE_PARAMETERS *, ULONG, TLV_CONTEXT *, ULONG *n, UINT8 **o) { return fk_gen(n, o); }
inline NDIS_STATUS GenerateWdiIndicationDisassociationFromIhv(WDI_INDICATION_DISASSOCIATION_PARAMETERS *, ULONG, TLV_CONTEXT *, ULONG *n, UINT8 **o) { return fk_gen(n, o); }
inline VOID FreeGenerated(UINT8 *p) { free(p); }
/* capabilities: taken and forgotten */
typedef enum { DOT11_AUTH_ALGO_80211_OPEN = 1, DOT11_AUTH_ALGO_RSNA_PSK = 7, DOT11_AUTH_ALGO_WPA3_SAE = 9 } DOT11_AUTH_ALGORITHM;
typedef enum { DOT11_CIPHER_ALGO_NONE, DOT11_CIPHER_ALGO_CCMP = 4, DOT11_CIPHER_ALGO_BIP = 6 } DOT11_CIPHER_ALGORITHM;
typedef struct { DOT11_AUTH_ALGORITHM a; DOT11_CIPHER_ALGORITHM c; } DOT11_AUTH_CIPHER_PAIR;
typedef int RSNA_AKM_SUITE;
enum { rsna_akm_psk, rsna_akm_sae_pmk256, WDI_BLUETOOTH_COEXISTENCE_PERFORMANCE_MAINTAINED, WDI_DATA_RATE_RX_RATE = 1, WDI_DATA_RATE_TX_RATE = 2 };
typedef struct { ULONG ChannelNumber, ChannelCenterFrequency; } WDI_CHANNEL_MAPPING_ENTRY;
typedef struct { WDI_BAND_ID BandID; BOOLEAN BandState; ULONG NumValidPhyTypes; WDI_PHY_TYPE *ValidPhyTypeList; ULONG NumValidChannelTypes; WDI_CHANNEL_MAPPING_ENTRY *ValidChannelTypes; ULONG NumChannelWidths; UINT32 *ChannelWidthList; } WIFI_BAND_INFO;
typedef struct { WDI_PHY_TYPE PhyType; ULONG NumberDataRateEntries; struct { int DataRateFlag; USHORT DataRateValue; } DataRateList[32]; } WIFI_PHY_INFO;
typedef struct { BOOLEAN HardwareRadioState, SoftwareRadioState; char FirmwareVersion[64]; ULONG NumRxStreams, NumTxStreams, BluetoothCoexistenceSupport, NumRadios; } WIFI_DEVICE_CAPABILITIES;
typedef struct { ULONG ScanSSIDListSize, DesiredSSIDListSize, PrivacyExemptionListSize, KeyMappingTableSize, DefaultKeyTableSize, WEPKeyValueMaxLength, MaxNumPerSTA, MFPCapable, NumSupportedUnicastAlgorithms,
                     NumSupportedMulticastDataAlgorithms, NumSupportedMulticastMgmtAlgorithms, MaxMLOLinksSupported, NumAkmsSupported; DOT11_AUTH_CIPHER_PAIR *UnicastAlgorithmsList, *MulticastDataAlgorithmsList,
                     *MulticastMgmtAlgorithmsList; WDI_MAC_ADDRESS *MLOAddressesList; RSNA_AKM_SUITE *AkmsList; } WIFI_STATION_CAPABILITIES;
typedef struct { ULONG NumBands; WIFI_BAND_INFO *BandInfoList; } WIFI_BAND_CAPABILITIES;
typedef struct { ULONG NumPhyTypes; WIFI_PHY_INFO *PhyInfoList; } WIFI_PHY_CAPABILITIES;
#define WIFI_DEVICE_CAPABILITIES_INIT(p) memset(p, 0, sizeof *(p))
#define WIFI_STATION_CAPABILITIES_INIT(p) memset(p, 0, sizeof *(p))
#define WIFI_BAND_CAPABILITIES_INIT(p) memset(p, 0, sizeof *(p))
#define WIFI_PHY_CAPABILITIES_INIT(p) memset(p, 0, sizeof *(p))
#define WifiDeviceSetDeviceCapabilities(d, p) ((void)(p), STATUS_SUCCESS)
#define WifiDeviceSetStationCapabilities(d, p) ((void)(p), STATUS_SUCCESS)
#define WifiDeviceSetBandCapabilities(d, p) ((void)(p), STATUS_SUCCESS)
#define WifiDeviceSetPhyCapabilities(d, p) ((void)(p), STATUS_SUCCESS)
#endif
