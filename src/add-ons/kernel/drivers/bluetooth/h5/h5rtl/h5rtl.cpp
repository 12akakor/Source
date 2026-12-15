/*
 * Copyright 2026, Akakor, 197073812+12akakor@users.noreply.github.com.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	The Bluetooth part of a Realtek RTL8723BS behind the high speed UART of an
	Intel Bay Trail SoC, as on the Teclast X98 Air III: ACPI OBDA8723, a child
	of the UART (80860F0A). The controller speaks the Three-wire UART transport
	(H5, Bluetooth Core Volume 4 Part D) at 115200 baud with even parity.

	The driver powers the controller, sets up the UART and the H5 link, loads
	the Realtek patch with its configuration (linux-firmware rtl_bt files),
	switches to the configured baud rate and then publishes
	bluetooth/h5/<n> for bluetooth_server, passing HCI packets between the
	H5 link and the HCI layer.

	The UART is a DesignWare 16550 (registers 4 bytes apart) with the LPSS
	private registers at 0x800, among them the fractional clock divider in
	front of its 100 MHz input clock (Linux acpi_lpss.c and 8250_lpss.c).
*/


#include <new>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <ACPI.h>
#include <FindDirectory.h>
#include <KernelExport.h>
#include <condition_variable.h>
#include <device_manager.h>
#include <kernel.h>
#include <lock.h>
#include <util/AutoLock.h>

#include <baytrail_gpio.h>
#include <bluetooth/HCI/btHCI_transport.h>
#include <net_buffer.h>

extern "C" {
#	include "acpi.h"
}


#define LOG(x...)	dprintf("h5rtl: " x)

#define H5RTL_DRIVER_MODULE_NAME	"drivers/bluetooth/h5/h5rtl/driver_v1"
#define H5RTL_DEVICE_MODULE_NAME	"drivers/bluetooth/h5/h5rtl/device_v1"
#define H5RTL_PUBLISH_PATH			"bluetooth/h5/0"

// DesignWare UART, 32 bit registers
#define UART_RBR		0x00
#define UART_THR		0x00
#define UART_DLL		0x00
#define UART_IER		0x04
#define UART_DLM		0x04
#define UART_IIR		0x08
#define UART_FCR		0x08
#define UART_LCR		0x0c
#define UART_MCR		0x10
#define UART_LSR		0x14
#define UART_USR		0x7c
#define UART_CPR		0xf4
#define UART_UCV		0xf8

#define IER_RX			0x01	// data and timeout
#define IER_LINE		0x04
#define FCR_ENABLE		0x01
#define FCR_CLEAR		0x06
#define FCR_RX_HALF		0x80
#define LCR_8BIT		0x03
#define LCR_PARITY		0x08
#define LCR_EVEN		0x10
#define LCR_DLAB		0x80
#define MCR_DTR			0x01
#define MCR_RTS			0x02
#define MCR_OUT2		0x08
#define MCR_AUTO_FLOW	0x20
#define LSR_DATA		0x01
#define LSR_ERRORS		0x1e
#define LSR_THRE		0x20
#define IIR_NONE		0x01

// LPSS private registers
#define LPSS_CLOCK		0x800
#define  LPSS_CLOCK_ENABLE	(1u << 0)
#define  LPSS_CLOCK_UPDATE	(1u << 31)
#define LPSS_RESETS		0x804
#define  LPSS_RESETS_OFF	0x3		// function and APB out of reset
#define LPSS_TX_INT		0x820
#define  LPSS_TX_INT_MASK	(1u << 1)

// 100 MHz * 12 / 25 = 48 MHz: 3,000,000 baud divides it exactly, 115200
// with 0.16 % error
#define CLOCK_M			12
#define CLOCK_N			25
#define UART_CLOCK		48000000

#define RX_RING_SIZE	4096
#define MAX_FRAME		(4 + 1024 + 2)

// H5
#define H5_ACK			0
#define H5_COMMAND		1
#define H5_ACL			2
#define H5_EVENT		4
#define H5_LINK			15
#define H5_WINDOW		4
#define H5_TIMEOUT		250000
#define H5_RETRIES		10

static const uint8 kSync[] = { 0x01, 0x7e };
static const uint8 kSyncResponse[] = { 0x02, 0x7d };
static const uint8 kConfig[] = { 0x03, 0xfc, H5_WINDOW };
static const uint8 kConfigResponse[] = { 0x04, 0x7b };
static const uint8 kWakeup[] = { 0x05, 0xfa };
static const uint8 kWoken[] = { 0x06, 0xf9 };

// HCI
#define HCI_EVENT_COMMAND_COMPLETE	0x0e
#define HCI_EVENT_COMMAND_STATUS	0x0f
#define HCI_RESET					0x0c03
#define HCI_READ_LOCAL_VERSION		0x1001
#define HCI_READ_BD_ADDR			0x1009
#define RTL_READ_ROM_VERSION		0xfc6d
#define RTL_SET_BAUD_RATE			0xfc17
#define RTL_DOWNLOAD				0xfc20
#define RTL_FRAGMENT				252
#define RTL_FIRMWARE_MAX			(256 * 1024)

#define RTL_FIRMWARE		"rtl8723bs_fw.bin"
#define RTL_CONFIG			"rtl8723bs_config-OBDA8723.bin"
#define RTL_LMP_8723B		0x8723
#define RTL_PROJECT_8723B	1


struct h5rtl {
	device_node*	node;
	acpi_module_info* acpi;
	baytrail_gpio_pins_module_info* gpio;

	// the UART
	area_id			registersArea;
	addr_t			registers;
	int32			irq;
	bool			interruptInstalled;

	// GpioIo pins of OBDA8723: device wake and enable
	char			pinCommunity[2][8];
	uint32			pin[2];
	uint32			pinCount;
	uint32			baudRate;
	bool			evenParity;
	char			uartPath[64];

	// received bytes, filled by the interrupt handler
	spinlock		rxLock;
	uint8			rxRing[RX_RING_SIZE];
	uint32			rxHead;
	uint32			rxCount;
	uint32			rxLost;
	uint32			rxErrors;
	uint32			rxTotal;
	sem_id			rxSem;

	// frame being received
	uint8			frame[MAX_FRAME];
	uint32			frameLength;
	bool			inFrame;
	bool			escaped;
	bool			frameTooLong;

	// H5 state, under lock
	mutex			lock;
	mutex			txLock;
	ConditionVariable changed;
	bool			synced;
	bool			configured;
	uint8			peerConfig;
	uint8			txSeq;			// sequence number of the next reliable packet
	bool			txWaiting;		// that packet waits for its ack
	uint8			rxAck;			// next sequence number expected

	// the last HCI event
	uint8			event[2 + 255];
	uint32			eventLength;
	bool			eventReady;

	// reliable packets go out one at a time
	mutex			sendLock;

	// towards the HCI layer
	bool			ready;
	bool			up;
	int32			openCount;
	hci_id			hciId;
	bt_hci_transport_hooks hooks;

	thread_id		rxThread;
	thread_id		setupThread;
	volatile bool	stop;
};


static device_manager_info* sDeviceManager;
static bt_hci_module_info* sHci;
static net_buffer_module_info* sBufferModule;
static h5rtl* sDevice;
	// the HCI hooks only get the hci_id; there is one such controller


//	#pragma mark - UART


static inline uint32
read_reg(h5rtl* device, uint32 offset)
{
	return *(volatile uint32*)(device->registers + offset);
}


static inline void
write_reg(h5rtl* device, uint32 offset, uint32 value)
{
	*(volatile uint32*)(device->registers + offset) = value;
}


/*!	The DesignWare UART ignores a write to LCR while it is busy; retry after
	clearing the FIFOs, as Linux's 8250_dw does.
*/
static void
write_lcr(h5rtl* device, uint32 value)
{
	for (int i = 0; i < 1000; i++) {
		write_reg(device, UART_LCR, value);
		if ((read_reg(device, UART_LCR) & 0xff) == value)
			return;
		write_reg(device, UART_FCR, FCR_ENABLE | FCR_CLEAR | FCR_RX_HALF);
		read_reg(device, UART_RBR);
	}
	LOG("LCR stays %#" B_PRIx32 " instead of %#" B_PRIx32 " (USR %#" B_PRIx32
		")\n", read_reg(device, UART_LCR), value, read_reg(device, UART_USR));
}


static void
uart_set_line(h5rtl* device, uint32 baudRate, bool evenParity)
{
	uint32 divisor = (UART_CLOCK + 8 * baudRate) / (16 * baudRate);
	uint32 lcr = LCR_8BIT | (evenParity ? LCR_PARITY | LCR_EVEN : 0);

	write_lcr(device, lcr | LCR_DLAB);
	write_reg(device, UART_DLL, divisor & 0xff);
	write_reg(device, UART_DLM, (divisor >> 8) & 0xff);
	write_lcr(device, lcr);
	write_reg(device, UART_FCR, FCR_ENABLE | FCR_CLEAR | FCR_RX_HALF);

	cpu_status state = disable_interrupts();
	acquire_spinlock(&device->rxLock);
	device->rxCount = 0;
	release_spinlock(&device->rxLock);
	restore_interrupts(state);

	LOG("UART at %" B_PRIu32 " baud (divisor %" B_PRIu32 "), 8 bits, %s "
		"parity\n", baudRate, divisor, evenParity ? "even" : "no");
}


static void
uart_init(h5rtl* device)
{
	LOG("LPSS clock %#" B_PRIx32 ", resets %#" B_PRIx32 ", CPR %#" B_PRIx32
		", version %#" B_PRIx32 "\n", read_reg(device, LPSS_CLOCK),
		read_reg(device, LPSS_RESETS), read_reg(device, UART_CPR),
		read_reg(device, UART_UCV));

	uint32 resets = read_reg(device, LPSS_RESETS);
	if ((resets & LPSS_RESETS_OFF) != LPSS_RESETS_OFF)
		write_reg(device, LPSS_RESETS, resets | LPSS_RESETS_OFF);

	write_reg(device, LPSS_TX_INT,
		read_reg(device, LPSS_TX_INT) | LPSS_TX_INT_MASK);

	uint32 clock = LPSS_CLOCK_ENABLE | (CLOCK_M << 1) | (CLOCK_N << 16);
	write_reg(device, LPSS_CLOCK, clock);
	write_reg(device, LPSS_CLOCK, clock | LPSS_CLOCK_UPDATE);

	write_reg(device, UART_IER, 0);
	// no automatic flow control yet; Android started the same way
	write_reg(device, UART_MCR, MCR_DTR | MCR_RTS | MCR_OUT2);
	uart_set_line(device, device->baudRate, device->evenParity);
	read_reg(device, UART_LSR);
	read_reg(device, UART_IIR);
}


static int32
uart_interrupt(void* data)
{
	h5rtl* device = (h5rtl*)data;
	if ((read_reg(device, UART_IIR) & IIR_NONE) != 0)
		return B_UNHANDLED_INTERRUPT;

	uint32 received = 0;
	acquire_spinlock(&device->rxLock);
	for (;;) {
		uint32 status = read_reg(device, UART_LSR);
		if ((status & LSR_ERRORS) != 0)
			device->rxErrors++;
		if ((status & LSR_DATA) == 0)
			break;

		uint8 byte = read_reg(device, UART_RBR);
		received++;
		if (device->rxCount == RX_RING_SIZE) {
			device->rxLost++;
			continue;
		}
		device->rxRing[(device->rxHead + device->rxCount) % RX_RING_SIZE]
			= byte;
		device->rxCount++;
	}
	device->rxTotal += received;
	release_spinlock(&device->rxLock);

	// the DesignWare busy interrupt is cleared by reading USR
	read_reg(device, UART_USR);

	if (received == 0)
		return B_HANDLED_INTERRUPT;
	release_sem_etc(device->rxSem, 1, B_DO_NOT_RESCHEDULE);
	return B_INVOKE_SCHEDULER;
}


// shortcut: sends by polling THRE, fine for commands and the patch; use the
// transmit interrupt once ACL data goes through here
static status_t
uart_write(h5rtl* device, const uint8* data, size_t length)
{
	for (size_t i = 0; i < length; i++) {
		bigtime_t timeout = system_time() + 20000;
		while ((read_reg(device, UART_LSR) & LSR_THRE) == 0) {
			if (system_time() > timeout)
				return B_TIMED_OUT;
			spin(10);
		}
		write_reg(device, UART_THR, data[i]);
	}
	return B_OK;
}


//	#pragma mark - H5


static void
slip_put(uint8* buffer, size_t& length, uint8 byte)
{
	if (byte == 0xc0) {
		buffer[length++] = 0xdb;
		buffer[length++] = 0xdc;
	} else if (byte == 0xdb) {
		buffer[length++] = 0xdb;
		buffer[length++] = 0xdd;
	} else
		buffer[length++] = byte;
}


/*!	Sends one H5 packet; \a seq is only used for reliable packets. The caller
	holds device->lock, so that the ack field is current.
*/
static status_t
h5_send(h5rtl* device, uint8 type, bool reliable, uint8 seq,
	const uint8* payload, size_t length)
{
	if (length > 1024)
		return B_BAD_VALUE;

	uint8 header[4];
	header[0] = (reliable ? (seq & 7) | 0x80 : 0)
		| ((device->rxAck & 7) << 3);
	header[1] = type | ((length & 0xf) << 4);
	header[2] = length >> 4;
	header[3] = ~(header[0] + header[1] + header[2]);

	uint8 buffer[2 + 2 * (4 + 1024)];
	size_t bufferLength = 0;
	buffer[bufferLength++] = 0xc0;
	for (size_t i = 0; i < 4; i++)
		slip_put(buffer, bufferLength, header[i]);
	for (size_t i = 0; i < length; i++)
		slip_put(buffer, bufferLength, payload[i]);
	buffer[bufferLength++] = 0xc0;

	MutexLocker txLocker(device->txLock);
	return uart_write(device, buffer, bufferLength);
}


static void
h5_link_message(h5rtl* device, const uint8* message, size_t length)
{
	h5_send(device, H5_LINK, false, 0, message, length);
}


/*!	Sends a reliable packet and waits for its acknowledgement, resending it
	when none comes. One packet at a time: simple, and enough for commands.
*/
static status_t
h5_send_reliable(h5rtl* device, uint8 type, const uint8* payload,
	size_t length)
{
	MutexLocker sendLocker(device->sendLock);
	MutexLocker locker(device->lock);
	if (!device->configured)
		return B_NOT_INITIALIZED;

	uint8 seq = device->txSeq;
	device->txWaiting = true;
	for (int attempt = 0; attempt < H5_RETRIES; attempt++) {
		status_t status = h5_send(device, type, true, seq, payload, length);
		if (status != B_OK) {
			device->txWaiting = false;
			return status;
		}

		bigtime_t timeout = system_time() + H5_TIMEOUT;
		while (device->txWaiting && system_time() < timeout) {
			device->changed.Wait(&device->lock, B_ABSOLUTE_TIMEOUT, timeout);
		}
		if (!device->txWaiting)
			return B_OK;
	}

	device->txWaiting = false;
	LOG("packet %u (type %u) not acknowledged\n", seq, type);
	return B_TIMED_OUT;
}


/*!	Keeps an event for hci_command() while the driver sets the controller
	up; afterwards events and ACL data go to the HCI layer.
	Returns whether the packet is for the HCI layer.
*/
static bool
h5_deliver(h5rtl* device, uint8 type, const uint8* payload, size_t length)
{
	if (device->up)
		return type == H5_EVENT || type == H5_ACL;

	if (type != H5_EVENT || length < 2 || length > sizeof(device->event))
		return false;

	memcpy(device->event, payload, length);
	device->eventLength = length;
	device->eventReady = true;
	device->changed.NotifyAll();
	return false;
}


/*!	Handles one received, unescaped frame. Called with device->lock held.
	Returns whether the payload (\a _payload, \a _length) of type \a _type
	goes to the HCI layer.
*/
static bool
h5_receive_frame(h5rtl* device, const uint8* frame, size_t length,
	uint8* _type, const uint8** _payload, size_t* _length)
{
	if (length < 4 || (uint8)(frame[0] + frame[1] + frame[2] + frame[3])
			!= 0xff) {
		return false;
	}

	bool reliable = (frame[0] & 0x80) != 0;
	bool integrity = (frame[0] & 0x40) != 0;
	uint8 seq = frame[0] & 7;
	uint8 ack = (frame[0] >> 3) & 7;
	uint8 type = frame[1] & 0x0f;
	size_t payloadLength = (frame[1] >> 4) | ((size_t)frame[2] << 4);
	if (length != 4 + payloadLength + (integrity ? 2 : 0))
		return false;
	const uint8* payload = frame + 4;

	if (type == H5_LINK) {
		if (payloadLength < 2)
			return false;
		if (memcmp(payload, kSync, 2) == 0) {
			if (device->configured) {
				// the controller was reset: the link must be set up again
				LOG("controller sent SYNC again: it was reset\n");
				device->configured = false;
				device->synced = false;
				device->changed.NotifyAll();
			}
			h5_link_message(device, kSyncResponse, sizeof(kSyncResponse));
		} else if (memcmp(payload, kSyncResponse, 2) == 0) {
			device->synced = true;
			device->changed.NotifyAll();
		} else if (memcmp(payload, kConfig, 2) == 0) {
			h5_link_message(device, kConfigResponse,
				sizeof(kConfigResponse));
		} else if (memcmp(payload, kConfigResponse, 2) == 0) {
			device->peerConfig = payloadLength > 2 ? payload[2] : 0;
			device->configured = true;
			device->changed.NotifyAll();
		} else if (memcmp(payload, kWakeup, 2) == 0)
			h5_link_message(device, kWoken, sizeof(kWoken));
		return false;
	}

	if (!device->configured)
		return false;

	if (device->txWaiting && ack == ((device->txSeq + 1) & 7)) {
		device->txSeq = ack;
		device->txWaiting = false;
		device->changed.NotifyAll();
	}

	if (!reliable)
		return false;

	bool deliver = false;
	if (seq == device->rxAck) {
		device->rxAck = (device->rxAck + 1) & 7;
		deliver = h5_deliver(device, type, payload, payloadLength);
	}
	// acknowledge also a repeated packet, its first ack got lost
	h5_send(device, H5_ACK, false, 0, NULL, 0);

	*_type = type;
	*_payload = payload;
	*_length = payloadLength;
	return deliver;
}


static void
h5_frame_complete(h5rtl* device)
{
	uint8 type;
	const uint8* payload;
	size_t length;

	MutexLocker locker(device->lock);
	bool deliver = h5_receive_frame(device, device->frame,
		device->frameLength, &type, &payload, &length);
	locker.Unlock();

	// the frame buffer only changes in this thread, so the payload stays
	// valid outside the lock
	if (deliver && sHci != NULL) {
		sHci->PostTransportPacket(device->hciId,
			type == H5_EVENT ? BT_EVENT : BT_ACL, (void*)payload, length);
	}
}


static status_t
rx_thread(void* data)
{
	h5rtl* device = (h5rtl*)data;

	while (!device->stop) {
		status_t status = acquire_sem_etc(device->rxSem, 1, B_RELATIVE_TIMEOUT,
			100000);
		if (status != B_OK && status != B_TIMED_OUT)
			break;

		for (;;) {
			uint8 chunk[256];
			uint32 count = 0;
			cpu_status state = disable_interrupts();
			acquire_spinlock(&device->rxLock);
			while (count < sizeof(chunk) && device->rxCount > 0) {
				chunk[count++] = device->rxRing[device->rxHead];
				device->rxHead = (device->rxHead + 1) % RX_RING_SIZE;
				device->rxCount--;
			}
			release_spinlock(&device->rxLock);
			restore_interrupts(state);
			if (count == 0)
				break;

			for (uint32 i = 0; i < count; i++) {
				uint8 byte = chunk[i];
				if (byte == 0xc0) {
					if (device->inFrame && device->frameLength > 0
						&& !device->frameTooLong) {
						h5_frame_complete(device);
					}
					device->inFrame = true;
					device->frameLength = 0;
					device->escaped = false;
					device->frameTooLong = false;
					continue;
				}
				if (!device->inFrame)
					continue;
				if (device->escaped) {
					device->escaped = false;
					if (byte == 0xdc)
						byte = 0xc0;
					else if (byte == 0xdd)
						byte = 0xdb;
				} else if (byte == 0xdb) {
					device->escaped = true;
					continue;
				}
				if (device->frameLength == MAX_FRAME)
					device->frameTooLong = true;
				else
					device->frame[device->frameLength++] = byte;
			}
		}
	}
	return B_OK;
}


/*!	SYNC until the controller answers, then CONFIG. */
static status_t
h5_link_up(h5rtl* device)
{
	MutexLocker locker(device->lock);
	device->synced = false;
	device->configured = false;
	device->txSeq = 0;
	device->rxAck = 0;
	device->txWaiting = false;

	for (int i = 0; i < 30 && !device->synced; i++) {
		h5_link_message(device, kSync, sizeof(kSync));
		device->changed.Wait(&device->lock, B_RELATIVE_TIMEOUT, 100000);
	}
	if (!device->synced)
		return B_TIMED_OUT;

	for (int i = 0; i < 30 && !device->configured; i++) {
		h5_link_message(device, kConfig, sizeof(kConfig));
		device->changed.Wait(&device->lock, B_RELATIVE_TIMEOUT, 100000);
	}
	if (!device->configured)
		return B_TIMED_OUT;

	LOG("H5 link up, controller config %#x (window %u)\n", device->peerConfig,
		device->peerConfig & 7);
	return B_OK;
}


/*!	Sends an HCI command and waits for its Command Complete event, whose
	parameters (status first) are copied to \a reply.
*/
static status_t
hci_command(h5rtl* device, uint16 opcode, const uint8* parameters,
	uint8 length, uint8* reply, size_t* _replyLength)
{
	uint8 packet[3 + 255];
	packet[0] = opcode & 0xff;
	packet[1] = opcode >> 8;
	packet[2] = length;
	if (length > 0)
		memcpy(packet + 3, parameters, length);

	status_t status = B_OK;
	{
		MutexLocker locker(device->lock);
		device->eventReady = false;
		bool configured = device->configured;
		locker.Unlock();
		if (!configured)
			status = h5_link_up(device);
	}
	if (status == B_OK)
		status = h5_send_reliable(device, H5_COMMAND, packet, 3 + length);
	if (status != B_OK)
		return status;

	MutexLocker locker(device->lock);
	bigtime_t timeout = system_time() + 2000000;
	for (;;) {
		while (!device->eventReady && system_time() < timeout) {
			device->changed.Wait(&device->lock, B_ABSOLUTE_TIMEOUT, timeout);
		}
		if (!device->eventReady)
			return B_TIMED_OUT;
		device->eventReady = false;

		const uint8* event = device->event;
		if (event[0] == HCI_EVENT_COMMAND_COMPLETE && device->eventLength >= 5
			&& (event[3] | (event[4] << 8)) == opcode) {
			size_t replyLength = device->eventLength - 5;
			if (replyLength > *_replyLength)
				replyLength = *_replyLength;
			memcpy(reply, event + 5, replyLength);
			*_replyLength = replyLength;
			return B_OK;
		}
		if (event[0] == HCI_EVENT_COMMAND_STATUS && device->eventLength >= 6
			&& (event[4] | (event[5] << 8)) == opcode) {
			LOG("command %#x: status %#x\n", opcode, event[2]);
			return B_ERROR;
		}
	}
}


//	#pragma mark - setup


static void
power_cycle(h5rtl* device)
{
	// Which of the two pins is enable and which device wake depends on the
	// buffer the firmware returns; both high is "on and awake" either way.
	for (uint32 i = 0; i < device->pinCount; i++)
		device->gpio->set_output(device->pinCommunity[i], device->pin[i], false);
	snooze(200000);
	for (uint32 i = 0; i < device->pinCount; i++)
		device->gpio->set_output(device->pinCommunity[i], device->pin[i], true);
	snooze(500000);
}


/*!	Reads a file from data/firmware/realtek_bt, the non-packaged directory
	first.
*/
static status_t
read_firmware(const char* name, uint8** _data, size_t* _size)
{
	static const directory_which kDirectories[] = {
		B_SYSTEM_NONPACKAGED_DATA_DIRECTORY,
		B_SYSTEM_DATA_DIRECTORY,
	};

	int fd = -1;
	for (size_t i = 0; i < B_COUNT_OF(kDirectories) && fd < 0; i++) {
		char base[B_PATH_NAME_LENGTH];
		if (find_directory(kDirectories[i], -1, false, base, sizeof(base))
				!= B_OK) {
			continue;
		}
		char path[B_PATH_NAME_LENGTH];
		snprintf(path, sizeof(path), "%s/firmware/realtek_bt/%s", base, name);
		fd = open(path, O_RDONLY);
	}
	if (fd < 0)
		return B_ENTRY_NOT_FOUND;

	off_t size = lseek(fd, 0, SEEK_END);
	lseek(fd, 0, SEEK_SET);
	if (size <= 0 || size > RTL_FIRMWARE_MAX) {
		close(fd);
		return B_BAD_DATA;
	}

	uint8* data = (uint8*)malloc(size);
	if (data == NULL) {
		close(fd);
		return B_NO_MEMORY;
	}
	ssize_t bytesRead = read(fd, data, size);
	close(fd);
	if (bytesRead != size) {
		free(data);
		return B_IO_ERROR;
	}

	*_data = data;
	*_size = size;
	return B_OK;
}


static inline uint16
le16(const uint8* data)
{
	return data[0] | (data[1] << 8);
}


static inline uint32
le32(const uint8* data)
{
	return data[0] | (data[1] << 8) | (data[2] << 16)
		| ((uint32)data[3] << 24);
}


/*!	Finds the UART entry (offset 0x000c) of a Realtek configuration file:
	the controller's baud rate code and whether it uses flow control.
*/
static bool
rtl_uart_config(const uint8* config, size_t size, uint32* _baudCode,
	bool* _flowControl)
{
	static const uint8 kSignature[] = { 0x55, 0xab, 0x23, 0x87 };
	if (size < 6 || memcmp(config, kSignature, 4) != 0)
		return false;

	size_t end = 6 + le16(config + 4);
	if (end > size)
		end = size;
	for (size_t position = 6; position + 3 <= end;) {
		uint16 offset = le16(config + position);
		uint8 length = config[position + 2];
		const uint8* data = config + position + 3;
		if (position + 3 + length > end)
			break;
		if (offset == 0x000c && length >= 4) {
			*_baudCode = le32(data);
			*_flowControl = length >= 13 && (data[12] & 0x04) != 0;
			return true;
		}
		position += 3 + length;
	}
	return false;
}


/*!	The baud rates the Realtek codes stand for (Linux btrtl). */
static uint32
rtl_baud_rate(uint32 code)
{
	static const struct {
		uint32	code;
		uint32	rate;
	} kRates[] = {
		{ 0x0252c014, 115200 },
		{ 0x0252c00a, 230400 },
		{ 0x05f75004, 921600 },
		{ 0x00005004, 1000000 },
		{ 0x04928002, 1500000 },
		{ 0x01128002, 1500000 },
		{ 0x00005002, 2000000 },
		{ 0x0000b001, 2500000 },
		{ 0x04928001, 3000000 },
		{ 0x052a6001, 3500000 },
		{ 0x00005001, 4000000 },
	};

	for (size_t i = 0; i < B_COUNT_OF(kRates); i++) {
		if (kRates[i].code == code)
			return kRates[i].rate;
	}
	return 0;
}


/*!	Builds what is downloaded: the patch for this ROM version from the
	"Realtech" epatch file, its last four bytes replaced by the firmware
	version, followed by the configuration file (as Linux btrtl does).
*/
static status_t
rtl_build_patch(const uint8* firmware, size_t firmwareSize,
	const uint8* config, size_t configSize, uint8 romVersion,
	uint8** _patch, size_t* _patchSize)
{
	static const uint8 kExtension[] = { 0x51, 0x04, 0xfd, 0x77 };
	if (firmwareSize < 14 + 4 || memcmp(firmware, "Realtech", 8) != 0
		|| memcmp(firmware + firmwareSize - 4, kExtension, 4) != 0) {
		return B_BAD_DATA;
	}

	// the project ID in the extension section, read backwards
	int32 projectID = -1;
	const uint8* position = firmware + firmwareSize - 4;
	while (position >= firmware + 14 + 3) {
		uint8 opcode = *--position;
		uint8 length = *--position;
		uint8 data = *--position;
		if (opcode == 0xff || length == 0)
			break;
		if (opcode == 0 && length == 1) {
			projectID = data;
			break;
		}
		position -= length;
	}
	if (projectID != RTL_PROJECT_8723B) {
		LOG("firmware is for project %" B_PRId32 ", not the RTL8723B\n",
			projectID);
		return B_BAD_DATA;
	}

	uint32 version = le32(firmware + 8);
	uint16 count = le16(firmware + 12);
	if (14 + 8 * (size_t)count > firmwareSize)
		return B_BAD_DATA;

	for (uint16 i = 0; i < count; i++) {
		if (le16(firmware + 14 + 2 * i) != romVersion + 1)
			continue;

		uint16 length = le16(firmware + 14 + 2 * count + 2 * i);
		uint32 offset = le32(firmware + 14 + 4 * count + 4 * i);
		if (length < 4 || offset > firmwareSize
			|| length > firmwareSize - offset) {
			return B_BAD_DATA;
		}

		uint8* patch = (uint8*)malloc(length + configSize);
		if (patch == NULL)
			return B_NO_MEMORY;
		memcpy(patch, firmware + offset, length);
		memcpy(patch + length - 4, firmware + 8, 4);
		memcpy(patch + length, config, configSize);

		LOG("patch version %#" B_PRIx32 " for chip %u: %u bytes, with %"
			B_PRIuSIZE " bytes of configuration\n", version, romVersion + 1,
			length, configSize);
		*_patch = patch;
		*_patchSize = length + configSize;
		return B_OK;
	}

	LOG("firmware has no patch for chip %u\n", romVersion + 1);
	return B_BAD_DATA;
}


static status_t
rtl_download(h5rtl* device, const uint8* patch, size_t size)
{
	size_t count = (size + RTL_FRAGMENT - 1) / RTL_FRAGMENT;
	for (size_t i = 0; i < count; i++) {
		uint8 fragment[1 + RTL_FRAGMENT];
		size_t length = i + 1 < count ? RTL_FRAGMENT : size - i * RTL_FRAGMENT;

		// indices run 0 to 0x7f, then 1 to 0x7f again; bit 7 marks the last
		fragment[0] = i > 0x7f ? (i & 0x7f) + 1 : i;
		if (i + 1 == count)
			fragment[0] |= 0x80;
		memcpy(fragment + 1, patch + i * RTL_FRAGMENT, length);

		uint8 reply[8];
		size_t replyLength = sizeof(reply);
		status_t status = hci_command(device, RTL_DOWNLOAD, fragment,
			1 + length, reply, &replyLength);
		if (status == B_OK && (replyLength < 1 || reply[0] != 0))
			status = B_ERROR;
		if (status != B_OK) {
			LOG("download of fragment %" B_PRIuSIZE " of %" B_PRIuSIZE
				" failed: %s\n", i, count, strerror(status));
			return status;
		}
	}
	return B_OK;
}


/*!	Loads the patch: first the controller and then the UART go to the baud
	rate of the configuration, then the patch is downloaded.
*/
static status_t
rtl_setup(h5rtl* device, uint8 romVersion)
{
	uint8* firmware = NULL;
	uint8* config = NULL;
	uint8* patch = NULL;
	size_t firmwareSize, configSize, patchSize;

	status_t status = read_firmware(RTL_FIRMWARE, &firmware, &firmwareSize);
	if (status == B_OK)
		status = read_firmware(RTL_CONFIG, &config, &configSize);
	if (status != B_OK) {
		LOG("cannot read %s and %s: %s\n", RTL_FIRMWARE, RTL_CONFIG,
			strerror(status));
	}
	if (status == B_OK) {
		status = rtl_build_patch(firmware, firmwareSize, config, configSize,
			romVersion, &patch, &patchSize);
	}

	uint32 baudCode = 0;
	bool flowControl = false;
	uint32 baudRate = 0;
	if (status == B_OK
		&& rtl_uart_config(config, configSize, &baudCode, &flowControl)) {
		baudRate = rtl_baud_rate(baudCode);
	}
	// the 48 MHz UART clock only divides some rates closely enough
	if (baudRate != 0) {
		uint32 divisor = (UART_CLOCK + 8 * baudRate) / (16 * baudRate);
		if (divisor == 0 || (UART_CLOCK / (16 * divisor)) / (baudRate / 100)
				< 98 || (UART_CLOCK / (16 * divisor)) / (baudRate / 100)
				> 102) {
			LOG("cannot make %" B_PRIu32 " baud, staying at %" B_PRIu32 "\n",
				baudRate, device->baudRate);
			baudRate = 0;
		}
	}

	if (status == B_OK && baudRate != 0 && baudRate != device->baudRate) {
		uint8 code[4] = { (uint8)baudCode, (uint8)(baudCode >> 8),
			(uint8)(baudCode >> 16), (uint8)(baudCode >> 24) };
		uint8 reply[8];
		size_t replyLength = sizeof(reply);
		status = hci_command(device, RTL_SET_BAUD_RATE, code, sizeof(code),
			reply, &replyLength);
		if (status == B_OK) {
			snooze(100000);
			{
				MutexLocker txLocker(device->txLock);
				device->baudRate = baudRate;
				uart_set_line(device, baudRate, device->evenParity);
				uint32 mcr = MCR_DTR | MCR_RTS | MCR_OUT2;
				if (flowControl)
					mcr |= MCR_AUTO_FLOW;
				write_reg(device, UART_MCR, mcr);
			}
			LOG("flow control %s\n", flowControl ? "on" : "off");
		} else
			LOG("setting %" B_PRIu32 " baud: %s\n", baudRate, strerror(status));
	}

	if (status == B_OK) {
		bigtime_t start = system_time();
		status = rtl_download(device, patch, patchSize);
		if (status == B_OK) {
			LOG("patch loaded in %" B_PRIdBIGTIME " ms\n",
				(system_time() - start) / 1000);
		}
	}

	free(patch);
	free(config);
	free(firmware);
	return status;
}


static status_t
setup_thread(void* data)
{
	h5rtl* device = (h5rtl*)data;

	power_cycle(device);

	status_t status = h5_link_up(device);
	if (status != B_OK) {
		LOG("no H5 link: %" B_PRIu32 " bytes received, %" B_PRIu32
			" line errors, %" B_PRIu32 " lost\n", device->rxTotal,
			device->rxErrors, device->rxLost);
		return status;
	}

	uint8 reply[64];
	size_t replyLength = sizeof(reply);
	status = hci_command(device, HCI_READ_LOCAL_VERSION, NULL, 0, reply,
		&replyLength);
	if (status != B_OK || replyLength < 9
		|| (reply[7] | (reply[8] << 8)) != RTL_LMP_8723B) {
		LOG("not an RTL8723B: %s\n", strerror(status));
		return B_DEVICE_NOT_FOUND;
	}
	LOG("HCI version %u revision %#x, LMP version %u subversion %#x\n",
		reply[1], reply[2] | (reply[3] << 8), reply[4],
		reply[7] | (reply[8] << 8));

	replyLength = sizeof(reply);
	status = hci_command(device, RTL_READ_ROM_VERSION, NULL, 0, reply,
		&replyLength);
	if (status != B_OK || replyLength < 2 || reply[0] != 0) {
		LOG("Read ROM Version: %s\n", strerror(status));
		return B_ERROR;
	}
	LOG("ROM version %u\n", reply[1]);

	status = rtl_setup(device, reply[1]);
	if (status != B_OK)
		return status;

	// give the patch time to start before the next command
	snooze(50000);

	replyLength = sizeof(reply);
	status = hci_command(device, HCI_READ_LOCAL_VERSION, NULL, 0, reply,
		&replyLength);
	if (status == B_OK && replyLength >= 9) {
		LOG("patched: HCI revision %#x, LMP subversion %#x\n",
			reply[2] | (reply[3] << 8), reply[7] | (reply[8] << 8));
	} else
		LOG("Read Local Version after the patch: %s\n", strerror(status));

	replyLength = sizeof(reply);
	status = hci_command(device, HCI_READ_BD_ADDR, NULL, 0, reply,
		&replyLength);
	if (status == B_OK && replyLength >= 7) {
		LOG("address %02x:%02x:%02x:%02x:%02x:%02x\n", reply[6], reply[5],
			reply[4], reply[3], reply[2], reply[1]);
	}

	LOG("%" B_PRIu32 " bytes received, %" B_PRIu32 " line errors, %" B_PRIu32
		" lost\n", device->rxTotal, device->rxErrors, device->rxLost);

	device->ready = true;
	status = sDeviceManager->publish_device(device->node, H5RTL_PUBLISH_PATH,
		H5RTL_DEVICE_MODULE_NAME);
	LOG("publishing %s: %s\n", H5RTL_PUBLISH_PATH, strerror(status));
	return status;
}


//	#pragma mark - ACPI resources


static acpi_status
collect_bth_resources(acpi_resource* resource, void* context)
{
	h5rtl* device = (h5rtl*)context;

	if (resource->Type == ACPI_RESOURCE_TYPE_SERIAL_BUS
		&& resource->Data.CommonSerialBus.Type
			== ACPI_RESOURCE_SERIAL_TYPE_UART) {
		const ACPI_RESOURCE_UART_SERIALBUS& uart
			= resource->Data.UartSerialBus;
		device->baudRate = uart.DefaultBaudRate;
		device->evenParity = uart.Parity == ACPI_UART_PARITY_EVEN;
		if (uart.ResourceSource.StringPtr != NULL) {
			strlcpy(device->uartPath, uart.ResourceSource.StringPtr,
				sizeof(device->uartPath));
		}
		return AE_OK;
	}

	if (resource->Type != ACPI_RESOURCE_TYPE_GPIO
		|| resource->Data.Gpio.ConnectionType != ACPI_RESOURCE_GPIO_TYPE_IO
		|| resource->Data.Gpio.PinTableLength < 1
		|| resource->Data.Gpio.ResourceSource.StringPtr == NULL
		|| device->pinCount == 2) {
		return AE_OK;
	}

	const ACPI_RESOURCE_GPIO& gpio = resource->Data.Gpio;
	acpi_handle controller;
	acpi_object_type uid;
	if (device->acpi->get_handle(NULL, gpio.ResourceSource.StringPtr,
			&controller) != B_OK
		|| device->acpi->evaluate_object(controller, "_UID", NULL, &uid,
			sizeof(uid)) != B_OK
		|| uid.object_type != ACPI_TYPE_INTEGER) {
		return AE_OK;
	}

	uint32 index = device->pinCount++;
	snprintf(device->pinCommunity[index], sizeof(device->pinCommunity[index]),
		"%" B_PRIu64, uid.integer.integer);
	device->pin[index] = gpio.PinTable[0];
	return AE_OK;
}


static acpi_status
collect_uart_resources(acpi_resource* resource, void* context)
{
	physical_entry* entry = (physical_entry*)context;

	if (resource->Type == ACPI_RESOURCE_TYPE_FIXED_MEMORY32) {
		entry[0].address = resource->Data.FixedMemory32.Address;
		entry[0].size = resource->Data.FixedMemory32.AddressLength;
	} else if (resource->Type == ACPI_RESOURCE_TYPE_EXTENDED_IRQ)
		entry[1].address = resource->Data.ExtendedIrq.Interrupt;
	else if (resource->Type == ACPI_RESOURCE_TYPE_IRQ)
		entry[1].address = resource->Data.Irq.Interrupt;
	return AE_OK;
}


//	#pragma mark - HCI transport


/*!	Sends a command or ACL packet that came from the HCI layer. */
static status_t
send_buffer(hci_id id, net_buffer* buffer, uint8 type)
{
	h5rtl* device = sDevice;
	status_t status = B_ERROR;
	if (device != NULL && device->up && id == device->hciId
		&& buffer->size <= 1024) {
		uint8 packet[1024];
		status = sBufferModule->read(buffer, 0, packet, buffer->size);
		if (status == B_OK)
			status = h5_send_reliable(device, type, packet, buffer->size);
	}
	sBufferModule->free(buffer);
	return status;
}


static status_t
send_command(hci_id id, net_buffer* buffer)
{
	return send_buffer(id, buffer, H5_COMMAND);
}


static status_t
send_acl(hci_id id, net_buffer* buffer)
{
	return send_buffer(id, buffer, H5_ACL);
}


static status_t
send_sco(hci_id id, net_buffer* buffer)
{
	// shortcut: no SCO (voice) yet, add it with a headset
	sBufferModule->free(buffer);
	return B_NOT_SUPPORTED;
}


//	#pragma mark - device module


static status_t
h5rtl_init_device(void* driverCookie, void** _deviceCookie)
{
	*_deviceCookie = driverCookie;
	return B_OK;
}


static void
h5rtl_uninit_device(void* deviceCookie)
{
}


/*!	bluetooth_server opens the device; the first open registers it with the
	HCI layer, as h2generic does.
*/
static status_t
h5rtl_open(void* deviceCookie, const char* path, int openMode, void** _cookie)
{
	h5rtl* device = (h5rtl*)deviceCookie;
	if (!device->ready)
		return B_NOT_ALLOWED;

	MutexLocker locker(device->lock);
	if (device->openCount == 0) {
		if (sHci == NULL
			&& get_module(BT_HCI_MODULE_NAME, (module_info**)&sHci) != B_OK) {
			sHci = NULL;
			return B_ERROR;
		}
		if (sBufferModule == NULL
			&& get_module(NET_BUFFER_MODULE_NAME,
				(module_info**)&sBufferModule) != B_OK) {
			sBufferModule = NULL;
			return B_ERROR;
		}

		device->hooks.SendCommand = send_command;
		device->hooks.SendACL = send_acl;
		device->hooks.SendSCO = send_sco;
		device->hooks.SendESCO = send_sco;
		device->hooks.DeliverStatistics = NULL;
		device->hooks.kind = H5;

		bluetooth_device* bluetoothDevice;
		status_t status = sHci->RegisterDriver(&device->hooks,
			&bluetoothDevice);
		if (status != B_OK)
			return status;
		device->hciId = bluetoothDevice->index;
		sDevice = device;
		LOG("registered as HCI device %" B_PRId32 "\n", device->hciId);
	}
	device->openCount++;
	*_cookie = device;
	return B_OK;
}


static status_t
h5rtl_close(void* cookie)
{
	return B_OK;
}


static status_t
h5rtl_free(void* cookie)
{
	h5rtl* device = (h5rtl*)cookie;
	MutexLocker locker(device->lock);
	if (--device->openCount == 0) {
		device->up = false;
		sDevice = NULL;
		sHci->UnregisterDriver(device->hciId);
	}
	return B_OK;
}


static status_t
h5rtl_read(void* cookie, off_t position, void* buffer, size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


static status_t
h5rtl_write(void* cookie, off_t position, const void* buffer,
	size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


static status_t
h5rtl_control(void* cookie, uint32 op, void* buffer, size_t length)
{
	h5rtl* device = (h5rtl*)cookie;

	if (!IS_USER_ADDRESS(buffer))
		return B_BAD_ADDRESS;

	switch (op) {
		case ISSUE_BT_COMMAND:
		{
			uint8 command[3 + 255];
			if (length < 3 || length > sizeof(command))
				return B_BAD_VALUE;
			if (user_memcpy(command, buffer, length) != B_OK)
				return B_BAD_ADDRESS;
			return h5_send_reliable(device, H5_COMMAND, command, length);
		}

		case GET_HCI_ID:
			return user_memcpy(buffer, &device->hciId, sizeof(hci_id));

		case BT_UP:
		{
			MutexLocker locker(device->lock);
			device->up = true;
			return B_OK;
		}
	}

	return B_DEV_INVALID_IOCTL;
}


//	#pragma mark - driver module


static float
h5rtl_supports_device(device_node* parent)
{
	const char* bus;
	if (sDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false)
			!= B_OK
		|| strcmp(bus, "acpi") != 0) {
		return 0.0f;
	}

	const char* hid;
	if (sDeviceManager->get_attr_string(parent, ACPI_DEVICE_HID_ITEM, &hid,
			false) != B_OK
		|| strcmp(hid, "OBDA8723") != 0) {
		return 0.0f;
	}

	return 0.6f;
}


static status_t
h5rtl_register_device(device_node* node)
{
	device_attr attributes[] = {
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE,
			{ .string = "Realtek RTL8723BS Bluetooth (UART)" }},
		{ NULL }
	};

	return sDeviceManager->register_node(node, H5RTL_DRIVER_MODULE_NAME,
		attributes, NULL, NULL);
}


static void
free_device(h5rtl* device)
{
	device->stop = true;
	if (device->setupThread >= 0) {
		status_t result;
		wait_for_thread(device->setupThread, &result);
	}
	if (device->rxThread >= 0) {
		status_t result;
		wait_for_thread(device->rxThread, &result);
	}
	if (device->interruptInstalled) {
		write_reg(device, UART_IER, 0);
		remove_io_interrupt_handler(device->irq, uart_interrupt, device);
	}
	if (device->registersArea >= 0)
		delete_area(device->registersArea);
	if (device->rxSem >= 0)
		delete_sem(device->rxSem);
	if (device->gpio != NULL)
		put_module(BAYTRAIL_GPIO_PINS_MODULE_NAME);
	if (device->acpi != NULL)
		put_module(B_ACPI_MODULE_NAME);
	mutex_destroy(&device->lock);
	mutex_destroy(&device->txLock);
	mutex_destroy(&device->sendLock);
	delete device;
}


static status_t
h5rtl_init_driver(device_node* node, void** _driverCookie)
{
	h5rtl* device = new(std::nothrow) h5rtl();
	if (device == NULL)
		return B_NO_MEMORY;

	device->node = node;
	device->registersArea = -1;
	device->rxThread = -1;
	device->setupThread = -1;
	device->baudRate = 115200;
	B_INITIALIZE_SPINLOCK(&device->rxLock);
	mutex_init(&device->lock, "h5rtl");
	mutex_init(&device->txLock, "h5rtl transmit");
	mutex_init(&device->sendLock, "h5rtl send");
	device->changed.Init(device, "h5rtl");
	device->rxSem = create_sem(0, "h5rtl receive");

	status_t status = device->rxSem;
	if (status >= B_OK) {
		status = get_module(BAYTRAIL_GPIO_PINS_MODULE_NAME,
			(module_info**)&device->gpio);
		if (status != B_OK)
			device->gpio = NULL;
	}
	if (status >= B_OK) {
		status = get_module(B_ACPI_MODULE_NAME, (module_info**)&device->acpi);
		if (status != B_OK)
			device->acpi = NULL;
	}
	if (status < B_OK) {
		free_device(device);
		return status;
	}

	device_node* parent = sDeviceManager->get_parent_node(node);
	acpi_device_module_info* acpi;
	acpi_device acpiCookie;
	status = sDeviceManager->get_driver(parent, (driver_module_info**)&acpi,
		(void**)&acpiCookie);
	if (status == B_OK) {
		status = acpi->walk_resources(acpiCookie, (char*)"_CRS",
			collect_bth_resources, device);
	}
	sDeviceManager->put_node(parent);

	// the UART itself: power, registers and interrupt
	physical_entry uart[2];
	memset(uart, 0, sizeof(uart));
	acpi_handle uartHandle;
	if (status == B_OK && (device->uartPath[0] == '\0' || device->pinCount == 0))
		status = B_ENTRY_NOT_FOUND;
	if (status == B_OK) {
		status = device->acpi->get_handle(NULL, device->uartPath,
			&uartHandle);
	}
	if (status == B_OK) {
		device->acpi->evaluate_method(uartHandle, "_PS0", NULL, NULL);
		status = device->acpi->walk_resources(uartHandle, (char*)"_CRS",
			collect_uart_resources, uart);
	}
	if (status == B_OK && (uart[0].address == 0 || uart[0].size < 0x1000
			|| uart[1].address == 0)) {
		status = B_ENTRY_NOT_FOUND;
	}
	if (status == B_OK) {
		void* registers;
		device->registersArea = map_physical_memory("h5rtl uart",
			uart[0].address, uart[0].size, B_ANY_KERNEL_BLOCK_ADDRESS,
			B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &registers);
		status = device->registersArea >= 0 ? B_OK : device->registersArea;
		device->registers = (addr_t)registers;
	}
	if (status != B_OK) {
		LOG("no usable UART or pins: %s\n", strerror(status));
		free_device(device);
		return status;
	}

	LOG("%s at %#" B_PRIxPHYSADDR ", IRQ %" B_PRIu64 ", %" B_PRIu32
		" baud %s parity; pins %s/%" B_PRIu32 " and %s/%" B_PRIu32 "\n",
		device->uartPath, uart[0].address, (uint64)uart[1].address,
		device->baudRate, device->evenParity ? "even" : "no",
		device->pinCommunity[0], device->pin[0],
		device->pinCount > 1 ? device->pinCommunity[1] : "-",
		device->pinCount > 1 ? device->pin[1] : 0);

	device->irq = uart[1].address;
	uart_init(device);

	status = install_io_interrupt_handler(device->irq, uart_interrupt, device,
		0);
	if (status == B_OK) {
		device->interruptInstalled = true;
		write_reg(device, UART_IER, IER_RX | IER_LINE);

		device->rxThread = spawn_kernel_thread(rx_thread, "h5rtl receive",
			B_REAL_TIME_DISPLAY_PRIORITY, device);
		status = device->rxThread >= 0 ? B_OK : device->rxThread;
	}
	if (status == B_OK) {
		device->setupThread = spawn_kernel_thread(setup_thread, "h5rtl setup",
			B_NORMAL_PRIORITY, device);
		status = device->setupThread >= 0 ? B_OK : device->setupThread;
	}
	if (status != B_OK) {
		LOG("cannot start: %s\n", strerror(status));
		free_device(device);
		return status;
	}
	resume_thread(device->rxThread);
	resume_thread(device->setupThread);

	*_driverCookie = device;
	return B_OK;
}


static void
h5rtl_uninit_driver(void* driverCookie)
{
	free_device((h5rtl*)driverCookie);
}


static device_module_info sH5rtlDeviceModule = {
	{
		H5RTL_DEVICE_MODULE_NAME,
		0,
		NULL
	},

	h5rtl_init_device,
	h5rtl_uninit_device,
	NULL,	// remove

	h5rtl_open,
	h5rtl_close,
	h5rtl_free,
	h5rtl_read,
	h5rtl_write,
	NULL,	// io
	h5rtl_control,

	NULL,	// select
	NULL	// deselect
};


static driver_module_info sH5rtlDriverModule = {
	{
		H5RTL_DRIVER_MODULE_NAME,
		0,
		NULL
	},

	h5rtl_supports_device,
	h5rtl_register_device,
	h5rtl_init_driver,
	h5rtl_uninit_driver,
	NULL,	// register_child_devices
	NULL,	// rescan
	NULL	// removed
};


module_dependency module_dependencies[] = {
	{ B_DEVICE_MANAGER_MODULE_NAME, (module_info**)&sDeviceManager },
	{ NULL }
};


module_info* modules[] = {
	(module_info*)&sH5rtlDriverModule,
	(module_info*)&sH5rtlDeviceModule,
	NULL
};
