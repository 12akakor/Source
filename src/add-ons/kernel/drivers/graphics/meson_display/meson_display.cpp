/*
 * Copyright 2026, air/OS. All rights reserved.
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 *
 * The DDC access and the frame composer setup are ported from NetBSD's
 * sys/dev/ic/dw_hdmi.c:
 *
 * SPDX-License-Identifier: BSD-2-Clause AND MIT
 *
 * Copyright (c) 2019 Jared D. McNeill <jmcneill@invisible.ca>
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 * LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED
 * AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

/*	HDMI output of the Amlogic GXL SoCs (S905X, S905D). Chapter and page
	numbers are those of the S905X Datasheet, revision 0.2.

	The picture goes from the frame buffer through the OSD1 layer (page 252)
	and the progressive encoder ("ENCP") to the HDMI transmitter, a Synopsys
	DesignWare HDMI TX, and Amlogic's PHY. All of it runs from the HDMI PLL:

		24 MHz * M / N / OD = TMDS bit clock, / 5 / 2 = pixel clock

	Above 340 MHz (3840x2160 at 50 and 60 Hz) HDMI 2.0 wants a scrambled
	signal and a TMDS clock of a quarter of the pixel clock. The display is
	told over the DDC channel.

	Mainline U-Boot sets all of this up. The driver checks that it did, leaves
	the picture alone until another mode is asked for, and then changes only
	what depends on the mode. If the setup is not U-Boot's, the open fails and
	app_server uses the framebuffer driver.

	The datasheet names the clock, OSD and top level registers. It does not
	have the timing registers of the encoder, the transmitter's registers or
	the PHY settings. The transmitter comes from NetBSD, the numbers of the
	others from what U-Boot's drivers/video/meson programs.

	Hot plug and display power follow the bcm2711_display driver.

	shortcut: no hardware cursor, page flipping or retrace semaphore, add them
	once the mode change is known to work on real hardware.

	shortcut: the info frame does not name the video format, as with the modes
	before. HDMI 1.4 wants a vendor info frame for 3840x2160 at 24 - 30 Hz,
	add it if a display does not take the mode without.

	shortcut: the firmware's choice of HDMI or DVI stays when another display
	is connected, choose by the EDID once someone uses a DVI display.
*/


#include <AutoDeleterOS.h>
#include <Drivers.h>
#include <KernelExport.h>
#include <bus/FDT.h>
#include <device_manager.h>
#include <graphic_driver.h>

#include <boot_item.h>
#include <frame_buffer_console.h>
#include <kernel.h>
#include <lock.h>
#include <util/AutoLock.h>
#include <vm/vm.h>

#include <meson_display_info.h>
#include <meson_hdmitx.h>

#include <string.h>


#define DRIVER_NAME						"meson_display"
#define MESON_DISPLAY_DRIVER_MODULE_NAME \
	"drivers/graphics/meson_display/driver_v1"
#define MESON_DISPLAY_DEVICE_MODULE_NAME \
	"drivers/graphics/meson_display/device_v1"

#define INFO(x...)	dprintf(DRIVER_NAME ": " x)
#define ERROR(x...)	dprintf(DRIVER_NAME ": " x)


// Video processing unit, chapter 27.2. The datasheet counts in 32 bit words.
#define VPU_BASE					0xd0100000
#define VPU_SIZE					0x10000
#define VIU_OSD1_BLK0_CFG_W0		(0x1a1b * 4)	// pages 254 - 256
#define		OSD_BLK_CANVAS(value)		(((value) >> 16) & 0xff)
#define		OSD_BLK_MODE_MASK			(0xfu << 8)
#define		OSD_BLK_MODE_32				(5u << 8)
#define VIU_OSD1_BLK0_CFG_W1		(0x1a1c * 4)	// x in the buffer
#define VIU_OSD1_BLK0_CFG_W2		(0x1a1d * 4)	// y in the buffer
#define VIU_OSD1_BLK0_CFG_W3		(0x1a1e * 4)	// x on the display
#define VIU_OSD1_BLK0_CFG_W4		(0x1a13 * 4)	// y on the display
#define		OSD_BLK_RANGE(size)			((uint32)((size) - 1) << 16)
#define VPP_POSTBLEND_H_SIZE		(0x1d21 * 4)
#define VPU_HDMI_SETTING			(0x271b * 4)	// page 126
#define		HDMI_SETTING_INVERT_VSYNC	(1u << 3)
#define		HDMI_SETTING_INVERT_HSYNC	(1u << 2)
#define		HDMI_SETTING_SOURCE_MASK	3u
#define		HDMI_SETTING_SOURCE_ENCP	2u

// Progressive encoder, not in the datasheet
#define ENCP_VIDEO_EN				(0x1b80 * 4)
#define ENCP_VIDEO_MODE				(0x1b8d * 4)
#define		ENCP_MODE_UBOOT				0x4040
#define ENCP_VIDEO_MAX_PXCNT		(0x1b97 * 4)
#define ENCP_VIDEO_HAVON_END		(0x1ba3 * 4)
#define ENCP_VIDEO_HAVON_BEGIN		(0x1ba4 * 4)
#define ENCP_VIDEO_VAVON_BLINE		(0x1ba6 * 4)
#define ENCP_VIDEO_HSO_END			(0x1ba8 * 4)
#define ENCP_VIDEO_VSO_ELINE		(0x1bac * 4)
#define ENCP_VIDEO_MAX_LNCNT		(0x1bae * 4)
#define ENCP_VIDEO_VAVON_ELINE		(0x1baf * 4)
#define ENCP_DVI_HSO_BEGIN			(0x1c30 * 4)
#define ENCP_DVI_HSO_END			(0x1c31 * 4)
#define ENCP_DVI_VSO_BLINE			(0x1c32 * 4)
#define ENCP_DVI_VSO_ELINE			(0x1c34 * 4)
#define ENCP_DVI_VSO_BEGIN			(0x1c36 * 4)
#define ENCP_DVI_VSO_END			(0x1c38 * 4)
#define ENCP_DE_H_BEGIN				(0x1c3a * 4)
#define ENCP_DE_H_END				(0x1c3b * 4)
#define ENCP_DE_V_BEGIN				(0x1c3c * 4)
#define ENCP_DE_V_END				(0x1c3d * 4)
// The transmitter gets the picture this many pixels after the encoder.
#define ENCP_HDMI_DELAY				2

// Clock controller ("HIU"), pages 60 - 84
#define HIU_BASE					0xc883c000
#define HIU_SIZE					0x1000
#define HHI_VID_CLK_DIV				(0x59 * 4)
#define		VID_CLK_DIV_MASK			(0xfu << 24 | 0xff)	// ENCP's input, XD0
#define		VID_CLK_DIV_1				0u
#define		VID_CLK_DIV_2				1u
#define HHI_VID_CLK_CNTL			(0x5f * 4)
#define		VID_CLK_INPUT_MASK			(7u << 16)	// 0: HDMI PLL's divider
#define HHI_VID_PLL_CLK_DIV			(0x68 * 4)
#define		VID_PLL_DIV_ENABLE			(1u << 19)
#define		VID_PLL_DIV_PRESET			(1u << 15)
#define		VID_PLL_DIV_MASK			0xfffffu
#define		VID_PLL_DIV_5				0xa739cu
			// enabled, a ring of 15 bits holding 111001110011100, figure
			// III.21.7
#define HHI_VPU_CLK_CNTL			(0x6f * 4)		// clock tree on page 60
#define		VPU_CLK_SECOND				(1u << 31)
#define		VPU_CLK_MASK				0xfffu		// the first half
#define		VPU_CLK_667_MHZ				0x300u		// fclk_div3, enabled, / 1
#define HHI_HDMI_CLK_CNTL			(0x73 * 4)
#define		HDMI_CLK_PIXEL_MASK			(0xfu << 16)
#define HHI_HDMI_PLL_CNTL			(0xc8 * 4)		// pages 81, 82
#define		HDMI_PLL_LOCK				(1u << 31)
#define		HDMI_PLL_RESET				(1u << 28)
#define		HDMI_PLL_N(value)			(((value) >> 9) & 0x1f)
#define		HDMI_PLL_M_MASK				0x1ffu
#define HHI_HDMI_PLL_CNTL1			(0xc9 * 4)
#define		HDMI_PLL_FRACTION_MASK		0xfffu		// of 1024
#define HHI_HDMI_PLL_CNTL2			(0xca * 4)
#define		HDMI_PLL_OD_SHIFT			19			// three of two bits each
#define		HDMI_PLL_OD_MASK			(0x3fu << HDMI_PLL_OD_SHIFT)
#define HHI_HDMI_PHY_CNTL0			(0xe8 * 4)		// page 83
#define HHI_HDMI_PHY_CNTL1			(0xe9 * 4)
#define		HDMI_PHY_FIFO_CLOCK_ENABLE	0xeu
#define		HDMI_PHY_RESET				0x1u
#define HHI_HDMI_PHY_CNTL3			(0xeb * 4)

#define CRYSTAL_CLOCK				24000			// kHz
#define PLL_FRACTION				1024

// Memory controller, pages 421 - 423: where the frame buffers are
#define DMC_BASE					0xc8838000
#define DMC_SIZE					0x400
#define DMC_CAV_LUT_DATAL			(0x12 * 4)
#define DMC_CAV_LUT_DATAH			(0x13 * 4)
#define DMC_CAV_LUT_ADDR			(0x14 * 4)
#define		CAV_LUT_WRITE				(2u << 8)
#define CANVAS_ALIGNMENT			32

// Amlogic's wrapper of the transmitter, page 345
#define HDMITX_TOP_TMDS_CLK_PTTN_01	0x00a
#define HDMITX_TOP_TMDS_CLK_PTTN_23	0x00b
#define		TMDS_CLOCK_10				0x001f001fu	// 5 bits on, 5 off
#define HDMITX_TOP_TMDS_CLK_PTTN_CNTL 0x00c
#define		TMDS_CLOCK_LOAD				(1u << 0)
#define		TMDS_CLOCK_SHIFT			(1u << 1)
#define HDMITX_TOP_STAT0			0x00e
#define		TOP_STAT0_CONNECTED			(1u << 0)	// filtered HPD level

// DesignWare HDMI TX, 8 bit registers, from NetBSD's dw_hdmi.c
#define HDMI_IH_I2CM_STAT0			0x0105
#define		IH_I2CM_DONE				(1u << 1)
#define		IH_I2CM_ERROR				(1u << 0)
#define HDMI_FC_INVIDCONF			0x1000
#define		FC_INVIDCONF_HDCP_KEEPOUT	(1u << 7)
#define		FC_INVIDCONF_VSYNC_POSITIVE	(1u << 6)
#define		FC_INVIDCONF_HSYNC_POSITIVE	(1u << 5)
#define		FC_INVIDCONF_INTERLACED		(1u << 0)
#define HDMI_FC_INHACTIV0			0x1001
#define HDMI_FC_INHBLANK0			0x1003
#define HDMI_FC_INVACTIV0			0x1005
#define HDMI_FC_INVBLANK			0x1007
#define HDMI_FC_HSYNCINDELAY0		0x1008
#define HDMI_FC_HSYNCINWIDTH0		0x100a
#define HDMI_FC_VSYNCINDELAY		0x100c
#define HDMI_FC_VSYNCINWIDTH		0x100d
#define HDMI_FC_SCRAMBLER_CTRL		0x10e1	// looked up in Linux's dw-hdmi.h
#define HDMI_MC_SWRSTZ				0x4002
#define		MC_SWRSTZ_TMDS				(1u << 1)	// active low
#define HDMI_I2CM_SLAVE				0x7e00
#define HDMI_I2CM_ADDRESS			0x7e01
#define HDMI_I2CM_DATAO				0x7e02
#define HDMI_I2CM_DATAI				0x7e03
#define HDMI_I2CM_OPERATION			0x7e04
#define		I2CM_OPERATION_WRITE		(1u << 4)
#define		I2CM_OPERATION_READ			(1u << 0)
#define HDMI_I2CM_DIV				0x7e07
#define		I2CM_DIV_FAST_MODE			(1u << 3)
#define HDMI_I2CM_SOFTRSTZ			0x7e09
#define HDMI_I2CM_SS_SCL_HCNT0		0x7e0c
#define HDMI_I2CM_SS_SCL_LCNT0		0x7e0e
#define EDID_ADDRESS				0x50

// The display's status and control registers of HDMI 2.0
#define SCDC_ADDRESS				0x54
#define SCDC_TMDS_CONFIG			0x20
#define		SCDC_CLOCK_RATIO_40			(1u << 1)
#define		SCDC_SCRAMBLING				(1u << 0)

#define EDID_BLOCK_SIZE				128
#define MAX_PLAIN_CLOCK				340000	// kHz, not scrambled
#define MAX_SCRAMBLED_CLOCK			594000	// kHz


struct frame_buffer {
	area_id				area;
	uint8*				address;
	phys_addr_t			physical;
	size_t				size;
};

struct display_info {
	bool				initialized;
	addr_t				vpu;
	addr_t				hiu;
	addr_t				dmc;
	area_id				sharedArea;
	meson_display_shared_info* sharedInfo;
	frame_buffer		buffer;
	display_mode		currentMode;
		// the shared info has a copy for the accelerant: userland can map it
		// writable, so the driver never reads anything back from it
	bool				outputOn;
	bool				hotplugLevel;	// the last sample
	bool				connected;		// two samples in a row agreed
	bool				scrambling;		// and the display has confirmed it
	uint32				maxPixelClock;
	uint32				edidLength;
	uint8				edid[2 * EDID_BLOCK_SIZE];
};


static device_manager_info* sDeviceManager;
static meson_hdmitx_module_info* sTransmitter;
static mutex sLock = MUTEX_INITIALIZER(DRIVER_NAME);
static display_info sInfo;


static inline uint32
read32(addr_t address)
{
	return *(volatile uint32*)address;
}


static inline void
write32(addr_t address, uint32 value)
{
	*(volatile uint32*)address = value;
}


static inline void
update32(addr_t address, uint32 clear, uint32 set)
{
	write32(address, (read32(address) & ~clear) | set);
}


static inline uint32
dwc_read(uint32 reg)
{
	return sTransmitter->read(MESON_HDMITX_DWC, reg);
}


static inline void
dwc_write(uint32 reg, uint32 value)
{
	sTransmitter->write(MESON_HDMITX_DWC, reg, value);
}


static inline uint32
dwc_read16(uint32 reg)
{
	return dwc_read(reg) | (dwc_read(reg + 1) << 8);
}


static inline void
dwc_write16(uint32 reg, uint32 value)
{
	dwc_write(reg, value & 0xff);
	dwc_write(reg + 1, value >> 8);
}


//	#pragma mark - EDID


static void
start_ddc(uint8 address)
{
	dwc_write(HDMI_I2CM_SOFTRSTZ, 0);
	// U-Boot's numbers for 100 kHz, the reset may have cleared them
	sTransmitter->update(MESON_HDMITX_DWC, HDMI_I2CM_DIV, I2CM_DIV_FAST_MODE,
		0);
	dwc_write(HDMI_I2CM_SS_SCL_HCNT0, 0x67);
	dwc_write(HDMI_I2CM_SS_SCL_LCNT0, 0x78);
	dwc_write(HDMI_IH_I2CM_STAT0, IH_I2CM_DONE | IH_I2CM_ERROR);
	dwc_write(HDMI_I2CM_SLAVE, address);
}


/*!	Reads or writes one byte, of the data registers. */
static status_t
transfer_ddc(uint8 offset, uint32 operation)
{
	dwc_write(HDMI_I2CM_ADDRESS, offset);
	dwc_write(HDMI_I2CM_OPERATION, operation);

	// about 0.4 ms at 100 kHz
	bigtime_t deadline = system_time() + 10000;
	uint32 status;
	while (((status = dwc_read(HDMI_IH_I2CM_STAT0))
			& (IH_I2CM_DONE | IH_I2CM_ERROR)) == 0) {
		if (system_time() > deadline)
			return B_TIMED_OUT;
		snooze(100);
	}
	dwc_write(HDMI_IH_I2CM_STAT0, status);
	return (status & IH_I2CM_ERROR) != 0 ? B_IO_ERROR : B_OK;
}


static status_t
read_edid_block(uint32 block, uint8* data)
{
	start_ddc(EDID_ADDRESS);
	uint8 sum = 0;
	for (uint32 i = 0; i < EDID_BLOCK_SIZE; i++) {
		status_t status = transfer_ddc(block * EDID_BLOCK_SIZE + i,
			I2CM_OPERATION_READ);
		if (status != B_OK)
			return status;
		data[i] = dwc_read(HDMI_I2CM_DATAI);
		sum += data[i];
	}
	return sum == 0 ? B_OK : B_BAD_DATA;
}


/*!	Reads the base block and, if there is one, the first extension. Returns
	the length.
*/
static uint32
read_edid(uint8* edid)
{
	uint32 length = 0;
	for (uint32 block = 0; block < 2; block++) {
		status_t status = B_ERROR;
		for (int32 tries = 0; tries < 3 && status != B_OK; tries++)
			status = read_edid_block(block, edid + length);
		if (status != B_OK) {
			ERROR("reading EDID block %" B_PRIu32 " failed: %s\n", block,
				strerror(status));
			break;
		}
		length += EDID_BLOCK_SIZE;
		if (edid[126] == 0)
			break;
	}
	return length;
}


/*!	The highest pixel clock (kHz) for the display with the EDID. Displays for
	HDMI 2.0 have an "HDMI Forum" block with their limit in units of 5 MHz and
	bit 7 of the byte after it for the registers that turn scrambling on.
*/
static uint32
get_max_pixel_clock(const display_info& info)
{
	// The video processor has to be faster than the pixels. U-Boot sets it to
	// 667 MHz.
	uint32 clock = read32(info.hiu + HHI_VPU_CLK_CNTL);
	if ((clock & VPU_CLK_SECOND) != 0)
		clock >>= 16;
	if ((clock & VPU_CLK_MASK) != VPU_CLK_667_MHZ)
		return MESON_DISPLAY_MAX_CLOCK;

	const uint8* block = NULL;
	while ((block = meson_display_next_data_block(info.edid, info.edidLength,
			block)) != NULL) {
		if (meson_display_is_vendor_block(block, 0xc45dd8, 6)
			&& (block[6] & (1 << 7)) != 0) {
			uint32 limit = min_c(block[5] * 5000, MAX_SCRAMBLED_CLOCK);
			return max_c(limit, MESON_DISPLAY_MAX_CLOCK);
		}
	}
	return MESON_DISPLAY_MAX_CLOCK;
}


/*!	Tells a display for HDMI 2.0 which signal comes. It forgets it when it is
	unplugged or turned off.
*/
static void
set_display_scrambling(display_info& info, bool on)
{
	uint8 config = on ? SCDC_CLOCK_RATIO_40 | SCDC_SCRAMBLING : 0;
	start_ddc(SCDC_ADDRESS);
	dwc_write(HDMI_I2CM_DATAO, config);
	status_t status = transfer_ddc(SCDC_TMDS_CONFIG, I2CM_OPERATION_WRITE);
	if (status == B_OK)
		status = transfer_ddc(SCDC_TMDS_CONFIG, I2CM_OPERATION_READ);
	info.scrambling = on && status == B_OK
		&& dwc_read(HDMI_I2CM_DATAI) == config;
	if (on && !info.scrambling)
		ERROR("the display does not confirm scrambling\n");
}


//	#pragma mark - mode


/*!	Sets the HDMI PLL to ten times \a pixelClock (kHz): one bit on each TMDS
	line. Its oscillator runs at 24 MHz * M, between 2.5 and 6 GHz.
*/
static status_t
set_pixel_clock(const display_info& info, uint32 pixelClock)
{
	// M is limited to what U-Boot allows, and the dividers are 2 to 16, as
	// two of 1, 2 or 4. The third one is only in the way to the encoder. It
	// takes the place of the last divider when the PLL is not divided, as
	// that way does not take 6 GHz.
	uint32 shift = 4;
	uint32 multiplier;		// with a 10 bit fraction
	while (true) {
		multiplier = ((uint64)pixelClock * 10 << shift) * PLL_FRACTION
			/ CRYSTAL_CLOCK;
		if (multiplier < 248 * PLL_FRACTION)
			break;
		if (shift-- == 0)
			return B_BAD_VALUE;
	}
	if (multiplier < 106 * PLL_FRACTION)
		return B_BAD_VALUE;
	uint32 firstShift = min_c(shift, 2);
	uint32 dividers = shift == 0
		? 1 : (firstShift << 2) | ((shift - firstShift) << 4);

	addr_t hiu = info.hiu;
	update32(hiu + HHI_VID_PLL_CLK_DIV, VID_PLL_DIV_ENABLE, 0);

	update32(hiu + HHI_HDMI_PLL_CNTL, 0, HDMI_PLL_RESET);
	update32(hiu + HHI_HDMI_PLL_CNTL, HDMI_PLL_M_MASK,
		multiplier / PLL_FRACTION);
	update32(hiu + HHI_HDMI_PLL_CNTL1, HDMI_PLL_FRACTION_MASK,
		multiplier % PLL_FRACTION);
	update32(hiu + HHI_HDMI_PLL_CNTL2, HDMI_PLL_OD_MASK,
		dividers << HDMI_PLL_OD_SHIFT);
	update32(hiu + HHI_HDMI_PLL_CNTL, HDMI_PLL_RESET, 0);
	update32(hiu + HHI_VID_CLK_DIV, VID_CLK_DIV_MASK,
		shift == 0 ? VID_CLK_DIV_1 : VID_CLK_DIV_2);

	bigtime_t deadline = system_time() + 10000;
	bool locked;
	while (!(locked = (read32(hiu + HHI_HDMI_PLL_CNTL) & HDMI_PLL_LOCK) != 0)
		&& system_time() < deadline) {
		snooze(100);
	}

	// The divider is a ring of bits, load it again: the clock it runs on may
	// have had glitches.
	update32(hiu + HHI_VID_PLL_CLK_DIV, 0, VID_PLL_DIV_PRESET);
	update32(hiu + HHI_VID_PLL_CLK_DIV, VID_PLL_DIV_PRESET, 0);
	update32(hiu + HHI_VID_PLL_CLK_DIV, 0, VID_PLL_DIV_ENABLE);
	return locked ? B_OK : B_TIMED_OUT;
}


/*!	The encoder counts from the start of the sync pulses, the transmitter
	from the start of the picture.
*/
static void
set_timing(const display_info& info, const display_timing& timing)
{
	addr_t vpu = info.vpu;
	uint32 hSync = timing.h_sync_end - timing.h_sync_start;
	uint32 vSync = timing.v_sync_end - timing.v_sync_start;
	uint32 left = timing.h_total - timing.h_sync_start;
	uint32 top = timing.v_total - timing.v_sync_start;

	write32(vpu + ENCP_VIDEO_MAX_PXCNT, timing.h_total - 1);
	write32(vpu + ENCP_VIDEO_MAX_LNCNT, timing.v_total - 1);
	write32(vpu + ENCP_VIDEO_HAVON_BEGIN, left);
	write32(vpu + ENCP_VIDEO_HAVON_END, left + timing.h_display - 1);
	write32(vpu + ENCP_VIDEO_VAVON_BLINE, top);
	write32(vpu + ENCP_VIDEO_VAVON_ELINE, top + timing.v_display - 1);
	write32(vpu + ENCP_VIDEO_HSO_END, hSync);
	write32(vpu + ENCP_VIDEO_VSO_ELINE, vSync);

	left += ENCP_HDMI_DELAY;
	write32(vpu + ENCP_DE_H_BEGIN, left);
	write32(vpu + ENCP_DE_H_END, left + timing.h_display);
	write32(vpu + ENCP_DE_V_BEGIN, top);
	write32(vpu + ENCP_DE_V_END, top + timing.v_display);
	write32(vpu + ENCP_DVI_HSO_BEGIN, ENCP_HDMI_DELAY);
	write32(vpu + ENCP_DVI_HSO_END, ENCP_HDMI_DELAY + hSync);
	write32(vpu + ENCP_DVI_VSO_BLINE, 0);
	write32(vpu + ENCP_DVI_VSO_ELINE, vSync);
	write32(vpu + ENCP_DVI_VSO_BEGIN, ENCP_HDMI_DELAY);
	write32(vpu + ENCP_DVI_VSO_END, ENCP_HDMI_DELAY);

	bool hPositive = (timing.flags & B_POSITIVE_HSYNC) != 0;
	bool vPositive = (timing.flags & B_POSITIVE_VSYNC) != 0;
	update32(vpu + VPU_HDMI_SETTING,
		HDMI_SETTING_INVERT_HSYNC | HDMI_SETTING_INVERT_VSYNC,
		(hPositive ? HDMI_SETTING_INVERT_HSYNC : 0)
			| (vPositive ? HDMI_SETTING_INVERT_VSYNC : 0));

	sTransmitter->update(MESON_HDMITX_DWC, HDMI_FC_INVIDCONF,
		FC_INVIDCONF_HSYNC_POSITIVE | FC_INVIDCONF_VSYNC_POSITIVE,
		(hPositive ? FC_INVIDCONF_HSYNC_POSITIVE : 0)
			| (vPositive ? FC_INVIDCONF_VSYNC_POSITIVE : 0));
	dwc_write16(HDMI_FC_INHACTIV0, timing.h_display);
	dwc_write16(HDMI_FC_INHBLANK0, timing.h_total - timing.h_display);
	dwc_write16(HDMI_FC_INVACTIV0, timing.v_display);
	dwc_write(HDMI_FC_INVBLANK, timing.v_total - timing.v_display);
	dwc_write16(HDMI_FC_HSYNCINDELAY0, timing.h_sync_start - timing.h_display);
	dwc_write16(HDMI_FC_HSYNCINWIDTH0, hSync);
	dwc_write(HDMI_FC_VSYNCINDELAY, timing.v_sync_start - timing.v_display);
	dwc_write(HDMI_FC_VSYNCINWIDTH, vSync);
}


/*!	What set_timing() and set_pixel_clock() would have to be given for the
	mode the firmware set.
*/
static void
get_timing(const display_info& info, display_timing& timing)
{
	timing.h_display = dwc_read16(HDMI_FC_INHACTIV0);
	timing.h_total = timing.h_display + dwc_read16(HDMI_FC_INHBLANK0);
	timing.h_sync_start = timing.h_display + dwc_read16(HDMI_FC_HSYNCINDELAY0);
	timing.h_sync_end = timing.h_sync_start + dwc_read16(HDMI_FC_HSYNCINWIDTH0);
	timing.v_display = dwc_read16(HDMI_FC_INVACTIV0);
	timing.v_total = timing.v_display + dwc_read(HDMI_FC_INVBLANK);
	timing.v_sync_start = timing.v_display + dwc_read(HDMI_FC_VSYNCINDELAY);
	timing.v_sync_end = timing.v_sync_start + dwc_read(HDMI_FC_VSYNCINWIDTH);

	uint32 config = dwc_read(HDMI_FC_INVIDCONF);
	timing.flags
		= ((config & FC_INVIDCONF_HSYNC_POSITIVE) != 0 ? B_POSITIVE_HSYNC : 0)
		| ((config & FC_INVIDCONF_VSYNC_POSITIVE) != 0 ? B_POSITIVE_VSYNC : 0)
		| ((config & FC_INVIDCONF_INTERLACED) != 0 ? B_TIMING_INTERLACED : 0);

	uint32 pll = read32(info.hiu + HHI_HDMI_PLL_CNTL);
	uint32 multiplier = (pll & HDMI_PLL_M_MASK) * PLL_FRACTION
		+ (read32(info.hiu + HHI_HDMI_PLL_CNTL1) & HDMI_PLL_FRACTION_MASK);
	uint32 dividers = (read32(info.hiu + HHI_HDMI_PLL_CNTL2)
		& HDMI_PLL_OD_MASK) >> HDMI_PLL_OD_SHIFT;
	uint32 shift = (dividers & 3) + ((dividers >> 2) & 3) + (dividers >> 4);
	uint64 divisor = ((uint64)max_c(HDMI_PLL_N(pll), 1) * PLL_FRACTION * 10)
		<< shift;
	timing.pixel_clock
		= ((uint64)CRYSTAL_CLOCK * multiplier + divisor / 2) / divisor;
}


/*!	Has the OSD layer show \a width x \a height pixels of 32 bits of the
	buffer at \a physical.
*/
static void
show_buffer(const display_info& info, phys_addr_t physical, uint32 width,
	uint32 height, uint32 bytesPerRow)
{
	// the entry of the canvas table the firmware uses, in units of 8 bytes
	uint32 canvas = OSD_BLK_CANVAS(read32(info.vpu + VIU_OSD1_BLK0_CFG_W0));
	uint64 entry = (physical / 8) | ((uint64)(bytesPerRow / 8) << 29)
		| ((uint64)height << 41);
	write32(info.dmc + DMC_CAV_LUT_DATAL, (uint32)entry);
	write32(info.dmc + DMC_CAV_LUT_DATAH, entry >> 32);
	write32(info.dmc + DMC_CAV_LUT_ADDR, CAV_LUT_WRITE | canvas);
	read32(info.dmc + DMC_CAV_LUT_DATAH);
		// to have it written before the display is started

	write32(info.vpu + VIU_OSD1_BLK0_CFG_W1, OSD_BLK_RANGE(width));
	write32(info.vpu + VIU_OSD1_BLK0_CFG_W2, OSD_BLK_RANGE(height));
	write32(info.vpu + VIU_OSD1_BLK0_CFG_W3, OSD_BLK_RANGE(width));
	write32(info.vpu + VIU_OSD1_BLK0_CFG_W4, OSD_BLK_RANGE(height));
	write32(info.vpu + VPP_POSTBLEND_H_SIZE, width);
}


/*!	Starts the PHY for \a pixelClock (kHz), with U-Boot's signal levels and
	delays.
*/
static void
start_phy(display_info& info, uint32 pixelClock)
{
	// The TMDS clock is a pattern of 40 bits: 10 a period, or all of them.
	bool scramble = pixelClock > MAX_PLAIN_CLOCK;
	sTransmitter->write(MESON_HDMITX_TOP, HDMITX_TOP_TMDS_CLK_PTTN_01,
		scramble ? 0 : TMDS_CLOCK_10);
	sTransmitter->write(MESON_HDMITX_TOP, HDMITX_TOP_TMDS_CLK_PTTN_23,
		scramble ? 0x03ff03ff : TMDS_CLOCK_10);
	sTransmitter->write(MESON_HDMITX_TOP, HDMITX_TOP_TMDS_CLK_PTTN_CNTL,
		TMDS_CLOCK_LOAD);
	snooze(20000);
	sTransmitter->write(MESON_HDMITX_TOP, HDMITX_TOP_TMDS_CLK_PTTN_CNTL,
		TMDS_CLOCK_SHIFT);

	uint32 levels0 = 0x33604142;
	uint32 levels3 = 0x0016315b;
	if (pixelClock >= 371250) {
		levels0 = 0x333d3282;
		levels3 = 0x2136315b;
	} else if (pixelClock >= 297000) {
		levels0 = 0x33303382;
		levels3 = 0x2036315b;
	} else if (pixelClock >= 148500) {
		levels0 = 0x33303362;
		levels3 = 0x2016315b;
	}
	write32(info.hiu + HHI_HDMI_PHY_CNTL0, levels0);
	write32(info.hiu + HHI_HDMI_PHY_CNTL3, levels3);

	snooze(100000);
	// The signal has to come 1 to 100 ms after this (HDMI 2.0).
	info.scrambling = false;
	if (info.maxPixelClock > MAX_PLAIN_CLOCK)
		set_display_scrambling(info, scramble);
	for (int32 i = 0; i < 3; i++) {
		update32(info.hiu + HHI_HDMI_PHY_CNTL1, 0,
			HDMI_PHY_FIFO_CLOCK_ENABLE | HDMI_PHY_RESET);
		snooze(2000);
		update32(info.hiu + HHI_HDMI_PHY_CNTL1, HDMI_PHY_RESET, 0);
		snooze(2000);
	}
}


static inline uint32
bytes_per_row(uint32 width)
{
	return ROUNDUP(width * 4, CANVAS_ALIGNMENT);
}


static void
stop_output(const display_info& info)
{
	update32(info.hiu + HHI_HDMI_PHY_CNTL1,
		HDMI_PHY_FIFO_CLOCK_ENABLE | HDMI_PHY_RESET, 0);
	write32(info.hiu + HHI_HDMI_PHY_CNTL0, 0);
}


static void
start_output(display_info& info, uint32 pixelClock)
{
	start_phy(info, pixelClock);

	bool scramble = pixelClock > MAX_PLAIN_CLOCK;
	sTransmitter->update(MESON_HDMITX_DWC, HDMI_FC_INVIDCONF,
		FC_INVIDCONF_HDCP_KEEPOUT, scramble ? FC_INVIDCONF_HDCP_KEEPOUT : 0);
	if (scramble) {
		// the scrambler only starts after a reset with the bit above
		dwc_write(HDMI_MC_SWRSTZ, 0xff & ~MC_SWRSTZ_TMDS);
	}
	dwc_write(HDMI_FC_SCRAMBLER_CTRL, scramble ? 1 : 0);

	// The TMDS reset needs the frame composer written again, four times on
	// some versions (NetBSD's dwhdmi_mc_init()).
	dwc_write(HDMI_MC_SWRSTZ, 0xff & ~MC_SWRSTZ_TMDS);
	uint32 config = dwc_read(HDMI_FC_INVIDCONF);
	for (int32 i = 0; i < 4; i++)
		dwc_write(HDMI_FC_INVIDCONF, config);
}


/*!	Stops the output, changes the mode and starts it again. The output is
	also started if the PLL does not lock, for the caller to try another mode.
*/
static status_t
program_mode(display_info& info, const display_timing& timing,
	const frame_buffer& buffer)
{
	stop_output(info);
	write32(info.vpu + ENCP_VIDEO_EN, 0);

	status_t status = set_pixel_clock(info, timing.pixel_clock);
	set_timing(info, timing);
	show_buffer(info, buffer.physical, timing.h_display, timing.v_display,
		bytes_per_row(timing.h_display));

	write32(info.vpu + ENCP_VIDEO_EN, 1);
	start_output(info, timing.pixel_clock);
	return status;
}


//	#pragma mark - frame buffer


static status_t
create_buffer(frame_buffer& buffer, size_t size)
{
	size = ROUNDUP(size, B_PAGE_SIZE);
	virtual_address_restrictions virtualRestrictions = {};
	virtualRestrictions.address_specification = B_ANY_KERNEL_ADDRESS;
	physical_address_restrictions physicalRestrictions = {};
	physicalRestrictions.high_address = (phys_addr_t)1 << 32;
	buffer.area = create_area_etc(B_SYSTEM_TEAM, "meson display frame buffer",
		size, B_CONTIGUOUS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, 0, 0,
		&virtualRestrictions, &physicalRestrictions, (void**)&buffer.address);
	if (buffer.area < 0)
		return buffer.area;

	physical_entry entry;
	status_t status = get_memory_map(buffer.address, B_PAGE_SIZE, &entry, 1);
	if (status == B_OK) {
		// The display does not see the CPU caches: take the cleared pages out
		// of them, and keep the buffer uncached from here on.
		memset(buffer.address, 0, size);
		for (addr_t line = (addr_t)buffer.address;
				line < (addr_t)buffer.address + size; line += 64) {
			asm volatile("dc civac, %0" : : "r" (line) : "memory");
		}
		memory_full_barrier();
		status = vm_set_area_memory_type(buffer.area, entry.address,
			B_WRITE_COMBINING_MEMORY);
	}
	if (status != B_OK) {
		delete_area(buffer.area);
		return status;
	}
	buffer.physical = entry.address;
	buffer.size = size;
	return B_OK;
}


/*!	The current mode as the accelerant and the console see it. */
static void
update_mode(display_info& info, const display_mode& mode, uint32 bytesPerRow)
{
	meson_display_shared_info& sharedInfo = *info.sharedInfo;
	info.currentMode = mode;
	sharedInfo.current_mode = mode;
	sharedInfo.bytes_per_row = bytesPerRow;
	sharedInfo.frame_buffer_size = info.buffer.size;
	frame_buffer_update((addr_t)info.buffer.address, mode.timing.h_display,
		mode.timing.v_display, 32, bytesPerRow);
}


static void
set_output_on(display_info& info, bool on)
{
	info.outputOn = on;
	info.sharedInfo->dpms_mode = on ? B_DPMS_ON : B_DPMS_OFF;
}


/*!	Any mode but B_DPMS_ON takes the signal off the cable, for the display to
	go to sleep. The encoder keeps running.
*/
static status_t
change_dpms_mode(display_info& info, uint32 mode)
{
	if (mode != B_DPMS_ON && mode != B_DPMS_STAND_BY && mode != B_DPMS_SUSPEND
		&& mode != B_DPMS_OFF) {
		return B_BAD_VALUE;
	}
	bool on = mode == B_DPMS_ON;
	if (on == info.outputOn)
		return B_OK;
	if (on)
		start_output(info, info.currentMode.timing.pixel_clock);
	else
		stop_output(info);
	set_output_on(info, on);
	return B_OK;
}


/*!	Changes the mode, and turns the output on. If the mode needs a larger
	buffer, it gets one for 1920x1200 at least: after some uptime there may
	not be enough contiguous memory for yet another. The 32 MB of 3840x2160
	are only taken for that mode, as there are boxes with 1 GB. If the mode
	does not come up, the previous one is set again.
*/
static status_t
change_mode(display_info& info, const display_mode& target)
{
	const display_timing& timing = target.timing;
	if (target.space != B_RGB32
		|| !meson_display_valid_timing(timing, info.maxPixelClock)
		|| target.virtual_width != timing.h_display
		|| target.virtual_height != timing.v_display) {
		return B_BAD_VALUE;
	}
	if (memcmp(&timing, &info.currentMode.timing, sizeof(timing)) == 0)
		return change_dpms_mode(info, B_DPMS_ON);

	uint32 bytesPerRow = bytes_per_row(timing.h_display);
	frame_buffer buffer = info.buffer;
	bool newBuffer = (size_t)bytesPerRow * timing.v_display > buffer.size;
	if (newBuffer) {
		size_t size = (size_t)bytesPerRow * timing.v_display;
		status_t status = create_buffer(buffer,
			max_c(size, (size_t)bytes_per_row(1920) * 1200));
		if (status != B_OK)
			status = create_buffer(buffer, size);
		if (status != B_OK) {
			ERROR("no frame buffer for %ux%u: %s\n", timing.h_display,
				timing.v_display, strerror(status));
			return status;
		}
	}

	status_t status = program_mode(info, timing, buffer);
	set_output_on(info, true);
	if (status != B_OK) {
		ERROR("the PLL does not lock at %" B_PRIu32 " kHz\n",
			timing.pixel_clock);
		program_mode(info, info.currentMode.timing, info.buffer);
		if (newBuffer)
			delete_area(buffer.area);
		return status;
	}

	// the console moves to the new buffer before the old one goes
	area_id oldArea = info.buffer.area;
	info.buffer = buffer;
	update_mode(info, target, bytesPerRow);
	if (newBuffer) {
		info.sharedInfo->frame_buffer_generation++;
		delete_area(oldArea);
	}
	INFO("%ux%u, %" B_PRIu32 " kHz\n", timing.h_display, timing.v_display,
		timing.pixel_clock);
	return B_OK;
}


//	#pragma mark - hot plug


static void
set_edid(display_info& info, const uint8* edid, uint32 length)
{
	info.edidLength = length;
	memcpy(info.edid, edid, length);
	info.sharedInfo->edid_length = length;
	memcpy(info.sharedInfo->edid, edid, length);
	info.maxPixelClock = get_max_pixel_clock(info);
	info.sharedInfo->max_pixel_clock = info.maxPixelClock;
}


static inline bool
read_hotplug_level()
{
	return (sTransmitter->read(MESON_HDMITX_TOP, HDMITX_TOP_STAT0)
		& TOP_STAT0_CONNECTED) != 0;
}


/*!	Follows the hot plug level, app_server asks once a second. The output
	keeps running without a display. When one is connected whose EDID
	differs, the accelerant makes a new mode list, and app_server sets the
	mode stored for the display or its preferred one.

	A display that was away for less than two samples, or only turned off, has
	forgotten about the scrambling and shows nothing: start the output again.
*/
static void
update_displays(display_info& info)
{
	bool level = read_hotplug_level();
	bool stable = level == info.hotplugLevel;
	info.hotplugLevel = level;
	if (!info.outputOn)
		return;
	if (level && info.scrambling) {
		start_ddc(SCDC_ADDRESS);
		if (transfer_ddc(SCDC_TMDS_CONFIG, I2CM_OPERATION_READ) == B_OK
			&& (dwc_read(HDMI_I2CM_DATAI) & SCDC_SCRAMBLING) == 0) {
			INFO("the display lost the signal\n");
			stop_output(info);
			start_output(info, info.currentMode.timing.pixel_clock);
		}
	}
	if (!stable || level == info.connected)
		return;
	info.connected = level;
	INFO("display %s\n", level ? "connected" : "disconnected");
	if (!level)
		return;

	uint8 edid[2 * EDID_BLOCK_SIZE];
	uint32 length = read_edid(edid);
	if (length == 0 || (length == info.edidLength
			&& memcmp(edid, info.edid, length) == 0)) {
		return;
	}
	set_edid(info, edid, length);
	info.sharedInfo->edid_generation++;
	INFO("another display, EDID %" B_PRIu32 " bytes\n", length);
}


//	#pragma mark - setup


static area_id
map_registers(phys_addr_t base, size_t size, addr_t* _address)
{
	return map_physical_memory("meson_display registers", base, size,
		B_ANY_KERNEL_ADDRESS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA,
		(void**)_address);
}


/*!	Whether the display is set up as program_mode() leaves it, with the frame
	buffer the kernel was started with.
*/
static bool
check_firmware_setup(const display_info& info,
	const frame_buffer_boot_info& boot, const display_timing& timing)
{
	uint32 hdmi = read32(info.vpu + VPU_HDMI_SETTING);
	uint32 encoder = read32(info.vpu + ENCP_VIDEO_MODE);
	uint32 osd = read32(info.vpu + VIU_OSD1_BLK0_CFG_W0);
	uint32 osdX = read32(info.vpu + VIU_OSD1_BLK0_CFG_W1);
	uint32 osdY = read32(info.vpu + VIU_OSD1_BLK0_CFG_W2);
	uint32 pllDivider = read32(info.hiu + HHI_VID_PLL_CLK_DIV);
	uint32 clockDivider = read32(info.hiu + HHI_VID_CLK_DIV);
	uint32 clock = read32(info.hiu + HHI_VID_CLK_CNTL);
	uint32 hdmiClock = read32(info.hiu + HHI_HDMI_CLK_CNTL);

	if ((hdmi & HDMI_SETTING_SOURCE_MASK) == HDMI_SETTING_SOURCE_ENCP
		&& encoder == ENCP_MODE_UBOOT
		&& (osd & OSD_BLK_MODE_MASK) == OSD_BLK_MODE_32
		&& osdX == OSD_BLK_RANGE(timing.h_display)
		&& osdY == OSD_BLK_RANGE(timing.v_display)
		&& (pllDivider & VID_PLL_DIV_MASK) == VID_PLL_DIV_5
		&& (clockDivider & VID_CLK_DIV_MASK) == VID_CLK_DIV_2
		&& (clock & VID_CLK_INPUT_MASK) == 0
		&& (hdmiClock & HDMI_CLK_PIXEL_MASK) == 0
		&& boot.width == timing.h_display && boot.height == timing.v_display
		&& boot.depth == 32 && meson_display_valid_timing(timing,
			MESON_DISPLAY_MAX_CLOCK)) {
		return true;
	}

	ERROR("not set up by U-Boot: %ux%u at %" B_PRIu32 " kHz, buffer %" B_PRId32
		"x%" B_PRId32 "x%" B_PRId32 ", hdmi %#" B_PRIx32 ", encoder %#"
		B_PRIx32 ", osd %#" B_PRIx32 " %#" B_PRIx32 " %#" B_PRIx32
		", clocks %#" B_PRIx32 " %#" B_PRIx32 " %#" B_PRIx32 " %#" B_PRIx32
		"\n", timing.h_display, timing.v_display, timing.pixel_clock,
		boot.width, boot.height, boot.depth, hdmi, encoder, osd, osdX, osdY,
		pllDivider, clockDivider, clock, hdmiClock);
	return false;
}


/*!	Takes the display over as the firmware left it. Nothing is changed. */
static status_t
take_over(display_info& info)
{
	frame_buffer_boot_info* boot
		= (frame_buffer_boot_info*)get_boot_item(FRAME_BUFFER_BOOT_INFO, NULL);
	if (boot == NULL)
		return B_DEV_NOT_READY;

	AreaDeleter vpuArea(map_registers(VPU_BASE, VPU_SIZE, &info.vpu));
	AreaDeleter hiuArea(map_registers(HIU_BASE, HIU_SIZE, &info.hiu));
	AreaDeleter dmcArea(map_registers(DMC_BASE, DMC_SIZE, &info.dmc));
	if (!vpuArea.IsSet() || !hiuArea.IsSet() || !dmcArea.IsSet())
		return B_NO_MEMORY;

	display_mode mode = {};
	get_timing(info, mode.timing);
	if (!check_firmware_setup(info, *boot, mode.timing))
		return B_NOT_SUPPORTED;
	mode.space = B_RGB32;
	mode.virtual_width = mode.timing.h_display;
	mode.virtual_height = mode.timing.v_display;
	mode.flags = B_8_BIT_DAC | B_PARALLEL_ACCESS | B_DPMS;

	info.buffer.physical = boot->physical_frame_buffer;
	info.buffer.size = (size_t)boot->bytes_per_row * boot->height;
	AreaDeleter bufferArea(map_physical_memory("meson display frame buffer",
		info.buffer.physical, info.buffer.size,
		B_ANY_KERNEL_ADDRESS | B_WRITE_COMBINING_MEMORY,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA,
		(void**)&info.buffer.address));
	if (!bufferArea.IsSet())
		return bufferArea.Get();

	AreaDeleter sharedArea(create_area("meson display shared info",
		(void**)&info.sharedInfo, B_ANY_KERNEL_ADDRESS,
		ROUNDUP(sizeof(meson_display_shared_info), B_PAGE_SIZE), B_FULL_LOCK,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA | B_CLONEABLE_AREA));
	if (!sharedArea.IsSet())
		return sharedArea.Get();
	memset(info.sharedInfo, 0, sizeof(meson_display_shared_info));

	// The picture stays when the last user is gone, and so must the state:
	// keep the driver loaded.
	module_info* self;
	status_t status = get_module(MESON_DISPLAY_DRIVER_MODULE_NAME, &self);
	if (status != B_OK)
		return status;

	info.sharedInfo->firmware_mode = mode;
	uint8 edid[2 * EDID_BLOCK_SIZE];
	set_edid(info, edid, read_edid(edid));
	info.connected = info.hotplugLevel = read_hotplug_level();
	set_output_on(info, true);
	info.buffer.area = bufferArea.Detach();
	info.sharedArea = sharedArea.Detach();
	update_mode(info, mode, boot->bytes_per_row);
	vpuArea.Detach();
	hiuArea.Detach();
	dmcArea.Detach();
	INFO("firmware mode %ux%u, %" B_PRIu32 " kHz, EDID %" B_PRIu32
		" bytes\n", mode.timing.h_display, mode.timing.v_display,
		mode.timing.pixel_clock, info.edidLength);
	return B_OK;
}


/*!	Takes the signal off the cable for a power off: the box's firmware leaves
	the output running, and the display then shows white. The lock is kept, for
	userland not to turn the output on again.
*/
static void
prepare_power_off(bool reboot, void*)
{
	if (reboot)
		return;
	mutex_lock(&sLock);
	power_off_log("stopping the HDMI output\n");
	stop_output(sInfo);
	power_off_log("the HDMI output is stopped\n");
}


/*!	The machine did not switch off. Called by the thread that has the lock. */
static void
abort_power_off(bool reboot, void*)
{
	if (reboot)
		return;
	if (sInfo.outputOn)
		start_output(sInfo, sInfo.currentMode.timing.pixel_clock);
	mutex_unlock(&sLock);
}


static status_t
init_display(display_info& info)
{
	status_t status = get_module(MESON_HDMITX_MODULE_NAME,
		(module_info**)&sTransmitter);
	if (status != B_OK)
		return status;

	status = take_over(info);
	if (status != B_OK) {
		put_module(MESON_HDMITX_MODULE_NAME);
		return status;
	}

	// never unregistered: take_over() keeps the driver loaded
	if (register_kernel_shutdown_hook(&prepare_power_off, &abort_power_off,
			NULL) != B_OK) {
		ERROR("the output will stay on after a power off\n");
	}
	return B_OK;
}


//	#pragma mark - device module API


static status_t
display_init_device(void* driverCookie, void** _deviceCookie)
{
	*_deviceCookie = driverCookie;
	return B_OK;
}


static void
display_uninit_device(void* deviceCookie)
{
}


static status_t
display_open(void* deviceCookie, const char* path, int openMode, void** _cookie)
{
	MutexLocker locker(sLock);
	if (!sInfo.initialized) {
		status_t status = init_display(sInfo);
		if (status != B_OK) {
			ERROR("not taking over the display: %s\n", strerror(status));
			return status;
		}
		sInfo.initialized = true;
	}
	*_cookie = &sInfo;
	return B_OK;
}


static status_t
display_close(void* cookie)
{
	return B_OK;
}


static status_t
display_free(void* cookie)
{
	return B_OK;
}


static status_t
display_read(void* cookie, off_t position, void* buffer, size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


static status_t
display_write(void* cookie, off_t position, const void* buffer, size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


static status_t
display_control(void* cookie, uint32 op, void* buffer, size_t length)
{
	display_info* info = (display_info*)cookie;

	switch (op) {
		case B_GET_ACCELERANT_SIGNATURE:
			if (user_strlcpy((char*)buffer, MESON_DISPLAY_ACCELERANT_NAME,
					B_FILE_NAME_LENGTH) < B_OK) {
				return B_BAD_ADDRESS;
			}
			return B_OK;

		case MESON_DISPLAY_GET_PRIVATE_DATA:
			return user_memcpy(buffer, &info->sharedArea, sizeof(area_id));

		case MESON_DISPLAY_CLONE_FRAME_BUFFER:
		{
			MutexLocker locker(sLock);
			void* address;
			area_id area = vm_clone_area(B_CURRENT_TEAM,
				"cloned frame buffer", &address, B_ANY_ADDRESS,
				B_READ_AREA | B_WRITE_AREA, 0, info->buffer.area, true);
			if (area < 0)
				return area;
			// A clone of a RAM area is mapped cacheable, which the display
			// does not see.
			status_t status = vm_set_area_memory_type(area,
				info->buffer.physical, B_WRITE_COMBINING_MEMORY);
			if (status != B_OK) {
				_user_delete_area(area);
				return status;
			}
			return _user_get_area_info(area, (area_info*)buffer);
		}

		case MESON_DISPLAY_SET_DISPLAY_MODE:
		{
			display_mode mode;
			if (user_memcpy(&mode, buffer, sizeof(mode)) != B_OK)
				return B_BAD_ADDRESS;
			MutexLocker locker(sLock);
			return change_mode(*info, mode);
		}

		case MESON_DISPLAY_SET_DPMS_MODE:
		{
			uint32 mode;
			if (user_memcpy(&mode, buffer, sizeof(mode)) != B_OK)
				return B_BAD_ADDRESS;
			MutexLocker locker(sLock);
			return change_dpms_mode(*info, mode);
		}

		case MESON_DISPLAY_UPDATE_DISPLAYS:
		{
			MutexLocker locker(sLock);
			update_displays(*info);
			return B_OK;
		}
	}

	return B_DEV_INVALID_IOCTL;
}


//	#pragma mark - driver module API


static float
display_supports_device(device_node* parent)
{
	const char* bus;
	const char* compatible;
	if (sDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false)
			!= B_OK || strcmp(bus, "fdt") != 0
		|| sDeviceManager->get_attr_string(parent, "fdt/compatible",
			&compatible, false) != B_OK
		|| strcmp(compatible, "amlogic,meson-gxl-vpu") != 0) {
		return 0.0f;
	}
	return 0.8f;
}


static status_t
display_register_device(device_node* node)
{
	device_attr attrs[] = {
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE,
			{ .string = "Amlogic HDMI display" }},
		{ NULL }
	};

	return sDeviceManager->register_node(node,
		MESON_DISPLAY_DRIVER_MODULE_NAME, attrs, NULL, NULL);
}


static status_t
display_init_driver(device_node* node, void** _driverCookie)
{
	*_driverCookie = node;
	return B_OK;
}


static void
display_uninit_driver(void* driverCookie)
{
}


static status_t
display_register_child_devices(void* driverCookie)
{
	return sDeviceManager->publish_device((device_node*)driverCookie,
		MESON_DISPLAY_DEVICE_NAME, MESON_DISPLAY_DEVICE_MODULE_NAME);
}


static driver_module_info sDriverModule = {
	{
		MESON_DISPLAY_DRIVER_MODULE_NAME,
		0,
		NULL
	},

	display_supports_device,
	display_register_device,
	display_init_driver,
	display_uninit_driver,
	display_register_child_devices,
	NULL,	// rescan
	NULL,	// removed
};


static device_module_info sDeviceModule = {
	{
		MESON_DISPLAY_DEVICE_MODULE_NAME,
		0,
		NULL
	},

	display_init_device,
	display_uninit_device,
	NULL,	// removed

	display_open,
	display_close,
	display_free,
	display_read,
	display_write,
	NULL,	// io
	display_control,

	NULL,	// select
	NULL	// deselect
};


module_dependency module_dependencies[] = {
	{ B_DEVICE_MANAGER_MODULE_NAME, (module_info**)&sDeviceManager },
	{}
};


module_info* modules[] = {
	(module_info*)&sDriverModule,
	(module_info*)&sDeviceModule,
	NULL
};
