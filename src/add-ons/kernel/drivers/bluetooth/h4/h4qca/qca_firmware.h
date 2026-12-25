/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef H4QCA_QCA_FIRMWARE_H
#define H4QCA_QCA_FIRMWARE_H


#include <SupportDefs.h>


status_t	qca_check_patch(const uint8* data, size_t size,
				bool* _acknowledged);
status_t	qca_prepare_nvm(uint8* data, size_t size, uint8 rateCode);


#endif	// H4QCA_QCA_FIRMWARE_H
