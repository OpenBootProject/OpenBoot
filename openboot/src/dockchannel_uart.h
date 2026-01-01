/* SPDX-License-Identifier: MIT */
/* SPDX-FileCopyrightText: The Asahi Linux Contributors */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#ifndef DOCKCHANNEL_UART_H
#define DOCKCHANNEL_UART_H

#include "dbg/dbg_config.h"
#include "types.h"

int dockchannel_uart_init(void);

void dockchannel_uart_putbyte(u8 c);
u8 dockchannel_uart_getbyte(void);

void dockchannel_uart_putchar(u8 c);
u8 dockchannel_uart_getchar(void);

void dockchannel_uart_write(const void *buf, size_t count);
size_t dockchannel_uart_read(void *buf, size_t count);

void dockchannel_uart_puts(const char *s);
#ifdef MON_DOCKCHANNEL
/* The debug core's monitor transport (dbg/dbg_dockch.h): the node's reg[0] base once its data window is mapped for EL2 (0: no node, or it cannot be mapped), and the
 * lock the console takes around a write call, so that a monitor reply is not cut by console text. */
u64 dockchannel_uart_debug_base(void);
void dockchannel_uart_set_lock(volatile u32 *lock);
/* The tick console relay (el2_con_relay.c) is the one writer of the TX FIFO from now on: the console's own sink stops (its text is in the lifeline ring, which the relay copies). */
void dockchannel_uart_relay_owns(bool on);
/* Main loop, every pass: the transport's `dockch:` line once a second (dockch_diag_core.h). */
void dockchannel_uart_diag_poll(void);
#endif

int dockchannel_uart_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#endif
