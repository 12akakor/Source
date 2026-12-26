/*
 * Copyright 2026, The RenkuOS authors.
 * SPDX-License-Identifier: MIT
 */


/*!	Finding LE input devices and connecting them for the user (part of the
	LE manager), as the Bluetooth preferences and the scripting do for
	BR/EDR devices: while a program's inquiry runs, an LE scan runs with it,
	and what it finds goes to the same program; asked to connect such a
	device, the server pairs it over LE. The design follows R5's LEManager
	(r5os ccc42c6860, distro/bluetooth/server).
*/


#include "LEManagerPrivate.h"

#include <new>

#include <Application.h>
#include <Autolock.h>

#include <bluetooth/bdaddrUtils.h>
#include <bluetooth/HCI/btHCI_command.h>
#include <bluetooth/HCI/btHCI_event.h>
#include <bluetoothserver_p.h>

#include "BluetoothServer.h"
#include "LocalDeviceImpl.h"


using namespace Bluetooth;


static const bigtime_t kSearchTimeout = 80000000;
	// longer than the longest inquiry (48 * 1.28 s)
static const int32 kMaximumSeen = 64;
//! 30 ms every 60 ms, as bt_le_probe scans
static const uint16 kSearchInterval = 0x0060;
static const uint16 kSearchWindow = 0x0030;


/*!	A program's inquiry started on \a hid: look for LE devices as well, as
	long as it lasts. Called on the looper: never waits.
*/
void
LEManager::_StartSearch(hci_id hid)
{
	BAutolock locker(fLock);
	bool ready = false;
	for (int32 i = 0; i < fControllers.CountItems(); i++)
		ready |= fControllers.ItemAt(i)->hid == hid;
	if (!ready || fSearchingHid >= 0 || fProgramScanning || fQuitting)
		return;

	thread_id thread = spawn_thread(_SearchThread, "le search",
		B_NORMAL_PRIORITY, this);
	if (thread < 0)
		return;
	if (!_AddWorker(thread)) {
		kill_thread(thread);
		return;
	}
	while (acquire_sem_etc(fSearchEnd, 1, B_RELATIVE_TIMEOUT, 0) == B_OK)
		;
	fSeen.MakeEmpty();
	fSearchingHid = hid;
	resume_thread(thread);
}


/*!	The inquiry on \a hid ended, or the controller is needed: ends the
	search. _SearchThread() may still be at it.
*/
void
LEManager::_EndSearch(hci_id hid)
{
	BAutolock locker(fLock);
	if (fSearchingHid == hid)
		release_sem(fSearchEnd);
}


status_t
LEManager::_SearchThread(void* data)
{
	LEManager* manager = (LEManager*)data;
	manager->_Search();
	manager->_WorkerDone();
	return B_OK;
}


void
LEManager::_Search()
{
	const hci_id hid = fSearchingHid;
	_PauseAutoConnect(hid);

	hci_cp_le_set_scan_parameters parameters;
	parameters.type = HCI_LE_SCAN_ACTIVE;
		// the name is often in the scan response only
	parameters.interval = B_HOST_TO_LENDIAN_INT16(kSearchInterval);
	parameters.window = B_HOST_TO_LENDIAN_INT16(kSearchWindow);
	parameters.own_address_type = 0;
	parameters.filter_policy = 0;
	_Command(hid, PACK_OPCODE(OGF_LE_CONTROL, OCF_LE_SET_SCAN_PARAMETERS),
		&parameters, sizeof(parameters));

	hci_cp_le_set_scan_enable enable;
	enable.enable = 1;
	enable.filter_duplicates = 1;
	_Command(hid, PACK_OPCODE(OGF_LE_CONTROL, OCF_LE_SET_SCAN_ENABLE),
		&enable, sizeof(enable));

	acquire_sem_etc(fSearchEnd, 1, B_RELATIVE_TIMEOUT, kSearchTimeout);

	enable.enable = 0;
	enable.filter_duplicates = 0;
	_Command(hid, PACK_OPCODE(OGF_LE_CONTROL, OCF_LE_SET_SCAN_ENABLE),
		&enable, sizeof(enable));

	fLock.Lock();
	fSearchingHid = -1;
	fLock.Unlock();
	_ResumeAutoConnect(hid);
}


/*!	An LE Advertising Report event, \a data from its number of reports on.
	The input devices that want to be found go to the program whose inquiry
	runs, again when their name comes later. Called on the event thread.
*/
void
LEManager::_AdvertisingReport(hci_id hid, const uint8* data, size_t length)
{
	size_t offset = 1;
	for (uint8 count = data[0]; count > 0; count--) {
		const hci_ev_le_advertising_info* report
			= (const hci_ev_le_advertising_info*)(data + offset);
		// the event comes from the air: the data and the RSSI after it must
		// fit
		if (offset + sizeof(*report) > length
			|| offset + sizeof(*report) + report->length + 1 > length)
			return;
		offset += sizeof(*report) + report->length + 1;

		BAutolock locker(fLock);
		if (fSearchingHid != hid)
			return;
		Seen* seen = _FindSeen(report->address);
		if (seen == NULL) {
			seen = new(std::nothrow) Seen;
			if (seen == NULL)
				return;
			memset(&seen->data, 0, sizeof(seen->data));
			seen->address = report->address;
			seen->connectable = false;
			seen->told = false;
			if (fSeen.CountItems() >= kMaximumSeen)
				delete fSeen.RemoveItemAt(0);
			if (!fSeen.AddItem(seen)) {
				delete seen;
				return;
			}
		}
		seen->addressType = report->address_type & 1;
		if (report->event_type == HCI_LE_ADV_IND)
			seen->connectable = true;
		const LEAdvertisingData before = seen->data;
		LEParseAdvertisingData(report->data, report->length, &seen->data);

		const LEAdvertisingData found = seen->data;
		const uint32 deviceClass = LEInputDeviceClass(found);
		// a device with BR/EDR as well (a public address, and its flags do
		// not deny it) is found by the inquiry
		if (!seen->connectable || deviceClass == 0
			|| (found.flags & kLEFlagDiscoverable) == 0
			|| (seen->addressType == 0
				&& (found.flags & kLEFlagNoClassic) == 0)
			|| (seen->told && strcmp(before.name, found.name) == 0))
			continue;
		seen->told = true;
		locker.Unlock();

		char address[18];
		LOG(LE_LOG_INFO, "found %s \"%s\", class %#" B_PRIx32,
			LEAddressString(report->address.b, address), found.name,
			deviceClass);
		// the event thread holds the devices lock
		LocalDeviceImpl* device
			= ((BluetoothServer*)be_app)->LocateLocalDeviceImpl(hid);
		if (device != NULL) {
			device->LowEnergyDeviceFound(report->address, deviceClass,
				found.name, (int8)report->data[report->length]);
		}
	}
}


LEManager::Seen*
LEManager::_FindSeen(const bdaddr_t& address)
{
	for (int32 i = 0; i < fSeen.CountItems(); i++) {
		if (bdaddrUtils::Compare(fSeen.ItemAt(i)->address, address))
			return fSeen.ItemAt(i);
	}
	return NULL;
}


bool
LEManager::IsBonded(const bdaddr_t& address) const
{
	return fBonds.Has(address);
}


/*!	The user asked to connect \a address: false when it is no LE device. One
	that the last search found is paired, also when it was before: it asks
	for it. A bonded one connects by itself as soon as it is on.
	LocalDeviceImpl::LowEnergyLinkUp() or LowEnergyConnectFailed() tells the
	outcome. Called on the looper: never waits.
*/
bool
LEManager::Connect(hci_id hid, const bdaddr_t& address)
{
	uint8 type;
	{
		BAutolock locker(fLock);
		if (_FindLink(address) != NULL)
			return true;
		Seen* seen = _FindSeen(address);
		if (seen != NULL && seen->told)
			type = seen->addressType;
		else if (!IsBonded(address))
			return false;
		else {
			locker.Unlock();
			fBonds.SetRefused(address, false);
			_RefreshAutoConnect(hid);
			return true;
		}
	}

	BMessage* request = new(std::nothrow) BMessage(BT_MSG_LE_PAIR);
	if (request == NULL)
		return true;
	request->AddInt32("hci_id", hid);
	request->AddData("address", B_RAW_TYPE, &address, sizeof(address));
	request->AddUInt8("address_type", type);
	request->AddBool("allow_legacy", true);
		// the user is asked before one that does not protect the link
	Pair(request);
	return true;
}


/*!	The user does not want to wait for \a address any longer: false when it
	is no LE device.
*/
bool
LEManager::CancelConnect(hci_id hid, const bdaddr_t& address)
{
	bool connecting;
	uint16 handle = 0;
	bool linked = false;
	{
		BAutolock locker(fLock);
		connecting = fConnectingHid == hid
			&& bdaddrUtils::Compare(fConnectingAddress, address);
		LELink* link = _FindLink(address);
		if (link != NULL) {
			linked = true;
			handle = link->handle;
		}
	}
	if (connecting) {
		// the pairing hears of it
		_Command(hid, PACK_OPCODE(OGF_LE_CONTROL, OCF_LE_CREATE_CONN_CANCEL),
			NULL, 0);
	} else if (linked) {
		uint8 disconnect[3] = { (uint8)handle, (uint8)(handle >> 8),
			kRemoteUserTerminated };
		_Command(hid, PACK_OPCODE(OGF_LINK_CONTROL, OCF_DISCONNECT),
			disconnect, sizeof(disconnect));
	} else if (IsBonded(address))
		_TellFailed(hid, address);
	else
		return false;
	return true;
}


//!	The user removed \a address: its keys go, and nothing waits for it.
void
LEManager::Forget(hci_id hid, const bdaddr_t& address)
{
	if (fBonds.Remove(address) == B_OK)
		_RefreshAutoConnect(hid);
}


//!	\a link, to the device known as \a address, is secured and served.
void
LEManager::_TellConnected(LELink* link, const bdaddr_t& address)
{
	// the event thread holds the devices lock while a link goes away: it is
	// told before that, or not at all
	BluetoothServer* server = (BluetoothServer*)be_app;
	BAutolock devicesLocker(server->DevicesLock());
	{
		BAutolock locker(fLock);
		if (link->gone)
			return;
		// the next time, it connects with the bond
		fSeen.RemoveItem(_FindSeen(link->address));
	}
	LocalDeviceImpl* device = server->LocateLocalDeviceImpl(link->hid);
	if (device != NULL)
		device->LowEnergyLinkUp(address, link->handle, link->paired);
}


void
LEManager::_TellFailed(hci_id hid, const bdaddr_t& address, bool keyRefused)
{
	BluetoothServer* server = (BluetoothServer*)be_app;
	BAutolock devicesLocker(server->DevicesLock());
	LocalDeviceImpl* device = server->LocateLocalDeviceImpl(hid);
	if (device != NULL)
		device->LowEnergyConnectFailed(address, keyRefused);
}
