/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * libiio - Library for interfacing industrial I/O (IIO) devices
 *
 * Copyright (C) 2026 Analog Devices, Inc.
 *
 * Receive core of UDP sample mode for the DAQIRI backend: what happens to one
 * stream between the engine's queue and the application's blocks. It takes
 * the datagrams of a socket queue (dq_core_datagram()) or the Ethernet frames
 * of a raw queue (dq_core_frame(), which validates them down to UDP and then
 * goes the same way), runs each through the sequence tracker
 * (daqiri-udp-stream.h) and assembles the payloads into the queued blocks
 * (daqiri-asm.h). Both kinds of queue therefore share the sequence tracking,
 * the loss accounting and the block delivery. daqiri-udp.c describes the
 * block states and what a loss, an overrun and a stream failure do.
 *
 * Free of libiio, DAQIRI and CUDA dependencies so it can be unit tested on
 * its own. Nothing here locks: the caller serialises every call on a core
 * (the backend holds the buffer's lock).
 */

#ifndef DAQIRI_UDP_CORE_H
#define DAQIRI_UDP_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "daqiri-asm.h"
#include "daqiri-l2.h"
#include "daqiri-udp-stream.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Bytes the assembler can carry over to the next block: one UDP payload */
#define DQ_UDP_CARRY_CAP 65536

/* Ethernet, one VLAN tag, IPv4 and UDP headers: segment 0 of a split frame
 * shorter than this cannot hold them, and a raw queue's buffer gives this
 * much of a frame to the headers when the setup asks for a payload size */
#define DQ_UDP_L2_HDR_MAX 46

enum dq_blk_state {
	DQ_BLK_FREE,
	DQ_BLK_QUEUED,
	DQ_BLK_FILLING,
	DQ_BLK_DONE,
	DQ_BLK_ERROR,
	DQ_BLK_CANCELLED,
};

struct dq_udp_block {
	struct dq_udp_block *next;
	void *data;
	size_t size;
	size_t mapped; /* the owner's: from dq_mem_alloc(), for dq_mem_free() */
	enum dq_blk_state state;
	int err;
};

struct dq_udp_core {
	int fatal; /* stream failure; every block fails with it */

	struct dq_udp_block *head, *tail; /* QUEUED, in order */
	struct dq_udp_block *cur;	  /* FILLING */
	bool cur_gap;			  /* cur follows an unsized loss */
	bool delivered;			  /* the last datagram went into a block */
	bool overrun_pending;		  /* dropped datagrams the next block must report */
	bool resync_pending;		  /* a resync found no block: the next one fails */

	struct dq_udp_rx rx;
	struct dq_asm as;

	uint64_t dropped_no_block, overrun_events;
	uint64_t blocks_completed, blocks_failed, blocks_with_gaps;
	int last_error;

	/* Frames: where the stream comes from (0: any) and where it goes to */
	uint32_t src_ip, dst_ip;
	uint16_t src_port, dst_port;
	uint64_t l2_rejected, vlan_packets, hds_packets;
	enum dq_l2_status l2_last; /* reason of the last rejection */

	uint8_t *split; /* DQ_UDP_CARRY_CAP: a split payload made contiguous */

	/* Called when a block left QUEUED/FILLING; may be NULL */
	void (*settled)(void *arg);
	void *arg;
};

/* No stream, no block, every counter 0. Returns 0 or -ENOMEM. */
int dq_core_init(struct dq_udp_core *c, bool lossy);
void dq_core_fini(struct dq_udp_core *c);

/*
 * A new stream, from a setup response: the tracker expects sequence number 0
 * of stream_id, the assembler forgets the old position, and a stream failure
 * is over. The counters and the queued blocks are kept.
 */
void dq_core_start(struct dq_udp_core *c, uint32_t stream_id, uint16_t payload_bytes);

/*
 * What a frame must carry to belong to the stream: the source address and
 * port (0: not checked) and the destination address and port, host order.
 * Datagrams (dq_core_datagram()) are not checked: their socket filtered them.
 */
void dq_core_filter(struct dq_udp_core *c, uint32_t src_ip, uint16_t src_port, uint32_t dst_ip,
		uint16_t dst_port);

/*
 * Queue a FREE block behind the others; when the stream has failed it becomes
 * ERROR right away instead.
 */
void dq_core_enqueue(struct dq_udp_core *c, struct dq_udp_block *b);

/*
 * One datagram. The first hdr_len bytes are at hdr; with header-data split
 * payload_len more follow at payload, otherwise payload_len is 0.
 */
void dq_core_datagram(struct dq_udp_core *c, const uint8_t *hdr, uint32_t hdr_len,
		const uint8_t *payload, uint32_t payload_len);

/*
 * One frame of a raw queue: Ethernet, at most one VLAN tag, IPv4, UDP and the
 * datagram, in seg0 (len0 bytes) and, with header-data split, the rest of the
 * payload in seg1 (len1 bytes, otherwise 0).
 */
void dq_core_frame(struct dq_udp_core *c, const uint8_t *seg0, uint32_t len0, const uint8_t *seg1,
		uint32_t len1);

/* Fail the current and the queued blocks, and those enqueued later */
void dq_core_fail(struct dq_udp_core *c, int err);

/*
 * The stream stopped: a partly filled block is queued again, first, and
 * starts over from the next datagram; a stream failure is over.
 */
void dq_core_stop(struct dq_udp_core *c);

/* The current and the queued blocks become CANCELLED */
void dq_core_cancel(struct dq_udp_core *c);

/* Forget b, which its owner frees: current, queued or neither */
void dq_core_remove(struct dq_udp_core *c, struct dq_udp_block *b);

#ifdef __cplusplus
}
#endif

#endif /* DAQIRI_UDP_CORE_H */
