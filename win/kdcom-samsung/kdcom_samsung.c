/*++
    kdcom_samsung.c

    UNTESTED SKELETON. kdcom-class debug transport for the Apple Samsung
    S5L-family UART on T6050 (Apple M5). Not compiled, loaded or executed
    anywhere yet. Register model is from analysis of the stock serial driver
    (UFSTAT +0x18 / UTXH +0x20 / URXH +0x24, 32-bit, PA 0x505200000,
    window 0x4000); the UFSTAT bit-9 TXFULL poll and the UTXH store are PROVEN
    from code but not yet confirmed on hardware.

    The transport-selection mechanism (DBG2 OEM data vs boot setting vs kdcom
    replacement) is UNRESOLVED by design. See README.md.

    SPDX-License-Identifier: GPL-2.0-or-later
    SPDX-FileCopyrightText: 2026 Sasha Kot
--*/

/*++
    NOTE: the exact prototypes must be synced from the WDK kdcom.h of the
    target Windows build (KD_TRANSPORT_INTERFACE for recent builds, or the
    legacy KdInitialize/KdPrint-style serial contract). The stubs below are
    shape-only placeholders so the register core can be reviewed before the
    interface is pinned.
--*/

#include <ntddk.h>

/*
 * Register model (from analysis of the stock serial driver).
 * All accesses are 32-bit. There is NO LSR at +0x05 (that byte is UCON) and
 * the layout is not PL011 UARTFR: do not borrow 16550/PL011 drivers.
 */
#define SAMSUNG_UFSTAT_OFFSET     0x18UL
#define SAMSUNG_UTXH_OFFSET       0x20UL
#define SAMSUNG_URXH_OFFSET       0x24UL

#define SAMSUNG_UFSTAT_RXCNT_MASK 0x0F   /* bits 3:0  */
#define SAMSUNG_UFSTAT_RXFULL     0x100  /* bit  8    */
#define SAMSUNG_UFSTAT_TXFULL     0x200  /* bit  9    */

#define SAMSUNG_UART_PA           0x505200000ULL
#define SAMSUNG_UART_WINDOW       0x4000UL

/* Polling budgets. Values are placeholders pending hardware measurements. */
#define SAMSUNG_TX_SPIN_LIMIT     0x100000UL
#define SAMSUNG_RX_SPIN_LIMIT     0x100000UL

static volatile ULONG *g_UartBase = NULL;

static
ULONG
SamsungRead32 (
    _In_ ULONG Offset
    )
{
    return READ_REGISTER_ULONG((PULONG)((PUCHAR)g_UartBase + Offset));
}

static
VOID
SamsungWrite32 (
    _In_ ULONG Offset,
    _In_ ULONG Value
    )
{
    WRITE_REGISTER_ULONG((PULONG)((PUCHAR)g_UartBase + Offset), Value);
}

static
BOOLEAN
SamsungUartPutByte (
    _In_ UCHAR Byte
    )
{
    ULONG Spin;

    for (Spin = 0; Spin < SAMSUNG_TX_SPIN_LIMIT; Spin++) {
        if ((SamsungRead32(SAMSUNG_UFSTAT_OFFSET) & SAMSUNG_UFSTAT_TXFULL) == 0) {
            SamsungWrite32(SAMSUNG_UTXH_OFFSET, (ULONG)Byte);
            return TRUE;
        }
    }
    return FALSE;
}

static
BOOLEAN
SamsungUartGetByte (
    _Out_ PUCHAR Byte,
    _In_ ULONG TimeoutIterations
    )
{
    ULONG Spin;

    for (Spin = 0; Spin < TimeoutIterations; Spin++) {
        ULONG Ufstat = SamsungRead32(SAMSUNG_UFSTAT_OFFSET);

        if ((Ufstat & SAMSUNG_UFSTAT_RXCNT_MASK) != 0) {
            *Byte = (UCHAR)(SamsungRead32(SAMSUNG_URXH_OFFSET) & 0xFF);
            return TRUE;
        }
        if ((Ufstat & SAMSUNG_UFSTAT_RXFULL) != 0) {
            /*
             * RXFIFO marked full but RXCNT reads zero: model violation.
             * Drop the queue rather than spin forever (policy TBD on hardware).
             */
            break;
        }
    }
    return FALSE;
}

/*++
    Transport glue placeholders. Sync with WDK kdcom.h before building:
    the real entry points are KdInitializeLibrary-style routines that fill a
    KD_TRANSPORT_INTERFACE (KdPrint, KdReceivePacket, KdSendPacket, ...).
--*/

NTSTATUS
KdSamsungInitialize (
    _In_ PULONG DebugDeviceAddress,   /* from DBG2 GAS, expect 0x505200000 */
    _In_ ULONG DebugDeviceIrq         /* from handoff/DBG2; unused, polled */
    )
{
    if ((DebugDeviceAddress == NULL) ||
        (*DebugDeviceAddress == 0) ||
        ((*DebugDeviceAddress % sizeof(ULONG)) != 0)) {
        return STATUS_INVALID_PARAMETER;
    }

    g_UartBase = (volatile ULONG *)(ULONG_PTR)*DebugDeviceAddress;
    UNREFERENCED_PARAMETER(DebugDeviceIrq);
    return STATUS_SUCCESS;
}

NTSTATUS
KdSamsungSendBytes (
    _In_reads_(Length) PUCHAR Buffer,
    _In_ ULONG Length
    )
{
    ULONG Index;

    for (Index = 0; Index < Length; Index++) {
        if (!SamsungUartPutByte(Buffer[Index])) {
            return STATUS_IO_TIMEOUT;
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS
KdSamsungReceiveByte (
    _Out_ PUCHAR Byte
    )
{
    return SamsungUartGetByte(Byte, SAMSUNG_RX_SPIN_LIMIT)
        ? STATUS_SUCCESS
        : STATUS_TIMEOUT;
}
