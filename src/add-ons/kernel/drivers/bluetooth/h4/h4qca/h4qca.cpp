/*
 * Copyright 2026, air/OS. All rights reserved.
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	The Bluetooth half of a Qualcomm Atheros QCA9377 behind UART A of an
	Amlogic S905X, speaking HCI with H4 framing (a type byte in front of every
	packet). The Wi-Fi half is on SDIO, atheros10kwifi drives it.

	The controller is set up when the device is opened: it is switched on,
	told to go faster, loaded with its firmware, and then registered with the
	HCI layer, which gets every complete packet without its type byte. Voice
	(SCO) packets have nowhere to go in this stack and are dropped. It is
	switched off again when the device is closed.

	The vendor commands are those of Qualcomm's hw_rome.c in Android's
	hardware/qcom/bt (libbt-vendor, Apache-2.0); no code is from there. The H4
	framing and the device hooks are those of h4bcm.
*/


#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <ByteOrder.h>
#include <Drivers.h>
#include <FindDirectory.h>
#include <KernelExport.h>
#include <bus/FDT.h>
#include <device_manager.h>
#include <kernel.h>
#include <lock.h>
#include <net_buffer.h>
#include <util/AutoLock.h>
#include <util/list.h>

#include <bluetooth/HCI/btHCI.h>
#include <bluetooth/HCI/btHCI_acl.h>
#include <bluetooth/HCI/btHCI_transport.h>

#include "meson_uart.h"
#include "qca_firmware.h"

extern "C" {
#include <libfdt_env.h>
#include <fdt.h>
#include <libfdt.h>
};


#define DRIVER_MODULE_NAME	"drivers/bluetooth/h4/h4qca/driver_v1"
#define DEVICE_MODULE_NAME	"drivers/bluetooth/h4/h4qca/device_v1"
#define DEVICE_PATH			"bluetooth/h4/h4qca/0"
#define FIRMWARE_DIRECTORY	"/firmware/h4qca/"

#define H4_COMMAND			0x01
#define H4_ACL				0x02
#define H4_SCO				0x03
#define H4_EVENT			0x04

#define HCI_RESET					0x0c03
#define HCI_READ_BUFFER_SIZE		0x1005
#define HCI_READ_BD_ADDR			0x1009
#define HCI_QCA_DOWNLOAD			0xfc00
#define  DOWNLOAD_VERSION			0x19
#define  DOWNLOAD_TLV				0x1e
#define HCI_QCA_SET_RATE			0xfc48
#define HCI_EVENT_DISCONNECTED		0x05
#define HCI_EVENT_COMMAND_COMPLETE	0x0e
#define HCI_EVENT_COMPLETED_PACKETS	0x13
#define HCI_EVENT_VENDOR			0xff
#define  VENDOR_VERSION				0x02
#define  VENDOR_TLV					0x04

#define MAX_FIRMWARE_SIZE			(1024 * 1024)
#define MAX_TLV_SEGMENT				243

// include/dt-bindings/gpio/meson-gxl-gpio.h: GPIOX_17
static const uint32 kBluetoothEnablePin = 96;

static const bigtime_t kCommandTimeout = 2000000;

// what may wait for the controller before the L2CAP layer holds its data back
static const int32 kMaxQueuedPackets = 256;

// The speeds to try, with their codes for the controller. It starts at
// 115200, too slow for sound. 2 MBit/s is the fastest one that both sides
// reach exactly.
static const struct {
	uint32	rate;
	uint8	code;
} kSpeeds[] = {
	{ 2000000, 0x0d },
	{ 1000000, 0x0b },
	{ 115200, 0x00 }
};


struct h4qca_driver {
	device_node*	node;
	uint64			registers;
	uint32			interrupt;
};


device_manager_info* gDeviceManager;
extern void* gFDT;

static bt_hci_module_info* sHci;
static net_buffer_module_info* sBuffers;

// There is one UART A, so the rest of the state is static.
static mutex sLock = MUTEX_INITIALIZER("h4qca");
static mutex sSendLock = MUTEX_INITIALIZER("h4qca send");
static bool sOpen;
static int32 sReady;			// set up; packets go up to the HCI layer
static hci_id sHciId = -1;
static bt_hci_statistics sStatistics;
static uint8 sSendBuffer[1 + HCI_MAX_FRAME_SIZE];

// The data on its way to the controller. A thread sends it, as long as the
// controller has room for it.
static mutex sDataLock = MUTEX_INITIALIZER("h4qca data");
static struct list sQueue;			// of net_buffers
static int32 sQueued;
static int32 sMaxPackets;			// the controller's room
static uint16 sMaxPacketSize;
static int32 sRoom;					// what is left of it
static uint16 sPending[0x1000];		// packets in the controller, by handle
static bluetooth_device* sDevice;
static sem_id sDataSem = -1;
static thread_id sDataThread = -1;

// the receiving side's state: the packet being put together
static uint8 sPacket[HCI_MAX_FRAME_SIZE];
static uint8 sType;
static size_t sHave;
static size_t sHeaderSize;
static size_t sWanted;

// the event that send_command() waits for: its first bytes behind the length
static mutex sSetupLock = MUTEX_INITIALIZER("h4qca setup");
static sem_id sSetupSem = -1;
static uint8 sAwaitedCode;		// 0: none
static uint8 sAwaitedStart[3];
static size_t sAwaitedStartSize;
static uint8 sSetupEvent[HCI_MAX_EVENT_SIZE];
static size_t sSetupEventSize;

// the last bytes that came in during the setup, for the log
static uint8 sReceived[128];
static size_t sReceivedSize;


//	#pragma mark - flow control


static void
set_queued_locked(int32 count)
{
	sQueued = count;
	sDevice->aclRoom = max_c(0, kMaxQueuedPackets - count);
}


static uint16
packet_handle(net_buffer* buffer)
{
	uint8 header[2] = {};
	sBuffers->read(buffer, 0, header, sizeof(header));
	return (header[0] | header[1] << 8) & 0x0fff;
}


/*!	Drops the queued packets for \a handle, or all if it is -1. */
static void
drop_packets_locked(int32 handle)
{
	net_buffer* next = (net_buffer*)list_get_first_item(&sQueue);
	while (net_buffer* buffer = next) {
		next = (net_buffer*)list_get_next_item(&sQueue, buffer);
		if (handle >= 0 && packet_handle(buffer) != handle)
			continue;
		list_remove_item(&sQueue, buffer);
		set_queued_locked(sQueued - 1);
		sBuffers->free(buffer);
	}
}


/*!	HCI flow control (Core Specification, Vol 4, Part E 4.1.1): the controller
	has room for a number of data packets, and tells with Number Of Completed
	Packets when it has sent some. It does not count those of a link that
	ended, nor those before a reset.

	shortcut: an LE link takes from the same room, though the controller may
	have separate, fewer buffers for it. Input devices are sent one short
	packet at a time; count them apart when something sends more over LE.
*/
static void
count_completed_packets(const uint8* event, size_t length)
{
	MutexLocker locker(sDataLock);
	const uint8* data = event + 2;
	length -= 2;

	if (event[0] == HCI_EVENT_COMPLETED_PACKETS && length >= 1) {
		for (size_t i = 0; i < data[0] && 1 + 4 * (i + 1) <= length; i++) {
			const uint8* entry = data + 1 + 4 * i;
			uint16 handle = (entry[0] | entry[1] << 8) & 0x0fff;
			uint16 count = min_c(entry[2] | entry[3] << 8, sPending[handle]);
			sPending[handle] -= count;
			sRoom += count;
		}
	} else if (event[0] == HCI_EVENT_DISCONNECTED && length >= 3
		&& data[0] == 0) {
		uint16 handle = (data[1] | data[2] << 8) & 0x0fff;
		sRoom += sPending[handle];
		sPending[handle] = 0;
		drop_packets_locked(handle);
	} else if (event[0] == HCI_EVENT_COMMAND_COMPLETE && length >= 3
		&& (data[1] | data[2] << 8) == HCI_RESET) {
		memset(sPending, 0, sizeof(sPending));
		sRoom = sMaxPackets;
		drop_packets_locked(-1);
	} else
		return;

	release_sem(sDataSem);
}


//	#pragma mark - receiving


/*!	One complete packet without its type byte. */
static void
deliver(uint8 type, uint8* data, size_t length)
{
	sStatistics.successfulRX++;
	if (atomic_get(&sReady) != 0) {
		if (type == H4_EVENT)
			count_completed_packets(data, length);
		sHci->PostTransportPacket(sHciId, type == H4_EVENT ? BT_EVENT : BT_ACL,
			data, length);
		return;
	}

	// for send_command()
	MutexLocker locker(sSetupLock);
	if (type == H4_EVENT && sAwaitedCode != 0 && data[0] == sAwaitedCode
		&& length <= sizeof(sSetupEvent) && length >= 2 + sAwaitedStartSize
		&& memcmp(data + 2 + (sAwaitedCode == HCI_EVENT_COMMAND_COMPLETE),
			sAwaitedStart, sAwaitedStartSize) == 0) {
		memcpy(sSetupEvent, data, length);
		sSetupEventSize = length;
		sAwaitedCode = 0;
		release_sem(sSetupSem);
	}
}


/*!	Cuts the bytes from the UART into packets. A packet that stops coming
	for 100 ms (\a data is NULL) is dropped, so that a byte lost or garbage
	at power-up cannot leave the framing out of step for good.
*/
static void
receive(const uint8* data, size_t length)
{
	if (data == NULL) {
		if (sType != 0) {
			sStatistics.errorRX++;
			sType = 0;
		}
		return;
	}

	if (atomic_get(&sReady) == 0) {
		MutexLocker locker(sSetupLock);
		size_t size = min_c(length, sizeof(sReceived));
		size_t keep = min_c(sReceivedSize, sizeof(sReceived) - size);
		memmove(sReceived, sReceived + sReceivedSize - keep, keep);
		memcpy(sReceived + keep, data + length - size, size);
		sReceivedSize = keep + size;
	}

	for (size_t i = 0; i < length; i++) {
		uint8 byte = data[i];
		sStatistics.bytesRX++;

		if (sType == 0) {
			// between packets: a type byte
			if (byte == H4_EVENT)
				sHeaderSize = 2;
			else if (byte == H4_ACL)
				sHeaderSize = 4;
			else if (byte == H4_SCO)
				sHeaderSize = 3;
			else {
				// out of step; the next known type byte ends it
				sStatistics.errorRX++;
				continue;
			}
			sType = byte;
			sHave = 0;
			sWanted = sHeaderSize;
			continue;
		}

		if (sHave < sizeof(sPacket))
			sPacket[sHave] = byte;
		sHave++;

		if (sHave == sHeaderSize) {
			size_t payload;
			if (sType == H4_EVENT)
				payload = sPacket[1];
			else if (sType == H4_ACL)
				payload = sPacket[2] | (sPacket[3] << 8);
			else
				payload = sPacket[2];
			sWanted = sHeaderSize + payload;
		}

		if (sHave == sWanted) {
			if (sWanted > sizeof(sPacket))
				sStatistics.errorRX++;
			else if (sType != H4_SCO)
				deliver(sType, sPacket, sWanted);
			sType = 0;
		}
	}
}


//	#pragma mark - sending


/*!	Sends the \a length bytes that are in sSendBuffer behind the type. */
static status_t
send_packet_locked(uint8 type, size_t length)
{
	ASSERT_LOCKED_MUTEX(&sSendLock);

	sSendBuffer[0] = type;
	status_t status = meson_uart_send(sSendBuffer, length + 1);
	if (status != B_OK) {
		sStatistics.errorTX++;
		return status;
	}
	sStatistics.bytesTX += length + 1;
	sStatistics.successfulTX++;
	return B_OK;
}


/*!	Sends a command or a data packet. */
static status_t
send_buffer(net_buffer* buffer)
{
	MutexLocker locker(sSendLock);
	if (atomic_get(&sReady) == 0)
		return B_DEV_NOT_READY;
	size_t size = buffer->size;
	if (size > HCI_MAX_FRAME_SIZE)
		return B_BAD_VALUE;
	status_t status = sBuffers->read(buffer, 0, sSendBuffer + 1, size);
	if (status != B_OK)
		return status;
	return send_packet_locked(buffer->protocol == BT_COMMAND
		? H4_COMMAND : H4_ACL, size);
}


static net_buffer*
next_data_packet()
{
	MutexLocker locker(sDataLock);
	if (sRoom == 0)
		return NULL;
	net_buffer* buffer = (net_buffer*)list_remove_head_item(&sQueue);
	if (buffer != NULL) {
		set_queued_locked(sQueued - 1);
		sRoom--;
		sPending[packet_handle(buffer)]++;
	}
	return buffer;
}


static status_t
data_thread(void*)
{
	while (acquire_sem(sDataSem) == B_OK) {
		while (net_buffer* buffer = next_data_packet()) {
			if (send_buffer(buffer) != B_OK) {
				// the controller did not get it, and will not count it
				MutexLocker locker(sDataLock);
				uint16 handle = packet_handle(buffer);
				if (sPending[handle] > 0) {
					sPending[handle]--;
					sRoom++;
				}
			}
			sBuffers->free(buffer);
		}
	}
	return B_OK;
}


/*!	The HCI layer's hook. Commands stay the caller's; data is the
	transport's to free, sent or not.
*/
static status_t
send_hook(hci_id id, net_buffer* buffer)
{
	if (buffer->protocol == BT_COMMAND)
		return id == sHciId ? send_buffer(buffer) : B_DEV_NOT_READY;
	if (buffer->protocol != BT_ACL)
		return B_NOT_SUPPORTED;

	MutexLocker locker(sDataLock);
	if (id != sHciId || atomic_get(&sReady) == 0) {
		sBuffers->free(buffer);
		return B_DEV_NOT_READY;
	}
	list_add_item(&sQueue, buffer);
	set_queued_locked(sQueued + 1);
	release_sem_etc(sDataSem, 1, B_DO_NOT_RESCHEDULE);
	return B_OK;
}


static bt_hci_transport_hooks sHooks = {
	&send_hook,
	&send_hook,
	&send_hook,
	NULL,
	NULL,
	H4
};


//	#pragma mark - setting up the controller


/*!	Sends a command during the setup. If \a eventCode is not 0, waits for the
	event with that code that starts with the \a startSize bytes at \a start
	(for a Command Complete event: behind the number of packets), and leaves
	it in sSetupEvent.
*/
static status_t
send_command(uint16 opcode, const void* parameters, uint8 length,
	uint8 eventCode, const uint8* start, size_t startSize)
{
	// nothing left over from an event that came too late
	while (acquire_sem_etc(sSetupSem, 1, B_RELATIVE_TIMEOUT, 0) == B_OK)
		;

	MutexLocker setupLocker(sSetupLock);
	sAwaitedCode = eventCode;
	sAwaitedStartSize = startSize;
	memcpy(sAwaitedStart, start, startSize);
	setupLocker.Unlock();

	MutexLocker sendLocker(sSendLock);
	sSendBuffer[1] = opcode & 0xff;
	sSendBuffer[2] = opcode >> 8;
	sSendBuffer[3] = length;
	memcpy(sSendBuffer + 4, parameters, length);
	status_t status = send_packet_locked(H4_COMMAND, 3 + length);
	sendLocker.Unlock();

	if (status == B_OK && eventCode != 0) {
		status = acquire_sem_etc(sSetupSem, 1, B_RELATIVE_TIMEOUT,
			kCommandTimeout);
	}

	// A vendor event comes ahead of the Command Complete event, which the
	// next command has to wait for. Linux also gives the controller this time
	// to start the patch.
	if (eventCode == HCI_EVENT_VENDOR)
		snooze(10000);
	return status;
}


/*!	Sends a standard command without parameters, and waits for its Command
	Complete event with \a replySize bytes behind the status.
*/
static status_t
hci_command(uint16 opcode, size_t replySize)
{
	uint8 start[] = { (uint8)(opcode & 0xff), (uint8)(opcode >> 8) };
	status_t status = send_command(opcode, NULL, 0, HCI_EVENT_COMMAND_COMPLETE,
		start, sizeof(start));
	if (status != B_OK)
		return status;

	// code, length, packets allowed, opcode, status, parameters
	if (sSetupEventSize < 6 + replySize)
		return B_BAD_DATA;
	return sSetupEvent[5] == 0 ? B_OK : B_IO_ERROR;
}


/*!	The version names the firmware files: the SoC's id and the ROM's version,
	0x00230302 for the QCA9377.
*/
static status_t
read_version(uint32* _version)
{
	uint8 command = DOWNLOAD_VERSION;
	uint8 start[] = { 0, VENDOR_VERSION };
	status_t status = send_command(HCI_QCA_DOWNLOAD, &command, 1,
		HCI_EVENT_VENDOR, start, sizeof(start));
	if (status != B_OK)
		return status;

	// code, length, 0, type, product (4), patch (2), ROM (2), SoC (4)
	if (sSetupEventSize < 16)
		return B_BAD_DATA;
	const uint8* event = sSetupEvent;
	*_version = event[12] << 16 | event[13] << 24 | event[10] | event[11] << 8;
	INFO("controller version %#010" B_PRIx32 ", product %#x, patch %#x\n",
		*_version, event[4] | event[5] << 8, event[8] | event[9] << 8);
	return B_OK;
}


static status_t
set_speed(uint32 rate, uint8 code)
{
	status_t status = send_command(HCI_QCA_SET_RATE, &code, 1, 0, NULL, 0);

	// The answers may come at either speed: let them pass, the controller has
	// to answer the next command. Linux waits as long, before it changes its
	// own speed.
	snooze(300000);
	return status == B_OK ? meson_uart_set_speed(rate) : status;
}


static status_t
read_firmware_file(const char* name, uint8** _data, size_t* _size)
{
	static const directory_which kDirectories[] = {
		B_SYSTEM_NONPACKAGED_DATA_DIRECTORY,
		B_SYSTEM_DATA_DIRECTORY
	};

	char path[B_PATH_NAME_LENGTH];
	int fd = -1;
	for (size_t i = 0; i < B_COUNT_OF(kDirectories) && fd < 0; i++) {
		if (find_directory(kDirectories[i], -1, false, path, sizeof(path))
				!= B_OK) {
			continue;
		}
		strlcat(path, FIRMWARE_DIRECTORY, sizeof(path));
		strlcat(path, name, sizeof(path));
		fd = open(path, O_RDONLY);
	}
	if (fd < 0) {
		ERROR("firmware file %s not found\n", name);
		return B_ENTRY_NOT_FOUND;
	}

	off_t size = lseek(fd, 0, SEEK_END);
	if (size <= 0 || size > MAX_FIRMWARE_SIZE) {
		close(fd);
		return B_BAD_DATA;
	}

	uint8* data = (uint8*)malloc(size);
	if (data == NULL) {
		close(fd);
		return B_NO_MEMORY;
	}
	ssize_t bytesRead = pread(fd, data, size, 0);
	close(fd);
	if (bytesRead != size) {
		free(data);
		return B_IO_ERROR;
	}

	*_data = data;
	*_size = size;
	return B_OK;
}


/*!	Sends a file in pieces. The controller always acknowledges the last one,
	and the others if \a acknowledged.
*/
static status_t
download(const uint8* data, size_t size, bool acknowledged)
{
	while (size > 0) {
		uint8 command[2 + MAX_TLV_SEGMENT];
		size_t segment = min_c(size, MAX_TLV_SEGMENT);
		command[0] = DOWNLOAD_TLV;
		command[1] = segment;
		memcpy(command + 2, data, segment);
		data += segment;
		size -= segment;

		bool wait = acknowledged || size == 0;
		uint8 start[] = { 0, VENDOR_TLV };
		status_t status = send_command(HCI_QCA_DOWNLOAD, command, 2 + segment,
			wait ? HCI_EVENT_VENDOR : 0, start, sizeof(start));
		if (status != B_OK)
			return status;
		if (wait && (sSetupEventSize < 5 || sSetupEvent[4] != 0)) {
			ERROR("the controller refuses the firmware, status %#x\n",
				sSetupEvent[4]);
			return B_IO_ERROR;
		}
	}
	return B_OK;
}


static status_t
load_firmware(uint32 version, uint8 rateCode)
{
	char name[32];
	uint8* data;
	size_t size;
	snprintf(name, sizeof(name), "rampatch_%08" B_PRIx32 ".bin", version);
	status_t status = read_firmware_file(name, &data, &size);
	if (status != B_OK)
		return status;
	bool acknowledged;
	status = qca_check_patch(data, size, &acknowledged);
	if (status == B_OK)
		status = download(data, size, acknowledged);
	free(data);
	if (status != B_OK) {
		ERROR("loading %s failed: %s\n", name, strerror(status));
		return status;
	}

	snprintf(name, sizeof(name), "nvm_%08" B_PRIx32 ".bin", version);
	status = read_firmware_file(name, &data, &size);
	if (status != B_OK)
		return status;
	status = qca_prepare_nvm(data, size, rateCode);
	if (status == B_OK)
		status = download(data, size, true);
	free(data);
	if (status != B_OK)
		ERROR("loading %s failed: %s\n", name, strerror(status));
	return status;
}


static void
log_received()
{
	MutexLocker locker(sSetupLock);
	ERROR("the last %" B_PRIuSIZE " bytes received:\n", sReceivedSize);
	dump_block((const char*)sReceived, sReceivedSize, "h4qca: ");
}


/*!	Switches the controller on and loads its firmware, at the given speed. */
static status_t
setup_controller(uint32 rate, uint8 code)
{
	bigtime_t start = system_time();

	// The chip has no public data on these times: they are guesses on the
	// safe side.
	meson_bluetooth_power(false);
	snooze(50000);
	mutex_lock(&sSetupLock);
	sReceivedSize = 0;
	mutex_unlock(&sSetupLock);
	status_t status = meson_uart_set_speed(115200);
	if (status != B_OK)
		return status;
	meson_bluetooth_power(true);
	snooze(200000);

	// The speed comes first, as in Linux. Asked for its version before, a
	// QCA9377 did not answer at 2 MBit/s any more.
	uint32 version;
	if (rate != 115200)
		status = set_speed(rate, code);
	if (status == B_OK)
		status = read_version(&version);
	if (status != B_OK) {
		ERROR("no version from the controller at %" B_PRIu32 " baud: %s\n", rate,
			strerror(status));
		return status;
	}

	status = load_firmware(version, code);
	if (status != B_OK)
		return status;

	// starts the firmware with its settings
	status = hci_command(HCI_RESET, 0);
	if (status == B_OK)
		status = hci_command(HCI_READ_BD_ADDR, 6);
	if (status != B_OK) {
		ERROR("the firmware does not answer: %s\n", strerror(status));
		return status;
	}

	const uint8* address = sSetupEvent + 6;
	INFO("ready after %" B_PRId64 " ms at %" B_PRIu32 " baud, address "
		"%02x:%02x:%02x:%02x:%02x:%02x\n", (system_time() - start) / 1000,
		rate, address[5], address[4], address[3], address[2], address[1],
		address[0]);

	// size of a data packet (2), of a voice packet (1), number of each (2)
	status = hci_command(HCI_READ_BUFFER_SIZE, 7);
	if (status != B_OK) {
		ERROR("no buffer size from the controller: %s\n", strerror(status));
		return status;
	}
	sMaxPacketSize = sSetupEvent[6] | sSetupEvent[7] << 8;
	sMaxPackets = sSetupEvent[9] | sSetupEvent[10] << 8;
	INFO("the controller takes %" B_PRId32 " data packets of %u bytes\n",
		sMaxPackets, sMaxPacketSize);
	return sMaxPackets > 0 ? B_OK : B_BAD_DATA;
}


//	#pragma mark - device


static void
take_down()
{
	// nobody is in the UART code with this lock held
	mutex_lock(&sSendLock);
	atomic_set(&sReady, 0);
	mutex_unlock(&sSendLock);

	delete_sem(sDataSem);
	sDataSem = -1;
	if (sDataThread >= 0)
		wait_for_thread(sDataThread, NULL);
	sDataThread = -1;

	meson_uart_close();
	if (sDevice != NULL) {
		mutex_lock(&sDataLock);
		drop_packets_locked(-1);
		mutex_unlock(&sDataLock);
		sHci->UnregisterDriver(sHciId);
	}
	sDevice = NULL;
	sHciId = -1;

	if (sSetupSem >= 0)
		delete_sem(sSetupSem);
	sSetupSem = -1;
}


static status_t
bring_up(const h4qca_driver* driver)
{
	sSetupSem = create_sem(0, "h4qca setup");
	if (sSetupSem < 0)
		return sSetupSem;
	sDataSem = create_sem(0, "h4qca data");
	if (sDataSem < 0)
		return sDataSem;

	sType = 0;
	sAwaitedCode = 0;
	memset(&sStatistics, 0, sizeof(sStatistics));

	status_t status = meson_uart_open(driver->registers, driver->interrupt,
		receive);
	if (status != B_OK)
		return status;

	for (size_t i = 0; i < B_COUNT_OF(kSpeeds); i++) {
		status = setup_controller(kSpeeds[i].rate, kSpeeds[i].code);
		if (status == B_OK)
			break;
		log_received();
		meson_uart_dump_state();
		if (status == B_ENTRY_NOT_FOUND)
			break;
	}
	if (status != B_OK)
		return status;

	status = sHci->RegisterDriver(&sHooks, &sDevice);
	if (status != B_OK) {
		sDevice = NULL;
		return status;
	}
	sHciId = sDevice->index;

	// The HCI layer cuts the data into packets of this size. It starts with
	// the 48 bytes that every controller takes, too little for sound.
	if (sMaxPacketSize >= sDevice->mtu) {
		sDevice->mtu = min_c(sMaxPacketSize,
			HCI_MAX_FRAME_SIZE - HCI_ACL_HDR_SIZE);
	}
	list_init(&sQueue);
	memset(sPending, 0, sizeof(sPending));
	sRoom = sMaxPackets;
	set_queued_locked(0);

	sDataThread = spawn_kernel_thread(data_thread, "h4qca data",
		B_URGENT_DISPLAY_PRIORITY, NULL);
	if (sDataThread < 0)
		return sDataThread;
	resume_thread(sDataThread);
	atomic_set(&sReady, 1);
	return B_OK;
}


static status_t
h4qca_init_device(void* driverCookie, void** _deviceCookie)
{
	status_t status = get_module(BT_HCI_MODULE_NAME, (module_info**)&sHci);
	if (status != B_OK)
		return status;
	status = get_module(NET_BUFFER_MODULE_NAME, (module_info**)&sBuffers);
	if (status != B_OK) {
		put_module(BT_HCI_MODULE_NAME);
		return status;
	}

	*_deviceCookie = driverCookie;
	return B_OK;
}


static void
h4qca_uninit_device(void* deviceCookie)
{
	put_module(NET_BUFFER_MODULE_NAME);
	put_module(BT_HCI_MODULE_NAME);
}


static status_t
h4qca_open(void* deviceCookie, const char* path, int openMode, void** _cookie)
{
	MutexLocker locker(sLock);
	if (sOpen)
		return B_BUSY;

	status_t status = bring_up((h4qca_driver*)deviceCookie);
	if (status != B_OK) {
		take_down();
		return status;
	}

	sOpen = true;
	*_cookie = NULL;
	return B_OK;
}


static status_t
h4qca_close(void* cookie)
{
	return B_OK;
}


static status_t
h4qca_free(void* cookie)
{
	MutexLocker locker(sLock);
	take_down();
	sOpen = false;
	return B_OK;
}


static status_t
h4qca_control(void* cookie, uint32 op, void* buffer, size_t length)
{
	if (buffer == NULL || !IS_USER_ADDRESS(buffer))
		return B_BAD_VALUE;

	switch (op) {
		case ISSUE_BT_COMMAND:
		{
			// opcode, length, parameters; no type byte
			if (length < 3 || length > 3 + 255)
				return B_BAD_VALUE;
			MutexLocker locker(sSendLock);
			if (user_memcpy(sSendBuffer + 1, buffer, length) != B_OK)
				return B_BAD_ADDRESS;
			// the controller would wait for what the header promises
			if (sSendBuffer[3] != length - 3)
				return B_BAD_VALUE;
			return send_packet_locked(H4_COMMAND, length);
		}

		case BT_UP:
			// receiving since the device was opened
			return B_OK;

		case GET_STATS:
			return user_memcpy(buffer, &sStatistics, sizeof(sStatistics));

		case GET_HCI_ID:
			return user_memcpy(buffer, &sHciId, sizeof(hci_id));
	}

	return B_DEV_INVALID_IOCTL;
}


static status_t
h4qca_read(void* cookie, off_t position, void* buffer, size_t* _length)
{
	*_length = 0;
	return B_OK;
}


static status_t
h4qca_write(void* cookie, off_t position, const void* buffer, size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


//	#pragma mark - driver


/*!	Whether \a uart has a Bluetooth controller that is switched on by GPIOX_17
	of a GXL SoC (S905X, S905D), as on the P212 reference board. Other SoCs
	with this UART have other pin registers.

	The type of the controller in the device tree is not checked: it names the
	Broadcom one of the reference board, also on boards with a QCA9377. The
	controller itself is asked when the device is opened.
*/
static bool
has_bluetooth(int uart)
{
	int node = fdt_subnode_offset(gFDT, uart, "bluetooth");
	if (node < 0)
		return false;

	int length;
	const fdt32_t* cells = (const fdt32_t*)fdt_getprop(gFDT, node,
		"shutdown-gpios", &length);
	if (cells == NULL) {
		// the name of the property for Qualcomm controllers
		cells = (const fdt32_t*)fdt_getprop(gFDT, node, "enable-gpios",
			&length);
	}
	if (cells == NULL || length != 12
		|| fdt32_to_cpu(cells[1]) != kBluetoothEnablePin) {
		return false;
	}

	node = fdt_node_offset_by_phandle(gFDT, fdt32_to_cpu(cells[0]));
	node = node < 0 ? node : fdt_parent_offset(gFDT, node);
	return node >= 0 && fdt_node_check_compatible(gFDT, node,
		"amlogic,meson-gxl-periphs-pinctrl") == 0;
}


static float
h4qca_supports_device(device_node* parent)
{
	const char* bus;
	uint32 node;
	if (gDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false)
			!= B_OK || strcmp(bus, "fdt") != 0
		|| gDeviceManager->get_attr_uint32(parent, "fdt/node", &node, false)
			!= B_OK
		|| fdt_node_check_compatible(gFDT, node, "amlogic,meson-gx-uart")
			!= 0) {
		return 0.0f;
	}

	const char* status = (const char*)fdt_getprop(gFDT, node, "status", NULL);
	if (status != NULL && strcmp(status, "okay") != 0
		&& strcmp(status, "ok") != 0) {
		return 0.0f;
	}
	return has_bluetooth(node) ? 0.8f : 0.0f;
}


static status_t
h4qca_register_device(device_node* parent)
{
	device_attr attrs[] = {
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE,
			{ .string = "Qualcomm Atheros Bluetooth on UART" }},
		{}
	};

	return gDeviceManager->register_node(parent, DRIVER_MODULE_NAME, attrs,
		NULL, NULL);
}


static status_t
h4qca_init_driver(device_node* node, void** _cookie)
{
	h4qca_driver* driver = new(std::nothrow) h4qca_driver;
	if (driver == NULL)
		return B_NO_MEMORY;
	driver->node = node;

	device_node* parent = gDeviceManager->get_parent_node(node);
	fdt_device_module_info* fdt;
	fdt_device* device;
	uint64 size;
	uint64 interrupt;
	status_t status = gDeviceManager->get_driver(parent,
		(driver_module_info**)&fdt, (void**)&device);
	if (status == B_OK
		&& (!fdt->get_reg(device, 0, &driver->registers, &size)
			|| !fdt->get_interrupt(device, 0, NULL, &interrupt))) {
		ERROR("no registers or no interrupt in the device tree\n");
		status = B_BAD_DATA;
	}
	gDeviceManager->put_node(parent);
	if (status != B_OK) {
		delete driver;
		return status;
	}
	driver->interrupt = interrupt;

	status = register_kernel_shutdown_hook(&meson_bluetooth_shutdown, NULL,
		NULL);
	if (status != B_OK) {
		delete driver;
		return status;
	}

	*_cookie = driver;
	return B_OK;
}


static void
h4qca_uninit_driver(void* cookie)
{
	unregister_kernel_shutdown_hook(&meson_bluetooth_shutdown, NULL);
	delete (h4qca_driver*)cookie;
}


static status_t
h4qca_register_child_devices(void* cookie)
{
	return gDeviceManager->publish_device(((h4qca_driver*)cookie)->node,
		DEVICE_PATH, DEVICE_MODULE_NAME);
}


static driver_module_info sDriverModule = {
	{
		DRIVER_MODULE_NAME,
		0,
		NULL
	},

	h4qca_supports_device,
	h4qca_register_device,
	h4qca_init_driver,
	h4qca_uninit_driver,
	h4qca_register_child_devices,
	NULL,	// rescan
	NULL	// removed
};


static device_module_info sDeviceModule = {
	{
		DEVICE_MODULE_NAME,
		0,
		NULL
	},

	h4qca_init_device,
	h4qca_uninit_device,
	NULL,	// removed

	h4qca_open,
	h4qca_close,
	h4qca_free,
	h4qca_read,
	h4qca_write,
	NULL,	// io
	h4qca_control,

	NULL,	// select
	NULL	// deselect
};


module_dependency module_dependencies[] = {
	{ B_DEVICE_MANAGER_MODULE_NAME, (module_info**)&gDeviceManager },
	{}
};


module_info* modules[] = {
	(module_info*)&sDriverModule,
	(module_info*)&sDeviceModule,
	NULL
};
