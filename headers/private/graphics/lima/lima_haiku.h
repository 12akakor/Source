/*
 * Copyright 2017-2018 Qiang Yu <yuq825@gmail.com>
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef _LIMA_HAIKU_H
#define _LIMA_HAIKU_H


/*	The interface of the Mali-450 render node of the Amlogic S905X
	(/dev/gpu/meson_mali, driver meson_mali).

	The requests carry the structures of the DRM lima interface, so that Mesa's
	lima driver needs no translation. The part below is taken from
	include/uapi/drm/lima_drm.h, which is "(GPL-2.0 WITH Linux-syscall-note) OR
	MIT", under the MIT license.

	Use the four-argument ioctl(fd, op, &request, sizeof(request)): the length
	must match the structure exactly. So far the driver only identifies the GPU;
	it does not run jobs.
*/


#include <Drivers.h>
#include <SupportDefs.h>


#define LIMA_HAIKU_DEVICE_PATH	"/dev/gpu/meson_mali"

enum {
	LIMA_HAIKU_GET_PARAM = B_DEVICE_OP_CODES_END + 0x7700,
		// struct drm_lima_get_param
};


enum drm_lima_param_gpu_id {
	DRM_LIMA_PARAM_GPU_ID_UNKNOWN,
	DRM_LIMA_PARAM_GPU_ID_MALI400,
	DRM_LIMA_PARAM_GPU_ID_MALI450,
};

enum drm_lima_param {
	DRM_LIMA_PARAM_GPU_ID,
	DRM_LIMA_PARAM_NUM_PP,
	DRM_LIMA_PARAM_GP_VERSION,
	DRM_LIMA_PARAM_PP_VERSION,
};

struct drm_lima_get_param {
	uint32	param;	// in, value in enum drm_lima_param
	uint32	pad;	// must be zero
	uint64	value;	// out
};


#endif	// _LIMA_HAIKU_H
