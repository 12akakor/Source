/*
 * Copyright 2026, The RenkuOS authors.
 * Copyright 2026, air/OS. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * The register definitions and the programming of the controller are ported
 * from NetBSD's sys/arch/arm/amlogic/mesongx_mmc.c:
 *
 * SPDX-License-Identifier: BSD-2-Clause AND MIT
 *
 * Copyright (c) 2019 Jared McNeill <jmcneill@invisible.ca>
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

/*	The SD/MMC host controller of the Amlogic GX SoCs (S905, S905X, S905D and
	S912), "SD_EMMC" in the S905X Datasheet, revision 0.2, chapter 32. The
	SoC has three: port A for SDIO (Wi-Fi), port B for the SD card slot, and
	port C for the eMMC.

	The eMMC holds the vendor's system and its boot loader, so port C is
	read-only: is_emmc_command_allowed() lets nothing through that changes what
	is on the device or its permanent settings. No setting turns that off.

	Commands go through the descriptor registers, one at a time, and the
	controller moves the data by DMA. As in the Allwinner driver, which the
	module glue comes from, the operation's memory is copied through one
	uncached, physically contiguous buffer.

	The pins and the card power of ports B and C stay as the boot firmware set
	them up. For port A the driver sets the pins and switches the Wi-Fi chip on.
	Ports A and C are probed once, when their bus comes up, and port B also
	when the card detect pin changes. */


#include <algorithm>
#include <new>
#include <string.h>

#include <ByteOrder.h>
#include <KernelExport.h>
#include <bus/FDT.h>
#include <device_manager.h>

#include <arch/atomic.h>
#include <condition_variable.h>
#include <util/AutoLock.h>
#include <util/BitUtils.h>
#include <vm/vm.h>

#include "IOSchedulerSimple.h"
#include "mmc.h"

extern "C" {
#include <libfdt_env.h>
#include <fdt.h>
#include <libfdt.h>
};


//#define TRACE_MESON_GX_MMC
#ifdef TRACE_MESON_GX_MMC
#	define TRACE(x...) dprintf("meson_gx_mmc: " x)
#else
#	define TRACE(x...) ;
#endif
#define INFO(x...)	dprintf("meson_gx_mmc: " x)
#define ERROR(x...)	dprintf("meson_gx_mmc: " x)


#define MESON_GX_MMC_DRIVER_MODULE_NAME	"busses/mmc/meson_gx_mmc/driver_v1"
#define MESON_GX_MMC_BUS_MODULE_NAME	"busses/mmc/meson_gx_mmc/device/v1"


// controller registers, S905X Datasheet 32.7
#define SD_EMMC_CLOCK			0x00
#define CLOCK_IRQ_SDIO_SLEEP	(1u << 25)	// sees DAT1 with the clock off
#define CLOCK_ALWAYS_ON			(1u << 24)
#define CLOCK_CO_PHASE_180		(2u << 8)
#define CLOCK_SOURCE_XTAL		(0u << 6)
#define CLOCK_SOURCE_FCLK_DIV2	(1u << 6)
#define SD_EMMC_DELAY			0x04
#define SD_EMMC_ADJUST			0x08
#define SD_EMMC_START			0x40
#define SD_EMMC_CFG				0x44
#define CFG_ERROR_ABORT			(1u << 27)
#define CFG_AUTO_CLOCK			(1u << 23)
#define CFG_STOP_CLOCK			(1u << 22)
#define CFG_RC_CC(log2)			((uint32)(log2) << 12)
#define CFG_RESPONSE_TIMEOUT(log2)	((uint32)(log2) << 8)
#define CFG_BLOCK_LENGTH(log2)	((uint32)(log2) << 4)
#define CFG_BLOCK_LENGTH_MASK	(0xfu << 4)
#define CFG_BUS_WIDTH_MASK		0x3u
#define SD_EMMC_STATUS			0x48
#define STATUS_CORE_BUSY		(1u << 31)
#define SD_EMMC_IRQ_ENABLE		0x4c
#define SD_EMMC_CMD_CFG			0x50
#define SD_EMMC_CMD_ARG			0x54	// writing it starts the command
#define SD_EMMC_CMD_DAT			0x58
#define SD_EMMC_CMD_RSP			0x5c	// bits 31:0, the others follow

// interrupt bits, in the status and the interrupt enable register
#define INT_CARD				(1u << 15)	// SDIO: the card pulls DAT1 low
#define INT_END_OF_CHAIN		(1u << 13)
#define INT_DESC_TIMEOUT		(1u << 12)
#define INT_RESPONSE_TIMEOUT	(1u << 11)
#define INT_RESPONSE_CRC		(1u << 10)
#define INT_DESC_ERROR			(1u << 9)
#define INT_TX_CRC				(1u << 8)
#define INT_RX_CRC				0xffu
#define INT_TIMEOUTS			(INT_DESC_TIMEOUT | INT_RESPONSE_TIMEOUT)
#define INT_ERRORS				(INT_TIMEOUTS | INT_RESPONSE_CRC \
									| INT_DESC_ERROR | INT_TX_CRC | INT_RX_CRC)
#define INT_WANTED				(INT_END_OF_CHAIN | INT_ERRORS)
#define INT_ALL					0xffffu

// command configuration, S905X Datasheet table 32.5
#define CMD_OWNER				(1u << 31)
#define CMD_INDEX(command)		((uint32)(command) << 24)
#define CMD_RESPONSE_IN_REG		(1u << 22)
#define CMD_LONG_RESPONSE		(1u << 21)
#define CMD_NO_RESPONSE_CRC		(1u << 20)
#define CMD_WRITE				(1u << 19)
#define CMD_DATA				(1u << 18)
#define CMD_NO_RESPONSE			(1u << 16)
#define CMD_TIMEOUT(log2)		((uint32)(log2) << 12)		// 2^n ms
#define CMD_END_OF_CHAIN		(1u << 11)
#define CMD_CHECK_BUSY			(1u << 10)
#define CMD_BLOCK_MODE			(1u << 9)

#define RESPONSE_NONE	CMD_NO_RESPONSE
#define RESPONSE_R1		CMD_RESPONSE_IN_REG
#define RESPONSE_R1B	(RESPONSE_R1 | CMD_CHECK_BUSY)
#define RESPONSE_R2		(CMD_RESPONSE_IN_REG | CMD_LONG_RESPONSE)
#define RESPONSE_R3		(CMD_RESPONSE_IN_REG | CMD_NO_RESPONSE_CRC)
#define RESPONSE_R4		RESPONSE_R3
#define RESPONSE_R5		RESPONSE_R1
#define RESPONSE_R6		RESPONSE_R1
#define RESPONSE_R7		RESPONSE_R1

// The clock controller ("HIU"), S905X Datasheet pages 62, 75 and 76. The clock
// of port C is in HHI_NAND_CLK_CNTL, which the datasheet does not say: that is
// from NetBSD's mesongxbb_clkc.c.
#define HIU_BASE				0xc883c000
#define HIU_SIZE				0x1000
#define HHI_GCLK_MPEG0			(0x50 * 4)
#define GCLK_MPEG0_SD_EMMC_A	(1u << 24)
#define GCLK_MPEG0_SD_EMMC_B	(1u << 25)
#define GCLK_MPEG0_SD_EMMC_C	(1u << 26)
#define HHI_NAND_CLK_CNTL		(0x97 * 4)
#define SD_EMMC_C_CLK_SHIFT		0
#define HHI_SD_EMMC_CLK_CNTL	(0x99 * 4)
#define SD_EMMC_A_CLK_SHIFT		0
#define SD_EMMC_B_CLK_SHIFT		16
#define SD_EMMC_CLK_MASK		0xfffu
#define SD_EMMC_CLK_ENABLE		(1u << 7)	// source 0, crystal; divide by 1

#define HHI_MPLL_CNTL6			(0xa5 * 4)		// S905X Datasheet page 77
#define MPLL_FCLK_DIV4_ENABLE	(1u << 29)

// Pins of bank GPIOX, S905X Datasheet pages 90, 91, 95 and 96
#define PERIPHS_BASE			0xc8834000
#define PERIPHS_SIZE			0x1000
#define GPIOX_OUTPUT_DISABLE	0x460
#define GPIOX_OUTPUT			0x464
#define PERIPHS_PIN_MUX_5		0x4c4
#define PIN_MUX_5_SDIO			(0x3fu << 26)	// GPIOX_0 to GPIOX_5
#define PIN_MUX_5_PWM_A			(1u << 25)		// GPIOX_6
#define PIN_MUX_5_PWM_E			(1u << 15)		// GPIOX_16
#define GPIOX_PULL_UP			0x4f8
#define GPIOX_PULL_ENABLE		0x530
#define GPIOX_SDIO_CLK			(1u << 4)
#define GPIOX_SDIO_CMD_DATA		0x2fu
#define GPIOX_WIFI_ENABLE		(1u << 6)

// Pins of bank CARD, S905X Datasheet pages 95 and 96
#define CARD_OUTPUT_DISABLE		0x448
#define CARD_INPUT				0x450
#define CARD_PULL_UP			0x4f0
#define CARD_PULL_ENABLE		0x528
#define CARD_DETECT				(1u << 26)		// CARD_6, low: there is a card

// PWM channel E, S905X Datasheet pages 59 and 518
#define PWM_EF_BASE				0xc1108000
#define PWM_EF_SIZE				0x1000
#define PWM_PWM_E				(0x21b0 * 4 - 0x8000)	// clocks high, low
#define PWM_MISC_REG_EF			(0x21b2 * 4 - 0x8000)
#define PWM_E_TWO_TIMERS		(1u << 25)
#define PWM_E_CLK_MASK			(0xffu << 8 | 3u << 4)
#define PWM_E_CLK_ENABLE		(1u << 15)
#define PWM_E_CLK_FCLK_DIV4		(2u << 4)		// 500 MHz, divide by 1
#define PWM_E_ENABLE			(1u << 0)

static const phys_addr_t kPortABase = 0xd0070000;
static const phys_addr_t kPortBBase = 0xd0072000;
static const phys_addr_t kPortCBase = 0xd0074000;

// GPIOX_6 and CARD_6 in the device tree,
// include/dt-bindings/gpio/meson-gxl-gpio.h
static const uint32 kWifiEnablePin = 85;
static const uint32 kCardDetectPin = 48;

static const int kCardDetectInterval = 5;	// in tenths of a second

static const uint32 kCrystalRate = 24000000;
static const uint32 kFclkDiv2Rate = 1000000000;

// shortcut: 40 MHz at most, where U-Boot stops as well, instead of the 50 MHz
// of a high speed card. More needs the sampling point to be tuned.
static const uint32 kMaxClockRate = 40000000;

static const size_t kBufferSize = 128 * 1024;
static const uint32 kBlockSize = 512;
	// a command moves at most 511 blocks

// Error bits of an R1 card status
static const uint32 kR1ErrorMask = 0xfff9a080;
static const uint32 kR1OutOfRange = 1u << 31;
// Error bits of an R5 response, SDIO Simplified Specification 3.00, 5.2
static const uint32 kR5ErrorMask = 0xcb00;


device_manager_info* gDeviceManager;

extern void* gFDT;

// for the registers that the ports share
static mutex sSharedRegistersLock
	= MUTEX_INITIALIZER("meson_gx_mmc shared registers");


struct meson_gx_mmc_device {
	device_node*	node;
	uint64			registers;
	uint64			registersSize;
	uint32			interrupt;
	uint32			maxFrequency;	// Hz
	bool			hasCardDetect;

	bool			IsWifiPort() const { return registers == kPortABase; }
	bool			IsEmmcPort() const { return registers == kPortCBase; }
	const char*		Name() const
						{ return IsWifiPort() ? "Wi-Fi SDIO port"
							: IsEmmcPort() ? "eMMC (read-only)"
							: "SD card slot"; }
};


class MesonGxMmcBus {
public:
								MesonGxMmcBus(const meson_gx_mmc_device& device);
								~MesonGxMmcBus();

			status_t			InitCheck() const { return fStatus; }

			status_t			SetClock(uint32 kilohertz);
			status_t			ExecuteCommand(uint8 command, uint32 argument,
									uint32* response);
			status_t			DoIO(uint8 command, IOOperation* operation,
									bool offsetAsSectors);
			void				SetScanSemaphore(sem_id semaphore);
			void				SetBusWidth(int width);
			void				SetCardType(card_type type)
									{ fCardType = type; }
			status_t			ReadData(uint8 command, uint32 argument,
									void* buffer, size_t length);
			status_t			SetTiming(int timing, uint32 flags);
			status_t			TransferIO(uint32 argument, bool isWrite,
									void* buffer, uint32 blockCount,
									uint32 blockSize);
			void				SetCardInterrupt(void (*handler)(void*),
									void* cookie);
			status_t			PowerCycle();
			void				Terminate();

			int32				HandleInterrupt();
			void				CheckCardDetect();

private:
			uint32				_Read(uint32 reg)
									{ return *(volatile uint32*)(fRegisters + reg); }
			void				_Write(uint32 reg, uint32 value)
									{ *(volatile uint32*)(fRegisters + reg) = value; }

			status_t			_EnableClocks();
			status_t			_PowerOnWifi();
			status_t			_InitCardDetect();
			bool				_IsCardDetected()
									{ return (fPins[CARD_INPUT / 4]
										& CARD_DETECT) == 0; }
			status_t			_AllocateBuffer();
			void				_Stop();
			status_t			_Wait(bigtime_t timeout);
			status_t			_SendCommand(uint8 command, uint32 argument,
									uint32 flags, uint32* response,
									size_t blockCount = 0,
									size_t blockSize = kBlockSize);
			status_t			_CopyVecs(bool toBuffer,
									const generic_io_vec* vecs, size_t count,
									size_t& index, generic_size_t& vecOffset,
									size_t size);

private:
			meson_gx_mmc_device	fDevice;
			area_id				fRegisterArea;
			volatile uint8*		fRegisters;
			status_t			fStatus;
			bool				fInterruptInstalled;
			uint32				fClock;			// Hz
			int32				fEvents;
			ConditionVariable	fEventCondition;
			card_type			fCardType;
			area_id				fBufferArea;
			uint8*				fBuffer;
			phys_addr_t			fBufferAddress;
			spinlock			fCardInterruptLock;
			void				(*fCardInterruptHandler)(void*);
			void*				fCardInterruptCookie;
			area_id				fPinArea;
			volatile uint32*	fPins;
			sem_id				fScanSemaphore;
			bool				fCardDetected;		// last reading
			bool				fCardReported;		// what the bus knows
};


static int32
meson_gx_mmc_interrupt(void* data)
{
	return ((MesonGxMmcBus*)data)->HandleInterrupt();
}


static void
meson_gx_mmc_check_card_detect(void* data, int /*iteration*/)
{
	((MesonGxMmcBus*)data)->CheckCardDetect();
}


MesonGxMmcBus::MesonGxMmcBus(const meson_gx_mmc_device& device)
	:
	fDevice(device),
	fRegisterArea(-1),
	fRegisters(NULL),
	fStatus(B_NO_INIT),
	fInterruptInstalled(false),
	fClock(0),
	fEvents(0),
	fCardType(CARD_TYPE_UNKNOWN),
	fBufferArea(-1),
	fBuffer(NULL),
	fBufferAddress(0),
	fCardInterruptLock(B_SPINLOCK_INITIALIZER),
	fCardInterruptHandler(NULL),
	fCardInterruptCookie(NULL),
	fPinArea(-1),
	fPins(NULL),
	fScanSemaphore(-1),
	fCardDetected(false),
	fCardReported(false)
{
	fEventCondition.Init(this, "meson_gx_mmc events");

	// The clocks first: a block without its bus clock may hang the CPU.
	fStatus = _EnableClocks();
	if (fStatus != B_OK)
		return;

	fRegisterArea = map_physical_memory("meson_gx_mmc registers",
		fDevice.registers, fDevice.registersSize, B_ANY_KERNEL_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, (void**)&fRegisters);
	if (fRegisterArea < 0) {
		fStatus = fRegisterArea;
		return;
	}

	fStatus = _AllocateBuffer();
	if (fStatus != B_OK)
		return;

	_Write(SD_EMMC_IRQ_ENABLE, 0);
	_Stop();
	_Write(SD_EMMC_DELAY, 0);
	_Write(SD_EMMC_ADJUST, 0);
	// 16 clock cycles between commands and 256 to wait for a response (a
	// card starts it within 64, SD Physical Layer Specification 4.12)
	// The Wi-Fi chip works on its own between commands, which may need the
	// card clock: only stop that for memory cards.
	_Write(SD_EMMC_CFG, CFG_ERROR_ABORT
		| (fDevice.IsWifiPort() ? 0 : CFG_AUTO_CLOCK)
		| CFG_RC_CC(4) | CFG_RESPONSE_TIMEOUT(8) | CFG_BLOCK_LENGTH(9));

	fStatus = install_io_interrupt_handler(fDevice.interrupt,
		meson_gx_mmc_interrupt, this, 0);
	if (fStatus != B_OK) {
		ERROR("cannot install the handler for interrupt %" B_PRIu32 "\n",
			fDevice.interrupt);
		return;
	}
	fInterruptInstalled = true;
	_Write(SD_EMMC_IRQ_ENABLE, INT_WANTED);

	fStatus = SetClock(400);
	if (fStatus == B_OK && fDevice.IsWifiPort())
		fStatus = _PowerOnWifi();
	if (fStatus != B_OK)
		return;

	INFO("%s at %#" B_PRIx64 ", interrupt %" B_PRIu32 ", up to %" B_PRIu32
		" Hz\n", fDevice.Name(), fDevice.registers, fDevice.interrupt,
		fDevice.maxFrequency);
}


MesonGxMmcBus::~MesonGxMmcBus()
{
	if (fScanSemaphore >= 0)
		unregister_kernel_daemon(meson_gx_mmc_check_card_detect, this);
	if (fPinArea >= 0)
		delete_area(fPinArea);
	if (fInterruptInstalled) {
		_Write(SD_EMMC_IRQ_ENABLE, 0);
		remove_io_interrupt_handler(fDevice.interrupt, meson_gx_mmc_interrupt,
			this);
	}
	// the controller must not write to the buffer once that is gone
	if (fRegisters != NULL)
		_Stop();
	if (fBufferArea >= 0)
		delete_area(fBufferArea);
	if (fRegisterArea >= 0)
		delete_area(fRegisterArea);
}


/*!	Turns on the bus clock of the port and its crystal clock input, and for
	port A the clock that _PowerOnWifi() makes the 32.768 kHz from. The other
	input, FCLK_DIV2, always runs: the firmware needs it for other blocks.

	shortcut: the lock only covers this driver, which needs a clock driver once
	a second driver changes the same registers.
*/
status_t
MesonGxMmcBus::_EnableClocks()
{
	volatile uint32* hiu;
	area_id area = map_physical_memory("meson_gx_mmc clock controller",
		HIU_BASE, HIU_SIZE, B_ANY_KERNEL_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, (void**)&hiu);
	if (area < 0)
		return area;

	uint32 gateBit = GCLK_MPEG0_SD_EMMC_B;
	uint32 clockRegister = HHI_SD_EMMC_CLK_CNTL;
	uint32 shift = SD_EMMC_B_CLK_SHIFT;
	if (fDevice.IsWifiPort()) {
		gateBit = GCLK_MPEG0_SD_EMMC_A;
		shift = SD_EMMC_A_CLK_SHIFT;
	} else if (fDevice.IsEmmcPort()) {
		gateBit = GCLK_MPEG0_SD_EMMC_C;
		clockRegister = HHI_NAND_CLK_CNTL;
		shift = SD_EMMC_C_CLK_SHIFT;
	}

	MutexLocker locker(sSharedRegistersLock);
	volatile uint32& gate = hiu[HHI_GCLK_MPEG0 / 4];
	volatile uint32& clock = hiu[clockRegister / 4];
	TRACE("firmware gate %#" B_PRIx32 ", clock %#" B_PRIx32 "\n", gate, clock);
	gate = gate | gateBit;
	clock = (clock & ~(SD_EMMC_CLK_MASK << shift))
		| (SD_EMMC_CLK_ENABLE << shift);
	if (fDevice.IsWifiPort()) {
		volatile uint32& pll = hiu[HHI_MPLL_CNTL6 / 4];
		pll = pll | MPLL_FCLK_DIV4_ENABLE;
	}
	memory_full_barrier();
	locker.Unlock();
	delete_area(area);
	return B_OK;
}


/*!	Connects the pins of port A, gives the Wi-Fi chip its 32.768 kHz clock and
	takes it out of reset: the "mmc-pwrseq-simple" node of the P212 reference
	board, meson_gx_mmc_supports_device() has checked that it is that one.

	shortcut: the pins and the PWM are written directly, which needs GPIO and
	PWM drivers once a second driver changes the same registers.
*/
status_t
MesonGxMmcBus::_PowerOnWifi()
{
	volatile uint32* periphs;
	area_id periphsArea = map_physical_memory("meson_gx_mmc pins",
		PERIPHS_BASE, PERIPHS_SIZE, B_ANY_KERNEL_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, (void**)&periphs);
	if (periphsArea < 0)
		return periphsArea;

	volatile uint32* pwm;
	area_id pwmArea = map_physical_memory("meson_gx_mmc PWM", PWM_EF_BASE,
		PWM_EF_SIZE, B_ANY_KERNEL_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, (void**)&pwm);
	if (pwmArea < 0) {
		delete_area(periphsArea);
		return pwmArea;
	}

	volatile uint32& outputDisable = periphs[GPIOX_OUTPUT_DISABLE / 4];
	volatile uint32& output = periphs[GPIOX_OUTPUT / 4];
	volatile uint32& pinMux = periphs[PERIPHS_PIN_MUX_5 / 4];
	volatile uint32& pullUp = periphs[GPIOX_PULL_UP / 4];
	volatile uint32& pullEnable = periphs[GPIOX_PULL_ENABLE / 4];
	volatile uint32& pwmControl = pwm[PWM_MISC_REG_EF / 4];

	MutexLocker locker(sSharedRegistersLock);

	// off; the level before the direction, so that the pin does not glitch
	output = output & ~GPIOX_WIFI_ENABLE;
	outputDisable = outputDisable & ~GPIOX_WIFI_ENABLE;
	pullUp = pullUp | GPIOX_SDIO_CMD_DATA;
	pullEnable = (pullEnable & ~GPIOX_SDIO_CLK) | GPIOX_SDIO_CMD_DATA;

	pwm[PWM_PWM_E / 4] = (7630 << 16) | 7629;
		// 500 MHz / 15259 = 32.768 kHz
	pwmControl = (pwmControl & ~(PWM_E_CLK_MASK | PWM_E_TWO_TIMERS))
		| PWM_E_CLK_FCLK_DIV4 | PWM_E_CLK_ENABLE | PWM_E_ENABLE;
	pinMux = (pinMux & ~PIN_MUX_5_PWM_A) | PIN_MUX_5_SDIO | PIN_MUX_5_PWM_E;
	memory_full_barrier();

	// The chip has no public data on these times: they are guesses on the
	// safe side, Linux waits 10 ms after switching it on.
	snooze(20000);
	output = output | GPIOX_WIFI_ENABLE;
	memory_full_barrier();
	locker.Unlock();
	snooze(50000);

	delete_area(pwmArea);
	delete_area(periphsArea);
	return B_OK;
}


status_t
MesonGxMmcBus::_AllocateBuffer()
{
	void* address;
	fBufferArea = create_area("meson_gx_mmc DMA buffer", &address,
		B_ANY_KERNEL_ADDRESS, kBufferSize, B_CONTIGUOUS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
	if (fBufferArea < 0)
		return fBufferArea;

	physical_entry entry;
	status_t status = get_memory_map(address, kBufferSize, &entry, 1);
	if (status != B_OK)
		return status;
	if (entry.size < kBufferSize || entry.address + kBufferSize > (1ull << 32)) {
		// the controller takes 32 bit addresses
		return B_BAD_DATA;
	}

	// The controller reads and writes the memory behind the CPU's back:
	// take what the allocation left in the cache out of it, and keep the
	// buffer out of the cache from here on.
	for (addr_t line = (addr_t)address; line < (addr_t)address + kBufferSize;
			line += 64) {
		asm volatile("dc civac, %0" : : "r" (line) : "memory");
	}
	memory_full_barrier();

	status = vm_set_area_memory_type(fBufferArea, entry.address,
		B_WRITE_COMBINING_MEMORY);
	if (status != B_OK)
		return status;

	fBuffer = (uint8*)address;
	fBufferAddress = entry.address;
	return B_OK;
}


/*!	Stops what the controller is doing, and forgets what it signalled, but for
	a card interrupt that somebody waits for.
*/
void
MesonGxMmcBus::_Stop()
{
	uint32 events = fCardInterruptHandler == NULL
		? INT_ALL : INT_ALL & ~INT_CARD;
	_Write(SD_EMMC_START, 0);
	_Write(SD_EMMC_STATUS, events);

	bigtime_t deadline = system_time() + 100000;
	while ((_Read(SD_EMMC_STATUS) & STATUS_CORE_BUSY) != 0) {
		if (system_time() > deadline) {
			ERROR("the controller does not stop, status %#" B_PRIx32 "\n",
				_Read(SD_EMMC_STATUS));
			break;
		}
		snooze(50);
		_Write(SD_EMMC_STATUS, events);
	}
	atomic_set(&fEvents, 0);
}


status_t
MesonGxMmcBus::SetClock(uint32 kilohertz)
{
	uint32 hertz = (uint32)std::min((uint64)kilohertz * 1000,
		(uint64)std::min(fDevice.maxFrequency, kMaxClockRate));
	if (hertz == 0)
		return B_BAD_VALUE;

	// the divider goes up to 63: 15.9 MHz is the least FCLK_DIV2 can make
	uint32 source = CLOCK_SOURCE_XTAL;
	uint32 sourceRate = kCrystalRate;
	if (hertz > 16000000) {
		source = CLOCK_SOURCE_FCLK_DIV2;
		sourceRate = kFclkDiv2Rate;
	}
	uint32 divider = (sourceRate + hertz - 1) / hertz;
	if (divider > 63)
		return B_BAD_VALUE;

	uint32 config = _Read(SD_EMMC_CFG);
	_Write(SD_EMMC_CFG, config | CFG_STOP_CLOCK);
	// The phases NetBSD uses: core clock 180 degrees, the others 0. The
	// datasheet recommends 180 for the transmit clock as well.
	_Write(SD_EMMC_CLOCK, CLOCK_CO_PHASE_180 | source | divider
		| (fDevice.IsWifiPort() ? CLOCK_IRQ_SDIO_SLEEP | CLOCK_ALWAYS_ON : 0));
	_Write(SD_EMMC_CFG, config & ~CFG_STOP_CLOCK);
	fClock = sourceRate / divider;

	TRACE("clock: %" B_PRIu32 " kHz asked for, %" B_PRIu32 " Hz set\n",
		kilohertz, fClock);
	return B_OK;
}


/*!	Waits until the controller is done with a command. */
status_t
MesonGxMmcBus::_Wait(bigtime_t timeout)
{
	bigtime_t deadline = system_time() + timeout;

	while (true) {
		ConditionVariableEntry entry;
		fEventCondition.Add(&entry);

		uint32 events = atomic_get(&fEvents);
		if ((events & (INT_END_OF_CHAIN | INT_ERRORS)) != 0) {
			if ((events & INT_TIMEOUTS) != 0)
				return B_TIMED_OUT;
			return (events & INT_ERRORS) != 0 ? B_IO_ERROR : B_OK;
		}

		status_t status = entry.Wait(B_ABSOLUTE_TIMEOUT, deadline);
		if (status != B_OK && status != B_INTERRUPTED) {
			ERROR("no interrupt, status %#" B_PRIx32 "\n",
				_Read(SD_EMMC_STATUS));
			return status;
		}
	}
}


/*!	Whether a command may go to the eMMC: only those that identify it, read
	from it, or change its bus width and timing, which it forgets when it is
	reset. Any other command is refused, known to this driver or not, so that
	nothing is written, erased, locked or programmed (JEDEC 84-B51, 6.10.4).
*/
static constexpr bool
is_emmc_command_allowed(uint8 command, uint32 argument, uint32 flags)
{
	if ((flags & CMD_WRITE) != 0)
		return false;

	switch (command) {
		case MMC_SEND_EXT_CSD:
		case SD_READ_MULTIPLE_BLOCKS:
			return (flags & CMD_DATA) != 0;

		case GO_IDLE_STATE:
			// other arguments start the boot mode
			return argument == 0;

		case MMC_SWITCH:
			// "write byte" to BUS_WIDTH [183] or HS_TIMING [185], values 0
			// to 15
			argument &= ~0xf00u;
			return (flags & CMD_DATA) == 0
				&& (argument == 0x03b70000 || argument == 0x03b90000);

		case MMC_SEND_OP_COND:
		case ALL_SEND_CID:
		case MMC_SET_RELATIVE_ADDR:
		case SELECT_DESELECT_CARD:
		case SEND_CSD:
		case SD_STOP_TRANSMISSION:
		case SEND_STATUS:
			return (flags & CMD_DATA) == 0;

		default:
			return false;
	}
}

static_assert(is_emmc_command_allowed(SD_READ_MULTIPLE_BLOCKS, 0, CMD_DATA)
	&& !is_emmc_command_allowed(SD_WRITE_MULTIPLE_BLOCKS, 0,
		CMD_DATA | CMD_WRITE)
	&& !is_emmc_command_allowed(SD_ERASE, 0, RESPONSE_R1B),
	"the eMMC can be read, but not written or erased");
static_assert(is_emmc_command_allowed(MMC_SWITCH, 0x03b70200, RESPONSE_R1B)
	&& !is_emmc_command_allowed(MMC_SWITCH, 0x03b34800, RESPONSE_R1B)
	&& !is_emmc_command_allowed(MMC_SWITCH, 0x03200100, RESPONSE_R1B),
	"the bus width can be set, but not PARTITION_CONFIG or FLUSH_CACHE");


/*!	Sends a command, and moves \a blockCount blocks between the card and the
	buffer if it has a data phase (CMD_DATA in \a flags). \a blockSize must be
	a power of two, unless it is a single block of at most 512 bytes.
*/
status_t
MesonGxMmcBus::_SendCommand(uint8 command, uint32 argument, uint32 flags,
	uint32* response, size_t blockCount, size_t blockSize)
{
	// every command to the device goes through here
	if (fDevice.IsEmmcPort()
		&& !is_emmc_command_allowed(command, argument, flags)) {
		// the bus manager looks for SD and SDIO cards first, which is normal
		if (is_mmc_card_type(fCardType)) {
			ERROR("the eMMC is read-only: refused command %u (%#" B_PRIx32
				")\n", command, argument);
		}
		return B_READ_ONLY_DEVICE;
	}

	uint32 address = 0;
	if ((flags & CMD_DATA) != 0) {
		if ((blockSize & (blockSize - 1)) == 0) {
			_Write(SD_EMMC_CFG, (_Read(SD_EMMC_CFG) & ~CFG_BLOCK_LENGTH_MASK)
				| CFG_BLOCK_LENGTH(log2(blockSize)));
			flags |= CMD_BLOCK_MODE | (uint32)blockCount;
		} else {
			// without CMD_BLOCK_MODE the length is in bytes
			flags |= (uint32)blockSize;
		}
		address = (uint32)fBufferAddress;
	}

	// an erase may take long, everything else is done within 4 seconds
	uint32 timeout = command == SD_ERASE ? 15 : 12;

	atomic_set(&fEvents, 0);
	_Write(SD_EMMC_CMD_CFG, CMD_OWNER | CMD_END_OF_CHAIN | CMD_TIMEOUT(timeout)
		| CMD_INDEX(command) | flags);
	_Write(SD_EMMC_CMD_DAT, address);
	_Write(SD_EMMC_CMD_RSP, 0);
		// with CMD_RESPONSE_IN_REG: no interrupts for response status bits
	memory_full_barrier();
	_Write(SD_EMMC_CMD_ARG, argument);

	status_t status = _Wait((1000LL << timeout) + 1000000);
	if (status != B_OK) {
		// Cards that do not know a command do not answer; the bus manager
		// probes that way, so it is not worth a line in the log.
		TRACE("command %u (%#" B_PRIx32 ") failed: %s, events %#" B_PRIx32
			"\n", command, argument, strerror(status),
			(uint32)atomic_get(&fEvents));
		_Stop();
		return status;
	}

	if (response != NULL && (flags & CMD_NO_RESPONSE) == 0) {
		if ((flags & CMD_LONG_RESPONSE) != 0) {
			// The registers have bits 127..0 of an R2 reply, CRC included;
			// the MMC stack wants bits 127..8, lowest word first.
			uint32 words[5] = {};
			for (int i = 0; i < 4; i++)
				words[i] = _Read(SD_EMMC_CMD_RSP + 4 * i);
			for (int i = 0; i < 4; i++)
				response[i] = (words[i] >> 8) | (words[i + 1] << 24);
		} else
			response[0] = _Read(SD_EMMC_CMD_RSP);
	}

	return B_OK;
}


status_t
MesonGxMmcBus::ExecuteCommand(uint8 command, uint32 argument, uint32* response)
{
	if (fStatus != B_OK)
		return fStatus;

	uint32 flags;
	switch (command) {
		case GO_IDLE_STATE:
			flags = RESPONSE_NONE;
			break;

		case SDIO_IO_SEND_OP_COND:
			flags = RESPONSE_R4;
			break;

		case SDIO_IO_RW_DIRECT:
			flags = RESPONSE_R5;
			break;

		case SD_APP_CMD:
		case SEND_STATUS:
		case SET_BLOCK_COUNT:
		case SD_ERASE_WR_BLK_START:
		case SD_ERASE_WR_BLK_END:
			flags = RESPONSE_R1;
			break;

		case SD_SET_BUS_WIDTH:
			// also MMC_SWITCH, which has R1b
			flags = is_mmc_card_type(fCardType) ? RESPONSE_R1B : RESPONSE_R1;
			break;

		case SELECT_DESELECT_CARD:
			flags = argument == 0 ? RESPONSE_NONE : RESPONSE_R1B;
			break;

		case SD_ERASE:
		case SD_STOP_TRANSMISSION:
			flags = RESPONSE_R1B;
			break;

		case ALL_SEND_CID:
		case SEND_CSD:
			flags = RESPONSE_R2;
			break;

		case MMC_SEND_OP_COND:
		case SD_SEND_OP_COND:
			flags = RESPONSE_R3;
			break;

		case SD_SEND_RELATIVE_ADDR:
			flags = is_mmc_card_type(fCardType) ? RESPONSE_R1 : RESPONSE_R6;
			break;

		case SD_SEND_IF_COND:
			if (is_mmc_card_type(fCardType))
				return B_NOT_ALLOWED;
					// MMC_SEND_EXT_CSD has a data phase: read_data()
			flags = RESPONSE_R7;
			break;

		default:
			ERROR("unknown command %u\n", command);
			return B_BAD_DATA;
	}

	if (response == NULL && flags != RESPONSE_NONE)
		return B_BAD_VALUE;

	return _SendCommand(command, argument, flags, response);
}


status_t
MesonGxMmcBus::DoIO(uint8 command, IOOperation* operation, bool offsetAsSectors)
{
	if (fStatus != B_OK)
		return fStatus;

	bool isWrite = operation->IsWrite();
	if (command != (isWrite ? SD_WRITE_MULTIPLE_BLOCKS : SD_READ_MULTIPLE_BLOCKS))
		return B_BAD_VALUE;

	uint64 offset = operation->Offset();
	generic_size_t length = operation->Length();
	if (offset % kBlockSize != 0 || length % kBlockSize != 0)
		return B_BAD_VALUE;

	const generic_io_vec* vecs = operation->Vecs();
	size_t count = operation->VecCount();
	uint64 unit = offsetAsSectors ? kBlockSize : 1;
	size_t vecIndex = 0;
	generic_size_t vecOffset = 0;

	while (length != 0) {
		size_t size = std::min(length, (generic_size_t)kBufferSize);

		if (isWrite) {
			status_t status = _CopyVecs(true, vecs, count, vecIndex,
				vecOffset, size);
			if (status != B_OK)
				return status;
		}

		uint32 response = 0;
		status_t status = _SendCommand(command, offset / unit,
			RESPONSE_R1 | CMD_DATA | (isWrite ? CMD_WRITE : 0), &response,
			size / kBlockSize);
		if (status == B_READ_ONLY_DEVICE) {
			// refused, so there is no transfer to stop
			return status;
		}
		if (status == B_OK && (response & kR1ErrorMask) != 0)
			status = B_IO_ERROR;

		// The card goes on until it is told to stop, also after an error.
		// Only then does it report what went wrong while writing. A read up
		// to the end of the card may report "out of range" here, which means
		// nothing (SD Physical Layer Specification 4.3.3).
		uint32 stopResponse = 0;
		status_t stopStatus = _SendCommand(SD_STOP_TRANSMISSION, 0,
			RESPONSE_R1B, &stopResponse);
		if (!isWrite)
			stopResponse &= ~kR1OutOfRange;
		if (stopStatus == B_OK && (stopResponse & kR1ErrorMask) != 0)
			stopStatus = B_IO_ERROR;
		if (status == B_OK)
			status = stopStatus;

		if (status != B_OK) {
			ERROR("%s of %" B_PRIuSIZE " bytes at %" B_PRIu64 " failed: "
				"%s, response %#" B_PRIx32 ", at the stop %#" B_PRIx32 "\n",
				isWrite ? "write" : "read", size, offset, strerror(status),
				response, stopResponse);
			return status;
		}

		if (!isWrite) {
			memory_full_barrier();
			status = _CopyVecs(false, vecs, count, vecIndex, vecOffset,
				size);
			if (status != B_OK)
				return status;
		}

		offset += size;
		length -= size;
	}

	return B_OK;
}


/*!	Copies the next \a size bytes of the operation's memory to the buffer
	or back, and moves \a index and \a vecOffset past them.
*/
status_t
MesonGxMmcBus::_CopyVecs(bool toBuffer, const generic_io_vec* vecs, size_t count,
	size_t& index, generic_size_t& vecOffset, size_t size)
{
	uint8* buffer = fBuffer;

	while (size != 0) {
		if (index >= count)
			return B_BAD_VALUE;
		if (vecOffset == vecs[index].length) {
			index++;
			vecOffset = 0;
			continue;
		}

		size_t toCopy = std::min((generic_size_t)size,
			vecs[index].length - vecOffset);
		status_t status;
		if (toBuffer) {
			status = vm_memcpy_from_physical(buffer,
				vecs[index].base + vecOffset, toCopy, false);
		} else {
			status = vm_memcpy_to_physical(vecs[index].base + vecOffset,
				buffer, toCopy, false);
		}
		if (status != B_OK)
			return status;

		buffer += toCopy;
		vecOffset += toCopy;
		size -= toCopy;
	}

	return B_OK;
}


/*!	A command that reads one small block (at most 512 bytes) through the
	data lines, such as the SD configuration register or the switch status.
*/
status_t
MesonGxMmcBus::ReadData(uint8 command, uint32 argument, void* buffer,
	size_t length)
{
	if (fStatus != B_OK)
		return fStatus;
	if (buffer == NULL || length == 0 || length > kBlockSize
		|| (length & (length - 1)) != 0) {
		return B_BAD_VALUE;
	}

	uint32 response = 0;
	status_t status = _SendCommand(command, argument, RESPONSE_R1 | CMD_DATA,
		&response, 1, length);
	if (status == B_OK && (response & kR1ErrorMask) != 0)
		status = B_IO_ERROR;
	if (status == B_OK) {
		memory_full_barrier();
		memcpy(buffer, fBuffer, length);
	}
	return status;
}


/*!	SDIO CMD53 with its data phase, see mmc_bus_interface::transfer_io. */
status_t
MesonGxMmcBus::TransferIO(uint32 argument, bool isWrite, void* buffer,
	uint32 blockCount, uint32 blockSize)
{
	if (fStatus != B_OK)
		return fStatus;
	if (buffer == NULL || blockCount == 0 || blockCount > 511 || blockSize == 0
		|| blockSize > 512
		|| (blockCount > 1 && (blockSize & (blockSize - 1)) != 0)
		|| blockCount * blockSize > MMC_MAX_TRANSFER_SIZE) {
		return B_BAD_VALUE;
	}

	size_t length = blockCount * blockSize;
	if (isWrite)
		memcpy(fBuffer, buffer, length);

	uint32 response = 0;
	status_t status = _SendCommand(SDIO_IO_RW_EXTENDED, argument,
		RESPONSE_R5 | CMD_DATA | (isWrite ? CMD_WRITE : 0), &response,
		blockCount, blockSize);
	if (status == B_OK && (response & kR5ErrorMask) != 0)
		status = B_IO_ERROR;
	if (status == B_OK && !isWrite) {
		memory_full_barrier();
		memcpy(buffer, fBuffer, length);
	}
	return status;
}


/*!	See mmc_bus_interface::set_card_interrupt. */
void
MesonGxMmcBus::SetCardInterrupt(void (*handler)(void*), void* cookie)
{
	InterruptsSpinLocker locker(fCardInterruptLock);
	fCardInterruptHandler = handler;
	fCardInterruptCookie = cookie;
	_Write(SD_EMMC_IRQ_ENABLE, INT_WANTED | (handler != NULL ? INT_CARD : 0));
}


/*!	The card was switched to \a timing by the bus manager: clock it to
	match. The controller has no DDR or 1.8 V signaling here, so only the
	legacy and high speed timings are supported.
*/
status_t
MesonGxMmcBus::SetTiming(int timing, uint32 flags)
{
	uint32 kilohertz;
	switch (timing) {
		case MMC_TIMING_LEGACY:
			kilohertz = 25000;
			break;
		case MMC_TIMING_HS:
		case MMC_TIMING_HS_SDR25:
			kilohertz = is_mmc_card_type(fCardType) ? 52000 : 50000;
			if (fDevice.maxFrequency < 50000000)
				return B_NOT_SUPPORTED;
			break;
		default:
			return B_NOT_SUPPORTED;
	}
	if ((flags & MMC_TIMING_QUERY) != 0)
		return B_OK;

	status_t status = SetClock(kilohertz);
	if (status == B_OK)
		INFO("%s timing: %" B_PRIu32 " Hz\n", mmc_timing_name(timing), fClock);
	return status;
}


void
MesonGxMmcBus::SetScanSemaphore(sem_id semaphore)
{
	if (semaphore < 0)
		return;

	// Look for a card right away, whatever the card detect pin says: the
	// system may be on it.
	release_sem(semaphore);

	if (!fDevice.hasCardDetect || _InitCardDetect() != B_OK)
		return;
	if (register_kernel_daemon(meson_gx_mmc_check_card_detect, this,
			kCardDetectInterval) == B_OK) {
		fScanSemaphore = semaphore;
	}
}


status_t
MesonGxMmcBus::_InitCardDetect()
{
	fPinArea = map_physical_memory("meson_gx_mmc card detect", PERIPHS_BASE,
		PERIPHS_SIZE, B_ANY_KERNEL_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, (void**)&fPins);
	if (fPinArea < 0)
		return fPinArea;

	MutexLocker locker(sSharedRegistersLock);
	fPins[CARD_OUTPUT_DISABLE / 4] = fPins[CARD_OUTPUT_DISABLE / 4]
		| CARD_DETECT;
	fPins[CARD_PULL_UP / 4] = fPins[CARD_PULL_UP / 4] | CARD_DETECT;
	fPins[CARD_PULL_ENABLE / 4] = fPins[CARD_PULL_ENABLE / 4] | CARD_DETECT;
	memory_full_barrier();
	locker.Unlock();
	snooze(1000);

	fCardDetected = fCardReported = _IsCardDetected();
	INFO("card detect pin: %s\n", fCardDetected ? "card" : "no card");
	return B_OK;
}


/*!	Has the bus look at the slot when the card detect pin has changed, and was
	the same twice in a row: the contacts bounce, and a card needs time to
	start up. Polled, as the pin interrupts of these SoCs see only one edge.
*/
void
MesonGxMmcBus::CheckCardDetect()
{
	bool detected = _IsCardDetected();
	if (detected == fCardDetected && detected != fCardReported) {
		INFO("card detect pin: %s\n", detected ? "card" : "no card");
		fCardReported = detected;
		release_sem(fScanSemaphore);
	}
	fCardDetected = detected;
}


void
MesonGxMmcBus::SetBusWidth(int width)
{
	_Write(SD_EMMC_CFG, (_Read(SD_EMMC_CFG) & ~CFG_BUS_WIDTH_MASK)
		| (width == 8 ? 2 : width == 4 ? 1 : 0));
}


/*!	See mmc_bus_interface::power_cycle. Only the Wi-Fi chip can be switched. */
status_t
MesonGxMmcBus::PowerCycle()
{
	return fDevice.IsWifiPort() ? _PowerOnWifi() : B_NOT_SUPPORTED;
}


void
MesonGxMmcBus::Terminate()
{
	_Write(SD_EMMC_IRQ_ENABLE, 0);
	_Write(SD_EMMC_CFG, _Read(SD_EMMC_CFG) | CFG_STOP_CLOCK);
}


int32
MesonGxMmcBus::HandleInterrupt()
{
	uint32 events = _Read(SD_EMMC_STATUS) & _Read(SD_EMMC_IRQ_ENABLE);
	if (events == 0)
		return B_UNHANDLED_INTERRUPT;

	if ((events & INT_CARD) != 0) {
		// The card holds the line until its driver has dealt with it: mask it
		// until SetCardInterrupt() is called again.
		SpinLocker locker(fCardInterruptLock);
		_Write(SD_EMMC_IRQ_ENABLE, INT_WANTED);
		_Write(SD_EMMC_STATUS, INT_CARD);
		if (fCardInterruptHandler != NULL)
			fCardInterruptHandler(fCardInterruptCookie);
	}

	events &= INT_WANTED;
	if (events == 0)
		return B_HANDLED_INTERRUPT;

	// acknowledge
	_Write(SD_EMMC_STATUS, events);
	memory_full_barrier();

	atomic_or(&fEvents, events);
	fEventCondition.NotifyAll();
	return B_HANDLED_INTERRUPT;
}


//	#pragma mark - driver


/*!	Whether the "gpios" property \a cells is \a pin of a GXL SoC (S905X, S905D).
	Other SoCs with this controller have other pin registers.
*/
static bool
is_gxl_pin(const fdt32_t* cells, int length, uint32 pin)
{
	if (cells == NULL || length != 12 || fdt32_to_cpu(cells[1]) != pin)
		return false;
	int node = fdt_node_offset_by_phandle(gFDT, fdt32_to_cpu(cells[0]));
	node = node < 0 ? node : fdt_parent_offset(gFDT, node);
	return node >= 0 && fdt_node_check_compatible(gFDT, node,
		"amlogic,meson-gxl-periphs-pinctrl") == 0;
}


/*!	Whether the Wi-Fi chip on port A is wired as on the P212 reference board,
	which _PowerOnWifi() counts on: its reset is GPIOX_6.
*/
static bool
is_wifi_port_supported(fdt_device_module_info* fdt, fdt_device* device)
{
	// The nodes may not be registered yet: look in the device tree itself.
	int length;
	const fdt32_t* cells = (const fdt32_t*)fdt->get_prop(device, "mmc-pwrseq",
		&length);
	if (cells == NULL || length != 4)
		return false;
	int node = fdt_node_offset_by_phandle(gFDT, fdt32_to_cpu(cells[0]));
	if (node < 0)
		return false;

	cells = (const fdt32_t*)fdt_getprop(gFDT, node, "reset-gpios", &length);
	return is_gxl_pin(cells, length, kWifiEnablePin);
}


/*!	Whether the card detect pin is wired as on the P212 reference board, and by
	its firmware on the Beelink Mini MXIII II: CARD_6, active low.
*/
static bool
has_card_detect(fdt_device_module_info* fdt, fdt_device* device)
{
	int length;
	const fdt32_t* cells = (const fdt32_t*)fdt->get_prop(device, "cd-gpios",
		&length);
	return is_gxl_pin(cells, length, kCardDetectPin)
		&& (fdt32_to_cpu(cells[2]) & 1) != 0;
}


static float
meson_gx_mmc_supports_device(device_node* parent)
{
	const char* bus;
	if (gDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false) != B_OK
		|| strcmp(bus, "fdt") != 0) {
		return 0.0f;
	}

	const char* compatible;
	if (gDeviceManager->get_attr_string(parent, "fdt/compatible", &compatible,
			false) != B_OK
		|| strcmp(compatible, "amlogic,meson-gx-mmc") != 0) {
		return 0.0f;
	}

	// controllers the board does not wire up are disabled
	fdt_device_module_info* fdt;
	fdt_device* device;
	if (gDeviceManager->get_driver(parent, (driver_module_info**)&fdt,
			(void**)&device) != B_OK) {
		return 0.0f;
	}
	const char* status = (const char*)fdt->get_prop(device, "status", NULL);
	if (status != NULL && strcmp(status, "okay") != 0
		&& strcmp(status, "ok") != 0) {
		return 0.0f;
	}

	uint64 registers;
	uint64 size;
	if (!fdt->get_reg(device, 0, &registers, &size))
		return 0.0f;
	if (registers == kPortBBase || registers == kPortCBase)
		return 1.0f;
	return registers == kPortABase && is_wifi_port_supported(fdt, device)
		? 1.0f : 0.0f;
}


static status_t
meson_gx_mmc_register_device(device_node* parent)
{
	device_attr attrs[] = {
		{B_DEVICE_PRETTY_NAME, B_STRING_TYPE,
			{.string = "Amlogic GX SD/MMC controller"}},
		{}
	};

	return gDeviceManager->register_node(parent, MESON_GX_MMC_DRIVER_MODULE_NAME,
		attrs, NULL, NULL);
}


static uint32
get_cell(fdt_device_module_info* fdt, fdt_device* device, const char* name,
	uint32 defaultValue)
{
	int length;
	const uint32* property = (const uint32*)fdt->get_prop(device, name,
		&length);
	if (property == NULL || length != 4)
		return defaultValue;
	return B_BENDIAN_TO_HOST_INT32(*property);
}


static status_t
meson_gx_mmc_init_driver(device_node* node, void** _cookie)
{
	device_node* parent = gDeviceManager->get_parent_node(node);
	fdt_device_module_info* fdt;
	fdt_device* fdtDevice;
	status_t status = gDeviceManager->get_driver(parent,
		(driver_module_info**)&fdt, (void**)&fdtDevice);
	if (status != B_OK) {
		gDeviceManager->put_node(parent);
		return status;
	}

	meson_gx_mmc_device* device = new(std::nothrow) meson_gx_mmc_device;
	if (device == NULL) {
		gDeviceManager->put_node(parent);
		return B_NO_MEMORY;
	}
	device->node = node;

	uint64 interrupt = 0;
	if (!fdt->get_reg(fdtDevice, 0, &device->registers, &device->registersSize)
		|| !fdt->get_interrupt(fdtDevice, 0, NULL, &interrupt)) {
		ERROR("no registers or no interrupt in the device tree\n");
		gDeviceManager->put_node(parent);
		delete device;
		return B_BAD_DATA;
	}
	device->interrupt = interrupt;

	device->maxFrequency = std::min(get_cell(fdt, fdtDevice, "max-frequency",
		52000000), (uint32)52000000);
	device->hasCardDetect = !device->IsWifiPort()
		&& has_card_detect(fdt, fdtDevice);

	gDeviceManager->put_node(parent);

	*_cookie = device;
	return B_OK;
}


static void
meson_gx_mmc_uninit_driver(void* cookie)
{
	delete (meson_gx_mmc_device*)cookie;
}


static status_t
meson_gx_mmc_register_child_devices(void* cookie)
{
	meson_gx_mmc_device* device = (meson_gx_mmc_device*)cookie;

	device_attr attrs[] = {
		{B_DEVICE_PRETTY_NAME, B_STRING_TYPE,
			{.string = device->Name()}},
		{B_DEVICE_BUS, B_STRING_TYPE, {.string = "mmc"}},
		{B_DEVICE_FIXED_CHILD, B_STRING_TYPE, {.string = MMC_BUS_MODULE_NAME}},
		{kMmcReadOnlyAttribute, B_UINT8_TYPE, {.ui8 = device->IsEmmcPort()}},
		// whole blocks in pieces of memory that are copied through the
		// driver's own buffer, at most the buffer's size per transfer
		{B_DMA_ALIGNMENT, B_UINT32_TYPE, {.ui32 = kBlockSize - 1}},
		{B_DMA_MAX_SEGMENT_COUNT, B_UINT32_TYPE,
			{.ui32 = (uint32)(kBufferSize / B_PAGE_SIZE)}},
		{B_DMA_MAX_SEGMENT_BLOCKS, B_UINT32_TYPE,
			{.ui32 = (uint32)(kBufferSize / kBlockSize)}},
		{B_DMA_MAX_TRANSFER_BLOCKS, B_UINT32_TYPE,
			{.ui32 = (uint32)(kBufferSize / kBlockSize)}},
		{}
	};

	return gDeviceManager->register_node(device->node,
		MESON_GX_MMC_BUS_MODULE_NAME, attrs, NULL, NULL);
}


//	#pragma mark - bus


static status_t
meson_gx_mmc_init_bus(device_node* node, void** _cookie)
{
	device_node* parent = gDeviceManager->get_parent_node(node);
	meson_gx_mmc_device* device;
	status_t status = gDeviceManager->get_driver(parent, NULL,
		(void**)&device);
	gDeviceManager->put_node(parent);
	if (status != B_OK)
		return status;

	MesonGxMmcBus* bus = new(std::nothrow) MesonGxMmcBus(*device);
	if (bus == NULL)
		return B_NO_MEMORY;

	status = bus->InitCheck();
	if (status != B_OK) {
		delete bus;
		return status;
	}

	*_cookie = bus;
	return B_OK;
}


static void
meson_gx_mmc_uninit_bus(void* cookie)
{
	delete (MesonGxMmcBus*)cookie;
}


static status_t
meson_gx_mmc_set_clock(void* cookie, uint32_t kilohertz)
{
	return ((MesonGxMmcBus*)cookie)->SetClock(kilohertz);
}


static status_t
meson_gx_mmc_execute_command(void* cookie, uint8_t command, uint32_t argument,
	uint32_t* response)
{
	return ((MesonGxMmcBus*)cookie)->ExecuteCommand(command, argument, response);
}


static status_t
meson_gx_mmc_do_io(void* cookie, uint8_t command, IOOperation* operation,
	bool offsetAsSectors)
{
	return ((MesonGxMmcBus*)cookie)->DoIO(command, operation, offsetAsSectors);
}


static void
meson_gx_mmc_set_scan_semaphore(void* cookie, sem_id semaphore)
{
	((MesonGxMmcBus*)cookie)->SetScanSemaphore(semaphore);
}


static void
meson_gx_mmc_set_bus_width(void* cookie, int width)
{
	((MesonGxMmcBus*)cookie)->SetBusWidth(width);
}


static void
meson_gx_mmc_terminate_bus(void* cookie)
{
	((MesonGxMmcBus*)cookie)->Terminate();
}


static void
meson_gx_mmc_set_card_type(void* cookie, card_type type)
{
	((MesonGxMmcBus*)cookie)->SetCardType(type);
}


static status_t
meson_gx_mmc_read_data(void* cookie, uint8_t command, uint32_t argument,
	void* buffer, size_t length)
{
	return ((MesonGxMmcBus*)cookie)->ReadData(command, argument, buffer, length);
}


static status_t
meson_gx_mmc_set_timing(void* cookie, int timing, uint32_t flags)
{
	return ((MesonGxMmcBus*)cookie)->SetTiming(timing, flags);
}


static status_t
meson_gx_mmc_transfer_io(void* cookie, uint32_t argument, bool isWrite,
	void* buffer, uint32_t blockCount, uint32_t blockSize)
{
	return ((MesonGxMmcBus*)cookie)->TransferIO(argument, isWrite, buffer,
		blockCount, blockSize);
}


static void
meson_gx_mmc_set_card_interrupt(void* cookie, void (*handler)(void*),
	void* handlerCookie)
{
	((MesonGxMmcBus*)cookie)->SetCardInterrupt(handler, handlerCookie);
}


static status_t
meson_gx_mmc_power_cycle(void* cookie)
{
	return ((MesonGxMmcBus*)cookie)->PowerCycle();
}


static driver_module_info sMesonGxMmcDriver = {
	{
		MESON_GX_MMC_DRIVER_MODULE_NAME,
		0,
		NULL
	},
	meson_gx_mmc_supports_device,
	meson_gx_mmc_register_device,
	meson_gx_mmc_init_driver,
	meson_gx_mmc_uninit_driver,
	meson_gx_mmc_register_child_devices,
	NULL,	// rescan
	NULL,	// device removed
};

static mmc_bus_interface sMesonGxMmcBus = {
	.info = {
		.info = {
			.name = MESON_GX_MMC_BUS_MODULE_NAME,
		},
		.init_driver = meson_gx_mmc_init_bus,
		.uninit_driver = meson_gx_mmc_uninit_bus,
	},
	.set_clock = meson_gx_mmc_set_clock,
	.execute_command = meson_gx_mmc_execute_command,
	.do_io = meson_gx_mmc_do_io,
	.set_scan_semaphore = meson_gx_mmc_set_scan_semaphore,
	.set_bus_width = meson_gx_mmc_set_bus_width,
	.terminate_bus = meson_gx_mmc_terminate_bus,
	.set_card_type = meson_gx_mmc_set_card_type,
	.read_data = meson_gx_mmc_read_data,
	.set_timing = meson_gx_mmc_set_timing,
	.transfer_io = meson_gx_mmc_transfer_io,
	.set_card_interrupt = meson_gx_mmc_set_card_interrupt,
	.power_cycle = meson_gx_mmc_power_cycle
};

module_dependency module_dependencies[] = {
	{B_DEVICE_MANAGER_MODULE_NAME, (module_info**)&gDeviceManager},
	{}
};

module_info* modules[] = {
	(module_info*)&sMesonGxMmcDriver,
	(module_info*)&sMesonGxMmcBus,
	NULL
};
