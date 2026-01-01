// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include "qspi_mock.h"

#define FLASH_SIZE 0x1000000
#define TX_CAPACITY 8192

static UINT8 p_regs[0x40];
static UINT8 c_regs[0x80];
static UINT8 flash[FLASH_SIZE];
static UINT8 tx_data[TX_CAPACITY];
static UINT8 rx_data[4096];
static UINT32 header;
static UINT32 header_words;
static UINT32 payload;
static UINT32 tx_bytes;
static UINT32 tx_fill;
static UINT32 rx_bytes;
static UINT32 rx_index;
static UINT32 transactions;
static UINT32 last_header;
static UINT32 wrdi_count;
static BOOLEAN started;
static BOOLEAN completion_timeout;
static UINT8 flash_status;

static UINT32 read_word(CONST VOID *buffer)
{
    UINT32 value;
    memcpy(&value, buffer, sizeof(value));
    return value;
}

static void write_word(VOID *buffer, UINT32 value)
{
    memcpy(buffer, &value, sizeof(value));
}

static UINT32 rx_size(void)
{
    if ((tx_data[0] == 0x6b) || (tx_data[0] == 0x05) || (tx_data[0] == 0x9f))
        return payload;
    return 0;
}

static void execute(void)
{
    UINT32 address;
    UINT32 count;
    UINT32 index;

    if (!started || completion_timeout || tx_bytes < ((header >> 16) & 0xf) + payload)
        return;
    if (tx_bytes == 0)
        return;
    transactions++;
    last_header = header;
    count = rx_size();
    rx_bytes = count;
    rx_index = 0;
    address = ((UINT32)tx_data[1] << 16) | ((UINT32)tx_data[2] << 8) | tx_data[3];
    switch (tx_data[0]) {
    case 0x05:
        rx_data[0] = flash_status;
        break;
    case 0x06:
        flash_status |= 2;
        break;
    case 0x04:
        flash_status = 0;
        wrdi_count++;
        break;
    case 0x9f:
        rx_data[0] = 0xc8;
        rx_data[1] = 0x83;
        rx_data[2] = 0x17;
        break;
    case 0x6b:
        assert(address + count <= FLASH_SIZE);
        memcpy(rx_data, flash + address, count);
        break;
    case 0x02:
        assert((flash_status & 2) != 0);
        assert(address + payload <= FLASH_SIZE);
        for (index = 0; index < payload; index++)
            flash[address + index] &= tx_data[4 + index];
        flash_status = 0;
        break;
    case 0x20:
    case 0xd8:
        count = tx_data[0] == 0x20 ? 0x1000 : 0x10000;
        assert((flash_status & 2) != 0);
        assert(address + count <= FLASH_SIZE);
        memset(flash + address, 0xff, count);
        flash_status = 0;
        break;
    default:
        assert(0);
    }
    tx_fill = 0;
    write_word(c_regs + 0x2c, 1);
}

VOID QspiMockReset(VOID)
{
    memset(p_regs, 0, sizeof(p_regs));
    memset(c_regs, 0, sizeof(c_regs));
    memset(flash, 0xff, sizeof(flash));
    memset(tx_data, 0, sizeof(tx_data));
    memset(rx_data, 0, sizeof(rx_data));
    write_word(c_regs + 0x38, 4);
    header_words = 0;
    header = payload = tx_bytes = tx_fill = rx_bytes = rx_index = 0;
    transactions = 0;
    last_header = 0;
    wrdi_count = 0;
    started = completion_timeout = FALSE;
    flash_status = 0;
}

UINTN QspiMockPBase(VOID) { return (UINTN)p_regs; }
UINTN QspiMockCBase(VOID) { return (UINTN)c_regs; }
UINT8 *QspiMockFlash(VOID) { return flash; }
VOID QspiMockSetCompletionTimeout(BOOLEAN Enable) { completion_timeout = Enable; }
UINT32 QspiMockTransactionCount(VOID) { return transactions; }
UINT32 QspiMockLastHeader(VOID) { return last_header; }
UINT32 QspiMockWrdiCount(VOID) { return wrdi_count; }
UINT32 QspiMockClockDivider(VOID) { return read_word(c_regs + 0x64); }

UINT32 EFIAPI MmioRead32(UINTN Address)
{
    UINT32 value;
    if (Address == (UINTN)(p_regs + 0x20)) {
        if (started)
            tx_fill = 0;
        return (tx_fill << 8) | (MIN(4, (rx_bytes - rx_index + 3) / 4) << 24);
    }
    if (Address == (UINTN)(p_regs + 0x1c)) {
        assert(rx_index < rx_bytes);
        value = 0;
        memcpy(&value, rx_data + rx_index, ((rx_bytes - rx_index) >= 4) ? 4 : rx_bytes - rx_index);
        rx_index += ((rx_bytes - rx_index) >= 4) ? 4 : rx_bytes - rx_index;
        return value;
    }
    if (Address >= (UINTN)p_regs && Address + 4 <= (UINTN)(p_regs + sizeof(p_regs)))
        return read_word((UINT8 *)Address);
    if (Address >= (UINTN)c_regs && Address + 4 <= (UINTN)(c_regs + sizeof(c_regs)))
        return read_word((UINT8 *)Address);
    assert(0);
    return 0;
}

UINT32 EFIAPI MmioWrite32(UINTN Address, UINT32 Value)
{
    UINT32 expected;
    UINT32 bytes;
    if (Address == (UINTN)(p_regs + 0x18)) {
        if (header_words == 0) {
            header = Value;
            header_words++;
        } else if (header_words == 1) {
            payload = Value;
            header_words++;
        } else {
            expected = ((header >> 16) & 0xf) + payload;
            assert(tx_bytes <= expected && expected <= TX_CAPACITY);
            bytes = expected - tx_bytes >= 4 ? 4 : expected - tx_bytes;
            memcpy(tx_data + tx_bytes, &Value, bytes);
            tx_bytes += bytes;
        }
        tx_fill++;
        execute();
        return Value;
    }
    if (Address == (UINTN)(c_regs + 0x00) && Value == 1) {
        started = TRUE;
        execute();
        return Value;
    }
    if (Address == (UINTN)(c_regs + 0x2c)) {
        write_word(c_regs + 0x2c, 0);
        started = FALSE;
        header_words = 0;
        header = payload = tx_bytes = tx_fill = rx_bytes = rx_index = 0;
        memset(tx_data, 0, 16);
        return Value;
    }
    write_word((VOID *)Address, Value);
    return Value;
}
