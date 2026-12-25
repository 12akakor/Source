/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Access to the registers of the HDMI transmitter of the Amlogic GX SoCs.
	Page numbers are those of the S905X Datasheet, revision 0.2.
*/


#include <meson_hdmitx.h>

#include <AutoDeleterOS.h>
#include <KernelExport.h>

#include <lock.h>
#include <util/AutoLock.h>


#define ERROR(x...)	dprintf("meson_hdmitx: " x)


// The address and data ports, pages 340 - 341
static const phys_addr_t kPortBase = 0xc883a000;
static const size_t kPortSize = 0x20;

// Clock controller ("HIU"), pages 60 - 77
static const phys_addr_t kClockBase = 0xc883c000;
static const size_t kClockSize = 0x400;
#define HHI_GCLK_MPEG2				(0x52 * 4)
#define		GCLK_MPEG2_HDMI_PCLK		(1u << 4)
#define HHI_HDMI_CLK_CNTL			(0x73 * 4)
#define		HDMI_CLK_SYS_ENABLE			(1u << 8)


static area_id sPortArea = -1;
static addr_t sPorts;
static mutex sLock;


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


/*!	Selects a register for the data port. The address is written and the data
	read twice, as Linux and U-Boot do on this SoC; the datasheet does not
	say why.
*/
static inline addr_t
select_register(uint32 block, uint32 reg)
{
	write32(sPorts + block, reg);
	write32(sPorts + block, reg);
	return sPorts + block + 4;
}


static uint32
read_locked(uint32 block, uint32 reg)
{
	addr_t data = select_register(block, reg);
	read32(data);
	return read32(data);
}


static uint32
hdmitx_read(uint32 block, uint32 reg)
{
	MutexLocker _(sLock);
	return read_locked(block, reg);
}


static void
hdmitx_write(uint32 block, uint32 reg, uint32 value)
{
	MutexLocker _(sLock);
	write32(select_register(block, reg), value);
}


static void
hdmitx_update(uint32 block, uint32 reg, uint32 clear, uint32 set)
{
	MutexLocker _(sLock);
	uint32 value = (read_locked(block, reg) & ~clear) | set;
	write32(select_register(block, reg), value);
}


static status_t
init_hdmitx()
{
	addr_t clocks;
	AreaDeleter clockArea(map_physical_memory("meson hdmitx clocks",
		kClockBase, kClockSize, B_ANY_KERNEL_ADDRESS, B_KERNEL_READ_AREA,
		(void**)&clocks));
	if (!clockArea.IsSet())
		return clockArea.Get();

	if ((read32(clocks + HHI_GCLK_MPEG2) & GCLK_MPEG2_HDMI_PCLK) == 0
		|| (read32(clocks + HHI_HDMI_CLK_CNTL) & HDMI_CLK_SYS_ENABLE) == 0) {
		ERROR("HDMI is not started by the firmware\n");
		return B_DEV_NOT_READY;
	}

	sPortArea = map_physical_memory("meson hdmitx ports", kPortBase,
		kPortSize, B_ANY_KERNEL_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, (void**)&sPorts);
	if (sPortArea < 0)
		return sPortArea;

	mutex_init(&sLock, "meson hdmitx");
	return B_OK;
}


static status_t
std_ops(int32 op, ...)
{
	switch (op) {
		case B_MODULE_INIT:
			return init_hdmitx();
		case B_MODULE_UNINIT:
			mutex_destroy(&sLock);
			delete_area(sPortArea);
			return B_OK;
	}
	return B_ERROR;
}


static meson_hdmitx_module_info sModule = {
	{
		MESON_HDMITX_MODULE_NAME,
		0,
		std_ops
	},
	hdmitx_read,
	hdmitx_write,
	hdmitx_update
};


module_info* modules[] = {
	(module_info*)&sModule,
	NULL
};
