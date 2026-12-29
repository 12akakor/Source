/*
 * Copyright 2026, air/OS. All rights reserved.
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	UART A of the Amlogic S905X ("UART0" in its datasheet), which carries the
	Bluetooth controller on the boards after the P212 reference design:
	GPIOX_12 to GPIOX_15 are TX, RX, CTS and RTS, GPIOX_17 switches the
	controller on.

	Page numbers are those of the S905X Datasheet, revision 0.2.

	Received bytes go from the interrupt handler into a ring, and from there,
	in a thread of their own, to the receive hook, as in the mini UART code of
	h4bcm that this comes from.

	shortcut: the clock gate and the pins are changed directly, without a lock
	against the other drivers that do so (meson_gx_mmc), which needs clock and
	GPIO drivers.
*/


#include "meson_uart.h"

#include <OS.h>
#include <arch/atomic.h>
#include <arch/int.h>


// UART registers, pages 504 to 506
#define UART_WFIFO				0x00
#define UART_RFIFO				0x04
#define UART_CONTROL			0x08
#define  CONTROL_RX_INTERRUPT	(1u << 27)
#define  CONTROL_CLEAR_ERROR	(1u << 24)
#define  CONTROL_RX_RESET		(1u << 23)
#define  CONTROL_TX_RESET		(1u << 22)
#define  CONTROL_RX_ENABLE		(1u << 13)
#define  CONTROL_TX_ENABLE		(1u << 12)
	// all others 0: 8 bits, no parity, 1 stop bit, RTS and CTS in use
#define UART_STATUS				0x0c
#define  STATUS_TX_BUSY			(1u << 25)
#define  STATUS_RX_OVERFLOW		(1u << 24)
#define  STATUS_TX_EMPTY		(1u << 22)
#define  STATUS_TX_FULL			(1u << 21)
#define  STATUS_RX_EMPTY		(1u << 20)
#define UART_MISC				0x10
#define  MISC_TX_IRQ_COUNT(x)	((x) << 8)
#define  MISC_RX_IRQ_COUNT(x)	(x)
#define UART_REG5				0x14
#define  REG5_USE_XTAL			(1u << 24)
#define  REG5_USE_NEW_RATE		(1u << 23)
#define UART_SIZE				0x18

// The rate is this divided by the divisor + 1: a third of the 24 MHz crystal.
// The datasheet does not mention the third, Linux' meson_uart.c counts on it.
static const uint32 kBaudClock = 24000000 / 3;

// The clock controller ("HIU"), gates on page 62
#define HIU_BASE				0xc883c000
#define HIU_SIZE				0x1000
#define HHI_GCLK_MPEG0			(0x50 * 4)
#define GCLK_MPEG0_UART0		(1u << 13)

// Pins of bank GPIOX, pages 90 and 91 (functions), 95 and 96 (levels, pulls)
#define PERIPHS_BASE			0xc8834000
#define PERIPHS_SIZE			0x1000
#define GPIOX_OUTPUT_DISABLE	0x460
#define GPIOX_OUTPUT			0x464
#define PERIPHS_PIN_MUX_5		0x4c4
#define PIN_MUX_5_UART_A		(0xfu << 16)	// GPIOX_12 to GPIOX_15
#define PIN_MUX_5_PWM_E			(1u << 15)		// GPIOX_16
#define GPIOX_PULL_UP			0x4f8
#define GPIOX_PULL_ENABLE		0x530
#define GPIOX_UART_RX_CTS		(1u << 13 | 1u << 14)
#define GPIOX_BLUETOOTH_ENABLE	(1u << 17)

#define RING_SIZE				8192
#define CHUNK_SIZE				256


static area_id sUartArea = -1;
static volatile uint8* sUart;
static area_id sPeriphsArea = -1;
static volatile uint8* sPeriphs;
static uint32 sInterrupt;
static bool sInterruptInstalled;

static meson_uart_receive_hook sHook;

// received bytes, from the interrupt handler to the reader thread
static uint8 sRing[RING_SIZE];
static int32 sRingHead;		// written by the interrupt handler only
static int32 sRingTail;		// written by the reader thread only
static int32 sOverruns;
static sem_id sRingSem = -1;
static thread_id sReader = -1;
static int32 sRunning;


static inline uint32
read32(volatile uint8* base, uint32 reg)
{
	return *(volatile uint32*)(base + reg);
}


static inline void
write32(volatile uint8* base, uint32 reg, uint32 value)
{
	*(volatile uint32*)(base + reg) = value;
}


static area_id
map_registers(const char* name, phys_addr_t base, size_t size,
	volatile uint8** _registers)
{
	return map_physical_memory(name, base, size, B_ANY_KERNEL_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, (void**)_registers);
}


//	#pragma mark - receiving


static int32
uart_interrupt(void* data)
{
	bool received = false;
	int32 head = sRingHead;
	int32 tail = atomic_get(&sRingTail);
	while (true) {
		uint32 status = read32(sUart, UART_STATUS);
		if ((status & STATUS_RX_OVERFLOW) != 0) {
			atomic_add(&sOverruns, 1);
			uint32 control = read32(sUart, UART_CONTROL);
			write32(sUart, UART_CONTROL, control | CONTROL_CLEAR_ERROR);
			write32(sUart, UART_CONTROL, control);
		}
		if ((status & STATUS_RX_EMPTY) != 0)
			break;

		uint8 byte = read32(sUart, UART_RFIFO);
		int32 next = (head + 1) % RING_SIZE;
		if (next != tail) {
			sRing[head] = byte;
			head = next;
		} else
			atomic_add(&sOverruns, 1);
		received = true;
	}

	if (!received)
		return B_UNHANDLED_INTERRUPT;

	// the bytes are in the ring before the reader sees the new head
	atomic_set(&sRingHead, head);
	release_sem_etc(sRingSem, 1, B_DO_NOT_RESCHEDULE);
	return B_INVOKE_SCHEDULER;
}


static status_t
reader_thread(void*)
{
	uint8 chunk[CHUNK_SIZE];
	while (atomic_get(&sRunning) != 0) {
		status_t status = acquire_sem_etc(sRingSem, 1, B_RELATIVE_TIMEOUT,
			100000);

		size_t length = 0;
		int32 head = atomic_get(&sRingHead);
		int32 tail = sRingTail;
		while (tail != head) {
			chunk[length++] = sRing[tail];
			tail = (tail + 1) % RING_SIZE;
			if (length == sizeof(chunk) || tail == head) {
				// the interrupt handler may use the space again
				atomic_set(&sRingTail, tail);
				sHook(chunk, length);
				length = 0;
				head = atomic_get(&sRingHead);
			}
		}

		if (status == B_TIMED_OUT)
			sHook(NULL, 0);
	}
	return B_OK;
}


//	#pragma mark - interface


static status_t
enable_clock()
{
	volatile uint8* hiu;
	area_id area = map_registers("h4qca clocks", HIU_BASE, HIU_SIZE, &hiu);
	if (area < 0)
		return area;
	write32(hiu, HHI_GCLK_MPEG0,
		read32(hiu, HHI_GCLK_MPEG0) | GCLK_MPEG0_UART0);
	memory_full_barrier();
	delete_area(area);
	return B_OK;
}


static void
setup_pins()
{
	write32(sPeriphs, GPIOX_PULL_UP,
		read32(sPeriphs, GPIOX_PULL_UP) | GPIOX_UART_RX_CTS);
	write32(sPeriphs, GPIOX_PULL_ENABLE,
		read32(sPeriphs, GPIOX_PULL_ENABLE) | GPIOX_UART_RX_CTS);
	uint32 mux = read32(sPeriphs, PERIPHS_PIN_MUX_5);
	write32(sPeriphs, PERIPHS_PIN_MUX_5, mux | PIN_MUX_5_UART_A);
	memory_full_barrier();

	// The controller shares the 32.768 kHz clock of the Wi-Fi half, which
	// meson_gx_mmc starts with that.
	if ((mux & PIN_MUX_5_PWM_E) == 0)
		INFO("the 32.768 kHz clock of the controller is not on\n");
}


/*!	Maps the UART, routes the pins to it and starts receiving: \a hook gets
	the bytes as they come, from a thread, and (NULL, 0) after 100 ms without
	any. meson_uart_set_speed() has to follow. On failure, meson_uart_close()
	cleans up.
*/
status_t
meson_uart_open(phys_addr_t registers, uint32 interrupt,
	meson_uart_receive_hook hook)
{
	status_t status = enable_clock();
	if (status != B_OK)
		return status;

	sUartArea = map_registers("h4qca uart", registers, UART_SIZE, &sUart);
	if (sUartArea < 0)
		return sUartArea;
	sPeriphsArea = map_registers("h4qca pins", PERIPHS_BASE, PERIPHS_SIZE,
		&sPeriphs);
	if (sPeriphsArea < 0)
		return sPeriphsArea;

	sRingSem = create_sem(0, "h4qca ring");
	if (sRingSem < 0)
		return sRingSem;
	sRingHead = sRingTail = 0;
	sOverruns = 0;
	sHook = hook;
	sInterrupt = interrupt;

	setup_pins();
	write32(sUart, UART_CONTROL,
		CONTROL_RX_RESET | CONTROL_TX_RESET | CONTROL_CLEAR_ERROR);
	write32(sUart, UART_MISC, MISC_TX_IRQ_COUNT(0) | MISC_RX_IRQ_COUNT(1));

	atomic_set(&sRunning, 1);
	sReader = spawn_kernel_thread(reader_thread, "h4qca reader",
		B_URGENT_DISPLAY_PRIORITY, NULL);
	if (sReader < 0)
		return sReader;
	resume_thread(sReader);

	// the UART signals received bytes with a pulse
	arch_int_configure_io_interrupt(sInterrupt, B_EDGE_TRIGGERED,
		B_RISING_EDGE_POLARITY);
	status = install_io_interrupt_handler(sInterrupt, uart_interrupt, NULL, 0);
	if (status != B_OK)
		return status;
	sInterruptInstalled = true;
	write32(sUart, UART_CONTROL,
		CONTROL_RX_ENABLE | CONTROL_TX_ENABLE | CONTROL_RX_INTERRUPT);
	return B_OK;
}


/*!	Stops receiving, switches the controller off, and unmaps everything. */
void
meson_uart_close()
{
	if (sInterruptInstalled) {
		write32(sUart, UART_CONTROL, 0);
		remove_io_interrupt_handler(sInterrupt, uart_interrupt, NULL);
		sInterruptInstalled = false;
	}
	if (sReader >= 0) {
		atomic_set(&sRunning, 0);
		status_t result;
		wait_for_thread(sReader, &result);
		sReader = -1;
	}
	if (sRingSem >= 0)
		delete_sem(sRingSem);
	sRingSem = -1;

	if (sPeriphsArea >= 0) {
		meson_bluetooth_power(false);
		delete_area(sPeriphsArea);
	}
	if (sUartArea >= 0)
		delete_area(sUartArea);
	sPeriphsArea = sUartArea = -1;
	sPeriphs = sUart = NULL;
}


/*!	Changes the speed once everything written so far is out. */
status_t
meson_uart_set_speed(uint32 baudRate)
{
	bigtime_t timeout = system_time() + 1000000;
	while (true) {
		uint32 status = read32(sUart, UART_STATUS);
		if ((status & STATUS_TX_EMPTY) != 0 && (status & STATUS_TX_BUSY) == 0)
			break;
		if (system_time() > timeout)
			return B_TIMED_OUT;
		snooze(50);
	}

	write32(sUart, UART_REG5, REG5_USE_XTAL | REG5_USE_NEW_RATE
		| ((kBaudClock + baudRate / 2) / baudRate - 1));
	memory_full_barrier();
	return B_OK;
}


/*!	Sends \a data; the controller's CTS holds the transmitter back when it
	has to. Fails if the UART takes nothing for a second.
*/
status_t
meson_uart_send(const uint8* data, size_t length)
{
	for (size_t i = 0; i < length; i++) {
		bigtime_t timeout = system_time() + 1000000;
		while ((read32(sUart, UART_STATUS) & STATUS_TX_FULL) != 0) {
			if (system_time() > timeout) {
				ERROR("the UART does not take data\n");
				return B_TIMED_OUT;
			}
			snooze(50);
		}
		write32(sUart, UART_WFIFO, data[i]);
	}
	return B_OK;
}


/*!	Logs the UART and pin state, for a controller that does not answer. */
void
meson_uart_dump_state()
{
	ERROR("UART: control %#" B_PRIx32 ", status %#" B_PRIx32 ", misc %#"
		B_PRIx32 ", rate %#" B_PRIx32 "; ring head %" B_PRId32 " tail %"
		B_PRId32 ", %" B_PRId32 " overruns\n", read32(sUart, UART_CONTROL),
		read32(sUart, UART_STATUS), read32(sUart, UART_MISC),
		read32(sUart, UART_REG5), atomic_get(&sRingHead),
		atomic_get(&sRingTail), atomic_get(&sOverruns));
	ERROR("pins: functions %#" B_PRIx32 ", output %#" B_PRIx32 ", disabled %#"
		B_PRIx32 "\n", read32(sPeriphs, PERIPHS_PIN_MUX_5),
		read32(sPeriphs, GPIOX_OUTPUT),
		read32(sPeriphs, GPIOX_OUTPUT_DISABLE));
}


static void
set_bluetooth_power(volatile uint8* periphs, bool on)
{
	// the level before the direction, so that the pin does not glitch
	uint32 output = read32(periphs, GPIOX_OUTPUT);
	write32(periphs, GPIOX_OUTPUT, on
		? output | GPIOX_BLUETOOTH_ENABLE : output & ~GPIOX_BLUETOOTH_ENABLE);
	write32(periphs, GPIOX_OUTPUT_DISABLE,
		read32(periphs, GPIOX_OUTPUT_DISABLE) & ~GPIOX_BLUETOOTH_ENABLE);
	memory_full_barrier();
}


void
meson_bluetooth_power(bool on)
{
	set_bluetooth_power(sPeriphs, on);
}


/*!	Switches the controller off before the machine, as Amlogic's firmware for the
	P212 board lets it wake the machine while it has power. The device may never
	have been opened, and then the pin is as the boot loader left it.
*/
void
meson_bluetooth_shutdown(bool reboot, void*)
{
	if (reboot)
		return;

	volatile uint8* periphs;
	area_id area = map_registers("h4qca pins", PERIPHS_BASE, PERIPHS_SIZE,
		&periphs);
	if (area < 0)
		return;
	set_bluetooth_power(periphs, false);
	delete_area(area);
}
