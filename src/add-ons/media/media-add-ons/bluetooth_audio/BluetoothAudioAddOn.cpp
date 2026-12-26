/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */


#include <Autolock.h>
#include <Locker.h>
#include <Looper.h>
#include <MediaAddOn.h>
#include <MediaDefs.h>
#include <Message.h>
#include <Messenger.h>
#include <ObjectList.h>
#include <Roster.h>
#include <String.h>
#include <bluetooth/bdaddrUtils.h>
#include <bluetooth/bluetooth.h>
#include <bluetooth/sdp.h>

#include <new>
#include <string.h>

#include <bluetoothserver_p.h>

#include "BluetoothAudioNode.h"


struct audio_device {
	bdaddr_t		address;
	BString			name;
	flavor_info		flavor;
	media_format	format;
	bool			paired;
		// offered as an output
};


class DeviceWatcher;


/*!	One output for every paired audio device: speakers, headphones. The
	bluetooth_server knows them, and tells when they change.
*/
class BluetoothAudioAddOn : public BMediaAddOn {
public:
								BluetoothAudioAddOn(image_id image);
	virtual						~BluetoothAudioAddOn();

	virtual	status_t			InitCheck(const char** failureText);
	virtual	int32				CountFlavors();
	virtual	status_t			GetFlavorAt(int32 index,
									const flavor_info** info);
	virtual	BMediaNode*			InstantiateNodeFor(const flavor_info* info,
									BMessage* config, status_t* error);
	virtual	status_t			GetConfigurationFor(BMediaNode* node,
									BMessage* config);
	virtual	bool				WantsAutoStart();
	virtual	status_t			AutoStart(int index, BMediaNode** node,
									int32* internalID, bool* hasMore);

			void				SetDevices(const BMessage& bonded);

private:
			audio_device*		_DeviceFor(const bdaddr_t& address,
									const BString& name);

			BLocker				fLock;
			BObjectList<audio_device, true> fDevices;
				// The index is the internal ID of the flavor. One that is
				// not paired any more stays, as does one that got another
				// name: the media server holds on to the IDs, and reads
				// the flavor_info without our lock.
			DeviceWatcher*		fWatcher;
};


/*!	Asks the bluetooth_server for the paired devices, now and whenever they
	change. The server may be started long after this add-on, or again.
*/
class DeviceWatcher : public BLooper {
public:
								DeviceWatcher(BluetoothAudioAddOn* addOn);

	virtual	void				MessageReceived(BMessage* message);

private:
			void				_Ask();

			BluetoothAudioAddOn* fAddOn;
};


DeviceWatcher::DeviceWatcher(BluetoothAudioAddOn* addOn)
	:
	BLooper("bluetooth audio devices"),
	fAddOn(addOn)
{
	be_roster->StartWatching(this, B_REQUEST_LAUNCHED);
	StartWatching(BMessenger(BLUETOOTH_SIGNATURE), BT_NOTICE_BONDS_CHANGED);
	_Ask();
}


void
DeviceWatcher::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case B_SOME_APP_LAUNCHED:
		{
			const char* signature;
			if (message->FindString("be:signature", &signature) == B_OK
				&& strcasecmp(signature, BLUETOOTH_SIGNATURE) == 0) {
				StartWatching(BMessenger(BLUETOOTH_SIGNATURE),
					BT_NOTICE_BONDS_CHANGED);
				_Ask();
			}
			break;
		}

		case B_OBSERVER_NOTICE_CHANGE:
			_Ask();
			break;

		case BT_MSG_GET_BONDED_DEVICES:
			fAddOn->SetDevices(*message);
			break;

		default:
			BLooper::MessageReceived(message);
			break;
	}
}


void
DeviceWatcher::_Ask()
{
	// the answer comes as a message: the server may be busy
	BMessage request(BT_MSG_GET_BONDED_DEVICES);
	BMessenger(BLUETOOTH_SIGNATURE).SendMessage(&request, this);
}


// #pragma mark - BluetoothAudioAddOn


BluetoothAudioAddOn::BluetoothAudioAddOn(image_id image)
	:
	BMediaAddOn(image),
	fLock("bluetooth audio devices"),
	fDevices(4),
	fWatcher(new DeviceWatcher(this))
{
	fWatcher->Run();
}


BluetoothAudioAddOn::~BluetoothAudioAddOn()
{
	be_roster->StopWatching(fWatcher);
	if (fWatcher->Lock())
		fWatcher->Quit();
}


status_t
BluetoothAudioAddOn::InitCheck(const char** failureText)
{
	return B_OK;
}


int32
BluetoothAudioAddOn::CountFlavors()
{
	BAutolock _(fLock);
	int32 count = 0;
	for (int32 i = 0; i < fDevices.CountItems(); i++) {
		if (fDevices.ItemAt(i)->paired)
			count++;
	}
	return count;
}


status_t
BluetoothAudioAddOn::GetFlavorAt(int32 index, const flavor_info** info)
{
	BAutolock _(fLock);
	for (int32 i = 0; index >= 0 && i < fDevices.CountItems(); i++) {
		audio_device* device = fDevices.ItemAt(i);
		if (device->paired && index-- == 0) {
			*info = &device->flavor;
			return B_OK;
		}
	}
	return B_BAD_INDEX;
}


BMediaNode*
BluetoothAudioAddOn::InstantiateNodeFor(const flavor_info* info,
	BMessage* config, status_t* error)
{
	BAutolock _(fLock);
	audio_device* device = fDevices.ItemAt(info->internal_id);
	if (device == NULL || !device->paired) {
		*error = B_BAD_INDEX;
		return NULL;
	}
	*error = B_OK;
	return new BluetoothAudioNode(this, info->internal_id,
		device->flavor.name, device->address);
}


status_t
BluetoothAudioAddOn::GetConfigurationFor(BMediaNode* node, BMessage* config)
{
	return B_OK;
}


bool
BluetoothAudioAddOn::WantsAutoStart()
{
	return false;
}


status_t
BluetoothAudioAddOn::AutoStart(int index, BMediaNode** node,
	int32* internalID, bool* hasMore)
{
	return B_NOT_SUPPORTED;
}


/*!	Whether \a device, from BT_MSG_GET_BONDED_DEVICES, plays sound: its SDP
	records tell (an Audio Sink), or its class (audio/video) as long as they
	were not read.
*/
static bool
is_audio_sink(const BMessage& device)
{
	uint16 serviceClass;
	int32 i = 0;
	for (; device.FindUInt16("service class", i, &serviceClass) == B_OK; i++) {
		if (serviceClass == SDP_SERVICE_CLASS_AUDIO_SINK)
			return true;
	}

	const void* deviceClass;
	ssize_t size;
	return i == 0
		&& device.FindData("class", B_RAW_TYPE, &deviceClass, &size) == B_OK
		&& size == 3 && (((const uint8*)deviceClass)[1] & 0x1f) == 0x04;
}


/*!	The answer of the bluetooth_server: the media server hears of the outputs
	that came and went.
*/
void
BluetoothAudioAddOn::SetDevices(const BMessage& bonded)
{
	bool changed = false;
	{
		BAutolock _(fLock);
		BObjectList<audio_device> paired(4);
		BMessage message;
		for (int32 i = 0; bonded.FindMessage("device", i, &message) == B_OK;
				i++) {
			const void* address;
			ssize_t size;
			BString name;
			if (message.FindData("address", B_RAW_TYPE, &address, &size)
					!= B_OK || size != sizeof(bdaddr_t)
				|| message.FindString("name", &name) != B_OK
				|| name.IsEmpty() || !is_audio_sink(message)) {
				// one without a name is told again when it has one
				continue;
			}
			audio_device* device = _DeviceFor(*(const bdaddr_t*)address, name);
			if (device != NULL)
				paired.AddItem(device);
		}

		for (int32 i = 0; i < fDevices.CountItems(); i++) {
			audio_device* device = fDevices.ItemAt(i);
			bool isPaired = paired.HasItem(device);
			changed |= device->paired != isPaired;
			device->paired = isPaired;
		}
	}

	if (changed)
		NotifyFlavorChange();
}


audio_device*
BluetoothAudioAddOn::_DeviceFor(const bdaddr_t& address, const BString& name)
{
	// The Bluetooth preferences and the Deskbar find the output by this
	// name. A flavor name is limited, a Bluetooth name can be longer.
	static const char* kSuffix = " (Bluetooth)";
	BString flavorName(name);
	while (flavorName.Length() + strlen(kSuffix) >= B_MEDIA_NAME_LENGTH)
		flavorName.TruncateChars(flavorName.CountChars() - 1);
	flavorName << kSuffix;

	for (int32 i = 0; i < fDevices.CountItems(); i++) {
		audio_device* device = fDevices.ItemAt(i);
		if (bdaddrUtils::Compare(device->address, address)
			&& device->name == flavorName) {
			return device;
		}
	}

	audio_device* device = new(std::nothrow) audio_device();
	if (device == NULL)
		return NULL;
	device->address = address;
	device->name = flavorName;
	device->paired = false;

	BluetoothAudioNode::GetFormat(&device->format);
	flavor_info& flavor = device->flavor;
	flavor.name = (char*)device->name.String();
	flavor.info = (char*)"Plays on a Bluetooth speaker or headphones.";
	flavor.kinds = B_BUFFER_CONSUMER | B_PHYSICAL_OUTPUT | B_TIME_SOURCE;
	flavor.flavor_flags = 0;
	flavor.internal_id = fDevices.CountItems();
	flavor.possible_count = 1;
	flavor.in_format_count = 1;
	flavor.in_formats = &device->format;
	flavor.out_format_count = 0;
	flavor.out_formats = NULL;
	if (!fDevices.AddItem(device)) {
		delete device;
		return NULL;
	}
	return device;
}


extern "C" _EXPORT BMediaAddOn*
make_media_addon(image_id image)
{
	return new BluetoothAudioAddOn(image);
}
