// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * libiio - Library for interfacing industrial I/O (IIO) devices
 *
 * Copyright (C) 2026 Analog Devices, Inc.
 */

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "daqiri-udp-core.h"
#include "iiod-udp-stream.h"

static void dq_core_settled(struct dq_udp_core *c)
{
	if (c->settled)
		c->settled(c->arg);
}

int dq_core_init(struct dq_udp_core *c, bool lossy)
{
	memset(c, 0, sizeof(*c));
	dq_udp_rx_init(&c->rx);

	/* The device's own sample layout: copied as it comes, never swapped */
	return dq_asm_init(&c->as, DQ_SWAP_NONE, lossy, DQ_UDP_CARRY_CAP);
}

void dq_core_fini(struct dq_udp_core *c)
{
	free(c->split);
	c->split = NULL;
	dq_asm_fini(&c->as);
}

void dq_core_start(struct dq_udp_core *c, uint32_t stream_id, uint16_t payload_bytes)
{
	dq_udp_rx_start(&c->rx, stream_id, payload_bytes);
	dq_asm_reset(&c->as);
	c->delivered = false;
	c->overrun_pending = false;
	c->resync_pending = false;
	c->fatal = 0;
}

void dq_core_filter(struct dq_udp_core *c, uint32_t src_ip, uint16_t src_port, uint32_t dst_ip,
		uint16_t dst_port)
{
	c->src_ip = src_ip;
	c->src_port = src_port;
	c->dst_ip = dst_ip;
	c->dst_port = dst_port;
}

void dq_core_enqueue(struct dq_udp_core *c, struct dq_udp_block *b)
{
	if (c->fatal) {
		b->state = DQ_BLK_ERROR;
		b->err = c->fatal;
		c->blocks_failed++;
		return;
	}

	b->state = DQ_BLK_QUEUED;
	b->next = NULL;
	if (c->tail)
		c->tail->next = b;
	else
		c->head = b;
	c->tail = b;
}

/* Finish the current block: DONE, or ERROR(err) */
static void dq_core_complete(struct dq_udp_core *c, int err)
{
	struct dq_udp_block *b = c->cur;

	if (c->cur_gap || c->as.had_gap)
		c->blocks_with_gaps++;

	if (err) {
		b->state = DQ_BLK_ERROR;
		b->err = err;
		c->blocks_failed++;
		c->last_error = err;
	} else {
		b->state = DQ_BLK_DONE;
		c->blocks_completed++;
	}

	c->cur = NULL;
	dq_core_settled(c);
}

/* Make the next queued block current. Blocks that the carry or pending
 * zeros fill on their own complete here. False when none is queued. */
static bool dq_core_next(struct dq_udp_core *c)
{
	struct dq_udp_block *b;

	while ((b = c->head)) {
		c->head = b->next;
		if (!c->head)
			c->tail = NULL;
		b->next = NULL;

		b->state = DQ_BLK_FILLING;
		c->cur = b;
		c->cur_gap = false;
		dq_asm_attach(&c->as, b->data, b->size);
		if (!dq_asm_done(&c->as))
			return true;

		dq_core_complete(c, 0);
	}

	return false;
}

void dq_core_fail(struct dq_udp_core *c, int err)
{
	struct dq_udp_block *b;

	c->fatal = err;
	if (c->cur)
		dq_core_complete(c, err);

	while ((b = c->head)) {
		c->head = b->next;
		b->next = NULL;
		b->state = DQ_BLK_ERROR;
		b->err = err;
		c->blocks_failed++;
	}
	c->tail = NULL;
	c->last_error = err;

	dq_asm_reset(&c->as);
	dq_core_settled(c);
}

void dq_core_stop(struct dq_udp_core *c)
{
	if (c->cur) {
		c->cur->state = DQ_BLK_QUEUED;
		c->cur->next = c->head;
		c->head = c->cur;
		if (!c->tail)
			c->tail = c->cur;
		c->cur = NULL;
	}
	c->fatal = 0;
}

void dq_core_cancel(struct dq_udp_core *c)
{
	struct dq_udp_block *b;

	if (c->cur) {
		c->cur->state = DQ_BLK_CANCELLED;
		c->cur = NULL;
	}
	while ((b = c->head)) {
		c->head = b->next;
		b->next = NULL;
		b->state = DQ_BLK_CANCELLED;
	}
	c->tail = NULL;
	dq_asm_reset(&c->as);
	c->delivered = false;
	c->overrun_pending = false;
	c->resync_pending = false;

	dq_core_settled(c);
}

void dq_core_remove(struct dq_udp_core *c, struct dq_udp_block *b)
{
	struct dq_udp_block **p;

	if (b == c->cur) {
		/* Nothing may be written into it any more */
		c->cur = NULL;
		dq_asm_reset(&c->as);
	} else if (b->state == DQ_BLK_QUEUED) {
		for (p = &c->head; *p; p = &(*p)->next) {
			if (*p == b) {
				*p = b->next;
				break;
			}
		}
		for (c->tail = c->head; c->tail && c->tail->next; c->tail = c->tail->next)
			;
	}
}

/* No block for a datagram: drop it. The first drop after a delivered one
 * starts an overrun, which the next block reports. */
static void dq_core_drop(struct dq_udp_core *c)
{
	c->dropped_no_block++;
	if (c->delivered) {
		c->overrun_events++;
		c->overrun_pending = true;
		c->delivered = false;
	}

	/* The next block starts with the next datagram */
	dq_asm_reset(&c->as);
}

/* Assemble one payload that follows <gap> lost datagrams */
static void dq_core_deliver(struct dq_udp_core *c, const uint8_t *payload, size_t len, uint32_t gap)
{
	bool done, flag = false;
	int ret;

	for (;;) {
		if (!c->cur && !dq_core_next(c)) {
			dq_core_drop(c);
			return;
		}

		if (c->resync_pending) {
			/* A gap too large to fill came while no block was
			 * queued: this block fails for it whatever lossy says,
			 * and reports the overrun of those drops as well. The
			 * datagram starts the next one. */
			c->resync_pending = false;
			c->overrun_pending = false;
			c->cur_gap = true;
			dq_core_complete(c, -EIO);
			dq_asm_reset(&c->as);
			gap = 0;
			continue;
		}

		if (c->overrun_pending) {
			/* Datagrams were dropped since the last delivered one:
			 * a gap of unknown size. Fail the block like a sized
			 * gap, or with lossy=1 flag it: there is nothing to
			 * fill. */
			c->overrun_pending = false;
			if (c->as.lossy)
				flag = true;
			else if (!gap)
				gap = 1;
		}

		if (flag)
			c->cur_gap = true;

		ret = dq_asm_push(&c->as, payload, len, gap, &done);
		if (ret >= 0) {
			c->delivered = true;
			if (done) {
				dq_core_complete(c, 0);
				/* What the block left over belongs to the blocks
				 * queued behind it, now: it may complete some
				 * (zeros of a gap filled the block and the payload
				 * is carried, or a block is smaller than a
				 * payload), and no datagram may follow */
				if (c->as.carry_len || c->as.zero_pending)
					dq_core_next(c);
			}
			return;
		}

		if (ret == -ENOSPC) {
			/* Not expected: a full block never stays current */
			dq_core_complete(c, 0);
			continue;
		}

		dq_core_complete(c, ret);
		if (ret != -EIO) {
			/* -ENOBUFS: a payload larger than block plus carry */
			dq_asm_reset(&c->as);
			return;
		}

		/* Gap with lossy=0: this datagram starts the next block */
		gap = 0;
	}
}

void dq_core_datagram(struct dq_udp_core *c, const uint8_t *hdr, uint32_t hdr_len,
		const uint8_t *payload, uint32_t payload_len)
{
	struct dq_udp_data out;
	const uint8_t *data;
	size_t head;
	int ret;

	ret = dq_udp_rx_header(&c->rx, hdr, hdr_len, (size_t)hdr_len + payload_len, &out);
	if (ret == DQ_UDP_SKIP || c->fatal)
		return;

	if (out.resync) {
		/* Too large to fill: resync on this datagram. A block fails as
		 * with lossy=0: the current one, or with none current (the gap
		 * fell on a block boundary) the next one, attached empty after
		 * dropping what the assembler owed, or with none queued either
		 * the first one a later datagram finds (resync_pending). */
		if (!c->cur) {
			dq_asm_reset(&c->as);
			dq_core_next(c);
		}
		if (c->cur) {
			c->cur_gap = true;
			dq_core_complete(c, -EIO);
			/* That block reports a pending overrun as well */
			c->overrun_pending = false;
		} else {
			c->resync_pending = true;
		}
		dq_asm_reset(&c->as);
		out.gap = 0;
	}

	data = out.payload;
	if (payload_len) {
		/* The payload bytes in hdr, then those in the second segment,
		 * pushed as one payload: the assembler sizes a lossy zero-fill
		 * from the length pushed. */
		head = hdr_len - IIOD_UDP_STREAM_HDR_LEN;
		if (!head) {
			data = payload;
		} else {
			if (!c->split) {
				c->split = malloc(DQ_UDP_CARRY_CAP);
				if (!c->split) {
					dq_core_fail(c, -ENOMEM);
					return;
				}
			}
			memcpy(c->split, out.payload, head);
			memcpy(c->split + head, payload, out.len - head);
			data = c->split;
		}
	}

	/* A gap this large was a resync above: it fits */
	dq_core_deliver(c, data, out.len, (uint32_t)out.gap);
}

void dq_core_frame(struct dq_udp_core *c, const uint8_t *seg0, uint32_t len0, const uint8_t *seg1,
		uint32_t len1)
{
	uint32_t frame_len = len0, hdr_len;
	enum dq_l2_status st;
	struct dq_l2_info l2;

	if (len1) {
		/* The headers are all in segment 0, the lengths they give
		 * cover both segments. The parser reads no further than the
		 * headers, which a segment 0 this long holds. */
		if (len0 < DQ_UDP_L2_HDR_MAX) {
			c->rx.c.malformed++;
			return;
		}
		frame_len += len1;
	}

	st = dq_l2_parse(seg0, frame_len, &l2);
	if (st != DQ_L2_OK) {
		c->l2_rejected++;
		c->l2_last = st;
		return;
	}
	if (l2.vlan_id)
		c->vlan_packets++;
	if (len1)
		c->hds_packets++;

	/* Not from where the setup said the stream comes from, or not to where
	 * it asked for it: a socket would not have received it either */
	if ((c->src_ip && l2.ip_src != c->src_ip) || (c->src_port && l2.udp_src != c->src_port) ||
			l2.ip_dst != c->dst_ip || l2.udp_dst != c->dst_port) {
		c->rx.c.foreign++;
		return;
	}

	/* l2.payload_len is the UDP payload: no Ethernet padding, and with
	 * header-data split it spans both segments */
	hdr_len = len0 - l2.payload_off;
	if (hdr_len > l2.payload_len)
		hdr_len = l2.payload_len;
	dq_core_datagram(c, seg0 + l2.payload_off, hdr_len, seg1, l2.payload_len - hdr_len);
}
