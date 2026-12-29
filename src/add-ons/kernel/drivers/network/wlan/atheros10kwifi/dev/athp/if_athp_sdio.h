/*-
 * SPDX-License-Identifier: ISC
 *
 * Copyright (c) 2004-2011 Atheros Communications Inc.
 * Copyright (c) 2011-2012 Qualcomm Atheros, Inc.
 * Copyright (c) 2016-2017 Erik Stromdahl <erik.stromdahl@gmail.com>
 *
 * Permission to use, copy, modify, and/or distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#ifndef	__IF_ATHP_SDIO_H__
#define	__IF_ATHP_SDIO_H__

/* All mailbox traffic is done in blocks of this size */
#define	ATHP_SDIO_BLOCK_SIZE		256
/* The longest single HTC message, padded */
#define	ATHP_SDIO_MAX_MSG_SIZE		4096
/* The most that is read at once for a bundle of messages */
#define	ATHP_SDIO_RX_BUF_SIZE		(64 * 1024)

/*
 * Mailbox windows in the address space of function 1. BMI and all received
 * messages use the first one. HTC messages are sent to the extended windows;
 * these sizes are those of the QCA9377.
 */
#define	ATHP_SDIO_MBOX_ADDR		0x1000
#define	ATHP_SDIO_MBOX_EXT0_ADDR	0x5000
#define	ATHP_SDIO_MBOX_EXT0_SIZE	(56 * 1024)
#define	ATHP_SDIO_MBOX_EXT1_ADDR	\
	(ATHP_SDIO_MBOX_EXT0_ADDR + ATHP_SDIO_MBOX_EXT0_SIZE + 2 * 1024)
#define	ATHP_SDIO_MBOX_EXT1_SIZE	(36 * 1024)

/* Registers in the address space of function 1 */
#define	ATHP_SDIO_HOST_INT_STATUS	0x800
#define	ATHP_SDIO_CPU_INT_STATUS	0x801
#define	ATHP_SDIO_ERROR_INT_STATUS	0x802
#define	ATHP_SDIO_INT_STATUS_ENABLE	0x828
#define	ATHP_SDIO_COUNT_DEC		0x840
#define	ATHP_SDIO_CHIP_CONTROL		0x868
#define	ATHP_SDIO_WINDOW_DATA		0x874
#define	ATHP_SDIO_WINDOW_WRITE_ADDR	0x878
#define	ATHP_SDIO_WINDOW_READ_ADDR	0x87c

/* The counter with the number of BMI commands the chip can take */
#define	ATHP_SDIO_BMI_CREDITS		(ATHP_SDIO_COUNT_DEC + 4 * 4)

/* HOST_INT_STATUS, and the same bits in INT_STATUS_ENABLE */
#define	ATHP_SDIO_INT_MBOX0		0x01
#define	ATHP_SDIO_INT_COUNTER		0x10
#define	ATHP_SDIO_INT_CPU		0x40
#define	ATHP_SDIO_INT_ERROR		0x80
#define	ATHP_SDIO_INT_ALL		(ATHP_SDIO_INT_MBOX0 \
	| ATHP_SDIO_INT_COUNTER | ATHP_SDIO_INT_CPU | ATHP_SDIO_INT_ERROR)

#define	ATHP_SDIO_CPU_INT_ASSERT	0x01
#define	ATHP_SDIO_ERROR_INT_TX_OVERFLOW	0x01
#define	ATHP_SDIO_ERROR_INT_RX_UNDERFLOW 0x02
#define	ATHP_SDIO_COUNTER_INT_ASSERT	0x01

#define	ATHP_SDIO_CHIP_CONTROL_AWAKE	0x10000

/* Registers of function 0 */
#define	ATHP_SDIO_F0_DRIVE_STRENGTH	0x15
#define	ATHP_SDIO_F0_IRQ_MODE		0x16
#define	ATHP_SDIO_F0_ASYNC_INT_DELAY	0xf0
#define	ATHP_SDIO_F0_STRENGTH_ENABLE	0xf2
#define	ATHP_SDIO_F0_RTC_STATE		0x1138
#define	ATHP_SDIO_RTC_STATE_ON		0x01

/* What the chip has at ATHP_SDIO_HOST_INT_STATUS */
struct athp_sdio_int_regs {
	uint8_t		host_int_status;
	uint8_t		cpu_int_status;
	uint8_t		error_int_status;
	uint8_t		counter_int_status;
	uint8_t		mbox_frame;
	uint8_t		rx_lookahead_valid;
	uint8_t		host_int_status2;
	uint8_t		gmbox_rx_avail;
	__le32		rx_lookahead[8];
	__le32		int_status_enable;
} __packed;

/* The start of an HTC message with a frame to send */
struct athp_sdio_frame {
	struct ath10k_htc_hdr	htc_hdr;
	struct htt_cmd_hdr	cmd_hdr;
	struct htt_data_tx_desc	cmd_tx;
} __packed;

/* An HTC message on its way to the chip */
struct athp_sdio_tx {
	STAILQ_ENTRY(athp_sdio_tx) next;
	uint32_t		addr;
	uint32_t		len;
	int			credits;
	uint8_t			data[];
};

struct ath10k_sdio {
	struct ath10k		sc_sc;		/* must be first */
	struct sdio_func	*func;
	struct ath10k_hif_cb	hif_cb;

	/* Mailbox window for each HTC endpoint */
	uint32_t		mbox_addr[ATH10K_HTC_EP_COUNT];
	uint32_t		mbox_size[ATH10K_HTC_EP_COUNT];
	bool			swap_mbox;
	bool			powered;
	bool			used;		/* has started a firmware */

	/* Only used by the interrupt thread */
	uint8_t			*rx_buf;

	/* Protects tx_queue, frame_queue, started and failed */
	struct mtx		tx_mtx;
	char			tx_mtx_buf[16];
	STAILQ_HEAD(, athp_sdio_tx) tx_queue;
	STAILQ_HEAD(, athp_sdio_tx) frame_queue; /* waits for credits */
	bool			started;
	bool			failed;
	struct taskqueue	*tx_taskq;
	struct task		tx_task;
};

#endif	/* __IF_ATHP_SDIO_H__ */
