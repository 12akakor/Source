/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include <sys/bus.h>
#include <sys/kernel.h>

#include <net/if.h>
#include <net/if_media.h>

#include <net80211/ieee80211_var.h>


extern driver_t* DRIVER_MODULE_NAME(athp, pci);
extern driver_t* DRIVER_MODULE_NAME(athp_sdio, sdio);

HAIKU_FBSD_WLAN_DRIVERS_GLUE(atheros10kwifi)
NO_HAIKU_FBSD_MII_DRIVER();
NO_HAIKU_REENABLE_INTERRUPTS();
HAIKU_DRIVER_REQUIREMENTS(FBSD_WLAN);
HAIKU_FIRMWARE_VERSION(0);
NO_HAIKU_FIRMWARE_NAME_MAP();


void
__haiku_init_hardware()
{
	driver_t *pci_drivers[] = {
		DRIVER_MODULE_NAME(athp, pci),
		NULL
	};
	driver_t *sdio_drivers[] = {
		DRIVER_MODULE_NAME(athp_sdio, sdio),
		NULL
	};
	_fbsd_init_hardware_pci(pci_drivers);
	_fbsd_init_hardware_sdio(sdio_drivers);
}


int
HAIKU_CHECK_DISABLE_INTERRUPTS(device_t dev)
{
	// athp(4) installs a filter and a handler for every vector, so the
	// compat layer never calls this: the filters mask the device and
	// schedule the handler thread themselves.
	return 1;
}
