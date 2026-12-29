/*
 * Copyright 2026, air/OS. All rights reserved.
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef H4QCA_MESON_UART_H
#define H4QCA_MESON_UART_H


#include <KernelExport.h>


#define ERROR(x...)	dprintf("h4qca: " x)
#define INFO(x...)	dprintf("h4qca: " x)


typedef void (*meson_uart_receive_hook)(const uint8* data, size_t length);


status_t	meson_uart_open(phys_addr_t registers, uint32 interrupt,
				meson_uart_receive_hook hook);
void		meson_uart_close();

status_t	meson_uart_set_speed(uint32 baudRate);
status_t	meson_uart_send(const uint8* data, size_t length);
void		meson_uart_dump_state();

void		meson_bluetooth_power(bool on);
void		meson_bluetooth_shutdown(bool reboot, void*);


#endif	// H4QCA_MESON_UART_H
