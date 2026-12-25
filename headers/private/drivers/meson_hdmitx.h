/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef _MESON_HDMITX_H
#define _MESON_HDMITX_H


#include <module.h>


#define MESON_HDMITX_MODULE_NAME "generic/meson_hdmitx/v1"

// The two register blocks behind the ports
#define MESON_HDMITX_TOP	0x00	// Amlogic's wrapper
#define MESON_HDMITX_DWC	0x10	// Synopsys DesignWare HDMI TX


/*!	The registers of the HDMI transmitter of the Amlogic GX SoCs, for the
	display and the audio driver. They are reached through an address and a
	data port, so all accesses go through one lock.

	The module only loads when the firmware started the transmitter: reading
	it without its clocks may hang the CPU.
*/
typedef struct meson_hdmitx_module_info {
	module_info	info;

	uint32		(*read)(uint32 block, uint32 reg);
	void		(*write)(uint32 block, uint32 reg, uint32 value);

	/*!	Clears the bits \a clear, then sets the bits \a set. */
	void		(*update)(uint32 block, uint32 reg, uint32 clear, uint32 set);
} meson_hdmitx_module_info;


#endif	/* _MESON_HDMITX_H */
