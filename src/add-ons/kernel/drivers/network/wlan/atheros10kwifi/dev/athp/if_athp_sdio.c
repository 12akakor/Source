/*-
 * SPDX-License-Identifier: ISC
 *
 * Copyright (c) 2004-2011 Atheros Communications Inc.
 * Copyright (c) 2011-2012,2017 Qualcomm Atheros, Inc.
 * Copyright (c) 2016-2017 Erik Stromdahl <erik.stromdahl@gmail.com>
 * Copyright (c) 2022-2024 Qualcomm Innovation Center, Inc. All rights reserved.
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

/*
 * SDIO attachment and transport, after sdio.c of Linux' ath10k.
 *
 * The chip has a mailbox instead of the copy engines of the PCI chips. BMI
 * commands and HTC messages are written to and read from a window in the
 * address space of function 1. Before a message can be read its length has to
 * be known: the first four bytes of the next message, the "lookahead", come
 * either from the interrupt registers or from the trailer of the message
 * before it.
 */

#include "opt_wlan.h"

#include <sys/param.h>
#include <sys/endian.h>
#include <sys/sockio.h>
#include <sys/mbuf.h>
#include <sys/kernel.h>
#include <sys/socket.h>
#include <sys/systm.h>
#include <sys/conf.h>
#include <sys/bus.h>
#include <sys/rman.h>
#include <sys/firmware.h>
#include <sys/module.h>
#include <sys/taskqueue.h>
#include <sys/condvar.h>

#include <machine/bus.h>
#include <machine/resource.h>

#include <net/bpf.h>
#include <net/if.h>
#include <net/if_var.h>
#include <net/if_arp.h>
#include <net/if_dl.h>
#include <net/if_media.h>
#include <net/if_types.h>

#include <netinet/in.h>
#include <netinet/in_systm.h>
#include <netinet/in_var.h>
#include <netinet/if_ether.h>
#include <netinet/ip.h>

#include <dev/sdio/sdio_haiku.h>

#include <net80211/ieee80211_var.h>
#include <net80211/ieee80211_regdomain.h>
#include <net80211/ieee80211_radiotap.h>
#include <net80211/ieee80211_ratectl.h>
#include <net80211/ieee80211_input.h>
#ifdef	IEEE80211_SUPPORT_SUPERG
#include <net80211/ieee80211_superg.h>
#endif

#include "hal/linux_compat.h"
#include "hal/linux_skb.h"
#include "hal/targaddrs.h"
#include "hal/hw.h"
#include "hal/rx_desc.h"
#include "hal/htt.h"
#include "hal/core.h"
#include "hal/htc.h"
#include "hal/wmi.h"
#include "hal/chip_id.h"

#include "if_athp_debug.h"
#include "if_athp_regio.h"
#include "if_athp_desc.h"
#include "if_athp_buf.h"
#include "if_athp_stats.h"
#include "if_athp_wmi.h"
#include "if_athp_core.h"
#include "if_athp_htc.h"
#include "if_athp_var.h"
#include "if_athp_hif.h"
#include "if_athp_sdio.h"
#include "if_athp_txrx.h"
#include "if_athp_main.h"
#include "if_athp_trace.h"
#include "if_athp_ioctl.h"
#include "if_athp_fwlog.h"

MALLOC_DECLARE(M_ATHPDEV);

#define	ATHP_SDIO_VENDOR_ATHEROS	0x0271
#define	ATHP_SDIO_DEVICE_QCA9377	0x0701

/* How long BMI waits for the chip */
#define	ATHP_SDIO_BMI_TIMEOUT_MSEC	2000

static inline struct ath10k_sdio *
ath10k_sdio_priv(struct ath10k *ar)
{
	return ((struct ath10k_sdio *)ar);
}

/*
 * Turn all interrupts on or off, inside the chip.
 */
static int
athp_sdio_enable_intrs(struct ath10k_sdio *sc, bool enable)
{
	const uint8_t on[4] = {
		ATHP_SDIO_INT_ALL,
		ATHP_SDIO_CPU_INT_ASSERT,
		ATHP_SDIO_ERROR_INT_RX_UNDERFLOW |
		    ATHP_SDIO_ERROR_INT_TX_OVERFLOW,
		ATHP_SDIO_COUNTER_INT_ASSERT
	};
	const uint8_t off[4] = {};

	return (-sdio_write_bytes(sc->func, ATHP_SDIO_INT_STATUS_ENABLE,
	    enable ? on : off, sizeof(on), true));
}

/*
 * The chip or the bus has failed. Keep the chip quiet, as its interrupt would
 * come back at once, and have the core restart it.
 */
static void
athp_sdio_fail(struct ath10k_sdio *sc, const char *reason)
{
	struct ath10k *ar = &sc->sc_sc;
	bool first;

	mtx_lock(&sc->tx_mtx);
	first = !sc->failed;
	sc->failed = true;
	mtx_unlock(&sc->tx_mtx);
	if (!first)
		return;

	ath10k_err(ar, "%s, restarting the chip\n", reason);
	(void) athp_sdio_enable_intrs(sc, false);
	taskqueue_enqueue(ar->workqueue, &ar->restart_work);
}

/*
 * Allow the mailbox to sleep, or keep it awake.
 */
static int
athp_sdio_set_sleep(struct ath10k_sdio *sc, bool sleep)
{
	struct ath10k *ar = &sc->sc_sc;
	uint32_t control;
	uint8_t state;
	int err, i;

	control = sdio_read_4(sc->func, ATHP_SDIO_CHIP_CONTROL, &err);
	if (err != 0)
		return (-err);
	if (sleep)
		control &= ~ATHP_SDIO_CHIP_CONTROL_AWAKE;
	else
		control |= ATHP_SDIO_CHIP_CONTROL_AWAKE;
	sdio_write_4(sc->func, ATHP_SDIO_CHIP_CONTROL, control, &err);
	if (err != 0 || sleep)
		return (-err);

	for (i = 0; i < 10; i++) {
		DELAY(125);
		state = sdio_f0_read_1(sc->func, ATHP_SDIO_F0_RTC_STATE, &err);
		if (err != 0)
			return (-err);
		if ((state & 0x3) == ATHP_SDIO_RTC_STATE_ON)
			return (0);
		DELAY(1500);
	}

	/* as in Linux this isn't fatal, but good to know */
	ath10k_warn(ar, "the chip did not wake up (state %d)\n",
	    state & 0x3);
	return (0);
}

/*
 * Diagnostic window: any address of the chip, 4 bytes at a time. A longer
 * transfer would run into the address registers that follow the data register.
 */
static int
athp_sdio_diag_read(struct ath10k *ar, u32 address, void *buf, size_t buf_len)
{
	struct ath10k_sdio *sc = ath10k_sdio_priv(ar);
	uint8_t *data = buf;
	uint8_t word[4];
	size_t offset;
	int err;

	for (offset = 0; offset < buf_len; offset += 4) {
		sdio_write_4(sc->func, ATHP_SDIO_WINDOW_READ_ADDR,
		    address + offset, &err);
		if (err != 0)
			return (-err);
		err = sdio_read_bytes(sc->func, ATHP_SDIO_WINDOW_DATA, word,
		    sizeof(word), true);
		if (err != 0)
			return (-err);
		memcpy(data + offset, word, MIN(buf_len - offset, 4));
	}
	return (0);
}

static int
athp_sdio_diag_write(struct ath10k *ar, u32 address, const void *buf,
    int nbytes)
{
	struct ath10k_sdio *sc = ath10k_sdio_priv(ar);
	const uint8_t *data = buf;
	int err, offset;

	if ((nbytes & 3) != 0)
		return (-EINVAL);

	for (offset = 0; offset < nbytes; offset += 4) {
		err = sdio_write_bytes(sc->func, ATHP_SDIO_WINDOW_DATA,
		    data + offset, 4, true);
		if (err != 0)
			return (-err);
		sdio_write_4(sc->func, ATHP_SDIO_WINDOW_WRITE_ADDR,
		    address + offset, &err);
		if (err != 0)
			return (-err);
	}
	return (0);
}

/*
 * Wait until any of the bits in mask is set in a register.
 */
static int
athp_sdio_bmi_wait(struct ath10k_sdio *sc, uint32_t reg, uint32_t mask)
{
	int deadline = ticks + MSEC_2_TICKS(ATHP_SDIO_BMI_TIMEOUT_MSEC);
	uint32_t value;
	int err;

	do {
		value = sdio_read_4(sc->func, reg, &err);
		if (err != 0)
			return (-err);
		if ((value & mask) != 0)
			return (0);
	} while ((int)(ticks - deadline) < 0);

	return (-ETIMEDOUT);
}

/*
 * Send a BMI command, get the response, or both.
 */
static int
athp_sdio_exchange_bmi_msg(struct ath10k *ar, void *req, u32 req_len,
    void *resp, u32 *resp_len)
{
	struct ath10k_sdio *sc = ath10k_sdio_priv(ar);
	int err;

	if (req != NULL) {
		/* reading the counter takes the credit */
		err = athp_sdio_bmi_wait(sc, ATHP_SDIO_BMI_CREDITS, 0xff);
		if (err == 0) {
			err = -sdio_write_bytes(sc->func, ATHP_SDIO_MBOX_ADDR,
			    req, req_len, true);
		}
		if (err != 0) {
			ath10k_warn(ar, "could not send a BMI command: %d\n",
			    err);
			return (err);
		}
	}

	if (resp == NULL || resp_len == NULL)
		return (0);

	err = athp_sdio_bmi_wait(sc, ATHP_SDIO_HOST_INT_STATUS,
	    ATHP_SDIO_INT_MBOX0);
	if (err == 0) {
		err = -sdio_read_bytes(sc->func, ATHP_SDIO_MBOX_ADDR, resp,
		    *resp_len, true);
	}
	if (err != 0)
		ath10k_warn(ar, "no response to a BMI command: %d\n", err);
	return (err);
}

/*
 * Get the lookaheads from a trailer. As the trailer comes from the chip
 * nothing in it can be trusted.
 */
static int
athp_sdio_rx_trailer(struct ath10k_sdio *sc, const uint8_t *trailer,
    int length, uint32_t *lookaheads, int *n_lookaheads)
{
	const struct ath10k_htc_record *record;
	int count;

	while (length > 0) {
		record = (const struct ath10k_htc_record *)trailer;
		if (length < (int)sizeof(record->hdr) ||
		    length < (int)sizeof(record->hdr) + record->hdr.len)
			return (-EINVAL);

		if (record->hdr.id == ATH10K_HTC_RECORD_LOOKAHEAD) {
			const struct ath10k_htc_lookahead_report *report =
			    record->lookahead_report;

			if (record->hdr.len < sizeof(*report))
				return (-EINVAL);
			/* the chip also sends reports that aren't valid */
			if (report->pre_valid ==
			    ((~report->post_valid) & 0xff)) {
				memcpy(lookaheads, report->lookahead, 4);
				*n_lookaheads = 1;
			}
		} else if (record->hdr.id ==
		    ATH10K_HTC_RECORD_LOOKAHEAD_BUNDLE) {
			count = record->hdr.len /
			    sizeof(struct ath10k_htc_lookahead_bundle);
			if (count == 0 ||
			    count > ATH10K_HTC_MAX_MSGS_PER_BUNDLE)
				return (-EINVAL);
			memcpy(lookaheads, record->lookahead_bundle, 4 * count);
			*n_lookaheads = count;
		}

		trailer += sizeof(record->hdr) + record->hdr.len;
		length -= sizeof(record->hdr) + record->hdr.len;
	}
	return (0);
}

/*
 * Hand a message over to HTC. size is what was read for it, padding included.
 */
static int
athp_sdio_rx_msg(struct ath10k_sdio *sc, const uint8_t *msg, uint32_t size,
    bool use_lookaheads, uint32_t *lookaheads, int *n_lookaheads)
{
	struct ath10k *ar = &sc->sc_sc;
	const struct ath10k_htc_hdr *hdr = (const struct ath10k_htc_hdr *)msg;
	const uint32_t payload_len = __le16_to_cpu(hdr->len);
	const uint32_t len = sizeof(*hdr) + payload_len;
	struct athp_buf *pbuf;
	int err;

	if (len > size)
		return (-EINVAL);

	if (use_lookaheads &&
	    (hdr->flags & ATH10K_HTC_FLAG_TRAILER_PRESENT) != 0) {
		if (hdr->trailer_len > payload_len)
			return (-EINVAL);
		err = athp_sdio_rx_trailer(sc, msg + len - hdr->trailer_len,
		    hdr->trailer_len, lookaheads, n_lookaheads);
		if (err != 0)
			return (err);
	}

	/* HTC calls the handler of the service, so there has to be one */
	if (hdr->eid >= ATH10K_HTC_EP_COUNT || (hdr->eid != ATH10K_HTC_EP_0 &&
	    ar->htc.endpoint[hdr->eid].service_id == ATH10K_HTC_SVC_ID_UNUSED)) {
		ath10k_warn(ar, "message for unused endpoint %d\n", hdr->eid);
		return (0);
	}

	pbuf = athp_getbuf(ar, &ar->buf_rx, len);
	if (pbuf == NULL)
		return (0);	/* only this message is lost */
	if (pbuf->m->m_next != NULL) {
		ath10k_warn(ar, "no single buffer for %u bytes\n", len);
		athp_freebuf(ar, &ar->buf_rx, pbuf);
		return (0);
	}
	memcpy(mbuf_skb_data(pbuf->m), msg, len);
	athp_buf_set_len(pbuf, len);
	(void) sc->hif_cb.rx_completion(ar, pbuf);
	return (0);
}

/*
 * Read all messages that a lookahead announces: one, or a bundle of messages
 * that take up the same space.
 */
static int
athp_sdio_rx_lookahead(struct ath10k_sdio *sc, uint32_t lookahead,
    uint32_t *lookaheads, int *n_lookaheads)
{
	struct ath10k *ar = &sc->sc_sc;
	const uint8_t *bytes = (const uint8_t *)&lookahead;
	const uint8_t flags = bytes[1];
	const uint32_t size = roundup(sizeof(struct ath10k_htc_hdr) +
	    (bytes[2] | (bytes[3] << 8)), ATHP_SDIO_BLOCK_SIZE);
	uint32_t before_last, last_size, i;
	int err;

	if (size > ATHP_SDIO_MAX_MSG_SIZE)
		return (-EINVAL);

	/* the number of messages before the last one of the bundle */
	before_last = (flags & ATH10K_HTC_FLAG_BUNDLE_MASK) >> 4;
	if (ar->htc.max_msgs_per_htc_bundle > 16)
		before_last += (flags & ATH10K_HTC_FLAG_BUNDLE_EXTRA_MASK) << 2;
	if ((int)before_last > ar->htc.max_msgs_per_htc_bundle)
		return (-EINVAL);

	last_size = size;
	if ((flags & ATH10K_HTC_FLAG_RECV_1MORE_BLOCK) != 0)
		last_size += ATHP_SDIO_BLOCK_SIZE;
	if (before_last * size + last_size > ATHP_SDIO_RX_BUF_SIZE)
		return (-E2BIG);

	err = -sdio_read_bytes(sc->func, ATHP_SDIO_MBOX_ADDR, sc->rx_buf,
	    before_last * size + last_size, false);
	for (i = 0; err == 0 && i <= before_last; i++) {
		err = athp_sdio_rx_msg(sc, sc->rx_buf + i * size,
		    i < before_last ? size : last_size, i == before_last,
		    lookaheads, n_lookaheads);
	}
	return (err);
}

/*
 * Interrupt handler. This runs in a thread; the card interrupt is off until it
 * returns.
 */
static void
athp_sdio_intr(void *arg)
{
	struct ath10k_sdio *sc = arg;
	struct ath10k *ar = &sc->sc_sc;
	struct athp_sdio_int_regs regs;
	uint32_t current[ATH10K_HTC_MAX_MSGS_PER_BUNDLE];
	uint32_t next[ATH10K_HTC_MAX_MSGS_PER_BUNDLE];
	uint8_t clear[4] = {};
	int n_current, n_next, i, err;

	/*
	 * Whoever stopped the driver also turns the chip's interrupts off, but
	 * can't get to it on a CPU that this thread keeps busy: the interrupt
	 * comes back as long as the chip isn't quiet.
	 */
	if (!sc->started || sc->failed) {
		(void) athp_sdio_enable_intrs(sc, false);
		return;
	}

	while (sc->started && !sc->failed) {
		if (sdio_read_bytes(sc->func, ATHP_SDIO_HOST_INT_STATUS, &regs,
		    sizeof(regs), true) != 0) {
			athp_sdio_fail(sc, "cannot read the interrupt status");
			return;
		}
		if ((regs.host_int_status & ATHP_SDIO_INT_ALL) == 0)
			return;

		n_current = 0;
		if ((regs.host_int_status & ATHP_SDIO_INT_MBOX0) != 0 &&
		    (regs.rx_lookahead_valid & ATHP_SDIO_INT_MBOX0) != 0) {
			memcpy(&current[0], &regs.rx_lookahead[0], 4);
			n_current = 1;
		} else if ((regs.host_int_status & ATHP_SDIO_INT_ALL) ==
		    ATHP_SDIO_INT_MBOX0) {
			/* announced, but not there yet: wait for the next one */
			return;
		}

		while (n_current > 0) {
			n_next = 0;
			for (i = 0; i < n_current; i++) {
				if (!sc->started)
					return;
				err = athp_sdio_rx_lookahead(sc, current[i],
				    next, &n_next);
				if (err != 0) {
					ath10k_err(ar, "receive error %d, "
					    "lookahead %08x\n", err,
					    __le32_to_cpu(current[i]));
					athp_sdio_fail(sc, "lost track of the "
					    "mailbox");
					return;
				}
			}
			memcpy(current, next, 4 * n_next);
			n_current = n_next;
		}

		if ((regs.host_int_status & ATHP_SDIO_INT_ERROR) != 0) {
			ath10k_warn(ar, "mailbox error 0x%x\n",
			    regs.error_int_status);
			/* one register is written, four times */
			clear[0] = regs.error_int_status & 0x0f;
			(void) sdio_write_bytes(sc->func,
			    ATHP_SDIO_ERROR_INT_STATUS, clear, sizeof(clear),
			    false);
		}
		if ((regs.host_int_status & ATHP_SDIO_INT_CPU) != 0) {
			clear[0] = regs.cpu_int_status &
			    ATHP_SDIO_CPU_INT_ASSERT;
			(void) sdio_write_bytes(sc->func,
			    ATHP_SDIO_CPU_INT_STATUS, clear, sizeof(clear),
			    false);
		}
		if ((regs.host_int_status & ATHP_SDIO_INT_COUNTER) != 0) {
			/* reading the counter clears it */
			(void) sdio_read_4(sc->func, ATHP_SDIO_COUNT_DEC, NULL);
		}
		if (((regs.host_int_status & ATHP_SDIO_INT_CPU) != 0 &&
		    (regs.cpu_int_status & ATHP_SDIO_CPU_INT_ASSERT) != 0) ||
		    ((regs.host_int_status & ATHP_SDIO_INT_COUNTER) != 0 &&
		    (regs.counter_int_status &
		    ATHP_SDIO_COUNTER_INT_ASSERT) != 0)) {
			athp_sdio_fail(sc, "firmware crashed");
			return;
		}
	}
}

/*
 * Get the next message to write. A frame has to wait until the firmware has room
 * for it: writing more makes the mailbox overflow, after which the firmware
 * crashes.
 */
static struct athp_sdio_tx *
athp_sdio_tx_next(struct ath10k_sdio *sc, bool *is_frame)
{
	struct ath10k *ar = &sc->sc_sc;
	struct ath10k_htc *htc = &ar->htc;
	struct ath10k_htc_ep *ep = &htc->endpoint[ar->htt.eid];
	struct athp_sdio_tx *tx;

	*is_frame = false;
	mtx_lock(&sc->tx_mtx);
	tx = STAILQ_FIRST(&sc->tx_queue);
	if (tx != NULL) {
		STAILQ_REMOVE_HEAD(&sc->tx_queue, next);
	} else if ((tx = STAILQ_FIRST(&sc->frame_queue)) != NULL) {
		ATHP_HTC_TX_LOCK(htc);
		if (ep->tx_credits >= tx->credits) {
			ep->tx_credits -= tx->credits;
			STAILQ_REMOVE_HEAD(&sc->frame_queue, next);
			*is_frame = true;
		} else
			tx = NULL;
		ATHP_HTC_TX_UNLOCK(htc);
	}
	mtx_unlock(&sc->tx_mtx);
	return (tx);
}

/*
 * The firmware has the frame. Unless the frame asks for it there will be no
 * report, so it is done now.
 */
static void
athp_sdio_frame_written(struct ath10k *ar, struct athp_sdio_tx *tx)
{
	struct htt_data_tx_desc *desc =
	    &((struct athp_sdio_frame *)tx->data)->cmd_tx;
	struct htt_tx_done tx_done = {};

	if (__le16_to_cpu(desc->id) == ar->htt.ping.msdu_id &&
	    ar->htt.ping.written == 0)
		ar->htt.ping.written = system_time();

	if ((__le16_to_cpu(desc->flags1) &
	    HTT_DATA_TX_DESC_FLAGS1_TX_COMPLETE) != 0)
		return;
	tx_done.success = true;
	tx_done.msdu_id = __le16_to_cpu(desc->id);
	ath10k_txrx_tx_unref(&ar->htt, &tx_done);
}

/*
 * Write the queued messages. As this sleeps, it can't be done by the caller of
 * tx_sg().
 */
static void
athp_sdio_tx_task(void *arg, int npending)
{
	struct ath10k_sdio *sc = arg;
	struct athp_sdio_tx *tx;
	bool is_frame;
	int err;

	while ((tx = athp_sdio_tx_next(sc, &is_frame)) != NULL) {
		err = 0;
		if (!sc->failed) {
			err = sdio_write_bytes(sc->func, tx->addr, tx->data,
			    tx->len, true);
			if (err == 0 && is_frame)
				athp_sdio_frame_written(&sc->sc_sc, tx);
		}
		free(tx, M_ATHPDEV);
		if (err != 0)
			athp_sdio_fail(sc, "cannot write to the mailbox");
	}
}

/*
 * Queue one HTC message, made up of all the items. It is copied, so the items
 * are complete when this returns.
 *
 * shortcut: one write per message, bundle them when transmitting is too slow.
 */
static int
athp_sdio_tx_sg(struct ath10k *ar, u8 pipe_id,
    struct ath10k_hif_sg_item *items, int n_items)
{
	struct ath10k_sdio *sc = ath10k_sdio_priv(ar);
	struct ath10k_htc *htc = &ar->htc;
	struct athp_sdio_tx *tx;
	uint32_t len = 0, padded_len;
	bool is_frame = false;
	int i;

	for (i = 0; i < n_items; i++)
		len += items[i].len;
	padded_len = roundup(len, ATHP_SDIO_BLOCK_SIZE);
	if (pipe_id >= ATH10K_HTC_EP_COUNT ||
	    padded_len > ATHP_SDIO_MAX_MSG_SIZE)
		return (-EINVAL);

	tx = malloc(sizeof(*tx) + padded_len, M_ATHPDEV, M_NOWAIT | M_ZERO);
	if (tx == NULL)
		return (-ENOMEM);
	/* the chip takes a message once the end of the window is written */
	tx->addr = sc->mbox_addr[pipe_id] + sc->mbox_size[pipe_id] - padded_len;
	tx->len = padded_len;
	tx->credits = howmany(len, max(htc->target_credit_size, 1));
	len = 0;
	for (i = 0; i < n_items; i++) {
		memcpy(tx->data + len, items[i].vaddr, items[i].len);
		len += items[i].len;
	}

	mtx_lock(&sc->tx_mtx);
	if (!sc->started || sc->failed) {
		mtx_unlock(&sc->tx_mtx);
		free(tx, M_ATHPDEV);
		return (-ESHUTDOWN);
	}
	if (ar->htt.disable_tx_comp && pipe_id == ar->htt.eid) {
		is_frame = ((struct athp_sdio_frame *)tx->data)->
		    cmd_hdr.msg_type == HTT_H2T_MSG_TYPE_TX_FRM;
		if (!is_frame) {
			/* a command goes first, and is only counted */
			ATHP_HTC_TX_LOCK(htc);
			htc->endpoint[pipe_id].tx_credits -= tx->credits;
			ATHP_HTC_TX_UNLOCK(htc);
		}
	}
	if (is_frame)
		STAILQ_INSERT_TAIL(&sc->frame_queue, tx, next);
	else
		STAILQ_INSERT_TAIL(&sc->tx_queue, tx, next);
	mtx_unlock(&sc->tx_mtx);
	taskqueue_enqueue(sc->tx_taskq, &sc->tx_task);

	for (i = 0; i < n_items; i++) {
		if (items[i].transfer_context != NULL) {
			(void) sc->hif_cb.tx_completion(ar,
			    items[i].transfer_context);
		}
	}
	return (0);
}

static void
athp_sdio_set_callbacks(struct ath10k *ar, struct ath10k_hif_cb *callbacks)
{
	ath10k_sdio_priv(ar)->hif_cb = *callbacks;
}

static void
athp_sdio_get_default_pipe(struct ath10k *ar, u8 *ul_pipe, u8 *dl_pipe)
{
	*ul_pipe = ATH10K_HTC_EP_0;
	*dl_pipe = ATH10K_HTC_EP_0;
}

static void
athp_sdio_send_complete_check(struct ath10k *ar, u8 pipe_id, int force)
{
	struct ath10k_sdio *sc = ath10k_sdio_priv(ar);

	/* messages are complete once they are queued, but may need credits */
	taskqueue_enqueue(sc->tx_taskq, &sc->tx_task);
}

static u16
athp_sdio_get_free_queue_number(struct ath10k *ar, u8 pipe_id)
{
	return (0);
}

/*
 * A pipe is an HTC endpoint here. WMI and HTT each get one of the two extended
 * windows, and the firmware says which.
 */
static int
athp_sdio_map_service_to_pipe(struct ath10k *ar, u16 service_id, u8 *ul_pipe,
    u8 *dl_pipe, int *ul_is_polled, int *dl_is_polled)
{
	struct ath10k_sdio *sc = ath10k_sdio_priv(ar);
	bool low;
	int eid;

	*ul_is_polled = 0;
	*dl_is_polled = 0;

	for (eid = 0; eid < ATH10K_HTC_EP_COUNT; eid++) {
		if (ar->htc.endpoint[eid].service_id == service_id)
			break;
	}
	if (eid == ATH10K_HTC_EP_COUNT)
		return (-EINVAL);

	switch (service_id) {
	case ATH10K_HTC_SVC_ID_RSVD_CTRL:
		low = true;
		break;
	case ATH10K_HTC_SVC_ID_WMI_CONTROL:
		low = !sc->swap_mbox;
		break;
	case ATH10K_HTC_SVC_ID_HTT_DATA_MSG:
		low = sc->swap_mbox;
		break;
	default:
		return (-EINVAL);
	}

	sc->mbox_addr[eid] = low ? ATHP_SDIO_MBOX_EXT0_ADDR :
	    ATHP_SDIO_MBOX_EXT1_ADDR;
	sc->mbox_size[eid] = low ? ATHP_SDIO_MBOX_EXT0_SIZE :
	    ATHP_SDIO_MBOX_EXT1_SIZE;
	*ul_pipe = eid;
	*dl_pipe = eid;
	return (0);
}

static void
athp_sdio_hif_stop(struct ath10k *ar)
{
	struct ath10k_sdio *sc = ath10k_sdio_priv(ar);
	struct athp_sdio_tx *tx;
	int conf_locks = 0;
	bool started;

	mtx_lock(&sc->tx_mtx);
	started = sc->started;
	sc->started = false;
	mtx_unlock(&sc->tx_mtx);
	/* a restart stops twice */
	if (!started)
		return;

	(void) athp_sdio_enable_intrs(sc, false);

	/*
	 * The interrupt thread may be waiting for the conf lock, in the credit
	 * handler of WMI for example, so it can't be held while waiting for
	 * the thread. The core already lets go of it just before this, while
	 * it waits for the firmware to suspend.
	 */
	while (mtx_owned(&ar->sc_conf_mtx)) {
		ATHP_CONF_UNLOCK(ar);
		conf_locks++;
	}
	sdio_teardown_intr(sc->func);
	taskqueue_drain(sc->tx_taskq, &sc->tx_task);
	while (conf_locks-- > 0)
		ATHP_CONF_LOCK(ar);

	/* nothing is added any more, and the task is done */
	STAILQ_CONCAT(&sc->tx_queue, &sc->frame_queue);
	while ((tx = STAILQ_FIRST(&sc->tx_queue)) != NULL) {
		STAILQ_REMOVE_HEAD(&sc->tx_queue, next);
		free(tx, M_ATHPDEV);
	}
}

static int
athp_sdio_hif_start(struct ath10k *ar)
{
	struct ath10k_sdio *sc = ath10k_sdio_priv(ar);
	int err;

	/* Give the firmware time to handle the BMI done command */
	pause("athpsd", MSEC_2_TICKS(20));
	err = athp_sdio_enable_intrs(sc, false);
	if (err != 0)
		return (err);

	/* The firmware says it is ready on endpoint 0, before any mapping */
	sc->mbox_addr[ATH10K_HTC_EP_0] = ATHP_SDIO_MBOX_EXT0_ADDR;
	sc->mbox_size[ATH10K_HTC_EP_0] = ATHP_SDIO_MBOX_EXT0_SIZE;
	sc->swap_mbox = false;

	sc->failed = false;
	sc->started = true;
	err = -sdio_setup_intr(sc->func, athp_sdio_intr, sc);
	if (err != 0) {
		sc->started = false;
		return (err);
	}
	err = athp_sdio_enable_intrs(sc, true);

	/*
	 * Let the mailbox sleep once and then keep it awake.
	 *
	 * shortcut: it stays awake until power_down, let it sleep when idle
	 * when this runs on a battery.
	 */
	if (err == 0)
		err = athp_sdio_set_sleep(sc, true);
	if (err == 0) {
		pause("athpsd", MSEC_2_TICKS(20));
		err = athp_sdio_set_sleep(sc, false);
	}
	if (err != 0)
		athp_sdio_hif_stop(ar);
	return (err);
}

/*
 * The firmware is up: see if it agreed to swap the mailbox windows, and to give
 * credits for frames.
 */
static int
athp_sdio_hif_start_post(struct ath10k *ar)
{
	__le32 flags;
	int err;

	err = athp_sdio_diag_read(ar,
	    host_interest_item_address(HI_ITEM(hi_acs_flags)), &flags,
	    sizeof(flags));
	if (err != 0)
		return (err);
	ath10k_sdio_priv(ar)->swap_mbox = (__le32_to_cpu(flags) &
	    HI_ACS_FLAGS_SDIO_SWAP_MAILBOX_FW_ACK) != 0;
	ar->htt.disable_tx_comp = (__le32_to_cpu(flags) &
	    HI_ACS_FLAGS_SDIO_REDUCE_TX_COMPL_FW_ACK) != 0;
	if (!ar->htt.disable_tx_comp)
		ath10k_warn(ar, "no transmit credits from this firmware\n");
	return (0);
}

/*
 * Set bits in a register of function 0.
 */
static int
athp_sdio_f0_update(struct ath10k_sdio *sc, uint32_t addr, uint8_t mask,
    uint8_t bits)
{
	uint8_t value;
	int err;

	value = sdio_f0_read_1(sc->func, addr, &err);
	if (err == 0) {
		sdio_f0_write_1(sc->func, addr, (value & ~mask) | bits, &err);
	}
	return (-err);
}

static int
athp_sdio_power_up(struct ath10k *ar)
{
	struct ath10k_sdio *sc = ath10k_sdio_priv(ar);
	int err;

	if (sc->powered)
		return (0);

	/*
	 * Once its firmware has run, the chip only takes a new one after a real
	 * reset. The core starts the firmware more than once: to ask for the MAC
	 * address, when the interface goes up, and after a crash. An earlier
	 * instance of the driver may have started it as well. Without a way to
	 * reset the chip the first start still has a chance.
	 */
	err = sdio_reset_card(sc->func);
	if (err != 0 && (err != EOPNOTSUPP || sc->used)) {
		ath10k_err(ar, "cannot reset the chip: %d\n", err);
		return (-err);
	}
	sc->used = true;

	/* driver type D, and allow the types A, C and D */
	err = athp_sdio_f0_update(sc, ATHP_SDIO_F0_DRIVE_STRENGTH, 0x70, 0x30);
	if (err == 0) {
		err = athp_sdio_f0_update(sc, ATHP_SDIO_F0_STRENGTH_ENABLE, 0,
		    0x0e);
	}
	/* card interrupts in 4 bit mode while the clock is off */
	if (err == 0)
		err = athp_sdio_f0_update(sc, ATHP_SDIO_F0_IRQ_MODE, 0, 0x02);
	if (err == 0) {
		err = athp_sdio_f0_update(sc, ATHP_SDIO_F0_ASYNC_INT_DELAY,
		    0xc0, 0x80);
	}
	if (err == 0)
		err = -sdio_set_block_size(sc->func, ATHP_SDIO_BLOCK_SIZE);
	if (err == 0)
		err = -sdio_enable_func(sc->func);
	if (err != 0) {
		ath10k_err(ar, "cannot set up the SDIO function: %d\n", err);
		return (err);
	}
	sc->powered = true;

	pause("athpsd", MSEC_2_TICKS(20));
	return (athp_sdio_enable_intrs(sc, false));
}

static void
athp_sdio_power_down(struct ath10k *ar)
{
	struct ath10k_sdio *sc = ath10k_sdio_priv(ar);

	if (!sc->powered)
		return;
	sc->powered = false;

	(void) athp_sdio_set_sleep(sc, true);
	(void) sdio_disable_func(sc->func);
}

static const struct ath10k_hif_ops ath10k_sdio_hif_ops = {
	.tx_sg			= athp_sdio_tx_sg,
	.diag_read		= athp_sdio_diag_read,
	.diag_write		= athp_sdio_diag_write,
	.exchange_bmi_msg	= athp_sdio_exchange_bmi_msg,
	.start			= athp_sdio_hif_start,
	.start_post		= athp_sdio_hif_start_post,
	.stop			= athp_sdio_hif_stop,
	.map_service_to_pipe	= athp_sdio_map_service_to_pipe,
	.get_default_pipe	= athp_sdio_get_default_pipe,
	.send_complete_check	= athp_sdio_send_complete_check,
	.set_callbacks		= athp_sdio_set_callbacks,
	.get_free_queue_number	= athp_sdio_get_free_queue_number,
	.power_up		= athp_sdio_power_up,
	.power_down		= athp_sdio_power_down,
};

static int
athp_sdio_probe(device_t dev)
{
	const struct sdio_attach_args *args = device_get_ivars(dev);

	if (args->vendor != ATHP_SDIO_VENDOR_ATHEROS ||
	    args->device != ATHP_SDIO_DEVICE_QCA9377)
		return (ENXIO);

	device_set_desc(dev, "QCA9377");
	return (BUS_PROBE_DEFAULT);
}

static void
athp_sdio_destroy_mutexes(struct ath10k_sdio *sc)
{
	struct ath10k *ar = &sc->sc_sc;

	mtx_destroy(&sc->tx_mtx);
	mtx_destroy(&ar->sc_conf_mtx);
	mtx_destroy(&ar->sc_data_mtx);
	mtx_destroy(&ar->sc_buf_mtx);
	mtx_destroy(&ar->sc_dma_mtx);
	mtx_destroy(&ar->sc_arvif_mtx);
	mtx_destroy(&ar->sc_mtx);
}

static int
athp_sdio_attach(device_t dev)
{
	struct ath10k_sdio *sc = device_get_softc(dev);
	struct ath10k *ar = &sc->sc_sc;

	ar->sc_dev = dev;
	ar->sc_invalid = 1;
	sc->func = sdio_get_function(dev);
	STAILQ_INIT(&sc->tx_queue);
	STAILQ_INIT(&sc->frame_queue);
	TASK_INIT(&sc->tx_task, 0, athp_sdio_tx_task, sc);

	/* Attach the log to gather information early if tunable is set. */
	ath10k_fwlog_register(ar);
	athp_attach_sysctl(ar);

	ar->sc_rx_wmi = 1;
	ar->sc_rx_htt = 1;

	if (ATHP_IS_ERR_RET(ath10k_core_init(ar)))
		return (ENXIO);

	sprintf(ar->sc_mtx_buf, "%s:def", device_get_nameunit(dev));
	mtx_init(&ar->sc_mtx, ar->sc_mtx_buf, MTX_NETWORK_LOCK, MTX_DEF);
	sprintf(ar->sc_buf_mtx_buf, "%s:buf", device_get_nameunit(dev));
	mtx_init(&ar->sc_buf_mtx, ar->sc_buf_mtx_buf, "athp buf", MTX_DEF);
	sprintf(ar->sc_dma_mtx_buf, "%s:dma", device_get_nameunit(dev));
	mtx_init(&ar->sc_dma_mtx, ar->sc_dma_mtx_buf, "athp dma", MTX_DEF);
	sprintf(ar->sc_conf_mtx_buf, "%s:conf", device_get_nameunit(dev));
	mtx_init(&ar->sc_conf_mtx, ar->sc_conf_mtx_buf, "athp conf",
	    MTX_DEF | MTX_RECURSE);
	sprintf(ar->sc_data_mtx_buf, "%s:data", device_get_nameunit(dev));
	mtx_init(&ar->sc_data_mtx, ar->sc_data_mtx_buf, "athp data", MTX_DEF);
	sprintf(ar->sc_arvif_mtx_buf, "%s:arvif", device_get_nameunit(dev));
	mtx_init(&ar->sc_arvif_mtx, ar->sc_arvif_mtx_buf, MTX_NETWORK_LOCK,
	    MTX_DEF);
	snprintf(sc->tx_mtx_buf, sizeof(sc->tx_mtx_buf), "%s:sdtx",
	    device_get_nameunit(dev));
	mtx_init(&sc->tx_mtx, sc->tx_mtx_buf, "athp sdio tx", MTX_DEF);

	callout_init_mtx(&ar->scan.timeout, &ar->sc_data_mtx, 0);

	if (ath10k_htt_rx_alloc_desc(ar, &ar->htt) != 0) {
		device_printf(dev, "%s: failed to alloc HTT RX descriptors\n",
		    __func__);
		goto bad;
	}

	sc->rx_buf = malloc(ATHP_SDIO_RX_BUF_SIZE, M_ATHPDEV, M_WAITOK);
	sc->tx_taskq = taskqueue_create("athp sdio taskq", M_WAITOK,
	    taskqueue_thread_enqueue, &sc->tx_taskq);
	if (sc->rx_buf == NULL || sc->tx_taskq == NULL ||
	    taskqueue_start_threads(&sc->tx_taskq, 1, PI_NET, "%s sdio taskq",
	    device_get_nameunit(dev)) != 0) {
		device_printf(dev, "%s: out of memory\n", __func__);
		goto bad;
	}

	/* The parts of the chip behind the mailbox are those of the QCA6174 */
	ar->sc_hwrev = ATH10K_HW_QCA6174;
	ar->sc_regofs = &qca6174_regs;
	ar->sc_regvals = &qca6174_values;
	/* The firmware wants the PCI device ID here, also without PCI */
	ar->sc_chipid = QCA9377_1_0_DEVICE_ID;

	if (athp_setup_bufs(ar) != 0)
		goto bad;

	ar->hif.ops = &ath10k_sdio_hif_ops;
	ar->hif.bus = ATH10K_BUS_SDIO;
	ar->sc_invalid = 0;

	athp_ioctl_setup(ar);
	if (ath10k_core_register(ar) != 0) {
		device_printf(dev, "%s: core registration failed\n", __func__);
		athp_ioctl_teardown(ar);
		athp_free_bufs(ar);
		goto bad;
	}
	return (0);

bad:
	ath10k_htt_rx_free_desc(ar, &ar->htt);
	if (sc->tx_taskq != NULL)
		taskqueue_free(sc->tx_taskq);
	free(sc->rx_buf, M_ATHPDEV);
	athp_sdio_destroy_mutexes(sc);
	ath10k_core_destroy(ar);
	return (ENXIO);
}

static int
athp_sdio_detach(device_t dev)
{
	struct ath10k_sdio *sc = device_get_softc(dev);
	struct ath10k *ar = &sc->sc_sc;

	ar->sc_invalid = 1;
	athp_ioctl_teardown(ar);

	/* stop the core - this detaches net80211 */
	ath10k_core_unregister(ar);
	/* both do nothing if the core has already done them */
	athp_sdio_hif_stop(ar);
	athp_sdio_power_down(ar);

	ath10k_htt_rx_free_desc(ar, &ar->htt);
	athp_free_bufs(ar);
	ath10k_core_destroy(ar);
	taskqueue_free(sc->tx_taskq);
	free(sc->rx_buf, M_ATHPDEV);
	bus_generic_detach(dev);
	athp_trace_close(ar);
	athp_sdio_destroy_mutexes(sc);
	return (0);
}

static int
athp_sdio_suspend(device_t dev)
{
	struct ath10k_sdio *sc = device_get_softc(dev);

	return (athp_suspend(&sc->sc_sc));
}

static int
athp_sdio_resume(device_t dev)
{
	struct ath10k_sdio *sc = device_get_softc(dev);

	return (athp_resume(&sc->sc_sc));
}

static int
athp_sdio_shutdown(device_t dev)
{
	struct ath10k_sdio *sc = device_get_softc(dev);

	return (athp_shutdown(&sc->sc_sc));
}

static device_method_t athp_sdio_methods[] = {
	DEVMETHOD(device_probe,		athp_sdio_probe),
	DEVMETHOD(device_attach,	athp_sdio_attach),
	DEVMETHOD(device_detach,	athp_sdio_detach),
	DEVMETHOD(device_suspend,	athp_sdio_suspend),
	DEVMETHOD(device_resume,	athp_sdio_resume),
	DEVMETHOD(device_shutdown,	athp_sdio_shutdown),

	DEVMETHOD_END
};

static driver_t athp_sdio_driver = {
	.name = "athp",
	.methods = athp_sdio_methods,
	.size = sizeof(struct ath10k_sdio)
};

DRIVER_MODULE(athp_sdio, sdio, athp_sdio_driver, NULL, NULL);
