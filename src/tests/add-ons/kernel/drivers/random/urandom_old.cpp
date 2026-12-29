/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 *
 * Test only: the random generator from before 93313bd20, as a second device
 * next to the current one, to compare their speed on one machine.
 */


#include <Drivers.h>
#include <kernel.h>
#include <util/AutoLock.h>

#include "yarrow_rng.h"


int32 api_version = B_CUR_DRIVER_API_VERSION;

static const char* sDevices[] = { "misc/urandom_old", NULL };
static mutex sLock = MUTEX_INITIALIZER("urandom_old");
static bool sSeeded;


static status_t
device_open(const char*, uint32, void**)
{
	MutexLocker locker(&sLock);
	if (!sSeeded && yarrow_init() != B_OK)
		return B_NO_MEMORY;
	sSeeded = true;
	return B_OK;
}


static status_t
device_close(void*)
{
	return B_OK;
}


static status_t
device_control(void*, uint32, void*, size_t)
{
	return B_DEV_INVALID_IOCTL;
}


static status_t
device_read(void* cookie, off_t, void* buffer, size_t* _length)
{
	MutexLocker locker(&sLock);
	return yarrow_rng_read(cookie, buffer, _length);
}


static status_t
device_write(void*, off_t, const void*, size_t*)
{
	return B_NOT_ALLOWED;
}


static device_hooks sHooks = {
	device_open, device_close, device_close, device_control, device_read,
	device_write
};


status_t
init_hardware()
{
	return B_OK;
}


status_t
init_driver()
{
	return B_OK;
}


void
uninit_driver()
{
	if (sSeeded)
		yarrow_uninit();
}


const char**
publish_devices()
{
	return sDevices;
}


device_hooks*
find_device(const char*)
{
	return &sHooks;
}
