/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	The render node of the Amlogic S905X's GPU, an ARM Mali-450 with one
	geometry processor (GP) and three pixel processors (PP), for Mesa's lima
	driver; see <graphics/lima/lima_haiku.h> for the interface. Scan-out is the
	display driver's business.

	This is the first step: the first open powers the GPU up and identifies it,
	the last close powers it down. No register of the GPU is touched before
	the first open, as an access without clock or power can hang the bus.

	Sources: the S905X datasheet 0.2 for clock, reset, power and addresses, and
	the MIT licensed files of Linux's lima driver for the places of the blocks
	in the GPU (lima_device.c) and the product numbers (lima_gp.c, lima_pp.c).
	The names of the GPU's own registers are only in a GPL-2.0 file there
	(lima_regs.h), which was not used: find_version() looks for the version
	registers instead.
*/


#include <new>
#include <string.h>

#include <Drivers.h>
#include <KernelExport.h>

#include <device_manager.h>
#include <kernel.h>
#include <lock.h>
#include <util/AutoLock.h>

#include <lima/lima_haiku.h>


#define MALI_DRIVER_MODULE_NAME	"drivers/gpu/meson_mali/driver_v1"
#define MALI_DEVICE_MODULE_NAME	"drivers/gpu/meson_mali/device_v1"

#define INFO(x...)	dprintf("meson_mali: " x)
#define ERROR(x...)	dprintf("meson_mali: " x)


// Registers of the SoC (S905X datasheet, chapters 16, 17 and 21). The
// addresses belong to the SoC, the compatible string stands for them.

#define MALI_BASE					0xd00c0000
#define MALI_SIZE					0x40000

#define HIU_BASE					0xc883c000
#define HIU_SIZE					0x1000
#define HHI_MALI_CLK_CNTL			(0x6c * 4)
#define		MALI_CLK_SELECT_SECOND		(1u << 31)
#define		MALI_CLK_FIRST_MASK			0xfffu
#define		MALI_CLK_FCLK_DIV4			(5u << 9)
#define		MALI_CLK_ENABLE				(1u << 8)
	// bits 6:0 are the divider - 1
#define HHI_MPLL_CNTL6				(0xa5 * 4)
#define		MPLL_CNTL6_DIV4_ENABLE		(1u << 29)

#define RESET_BASE					0xc1104000
#define RESET_SIZE					0x1000
#define RESET0_LEVEL				0x480
#define		RESET0_MALI_CAPB3			(1u << 20)
#define RESET2_LEVEL				0x488
#define		RESET2_MALI					(1u << 14)

#define AO_BASE						0xc8100000
#define AO_SIZE						0x1000
#define GEN_PWR_ISO_CNTL0			0xec
#define GEN_PWR_SLEEP_ACK0			0xf0
#define		SLEEP_ACK_MALI_SHIFT		4
	// the domains in the order of the power registers, 1 = off

// Power registers in the GPU (table II.17.4 and below it)
#define MALI_POWER_UP				0x2000
#define MALI_POWER_DOWN				0x2004

// Blocks in the GPU
#define MALI_GP						0x0000
#define MALI_GP_SIZE				0x1000
#define MALI_PP(i)					(0x8000 + (i) * 0x2000)
#define MALI_PP_SIZE				0x2000

// The upper half of a version register
#define PRODUCT_MALI450_GP			0x0d07
#define PRODUCT_MALI450_PP			0xcf07

static const uint32 kPixelProcessors = 3;
static const uint32 kPowerDomains = 3;
	// GP, PP0, and PP1 with PP2
static const bigtime_t kPowerTimeout = 10000;


struct mali_info {
	device_node*	node;
	mutex			lock;
	int32			openCount;

	area_id			gpuArea;
	addr_t			gpu;
	area_id			hiuArea;
	addr_t			hiu;
	area_id			resetArea;
	addr_t			reset;
	area_id			aoArea;
	addr_t			ao;

	uint32			gpVersion;
	uint32			ppVersion;
	uint32			ppCount;
};


static device_manager_info* sDeviceManager;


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


static area_id
map_registers(phys_addr_t base, size_t size, addr_t* _address)
{
	return map_physical_memory("meson_mali registers", base, size,
		B_ANY_KERNEL_ADDRESS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA,
		(void**)_address);
}


//	#pragma mark - power


/*!	Runs the GPU from the first clock at 500 MHz, FCLK_DIV4. That is the
	default of Beelink's Android (def_clock in its device tree), at the same
	voltage as all other clocks.
*/
static void
enable_clock(mali_info* info)
{
	uint32 dividers = read32(info->hiu + HHI_MPLL_CNTL6);
	if ((dividers & MPLL_CNTL6_DIV4_ENABLE) == 0) {
		INFO("turning FCLK_DIV4 on\n");
		write32(info->hiu + HHI_MPLL_CNTL6, dividers | MPLL_CNTL6_DIV4_ENABLE);
	}

	// change the source only while the clock is off
	uint32 clock = read32(info->hiu + HHI_MALI_CLK_CNTL)
		& ~(MALI_CLK_SELECT_SECOND | MALI_CLK_FIRST_MASK);
	write32(info->hiu + HHI_MALI_CLK_CNTL, clock);
	write32(info->hiu + HHI_MALI_CLK_CNTL, clock | MALI_CLK_FCLK_DIV4);
	write32(info->hiu + HHI_MALI_CLK_CNTL,
		clock | MALI_CLK_FCLK_DIV4 | MALI_CLK_ENABLE);

	// the clock must run before the first access to the GPU
	read32(info->hiu + HHI_MALI_CLK_CNTL);
	spin(10);
}


static void
disable_clock(mali_info* info)
{
	write32(info->hiu + HHI_MALI_CLK_CNTL,
		read32(info->hiu + HHI_MALI_CLK_CNTL) & ~MALI_CLK_ENABLE);
}


static void
release_reset(mali_info* info, uint32 offset, uint32 bit)
{
	uint32 level = read32(info->reset + offset);
	if ((level & bit) != 0)
		return;
	INFO("releasing the reset at %#" B_PRIx32 "\n", offset);
	write32(info->reset + offset, level | bit);
	read32(info->reset + offset);
	spin(10);
}


static status_t
switch_domain(mali_info* info, uint32 domain, bool on)
{
	uint32 off = 1u << (SLEEP_ACK_MALI_SHIFT + domain);
	if (((read32(info->ao + GEN_PWR_SLEEP_ACK0) & off) == 0) == on)
		return B_OK;

	write32(info->gpu + (on ? MALI_POWER_UP : MALI_POWER_DOWN), 1u << domain);
	bigtime_t timeout = system_time() + kPowerTimeout;
	while (((read32(info->ao + GEN_PWR_SLEEP_ACK0) & off) == 0) != on) {
		if (system_time() > timeout) {
			ERROR("power domain %" B_PRIu32 " does not go %s, state %#"
				B_PRIx32 "\n", domain, on ? "on" : "off",
				read32(info->ao + GEN_PWR_SLEEP_ACK0));
			return B_TIMED_OUT;
		}
		snooze(10);
	}
	return B_OK;
}


static void
power_down(mali_info* info)
{
	for (uint32 i = kPowerDomains; i-- > 0;) {
		if (switch_domain(info, i, false) != B_OK)
			break;
	}
	disable_clock(info);
}


/*!	One domain after the other, as the datasheet asks for (table II.17.4). */
static status_t
power_up(mali_info* info)
{
	INFO("powering up, clock %#" B_PRIx32 ", isolation %#" B_PRIx32
		", power state %#" B_PRIx32 "\n",
		read32(info->hiu + HHI_MALI_CLK_CNTL),
		read32(info->ao + GEN_PWR_ISO_CNTL0),
		read32(info->ao + GEN_PWR_SLEEP_ACK0));

	enable_clock(info);
	release_reset(info, RESET0_LEVEL, RESET0_MALI_CAPB3);
	release_reset(info, RESET2_LEVEL, RESET2_MALI);

	for (uint32 i = 0; i < kPowerDomains; i++) {
		status_t status = switch_domain(info, i, true);
		if (status != B_OK) {
			power_down(info);
			return status;
		}
	}
	return B_OK;
}


//	#pragma mark - identification


/*!	Returns the offset of the register in the block that holds the product
	number in its upper half, or -1.

	shortcut: reads up to 8 KB of registers, use the offsets once the box has
	reported them.
*/
static int32
find_version(mali_info* info, uint32 block, uint32 size, uint32 product)
{
	for (uint32 offset = 0; offset < size; offset += 4) {
		if (read32(info->gpu + block + offset) >> 16 == product)
			return offset;
	}
	return -1;
}


static status_t
identify(mali_info* info)
{
	int32 gpOffset = find_version(info, MALI_GP, MALI_GP_SIZE,
		PRODUCT_MALI450_GP);
	int32 ppOffset = find_version(info, MALI_PP(0), MALI_PP_SIZE,
		PRODUCT_MALI450_PP);
	if (gpOffset < 0 || ppOffset < 0) {
		ERROR("not a Mali-450: version registers at %" B_PRId32 " and %"
			B_PRId32 "\n", gpOffset, ppOffset);
		return B_DEVICE_NOT_FOUND;
	}

	info->gpVersion = read32(info->gpu + MALI_GP + gpOffset);
	info->ppVersion = read32(info->gpu + MALI_PP(0) + ppOffset);
	info->ppCount = 0;
	for (uint32 i = 0; i < kPixelProcessors; i++) {
		uint32 version = read32(info->gpu + MALI_PP(i) + ppOffset);
		if (version == info->ppVersion)
			info->ppCount++;
		else
			ERROR("PP%" B_PRIu32 " has version %#" B_PRIx32 "\n", i, version);
	}

	INFO("Mali-450, GP version %#" B_PRIx32 " (at %#" B_PRIx32 "), %" B_PRIu32
		" PPs version %#" B_PRIx32 " (at %#" B_PRIx32 ")\n", info->gpVersion,
		gpOffset, info->ppCount, info->ppVersion, ppOffset);
	return B_OK;
}


static void
unmap_hardware(mali_info* info)
{
	delete_area(info->gpuArea);
	delete_area(info->hiuArea);
	delete_area(info->resetArea);
	delete_area(info->aoArea);
	info->gpuArea = info->hiuArea = info->resetArea = info->aoArea = -1;
}


static status_t
start_gpu(mali_info* info)
{
	info->gpuArea = map_registers(MALI_BASE, MALI_SIZE, &info->gpu);
	info->hiuArea = map_registers(HIU_BASE, HIU_SIZE, &info->hiu);
	info->resetArea = map_registers(RESET_BASE, RESET_SIZE, &info->reset);
	info->aoArea = map_registers(AO_BASE, AO_SIZE, &info->ao);

	status_t status = B_NO_MEMORY;
	if (info->gpuArea >= 0 && info->hiuArea >= 0 && info->resetArea >= 0
		&& info->aoArea >= 0) {
		status = power_up(info);
	}
	if (status == B_OK) {
		status = identify(info);
		if (status != B_OK)
			power_down(info);
	}
	if (status != B_OK)
		unmap_hardware(info);
	return status;
}


//	#pragma mark - device module API


static status_t
mali_init_device(void* driverCookie, void** _deviceCookie)
{
	*_deviceCookie = driverCookie;
	return B_OK;
}


static void
mali_uninit_device(void* deviceCookie)
{
}


static status_t
mali_open(void* deviceCookie, const char* path, int openMode, void** _cookie)
{
	mali_info* info = (mali_info*)deviceCookie;
	MutexLocker locker(info->lock);
	if (info->openCount == 0) {
		status_t status = start_gpu(info);
		if (status != B_OK)
			return status;
	}
	info->openCount++;
	*_cookie = info;
	return B_OK;
}


static status_t
mali_close(void* cookie)
{
	return B_OK;
}


static status_t
mali_free(void* cookie)
{
	mali_info* info = (mali_info*)cookie;
	MutexLocker locker(info->lock);
	if (--info->openCount == 0) {
		power_down(info);
		unmap_hardware(info);
		INFO("powered down\n");
	}
	return B_OK;
}


static status_t
mali_read(void* cookie, off_t position, void* buffer, size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


static status_t
mali_write(void* cookie, off_t position, const void* buffer, size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


static status_t
get_param(mali_info* info, void* buffer, size_t length)
{
	drm_lima_get_param request;
	if (length != sizeof(request))
		return B_BAD_VALUE;
	if (!IS_USER_ADDRESS(buffer)
		|| user_memcpy(&request, buffer, sizeof(request)) != B_OK) {
		return B_BAD_ADDRESS;
	}
	if (request.pad != 0)
		return B_BAD_VALUE;

	switch (request.param) {
		case DRM_LIMA_PARAM_GPU_ID:
			request.value = DRM_LIMA_PARAM_GPU_ID_MALI450;
			break;
		case DRM_LIMA_PARAM_NUM_PP:
			request.value = info->ppCount;
			break;
		case DRM_LIMA_PARAM_GP_VERSION:
			request.value = info->gpVersion;
			break;
		case DRM_LIMA_PARAM_PP_VERSION:
			request.value = info->ppVersion;
			break;
		default:
			return B_BAD_VALUE;
	}
	return user_memcpy(buffer, &request, sizeof(request));
}


static status_t
mali_control(void* cookie, uint32 op, void* buffer, size_t length)
{
	if (op == LIMA_HAIKU_GET_PARAM)
		return get_param((mali_info*)cookie, buffer, length);
	return B_DEV_INVALID_IOCTL;
}


//	#pragma mark - driver module API


static float
mali_supports_device(device_node* parent)
{
	const char* bus;
	const char* compatible;
	if (sDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false)
			!= B_OK || strcmp(bus, "fdt") != 0
		|| sDeviceManager->get_attr_string(parent, "fdt/compatible",
			&compatible, false) != B_OK
		|| strcmp(compatible, "amlogic,meson-gxl-mali") != 0) {
		return 0.0f;
	}
	return 0.8f;
}


static status_t
mali_register_device(device_node* node)
{
	device_attr attrs[] = {
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE,
			{ .string = "Amlogic S905X Mali-450" }},
		{ NULL }
	};

	return sDeviceManager->register_node(node, MALI_DRIVER_MODULE_NAME, attrs,
		NULL, NULL);
}


static status_t
mali_init_driver(device_node* node, void** _driverCookie)
{
	mali_info* info = new(std::nothrow) mali_info;
	if (info == NULL)
		return B_NO_MEMORY;
	memset(info, 0, sizeof(*info));
	info->node = node;
	mutex_init(&info->lock, "meson_mali");

	*_driverCookie = info;
	return B_OK;
}


static void
mali_uninit_driver(void* driverCookie)
{
	mali_info* info = (mali_info*)driverCookie;
	mutex_destroy(&info->lock);
	delete info;
}


static status_t
mali_register_child_devices(void* driverCookie)
{
	mali_info* info = (mali_info*)driverCookie;
	return sDeviceManager->publish_device(info->node, "gpu/meson_mali",
		MALI_DEVICE_MODULE_NAME);
}


static driver_module_info sDriverModule = {
	{
		MALI_DRIVER_MODULE_NAME,
		0,
		NULL
	},

	mali_supports_device,
	mali_register_device,
	mali_init_driver,
	mali_uninit_driver,
	mali_register_child_devices,
	NULL,	// rescan
	NULL,	// removed
};


static device_module_info sDeviceModule = {
	{
		MALI_DEVICE_MODULE_NAME,
		0,
		NULL
	},

	mali_init_device,
	mali_uninit_device,
	NULL,	// removed

	mali_open,
	mali_close,
	mali_free,
	mali_read,
	mali_write,
	NULL,	// io
	mali_control,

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
