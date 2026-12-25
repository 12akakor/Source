/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * The audio setup of the HDMI transmitter is ported from NetBSD's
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

/*	Audio of the Amlogic GXL SoCs (S905X, S905D): HDMI, analog and SPDIF, all
	three with the same sound. Chapter and page numbers are those of the
	S905X Datasheet, revision 0.2.

	The audio interface unit ("AIU", chapter 29) reads the samples from a
	ring buffer in memory by itself. It has two readers for this. One makes
	I2S, for the HDMI transmitter and for the DAC in the SoC, the other makes
	SPDIF (IEC 60958). They run from the same clock.

	The HDMI transmitter is a Synopsys DesignWare HDMI TX. The datasheet
	describes the AIU, the clocks and how to reach the transmitter's
	registers, but not those registers: they come from NetBSD. It does not
	describe the registers of the DAC (T9015) either: their addresses and
	bits were looked up in Linux's sound/soc/codecs/t9015.c. What it leaves
	open about the AIU (the 256 byte blocks, the reset before a start, the
	bit clock skew, the data delay for the DAC) was checked against Linux's
	sound/soc/meson/aiu*.c.

	The video side belongs to the boot firmware, which started the
	transmitter, and to the meson_display driver. Only the audio part is
	touched here, through the module both drivers share.

	The AIU's interrupt is a pulse, and the kernel sets up all inputs of the
	GICv2 as level sensitive, which loses pulses. It is not needed either:
	the AIU shows its read position, and the sample rate tells how long to
	sleep until the next buffer is due.

	shortcut: 48 kHz, 16 bit stereo only, the system mixer converts the
	rest.

	shortcut: the amplifier and SPDIF pins are those of Amlogic's P212 board
	and the TV boxes made after it. Take them from the device tree once there
	is a GPIO driver, or before this runs on a board that uses them for
	something else. */


#include <AutoDeleterOS.h>
#include <KernelExport.h>
#include <bus/FDT.h>
#include <device_manager.h>
#include <kernel.h>
#include <lock.h>
#include <util/AutoLock.h>
#include <vm/vm.h>

#include <hmulti_audio.h>
#include <meson_hdmitx.h>

#include <algorithm>
#include <new>

#include <string.h>


#define DRIVER_NAME				"meson_aiu"
#define AIU_DRIVER_MODULE_NAME	"drivers/audio/hmulti/meson_aiu/driver_v1"
#define AIU_DEVICE_MODULE_NAME	"drivers/audio/hmulti/meson_aiu/device_v1"
#define AIU_DEVICE_PATH			"audio/hmulti/meson_aiu/1"

#define INFO(x...)	dprintf(DRIVER_NAME ": " x)
#define ERROR(x...)	dprintf(DRIVER_NAME ": " x)


// AIU registers, pages 400 - 418. The datasheet counts in 32 bit words.
#define AIU_958_MISC				(0x04 * 4)
#define		SPDIF_MISC_16_BIT_HIGH		(2u << 5)	// in the upper 16 of 24
#define		SPDIF_MISC_16_BIT			(1u << 1)
#define AIU_958_DCU_FF_CTRL			(0x07 * 4)
#define		SPDIF_FIFO_ENABLE			(1u << 0)
#define AIU_958_CHSTAT_L0			(0x08 * 4)
#define AIU_958_CHSTAT_L1			(0x09 * 4)
#define AIU_958_CTRL				(0x0a * 4)
#define		SPDIF_CTRL_HOLD				(1u << 0)
#define AIU_I2S_SOURCE_DESC			(0x0d * 4)
#define		SOURCE_DESC_SPLIT			(1u << 11)	// samples interleaved
#define		SOURCE_DESC_32_BIT			(1u << 9)
#define		SOURCE_DESC_24_BIT			(1u << 5)
#define		SOURCE_DESC_8_CHANNELS		(1u << 0)
#define AIU_I2S_DAC_CFG				(0x10 * 4)
#define		DAC_CFG_MSB_FIRST			(1u << 2)
#define AIU_I2S_SYNC				(0x11 * 4)
#define AIU_I2S_MISC				(0x12 * 4)
#define		I2S_MISC_FORCE_LEFT_RIGHT	(1u << 4)
#define		I2S_MISC_HOLD				(1u << 2)
#define AIU_RST_SOFT				(0x15 * 4)
#define		RST_SOFT_I2S_FAST			(1u << 0)
#define AIU_CLK_CTRL				(0x16 * 4)
#define		CLK_CTRL_LRCLK_SKEW_MASK	(3u << 8)
#define		CLK_CTRL_LRCLK_SKEW_I2S		(1u << 8)	// one bit before the MSB
#define		CLK_CTRL_LRCLK_INVERT		(1u << 7)
#define		CLK_CTRL_AOCLK_INVERT		(1u << 6)
#define		CLK_CTRL_SPDIF_DIV_MASK		(3u << 4)
#define		CLK_CTRL_SPDIF_DIV_2		(1u << 4)
#define		CLK_CTRL_SPDIF_DIV_ENABLE	(1u << 1)
#define		CLK_CTRL_I2S_DIV_ENABLE		(1u << 0)
#define AIU_CLK_CTRL_MORE			(0x19 * 4)
#define		CLK_CTRL_MORE_HDMI_AOCLKX2	(1u << 6)
#define		CLK_CTRL_MORE_I2S_DIV_MASK	0x3fu		// divides by n + 1
#define AIU_CODEC_DAC_LRCLK_CTRL	(0x28 * 4)
#define		DAC_LRCLK_DIV_MASK			0xfffu		// divides by n + 1
#define AIU_HDMI_CLK_DATA_CTRL		(0x2a * 4)
#define		HDMI_DATA_AIU_I2S			(2u << 4)
#define		HDMI_CLK_AIU				(2u << 0)
#define AIU_ACODEC_CTRL				(0x2c * 4)		// 0x152c on page 418
#define		ACODEC_DATA_ENABLE			(1u << 15)
#define		ACODEC_DATA_I2S				(1u << 6)
#define		ACODEC_CLK_I2S				(1u << 4)
#define		ACODEC_DATA_DELAY			(2u << 2)
#define AIU_958_CHSTAT_R0			(0x30 * 4)
#define AIU_958_CHSTAT_R1			(0x31 * 4)
#define AIU_MEM_I2S_START_PTR		(0x60 * 4)
#define AIU_MEM_I2S_RD_PTR			(0x61 * 4)
#define AIU_MEM_I2S_END_PTR			(0x62 * 4)
#define AIU_MEM_I2S_MASKS			(0x63 * 4)
#define		MEM_I2S_MASKS_ALL			0xffffu		// and no interrupts
#define AIU_MEM_I2S_CONTROL			(0x64 * 4)
#define		MEM_I2S_BUSY				(1u << 7)
#define		MEM_I2S_16_BIT				(1u << 6)
#define		MEM_I2S_EMPTY_ENABLE		(1u << 2)
#define		MEM_I2S_FILL_ENABLE			(1u << 1)
#define		MEM_I2S_INIT				(1u << 0)
#define AIU_MEM_958_START_PTR		(0x65 * 4)
#define AIU_MEM_958_RD_PTR			(0x66 * 4)
#define AIU_MEM_958_END_PTR			(0x67 * 4)
#define AIU_MEM_958_MASKS			(0x68 * 4)
#define		MEM_958_MASKS_ALL			0xffffu
#define AIU_MEM_958_CONTROL			(0x69 * 4)
#define		MEM_958_FETCHING			(1u << 10)
#define		MEM_958_LINEAR				(1u << 8)
#define		MEM_958_16_BIT				(1u << 7)
#define		MEM_958_SHOW_DDR_POINTER	(1u << 6)
#define		MEM_958_EMPTY_ENABLE		(1u << 2)
#define		MEM_958_FILL_ENABLE			(1u << 1)
#define		MEM_958_INIT				(1u << 0)
#define AIU_MEM_I2S_BUF_CNTL		(0x76 * 4)
#define		MEM_I2S_BUF_INIT			(1u << 0)
#define AIU_MEM_958_BUF_CNTL		(0x7f * 4)
#define		MEM_958_BUF_INIT			(1u << 0)

// The end pointers name the last block, which has this size for I2S, and the
// last byte for SPDIF.
#define AIU_BLOCK_SIZE				256

// Clock controller ("HIU"), pages 60 - 77
#define HIU_BASE					0xc883c000
#define HIU_SIZE					0x1000
#define HHI_GCLK_MPEG0				(0x50 * 4)
#define		GCLK_MPEG0_ACODEC			(1u << 28)
#define HHI_GCLK_MPEG1				(0x51 * 4)
#define		GCLK_MPEG1_AIU				((1u << 15)	/* top level */ \
										| (1u << 12)	/* mixer registers */ \
										| (1u << 8)		/* I2S output */ \
										| (1u << 7)		/* SPDIF output */ \
										| (1u << 6))	/* glue */
#define HHI_GCLK_MPEG2				(0x52 * 4)
#define		GCLK_MPEG2_AIU_PCLK			(1u << 10)
#define HHI_GCLK_OTHER				(0x54 * 4)
#define		GCLK_OTHER_AIU				((1u << 16)	/* SPDIF */ \
										| (1u << 14))	/* I2S bit clock */
#define HHI_AUD_CLK_CNTL			(0x5e * 4)
#define		AUD_CLK_AMCLK_MASK			0x7ffu
#define		AUD_CLK_AMCLK_MP0			(1u << 9)
#define		AUD_CLK_AMCLK_ENABLE		(1u << 8)	// divides by n + 1
#define HHI_AUD_CLK_CNTL2			(0x64 * 4)
#define		AUD_CLK2_SPDIF_OWN_DIVIDER	(1u << 27)	// else AMCLK
#define HHI_MPLL_CNTL5				(0xa4 * 4)
#define		MPLL_CNTL5_MP_OD			(1u << 12)
#define HHI_MPLL_CNTL7				(0xa6 * 4)		// MP0
#define		MPLL_MP0_DIVIDER_MASK		0x1ffffffu
#define		MPLL_MP0_SDM_ENABLE			(1u << 15)
#define		MPLL_MP0_ENABLE				(1u << 14)

// Reset controller, pages 85 - 86: writing a bit pulses that reset
#define RESET_BASE					0xc1104400
#define RESET_SIZE					0x20
#define RESET0_REGISTER				0x04
#define		RESET0_AIU					(1u << 6)
#define RESET3_REGISTER				0x10
#define		RESET3_ACODEC				(1u << 8)

// Pins, pages 90 - 95
#define PERIPHS_BASE				0xc8834400
#define PERIPHS_SIZE				0x100
#define PERIPHS_GPIOH_OEN			(0x0f * 4)		// low: output
#define PERIPHS_GPIOH_OUT			(0x10 * 4)
#define		GPIOH_5_AMPLIFIER			(1u << 25)	// high: on
#define PERIPHS_PIN_MUX_6			(0x32 * 4)
#define		PIN_MUX_6_SPDIF_OUT			(1u << 28)	// on GPIOH_4
#define		PIN_MUX_6_SPDIF_IN			(1u << 27)

// The DAC, a T9015: address from page 43, the rest is from Linux
#define ACODEC_BASE					0xc8832000
#define ACODEC_SIZE					0x14
#define ACODEC_BLOCK_ENABLE			0x00
#define		ACODEC_VMID_ENABLE			(1u << 15)
#define		ACODEC_VMID_FAST			(1u << 14)
#define		ACODEC_BIAS_ENABLE			(1u << 13)
#define		ACODEC_REFP_ENABLE			(1u << 12)
#define		ACODEC_DACS_ENABLE			(3u << 4)
#define		ACODEC_LINE_OUTS_ENABLE		(0xfu << 0)	// left and right, + and -
#define ACODEC_VOLUME				0x08
#define		ACODEC_VOLUME_LEFT_SHIFT	24
#define		ACODEC_VOLUME_RIGHT_SHIFT	16
#define		ACODEC_VOLUME_MUTE			(1u << 15)
#define ACODEC_LINE_OUT_CONFIG		0x0c
#define		ACODEC_LINE_OUT_POLARITY	0x1111u

// The volume of the DAC: 255 is 0 dB, 1 the lowest, 0 off
#define ACODEC_MAX_LEVEL			255
#define ACODEC_LEVEL_STEP_DB		0.375f
#define ACODEC_MIN_GAIN_DB			(-254 * ACODEC_LEVEL_STEP_DB)

// Amlogic's wrapper of the HDMI transmitter, pages 340 - 343
#define HDMITX_TOP_CLK_CNTL			0x001
#define		TOP_CLK_I2S_ENABLE			(1u << 3)

// DesignWare HDMI TX, 8 bit registers, from NetBSD's dw_hdmi.c
#define HDMI_FC_INVIDCONF			0x1000
#define		FC_INVIDCONF_HDMI_MODE		(1u << 3)	// else DVI
#define HDMI_FC_AUDICONF0			0x1025			// audio InfoFrame
#define		FC_AUDICONF0_2_CHANNELS		(1u << 4)
#define HDMI_FC_AUDICONF1			0x1026
#define HDMI_FC_AUDICONF2			0x1027
#define HDMI_FC_AUDICONF3			0x1028
#define HDMI_AUD_CONF0				0x3100
#define		AUD_CONF0_FIFO_RESET		(1u << 7)
#define		AUD_CONF0_I2S_SELECT		(1u << 5)
#define		AUD_CONF0_I2S_LINE_0		(1u << 0)
#define HDMI_AUD_CONF1				0x3101
#define		AUD_CONF1_I2S_16_BIT		16
#define HDMI_AUD_N1					0x3200
#define HDMI_AUD_N2					0x3201
#define HDMI_AUD_N3					0x3202
#define HDMI_AUD_CTS1				0x3203
#define HDMI_AUD_CTS2				0x3204
#define HDMI_AUD_CTS3				0x3205
#define HDMI_AUD_INPUTCLKFS			0x3206
#define		AUD_INPUTCLKFS_64			4
#define HDMI_MC_CLKDIS				0x4001
#define		MC_CLKDIS_AUDIO				(1u << 3)
#define HDMI_MC_SWRSTZ				0x4002
#define		MC_SWRSTZ_I2S				(1u << 3)	// active low

// MP0 / 8 = 256 fs, / 4 = bit clock of 64 fs, / 64 = fs. SPDIF takes 256 fs
// / 2 = 128 fs, two clocks for each of the 64 bits of a frame.
#define SAMPLE_RATE					48000
#define AMCLK_DIVIDER				8
#define I2S_DIVIDER					4
#define LRCLK_DIVIDER				64
#define MPLL_RATE \
	(SAMPLE_RATE * LRCLK_DIVIDER * I2S_DIVIDER * AMCLK_DIVIDER)

// N for 48 kHz, HDMI specification 1.4, 7.2.3
#define HDMI_AUDIO_N				(128 * SAMPLE_RATE / 1000)

#define PLAYBACK_CHANNELS			2
#define PLAYBACK_SAMPLE_SIZE		2
#define PLAYBACK_FRAME_SIZE			(PLAYBACK_CHANNELS * PLAYBACK_SAMPLE_SIZE)
#define PLAYBACK_BUFFERS			2
#define PLAYBACK_BUFFER_FRAMES		1024
#define PLAYBACK_BUFFER_SIZE		(PLAYBACK_BUFFER_FRAMES * PLAYBACK_FRAME_SIZE)
#define PLAYBACK_RING_FRAMES		(PLAYBACK_BUFFERS * PLAYBACK_BUFFER_FRAMES)
#define PLAYBACK_RING_SIZE			(PLAYBACK_BUFFERS * PLAYBACK_BUFFER_SIZE)
#define EXCHANGE_TIMEOUT			500000


struct aiu_driver {
	device_node*			node;
	area_id					registerArea;
	addr_t					registers;
	area_id					acodecArea;
	addr_t					acodec;
	area_id					bufferArea;
	uint8*					buffer;
	phys_addr_t				bufferPhysical;
	bool					hardwareReady;

	// Protects everything here.
	mutex					lock;
	int32					openCount;
	bool					running;
	meson_hdmitx_module_info* hdmi;			// while it plays sound

	// the analog output, from the mixer controls
	uint8					level[PLAYBACK_CHANNELS];
	bool					muted;

	int64					position;		// frames since the start
	bigtime_t				positionTime;
	int64					exchangedBuffers;
};


static device_manager_info* sDeviceManager;

static multi_channel_info sChannels[] = {
	{ 0, B_MULTI_OUTPUT_CHANNEL, B_CHANNEL_LEFT | B_CHANNEL_STEREO_BUS, 0 },
	{ 1, B_MULTI_OUTPUT_CHANNEL, B_CHANNEL_RIGHT | B_CHANNEL_STEREO_BUS, 0 },
	{ 2, B_MULTI_OUTPUT_BUS, B_CHANNEL_LEFT | B_CHANNEL_STEREO_BUS, 0 },
	{ 3, B_MULTI_OUTPUT_BUS, B_CHANNEL_RIGHT | B_CHANNEL_STEREO_BUS, 0 },
};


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


static area_id
map_registers(phys_addr_t base, size_t size, addr_t* _address)
{
	return map_physical_memory("meson_aiu registers", base, size,
		B_ANY_KERNEL_ADDRESS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA,
		(void**)_address);
}


//	#pragma mark - HDMI


/*!	Sets the transmitter up for the running I2S signal. As NetBSD's
	dwhdmi_audio_init(), plus the reset of the audio FIFO.

	Leaves it alone if the firmware did not start it, for which the module
	does not load, or if the display takes only DVI.
*/
static void
hdmi_audio_start(aiu_driver* driver)
{
	meson_hdmitx_module_info* hdmi;
	if (get_module(MESON_HDMITX_MODULE_NAME, (module_info**)&hdmi) != B_OK) {
		INFO("no sound over HDMI, the transmitter is not available\n");
		return;
	}
	if ((hdmi->read(MESON_HDMITX_DWC, HDMI_FC_INVIDCONF)
			& FC_INVIDCONF_HDMI_MODE) == 0) {
		INFO("no sound over HDMI, the display is set up as DVI\n");
		put_module(MESON_HDMITX_MODULE_NAME);
		return;
	}

	hdmi->update(MESON_HDMITX_TOP, HDMITX_TOP_CLK_CNTL, 0, TOP_CLK_I2S_ENABLE);

	hdmi->write(MESON_HDMITX_DWC, HDMI_AUD_CONF0, AUD_CONF0_FIFO_RESET);
	hdmi->write(MESON_HDMITX_DWC, HDMI_MC_SWRSTZ, 0xff & ~MC_SWRSTZ_I2S);

	// CTS 0: the transmitter measures it, from the I2S and the TMDS clock.
	// This way N does not depend on the video mode.
	hdmi->write(MESON_HDMITX_DWC, HDMI_AUD_CTS3, 0);
	hdmi->write(MESON_HDMITX_DWC, HDMI_AUD_CTS2, 0);
	hdmi->write(MESON_HDMITX_DWC, HDMI_AUD_CTS1, 0);
	hdmi->write(MESON_HDMITX_DWC, HDMI_AUD_N3, HDMI_AUDIO_N >> 16);
	hdmi->write(MESON_HDMITX_DWC, HDMI_AUD_N2, (HDMI_AUDIO_N >> 8) & 0xff);
	hdmi->write(MESON_HDMITX_DWC, HDMI_AUD_N1, HDMI_AUDIO_N & 0xff);

	hdmi->write(MESON_HDMITX_DWC, HDMI_AUD_INPUTCLKFS, AUD_INPUTCLKFS_64);
	hdmi->write(MESON_HDMITX_DWC, HDMI_AUD_CONF0,
		AUD_CONF0_I2S_SELECT | AUD_CONF0_I2S_LINE_0);
	hdmi->write(MESON_HDMITX_DWC, HDMI_AUD_CONF1, AUD_CONF1_I2S_16_BIT);

	hdmi->write(MESON_HDMITX_DWC, HDMI_FC_AUDICONF0,
		FC_AUDICONF0_2_CHANNELS);
	hdmi->write(MESON_HDMITX_DWC, HDMI_FC_AUDICONF1, 0);
	hdmi->write(MESON_HDMITX_DWC, HDMI_FC_AUDICONF2, 0);
	hdmi->write(MESON_HDMITX_DWC, HDMI_FC_AUDICONF3, 0);

	hdmi->update(MESON_HDMITX_DWC, HDMI_MC_CLKDIS, MC_CLKDIS_AUDIO, 0);
	driver->hdmi = hdmi;
}


static void
hdmi_audio_stop(aiu_driver* driver)
{
	if (driver->hdmi == NULL)
		return;

	driver->hdmi->update(MESON_HDMITX_DWC, HDMI_MC_CLKDIS, 0, MC_CLKDIS_AUDIO);
	put_module(MESON_HDMITX_MODULE_NAME);
	driver->hdmi = NULL;
}


//	#pragma mark - analog output and pins


static void
set_volume(aiu_driver* driver, bool playing)
{
	write32(driver->acodec + ACODEC_VOLUME,
		((uint32)driver->level[0] << ACODEC_VOLUME_LEFT_SHIFT)
			| ((uint32)driver->level[1] << ACODEC_VOLUME_RIGHT_SHIFT)
			| (!playing || driver->muted ? ACODEC_VOLUME_MUTE : 0));
}


/*!	Powers the DAC up, muted, then the amplifier behind it, and gives SPDIF its
	pin.
*/
static status_t
enable_outputs(aiu_driver* driver)
{
	addr_t periphs;
	AreaDeleter periphsArea(map_registers(PERIPHS_BASE, PERIPHS_SIZE,
		&periphs));
	if (!periphsArea.IsSet())
		return periphsArea.Get();

	set_volume(driver, false);
	write32(driver->acodec + ACODEC_LINE_OUT_CONFIG, ACODEC_LINE_OUT_POLARITY);

	// The reference voltage must be there before the outputs are, or they
	// pop. Linux gives it 200 ms in the fast mode.
	uint32 enable = ACODEC_VMID_ENABLE | ACODEC_REFP_ENABLE;
	write32(driver->acodec + ACODEC_BLOCK_ENABLE, enable | ACODEC_VMID_FAST);
	snooze(200000);
	write32(driver->acodec + ACODEC_BLOCK_ENABLE, enable | ACODEC_BIAS_ENABLE
		| ACODEC_DACS_ENABLE | ACODEC_LINE_OUTS_ENABLE);

	update32(periphs + PERIPHS_GPIOH_OUT, 0, GPIOH_5_AMPLIFIER);
	update32(periphs + PERIPHS_GPIOH_OEN, GPIOH_5_AMPLIFIER, 0);

	update32(periphs + PERIPHS_PIN_MUX_6, PIN_MUX_6_SPDIF_IN,
		PIN_MUX_6_SPDIF_OUT);
	return B_OK;
}


//	#pragma mark - AIU


/*!	Turns on the clocks of the AIU and the DAC, makes AMCLK from MP0, and
	resets both.

	shortcut: the clock and pin registers are shared and changed without a
	lock. The SD driver changes others of them; a clock and a pin driver are
	needed once two drivers change the same one.
*/
static status_t
enable_clocks()
{
	addr_t hiu;
	AreaDeleter hiuArea(map_registers(HIU_BASE, HIU_SIZE, &hiu));
	if (!hiuArea.IsSet())
		return hiuArea.Get();

	addr_t reset;
	AreaDeleter resetArea(map_registers(RESET_BASE, RESET_SIZE, &reset));
	if (!resetArea.IsSet())
		return resetArea.Get();

	update32(hiu + HHI_GCLK_MPEG0, 0, GCLK_MPEG0_ACODEC);
	update32(hiu + HHI_GCLK_MPEG1, 0, GCLK_MPEG1_AIU);
	update32(hiu + HHI_GCLK_MPEG2, 0, GCLK_MPEG2_AIU_PCLK);
	update32(hiu + HHI_GCLK_OTHER, 0, GCLK_OTHER_AIU);

	// MP0 divides the fixed PLL by N + SDM / 2^14 (bits 24:16 and 13:0).
	// Besides AMCLK only PCM, PDM and the test clock can use it (page 60), and
	// no driver does. SPDIF runs from AMCLK here, to stay in step with I2S.
	uint64 parent = 2000000000;
	if ((read32(hiu + HHI_MPLL_CNTL5) & MPLL_CNTL5_MP_OD) != 0)
		parent /= 2;
	uint32 divider = (parent << 14) / MPLL_RATE;

	update32(hiu + HHI_AUD_CLK_CNTL, AUD_CLK_AMCLK_ENABLE, 0);
	update32(hiu + HHI_MPLL_CNTL7, MPLL_MP0_DIVIDER_MASK,
		((divider >> 14) << 16) | (divider & 0x3fff) | MPLL_MP0_SDM_ENABLE
			| MPLL_MP0_ENABLE);
	snooze(1000);
		// to settle, page 71
	uint32 amclk = AUD_CLK_AMCLK_MP0 | (AMCLK_DIVIDER - 1);
	update32(hiu + HHI_AUD_CLK_CNTL, AUD_CLK_AMCLK_MASK, amclk);
	update32(hiu + HHI_AUD_CLK_CNTL2, AUD_CLK2_SPDIF_OWN_DIVIDER, 0);
	update32(hiu + HHI_AUD_CLK_CNTL, 0, AUD_CLK_AMCLK_ENABLE);

	write32(reset + RESET0_REGISTER, RESET0_AIU);
	write32(reset + RESET3_REGISTER, RESET3_ACODEC);
	snooze(10);
	return B_OK;
}


/*!	Sets SPDIF up for the ring, with its clock off. */
static void
spdif_prepare(aiu_driver* driver)
{
	addr_t regs = driver->registers;

	update32(regs + AIU_CLK_CTRL, CLK_CTRL_SPDIF_DIV_ENABLE
		| CLK_CTRL_SPDIF_DIV_MASK, CLK_CTRL_SPDIF_DIV_2);
	update32(regs + AIU_958_CTRL, 0, SPDIF_CTRL_HOLD);
	write32(regs + AIU_958_DCU_FF_CTRL, 0);
	write32(regs + AIU_958_MISC, SPDIF_MISC_16_BIT | SPDIF_MISC_16_BIT_HIGH);

	// Channel status, IEC 60958-3: consumer, PCM, copying allowed (bit 2),
	// 48 kHz (bit 25). Bit 0 is the first one sent.
	write32(regs + AIU_958_CHSTAT_L0, 1 << 2);
	write32(regs + AIU_958_CHSTAT_R0, 1 << 2);
	write32(regs + AIU_958_CHSTAT_L1, 1 << (25 - 16));
	write32(regs + AIU_958_CHSTAT_R1, 1 << (25 - 16));

	write32(regs + AIU_MEM_958_START_PTR, driver->bufferPhysical);
	write32(regs + AIU_MEM_958_RD_PTR, driver->bufferPhysical);
	write32(regs + AIU_MEM_958_END_PTR,
		driver->bufferPhysical + PLAYBACK_RING_SIZE - 1);
	write32(regs + AIU_MEM_958_MASKS, MEM_958_MASKS_ALL);

	uint32 control = MEM_958_LINEAR | MEM_958_16_BIT
		| MEM_958_SHOW_DDR_POINTER;
	write32(regs + AIU_MEM_958_CONTROL, control | MEM_958_INIT);
	write32(regs + AIU_MEM_958_CONTROL, control);
	update32(regs + AIU_MEM_958_BUF_CNTL, 0, MEM_958_BUF_INIT);
	update32(regs + AIU_MEM_958_BUF_CNTL, MEM_958_BUF_INIT, 0);
}


static void
playback_start(aiu_driver* driver)
{
	addr_t regs = driver->registers;

	// the clocks and the format, with the bit clock off
	update32(regs + AIU_CLK_CTRL, CLK_CTRL_I2S_DIV_ENABLE, 0);
	update32(regs + AIU_I2S_MISC, 0, I2S_MISC_HOLD);
	write32(regs + AIU_RST_SOFT, RST_SOFT_I2S_FAST);
	read32(regs + AIU_I2S_SYNC);

	update32(regs + AIU_I2S_SOURCE_DESC, SOURCE_DESC_32_BIT
		| SOURCE_DESC_24_BIT | SOURCE_DESC_8_CHANNELS, SOURCE_DESC_SPLIT);
	update32(regs + AIU_I2S_DAC_CFG, 0, DAC_CFG_MSB_FIRST);
	update32(regs + AIU_CODEC_DAC_LRCLK_CTRL, DAC_LRCLK_DIV_MASK,
		LRCLK_DIVIDER - 1);
	update32(regs + AIU_CLK_CTRL_MORE, CLK_CTRL_MORE_I2S_DIV_MASK,
		(I2S_DIVIDER - 1) | CLK_CTRL_MORE_HDMI_AOCLKX2);
	// I2S: left while the word clock is low, the MSB one bit later
	update32(regs + AIU_CLK_CTRL,
		CLK_CTRL_LRCLK_SKEW_MASK | CLK_CTRL_AOCLK_INVERT,
		CLK_CTRL_LRCLK_SKEW_I2S | CLK_CTRL_LRCLK_INVERT);
	write32(regs + AIU_HDMI_CLK_DATA_CTRL, HDMI_DATA_AIU_I2S | HDMI_CLK_AIU);
	write32(regs + AIU_ACODEC_CTRL, ACODEC_DATA_ENABLE | ACODEC_DATA_I2S
		| ACODEC_CLK_I2S | ACODEC_DATA_DELAY);

	// the ring
	write32(regs + AIU_MEM_I2S_START_PTR, driver->bufferPhysical);
	write32(regs + AIU_MEM_I2S_RD_PTR, driver->bufferPhysical);
	write32(regs + AIU_MEM_I2S_END_PTR,
		driver->bufferPhysical + PLAYBACK_RING_SIZE - AIU_BLOCK_SIZE);
	write32(regs + AIU_MEM_I2S_MASKS, MEM_I2S_MASKS_ALL);
	update32(regs + AIU_MEM_I2S_CONTROL, 0, MEM_I2S_16_BIT);
	update32(regs + AIU_I2S_MISC, 0, I2S_MISC_FORCE_LEFT_RIGHT);
	update32(regs + AIU_I2S_MISC, I2S_MISC_HOLD, 0);
	update32(regs + AIU_MEM_I2S_CONTROL, 0, MEM_I2S_INIT);
	update32(regs + AIU_MEM_I2S_CONTROL, MEM_I2S_INIT, 0);
	update32(regs + AIU_MEM_I2S_BUF_CNTL, 0, MEM_I2S_BUF_INIT);
	update32(regs + AIU_MEM_I2S_BUF_CNTL, MEM_I2S_BUF_INIT, 0);
	spdif_prepare(driver);

	// The transmitter's audio part is reset with the I2S clocks running.
	update32(regs + AIU_CLK_CTRL, 0,
		CLK_CTRL_I2S_DIV_ENABLE | CLK_CTRL_SPDIF_DIV_ENABLE);
	hdmi_audio_start(driver);
	set_volume(driver, true);

	update32(regs + AIU_MEM_958_CONTROL, 0,
		MEM_958_FILL_ENABLE | MEM_958_EMPTY_ENABLE);
	update32(regs + AIU_958_DCU_FF_CTRL, 0, SPDIF_FIFO_ENABLE);
	update32(regs + AIU_958_CTRL, SPDIF_CTRL_HOLD, 0);

	write32(regs + AIU_RST_SOFT, RST_SOFT_I2S_FAST);
	read32(regs + AIU_I2S_SYNC);
	update32(regs + AIU_MEM_I2S_CONTROL, 0,
		MEM_I2S_FILL_ENABLE | MEM_I2S_EMPTY_ENABLE);

	driver->position = 0;
	driver->positionTime = system_time();
	driver->exchangedBuffers = 0;
	driver->running = true;
	INFO("playback started\n");
}


static void
playback_stop(aiu_driver* driver)
{
	if (!driver->running)
		return;

	addr_t regs = driver->registers;
	hdmi_audio_stop(driver);
	set_volume(driver, false);
	update32(regs + AIU_958_CTRL, 0, SPDIF_CTRL_HOLD);
	update32(regs + AIU_958_DCU_FF_CTRL, SPDIF_FIFO_ENABLE, 0);
	update32(regs + AIU_MEM_958_CONTROL,
		MEM_958_FILL_ENABLE | MEM_958_EMPTY_ENABLE, 0);
	update32(regs + AIU_MEM_I2S_CONTROL,
		MEM_I2S_FILL_ENABLE | MEM_I2S_EMPTY_ENABLE, 0);

	// The ring may be freed next: let a started read finish.
	bigtime_t deadline = system_time() + 10000;
	while ((read32(regs + AIU_MEM_I2S_CONTROL) & MEM_I2S_BUSY) != 0
		|| (read32(regs + AIU_MEM_958_CONTROL) & MEM_958_FETCHING) != 0) {
		if (system_time() > deadline) {
			ERROR("the AIU does not stop reading\n");
			break;
		}
		snooze(50);
	}
	update32(regs + AIU_CLK_CTRL,
		CLK_CTRL_I2S_DIV_ENABLE | CLK_CTRL_SPDIF_DIV_ENABLE, 0);

	driver->running = false;
	INFO("playback stopped after %" B_PRId64 " frames\n", driver->position);
}


/*!	Brings \c position up to date with the AIU's read pointers. */
static void
update_position(aiu_driver* driver)
{
	uint32 offset = read32(driver->registers + AIU_MEM_I2S_RD_PTR)
		- (uint32)driver->bufferPhysical;
	bigtime_t now = system_time();

	// SPDIF may read a bit behind I2S, as its FIFO is another one. A buffer is
	// free when both are done with it. If SPDIF is far off it does not work,
	// which must not stop the rest.
	uint32 behind = (offset + (uint32)driver->bufferPhysical
		- read32(driver->registers + AIU_MEM_958_RD_PTR)) % PLAYBACK_RING_SIZE;
	if (behind < PLAYBACK_BUFFER_SIZE / 2)
		offset = (offset - behind) % PLAYBACK_RING_SIZE;

	int64 advance = (offset / PLAYBACK_FRAME_SIZE + PLAYBACK_RING_FRAMES
		- driver->position % PLAYBACK_RING_FRAMES) % PLAYBACK_RING_FRAMES;
	if (advance == 0)
		return;

	// The pointer does not show whole turns of the ring, if this thread was
	// held up for that long, but the time does.
	int64 elapsed = (now - driver->positionTime) * SAMPLE_RATE / 1000000;
	int64 turns = (elapsed - advance + PLAYBACK_RING_FRAMES / 2)
		/ PLAYBACK_RING_FRAMES;
	if (turns > 0)
		advance += turns * PLAYBACK_RING_FRAMES;

	driver->position += advance;
	driver->positionTime = now;
}


//	#pragma mark - multi_audio


static status_t
get_description(aiu_driver* driver, multi_description* data)
{
	data->interface_version = B_CURRENT_INTERFACE_VERSION;
	data->interface_minimum = B_CURRENT_INTERFACE_VERSION;

	strlcpy(data->friendly_name, "HDMI, AV, SPDIF (Amlogic AIU)",
		sizeof(data->friendly_name));
	strlcpy(data->vendor_info, "Renku", sizeof(data->vendor_info));

	data->output_channel_count = PLAYBACK_CHANNELS;
	data->output_bus_channel_count = PLAYBACK_CHANNELS;
	data->input_channel_count = 0;
	data->input_bus_channel_count = 0;
	data->aux_bus_channel_count = 0;

	if (data->request_channel_count >= (int32)B_COUNT_OF(sChannels))
		memcpy(data->channels, sChannels, sizeof(sChannels));

	data->output_rates = B_SR_48000;
	data->input_rates = 0;
	data->max_cvsr_rate = 0;
	data->min_cvsr_rate = 0;
	data->output_formats = B_FMT_16BIT;
	data->input_formats = 0;
	data->lock_sources = B_MULTI_LOCK_INTERNAL;
	data->timecode_sources = 0;
	data->interface_flags = B_MULTI_INTERFACE_PLAYBACK;
	data->start_latency = 30000;
	data->control_panel[0] = '\0';
	return B_OK;
}


static status_t
get_enabled_channels(aiu_driver* driver, multi_channel_enable* data)
{
	data->lock_source = B_MULTI_LOCK_INTERNAL;
	for (int32 i = 0; i < PLAYBACK_CHANNELS; i++)
		B_SET_CHANNEL(data->enable_bits, i, true);
	return B_OK;
}


static status_t
get_global_format(aiu_driver* driver, multi_format_info* data)
{
	data->output_latency = 0;
	data->input_latency = 0;
	data->timecode_kind = 0;
	data->output.format = B_FMT_16BIT;
	data->output.rate = B_SR_48000;
	data->input.format = 0;
	data->input.rate = 0;
	return B_OK;
}


static status_t
set_global_format(aiu_driver* driver, multi_format_info* data)
{
	// There is only one format; report it back.
	return get_global_format(driver, data);
}


enum {
	MIX_AV_OUTPUT = 1,
	MIX_AV_LEFT,
	MIX_AV_RIGHT,
	MIX_AV_MUTE,
	MIX_CONTROL_COUNT = MIX_AV_MUTE
};


/*!	Volume and mute of the analog output. HDMI and SPDIF have none in the
	hardware; the system mixer sets theirs.
*/
static status_t
list_mix_controls(aiu_driver* driver, multi_mix_control_info* data)
{
	// The generic code makes room for these, but puts the caller's list in.
	multi_mix_control* controls = data->controls;
	memset(controls, 0, MIX_CONTROL_COUNT * sizeof(multi_mix_control));
	for (int32 i = 0; i < MIX_CONTROL_COUNT; i++) {
		controls[i].id = MIX_AV_OUTPUT + i;
		controls[i].parent = i == 0 ? 0 : MIX_AV_OUTPUT;
	}

	controls[0].flags = B_MULTI_MIX_GROUP;
	strlcpy(controls[0].name, "AV output", sizeof(controls[0].name));

	for (int32 i = 1; i <= PLAYBACK_CHANNELS; i++) {
		controls[i].flags = B_MULTI_MIX_GAIN;
		controls[i].string = S_VOLUME;
		controls[i].gain.min_gain = ACODEC_MIN_GAIN_DB;
		controls[i].gain.max_gain = 0;
		controls[i].gain.granularity = ACODEC_LEVEL_STEP_DB;
	}
	controls[2].master = MIX_AV_LEFT;

	controls[3].flags = B_MULTI_MIX_ENABLE;
	controls[3].string = S_MUTE;

	data->control_count = MIX_CONTROL_COUNT;
	return B_OK;
}


static status_t
list_mix_connections(aiu_driver* driver, multi_mix_connection_info* data)
{
	return B_ERROR;
}


static status_t
list_mix_channels(aiu_driver* driver, multi_mix_channel_info* data)
{
	return B_ERROR;
}


static status_t
get_mix(aiu_driver* driver, multi_mix_value_info* data)
{
	MutexLocker locker(driver->lock);
	for (int32 i = 0; i < data->item_count; i++) {
		multi_mix_value& value = data->values[i];
		if (value.id == MIX_AV_LEFT || value.id == MIX_AV_RIGHT) {
			value.gain = (driver->level[value.id - MIX_AV_LEFT]
				- ACODEC_MAX_LEVEL) * ACODEC_LEVEL_STEP_DB;
		} else if (value.id == MIX_AV_MUTE)
			value.enable = driver->muted;
	}
	return B_OK;
}


static status_t
set_mix(aiu_driver* driver, multi_mix_value_info* data)
{
	MutexLocker locker(driver->lock);
	for (int32 i = 0; i < data->item_count; i++) {
		const multi_mix_value& value = data->values[i];
		if (value.id == MIX_AV_LEFT || value.id == MIX_AV_RIGHT) {
			// in this order, a gain that is not a number becomes the lowest
			float gain = std::min(0.0f,
				std::max((float)ACODEC_MIN_GAIN_DB, value.gain));
			driver->level[value.id - MIX_AV_LEFT] = ACODEC_MAX_LEVEL
				- (int32)(-gain / ACODEC_LEVEL_STEP_DB + 0.5f);
		} else if (value.id == MIX_AV_MUTE)
			driver->muted = value.enable;
	}
	set_volume(driver, driver->running);
	return B_OK;
}


/*!	The ring layout is fixed, so the requested buffer count and size are
	ignored.
*/
static status_t
get_buffers(aiu_driver* driver, multi_buffer_list* data)
{
	MutexLocker locker(driver->lock);

	if (!driver->running)
		memset(driver->buffer, 0, PLAYBACK_RING_SIZE);

	data->flags = B_MULTI_BUFFER_PLAYBACK;
	data->return_playback_buffers = PLAYBACK_BUFFERS;
	data->return_playback_channels = PLAYBACK_CHANNELS;
	data->return_playback_buffer_size = PLAYBACK_BUFFER_FRAMES;
	data->return_record_buffers = 0;
	data->return_record_channels = 0;
	data->return_record_buffer_size = 0;

	if (data->request_playback_buffers < PLAYBACK_BUFFERS
		|| data->request_playback_channels < PLAYBACK_CHANNELS) {
		return B_BAD_VALUE;
	}

	for (int32 i = 0; i < PLAYBACK_BUFFERS; i++) {
		buffer_desc descs[PLAYBACK_CHANNELS];
		for (int32 channel = 0; channel < PLAYBACK_CHANNELS; channel++) {
			descs[channel].base = (char*)driver->buffer
				+ i * PLAYBACK_BUFFER_SIZE + channel * PLAYBACK_SAMPLE_SIZE;
			descs[channel].stride = PLAYBACK_FRAME_SIZE;
		}
		if (!IS_USER_ADDRESS(data->playback_buffers[i])
			|| user_memcpy(data->playback_buffers[i], descs, sizeof(descs))
				!= B_OK) {
			return B_BAD_ADDRESS;
		}
	}
	return B_OK;
}


/*!	Waits until the AIU has begun to read another buffer. */
static status_t
buffer_exchange(aiu_driver* driver, multi_buffer_info* data)
{
	multi_buffer_info info;
	if (!IS_USER_ADDRESS(data)
		|| user_memcpy(&info, data, sizeof(info)) != B_OK) {
		return B_BAD_ADDRESS;
	}

	MutexLocker locker(driver->lock);
	if (!driver->running)
		playback_start(driver);

	bigtime_t deadline = system_time() + EXCHANGE_TIMEOUT;
	int64 buffers;
	while (true) {
		update_position(driver);
		buffers = driver->position / PLAYBACK_BUFFER_FRAMES;
		if (buffers != driver->exchangedBuffers)
			break;
		if (system_time() > deadline) {
			ERROR("the AIU does not read, control %#" B_PRIx32 ", read pointer %#"
				B_PRIx32 "\n", read32(driver->registers + AIU_MEM_I2S_CONTROL),
				read32(driver->registers + AIU_MEM_I2S_RD_PTR));
			return B_TIMED_OUT;
		}

		int64 left = PLAYBACK_BUFFER_FRAMES
			- driver->position % PLAYBACK_BUFFER_FRAMES;
		locker.Unlock();
		// The pointer moves in blocks, every 1.3 ms.
		status_t status = snooze_etc(
			std::max(left * 1000000 / SAMPLE_RATE, (int64)500),
			B_SYSTEM_TIMEBASE, B_RELATIVE_TIMEOUT | B_CAN_INTERRUPT);
		if (status == B_INTERRUPTED)
			return status;
		locker.Lock();
		if (!driver->running)
			return B_ERROR;
	}

	driver->exchangedBuffers = buffers;
	info.playback_buffer_cycle = buffers % PLAYBACK_BUFFERS;
	info.played_frames_count = buffers * PLAYBACK_BUFFER_FRAMES;
	info.played_real_time = driver->positionTime
		- (driver->position - info.played_frames_count) * 1000000 / SAMPLE_RATE;
	locker.Unlock();

	info.record_buffer_cycle = -1;
	info.recorded_real_time = 0;
	info.recorded_frames_count = 0;

	if (user_memcpy(data, &info, sizeof(info)) != B_OK)
		return B_BAD_ADDRESS;
	return B_OK;
}


static status_t
buffer_force_stop(aiu_driver* driver)
{
	MutexLocker locker(driver->lock);
	playback_stop(driver);
	return B_OK;
}


#define cookie_type aiu_driver
#include "../generic/multi.c"


//	#pragma mark - setup


static void
unmap_hardware(aiu_driver* driver)
{
	if (driver->bufferArea >= 0)
		delete_area(driver->bufferArea);
	if (driver->acodecArea >= 0)
		delete_area(driver->acodecArea);
	if (driver->registerArea >= 0)
		delete_area(driver->registerArea);
	driver->bufferArea = driver->acodecArea = driver->registerArea = -1;
}


static status_t
create_ring(aiu_driver* driver)
{
	// The media add-on writes into the ring directly, like with hda.
	void* address;
	driver->bufferArea = create_area("meson_aiu playback", &address,
		B_ANY_KERNEL_ADDRESS, PLAYBACK_RING_SIZE, B_32_BIT_CONTIGUOUS,
		B_READ_AREA | B_WRITE_AREA);
	if (driver->bufferArea < 0)
		return driver->bufferArea;

	physical_entry entry;
	status_t status = get_memory_map(address, PLAYBACK_RING_SIZE, &entry, 1);
	if (status != B_OK)
		return status;

	// The AIU does not see the CPU caches: take what the allocation left
	// there out of them, and keep the ring uncached from here on.
	for (addr_t line = (addr_t)address;
			line < (addr_t)address + PLAYBACK_RING_SIZE; line += 64) {
		asm volatile("dc civac, %0" : : "r" (line) : "memory");
	}
	memory_full_barrier();
	status = vm_set_area_memory_type(driver->bufferArea, entry.address,
		B_WRITE_COMBINING_MEMORY);
	if (status != B_OK)
		return status;

	driver->buffer = (uint8*)address;
	driver->bufferPhysical = entry.address;
	return B_OK;
}


static status_t
map_hardware(aiu_driver* driver)
{
	device_node* parent = sDeviceManager->get_parent_node(driver->node);
	fdt_device_module_info* module;
	fdt_device* device;
	uint64 regs, regsLength;
	status_t status = sDeviceManager->get_driver(parent,
		(driver_module_info**)&module, (void**)&device);
	if (status == B_OK && !module->get_reg(device, 0, &regs, &regsLength))
		status = B_BAD_DATA;
	sDeviceManager->put_node(parent);
	if (status != B_OK)
		return status;

	driver->registerArea = map_registers(regs, regsLength, &driver->registers);
	if (driver->registerArea < 0)
		return driver->registerArea;
	driver->acodecArea = map_registers(ACODEC_BASE, ACODEC_SIZE,
		&driver->acodec);
	if (driver->acodecArea < 0)
		return driver->acodecArea;

	status = create_ring(driver);
	if (status == B_OK)
		status = enable_clocks();
	if (status == B_OK)
		status = enable_outputs(driver);
	return status;
}


static status_t
aiu_init_device(void* driverCookie, void** _deviceCookie)
{
	*_deviceCookie = driverCookie;
	return B_OK;
}


static void
aiu_uninit_device(void* deviceCookie)
{
}


/*!	The hardware is set up on the first open rather than at boot, as nothing
	needs it before.
*/
static status_t
aiu_open(void* deviceCookie, const char* path, int openMode, void** _cookie)
{
	aiu_driver* driver = (aiu_driver*)deviceCookie;
	MutexLocker locker(driver->lock);
	if (!driver->hardwareReady) {
		status_t status = map_hardware(driver);
		if (status != B_OK) {
			ERROR("hardware setup failed: %s\n", strerror(status));
			unmap_hardware(driver);
			return status;
		}
		driver->hardwareReady = true;
	}
	driver->openCount++;
	*_cookie = driver;
	return B_OK;
}


static status_t
aiu_close(void* cookie)
{
	return B_OK;
}


static status_t
aiu_free(void* cookie)
{
	aiu_driver* driver = (aiu_driver*)cookie;
	MutexLocker locker(driver->lock);
	if (--driver->openCount == 0)
		playback_stop(driver);
	return B_OK;
}


static status_t
aiu_read(void* cookie, off_t position, void* buffer, size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


static status_t
aiu_write(void* cookie, off_t position, const void* buffer, size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


static status_t
aiu_control(void* cookie, uint32 op, void* buffer, size_t length)
{
	return multi_audio_control_generic((aiu_driver*)cookie, op, buffer,
		length);
}


//	#pragma mark - driver module API


static float
aiu_supports_device(device_node* parent)
{
	const char* bus;
	const char* compatible;
	if (sDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false)
			!= B_OK || strcmp(bus, "fdt") != 0
		|| sDeviceManager->get_attr_string(parent, "fdt/compatible",
			&compatible, false) != B_OK
		|| strcmp(compatible, "amlogic,aiu-gxl") != 0) {
		return 0.0f;
	}

	fdt_device_module_info* module;
	fdt_device* device;
	if (sDeviceManager->get_driver(parent, (driver_module_info**)&module,
			(void**)&device) != B_OK) {
		return 0.0f;
	}
	int length;
	const char* status = (const char*)module->get_prop(device, "status",
		&length);
	if (status != NULL && strcmp(status, "okay") != 0
		&& strcmp(status, "ok") != 0) {
		return 0.0f;
	}
	return 0.8f;
}


static status_t
aiu_register_device(device_node* node)
{
	device_attr attrs[] = {
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE,
			{ .string = "Amlogic audio" }},
		{ NULL }
	};

	return sDeviceManager->register_node(node, AIU_DRIVER_MODULE_NAME, attrs,
		NULL, NULL);
}


static status_t
aiu_init_driver(device_node* node, void** _driverCookie)
{
	aiu_driver* driver = new(std::nothrow) aiu_driver;
	if (driver == NULL)
		return B_NO_MEMORY;
	memset(driver, 0, sizeof(*driver));
	driver->node = node;
	driver->registerArea = driver->acodecArea = driver->bufferArea = -1;
	driver->level[0] = driver->level[1] = ACODEC_MAX_LEVEL;
	mutex_init(&driver->lock, "meson_aiu");

	*_driverCookie = driver;
	return B_OK;
}


static void
aiu_uninit_driver(void* driverCookie)
{
	aiu_driver* driver = (aiu_driver*)driverCookie;
	mutex_lock(&driver->lock);
	playback_stop(driver);
	unmap_hardware(driver);
	mutex_destroy(&driver->lock);
	delete driver;
}


static status_t
aiu_register_child_devices(void* driverCookie)
{
	aiu_driver* driver = (aiu_driver*)driverCookie;
	return sDeviceManager->publish_device(driver->node, AIU_DEVICE_PATH,
		AIU_DEVICE_MODULE_NAME);
}


static driver_module_info sDriverModule = {
	{
		AIU_DRIVER_MODULE_NAME,
		0,
		NULL
	},

	aiu_supports_device,
	aiu_register_device,
	aiu_init_driver,
	aiu_uninit_driver,
	aiu_register_child_devices,
	NULL,	// rescan
	NULL,	// removed
};


static device_module_info sDeviceModule = {
	{
		AIU_DEVICE_MODULE_NAME,
		0,
		NULL
	},

	aiu_init_device,
	aiu_uninit_device,
	NULL,	// removed

	aiu_open,
	aiu_close,
	aiu_free,
	aiu_read,
	aiu_write,
	NULL,	// io
	aiu_control,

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
