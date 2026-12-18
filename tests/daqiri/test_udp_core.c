// SPDX-License-Identifier: MIT
/*
 * libiio - Library for interfacing industrial I/O (IIO) devices
 *
 * Copyright (C) 2026 Analog Devices, Inc.
 *
 * Unit test for the receive core of UDP sample mode (daqiri-udp-core.c), which
 * needs neither DAQIRI nor a NIC. Every scenario runs on two cores: one gets
 * the datagrams, as from a socket queue, the other the same datagrams inside
 * Ethernet frames, as from a raw queue (dpdk, ibverbs), at the payload size
 * of an MTU of 9000. The blocks, their states and every counter must be the
 * same on both, and as the scenario expects. Frames that only a raw queue can
 * see (other senders, other protocols, VLAN tags, padding, header-data split)
 * are checked on their own.
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../daqiri-udp-core.h"
#include "../../iiod-udp-stream.h"
#include "test_framework.h"

/* The largest multiple of 16 bytes that an MTU of 9000 leaves to the samples
 * (9000 - 20 IPv4 - 8 UDP - 16 header = 8956), as the VCU118 stream uses */
#define PAYLOAD 8944

#define NBLK 8
#define STREAM 0x12345678u
#define SRC_IP 0xc0000201u /* 192.0.2.1 */
#define DST_IP 0xc0000202u /* 192.0.2.2 */
#define SRC_PORT 4990
#define DST_PORT 4991

enum mut {
	MUT_NONE,
	MUT_ARP,   /* EtherType ARP */
	MUT_TCP,   /* IPv4 protocol TCP */
	MUT_FRAG,  /* More Fragments */
	MUT_QINQ,  /* 802.1ad tag, then an 802.1Q tag */
	MUT_IPOPT, /* IPv4 header with options */
	MUT_TRUNC, /* cut inside the IPv4 header */
};

struct fspec {
	uint64_t seq;
	uint32_t stream, sip, dip;
	uint16_t payload, hdr_payload, sport, dport, vlan;
	uint8_t version;
	unsigned int gen, pad;
	enum mut mut;
};

struct rig {
	struct dq_udp_core c;
	bool raw;
	struct dq_udp_block blk[NBLK];
	unsigned int queued, settled, gen;
	size_t bsize;
	uint32_t stream;
	uint16_t payload;
};

/* The same scenario on a socket queue's core and on a raw queue's */
struct pair {
	struct rig s, r;
};

static uint8_t fbuf[16384];

/* Byte i of the payload of datagram seq, of the gen-th stream */
static uint8_t pat(unsigned int gen, uint64_t seq, size_t i)
{
	uint32_t x = (uint32_t)seq * 2654435761u + (uint32_t)i * 40503u + gen * 977u;

	return (uint8_t)(x >> 11);
}

static uint8_t *put16(uint8_t *p, uint16_t v)
{
	iiod_udp_stream_put16(p, v);
	return p + 2;
}

static uint8_t *put32(uint8_t *p, uint32_t v)
{
	iiod_udp_stream_put32(p, v);
	return p + 4;
}

/* The frame of s at f. Returns its length; the datagram starts at *off. */
static uint32_t build(uint8_t *f, const struct fspec *s, uint32_t *off)
{
	struct iiod_udp_stream_hdr hdr = {
		.version = s->version,
		.payload_length = s->hdr_payload,
		.stream_id = s->stream,
		.sequence = s->seq,
	};
	uint16_t udp_len = (uint16_t)(8 + IIOD_UDP_STREAM_HDR_LEN + s->payload);
	uint16_t ip_len = (uint16_t)(20 + (s->mut == MUT_IPOPT ? 4 : 0) + udp_len);
	uint8_t *p = f;
	size_t i;

	memcpy(p, "\x02\x00\x00\x00\x00\x02\x02\x00\x00\x00\x00\x01", 12);
	p += 12;
	if (s->mut == MUT_QINQ) {
		p = put16(p, 0x88a8);
		p = put16(p, 5);
		p = put16(p, 0x8100);
		p = put16(p, 7);
	} else if (s->vlan) {
		p = put16(p, 0x8100);
		p = put16(p, s->vlan);
	}
	p = put16(p, s->mut == MUT_ARP ? 0x0806 : 0x0800);

	*p++ = s->mut == MUT_IPOPT ? 0x46 : 0x45;
	*p++ = 0;
	p = put16(p, ip_len);
	p = put16(p, 0);
	p = put16(p, s->mut == MUT_FRAG ? 0x2000 : 0x4000);
	*p++ = 64;
	*p++ = s->mut == MUT_TCP ? 6 : 17;
	p = put16(p, 0);
	p = put32(p, s->sip);
	p = put32(p, s->dip);
	if (s->mut == MUT_IPOPT)
		p = put32(p, 0x01010101); /* four no-operation options */

	p = put16(p, s->sport);
	p = put16(p, s->dport);
	p = put16(p, udp_len);
	p = put16(p, 0);

	*off = (uint32_t)(p - f);
	iiod_udp_stream_hdr_pack(&hdr, p);
	p += IIOD_UDP_STREAM_HDR_LEN;
	for (i = 0; i < s->payload; i++)
		*p++ = pat(s->gen, s->seq, i);
	memset(p, 0x5a, s->pad);
	p += s->pad;

	return s->mut == MUT_TRUNC ? 30 : (uint32_t)(p - f);
}

static void settled(void *d)
{
	struct rig *r = d;

	r->settled++;
}

static void rig_start(struct rig *r, uint32_t stream, unsigned int gen)
{
	r->stream = stream;
	r->gen = gen;
	dq_core_start(&r->c, stream, r->payload);
	if (r->raw)
		dq_core_filter(&r->c, SRC_IP, SRC_PORT, DST_IP, DST_PORT);
}

static void rig_init(struct rig *r, bool raw, bool lossy, uint16_t payload, size_t bsize)
{
	unsigned int i;

	memset(r, 0, sizeof(*r));
	r->raw = raw;
	r->payload = payload;
	r->bsize = bsize;
	if (dq_core_init(&r->c, lossy))
		abort();
	r->c.settled = settled;
	r->c.arg = r;

	for (i = 0; i < NBLK; i++) {
		r->blk[i].data = malloc(bsize);
		if (!r->blk[i].data)
			abort();
		memset(r->blk[i].data, 0xee, bsize);
		r->blk[i].size = bsize;
	}

	rig_start(r, STREAM, 0);
}

static void rig_fini(struct rig *r)
{
	unsigned int i;

	for (i = 0; i < NBLK; i++)
		free(r->blk[i].data);
	dq_core_fini(&r->c);
}

static struct fspec rig_spec(const struct rig *r, uint64_t seq)
{
	struct fspec s = {
		.seq = seq,
		.stream = r->stream,
		.sip = SRC_IP,
		.dip = DST_IP,
		.payload = r->payload,
		.hdr_payload = r->payload,
		.sport = SRC_PORT,
		.dport = DST_PORT,
		.version = IIOD_UDP_STREAM_VERSION,
		.gen = r->gen,
	};

	return s;
}

/* One frame to a raw queue's core; its datagram alone to a socket queue's */
static void rig_feed(struct rig *r, const struct fspec *s)
{
	uint32_t off, len = build(fbuf, s, &off);

	if (r->raw)
		dq_core_frame(&r->c, fbuf, len, NULL, 0);
	else
		dq_core_datagram(&r->c, fbuf + off, len - off - s->pad, NULL, 0);
}

static void rig_seq(struct rig *r, uint64_t seq)
{
	struct fspec s = rig_spec(r, seq);

	rig_feed(r, &s);
}

static void pair_init(struct pair *p, bool lossy, uint16_t payload, size_t bsize)
{
	rig_init(&p->s, false, lossy, payload, bsize);
	rig_init(&p->r, true, lossy, payload, bsize);
}

static void pair_fini(struct pair *p)
{
	rig_fini(&p->s);
	rig_fini(&p->r);
}

static void pair_enq(struct pair *p, unsigned int n)
{
	for (; n; n--) {
		dq_core_enqueue(&p->s.c, &p->s.blk[p->s.queued++]);
		dq_core_enqueue(&p->r.c, &p->r.blk[p->r.queued++]);
	}
}

static void pair_seq(struct pair *p, uint64_t first, unsigned int n)
{
	for (; n; n--, first++) {
		rig_seq(&p->s, first);
		rig_seq(&p->r, first);
	}
}

/* n bytes of block b from off on are those of datagram seq from byte i on */
static bool blk_is(
		const struct rig *r, unsigned int b, size_t off, size_t n, uint64_t seq, size_t i)
{
	const uint8_t *d = r->blk[b].data;

	for (; n; n--, off++, i++) {
		if (d[off] != pat(r->gen, seq, i))
			return false;
	}

	return true;
}

static bool blk_fill(const struct rig *r, unsigned int b, size_t off, size_t n, uint8_t val)
{
	const uint8_t *d = r->blk[b].data;

	for (; n; n--, off++) {
		if (d[off] != val)
			return false;
	}

	return true;
}

/* Blocks first..first+n-1 hold datagrams seq.. back to back from byte 0 on */
static bool blks_stream(const struct rig *r, unsigned int first, unsigned int n, uint64_t seq)
{
	size_t pos = 0, off, k, i, len;
	unsigned int b;

	for (b = first; b < first + n; b++) {
		for (off = 0; off < r->bsize; off += len, pos += len) {
			k = pos / r->payload;
			i = pos % r->payload;
			len = r->payload - i;
			if (len > r->bsize - off)
				len = r->bsize - off;
			if (!blk_is(r, b, off, len, seq + k, i))
				return false;
		}
	}

	return true;
}

/* Both cores ended up the same: states, errors, bytes and counters */
static void pair_same(const struct pair *p, const char *what)
{
	const struct dq_udp_core *a = &p->s.c, *b = &p->r.c;
	bool blocks = true, counters;
	unsigned int i;

	for (i = 0; i < NBLK; i++) {
		const struct dq_udp_block *x = &p->s.blk[i], *y = &p->r.blk[i];

		if (x->state != y->state || x->err != y->err || memcmp(x->data, y->data, x->size))
			blocks = false;
	}

	counters = a->rx.c.packets == b->rx.c.packets && a->rx.c.bytes == b->rx.c.bytes &&
		   a->rx.c.lost_packets == b->rx.c.lost_packets &&
		   a->rx.c.gap_events == b->rx.c.gap_events && a->rx.c.foreign == b->rx.c.foreign &&
		   a->rx.c.malformed == b->rx.c.malformed &&
		   a->rx.c.duplicates == b->rx.c.duplicates && a->rx.c.late == b->rx.c.late &&
		   a->dropped_no_block == b->dropped_no_block &&
		   a->overrun_events == b->overrun_events &&
		   a->blocks_completed == b->blocks_completed &&
		   a->blocks_failed == b->blocks_failed &&
		   a->blocks_with_gaps == b->blocks_with_gaps && a->last_error == b->last_error &&
		   a->as.zero_filled == b->as.zero_filled &&
		   a->as.zero_pending == b->as.zero_pending && a->as.carry_len == b->as.carry_len &&
		   a->fatal == b->fatal && p->s.settled == p->r.settled;

	TEST_ASSERT(blocks, what);
	TEST_ASSERT(counters, "raw and socket counters are the same");
	TEST_ASSERT_EQ(b->l2_rejected, 0, "no frame rejected");
}

#define STATE(p, i) ((p)->r.blk[i].state)
#define ERR(p, i) ((p)->r.blk[i].err)

TEST_FUNCTION(in_order)
{
	struct pair p;

	pair_init(&p, false, PAYLOAD, 4 * PAYLOAD);
	pair_enq(&p, 3);
	pair_seq(&p, 0, 12);

	TEST_ASSERT(STATE(&p, 0) == DQ_BLK_DONE && STATE(&p, 1) == DQ_BLK_DONE &&
					STATE(&p, 2) == DQ_BLK_DONE,
			"three blocks done");
	TEST_ASSERT(blks_stream(&p.r, 0, 3, 0), "12 jumbo payloads, bit-exact");
	TEST_ASSERT_EQ(p.r.c.rx.c.packets, 12, "packets");
	TEST_ASSERT_EQ(p.r.c.rx.c.bytes, 12 * PAYLOAD, "bytes");
	TEST_ASSERT_EQ(p.r.c.rx.c.lost_packets, 0, "lost");
	TEST_ASSERT_EQ(p.r.c.blocks_completed, 3, "blocks completed");
	TEST_ASSERT_EQ(p.r.settled, 3, "a wake-up per block");
	pair_same(&p, "in order: same blocks");
	pair_fini(&p);
}

TEST_FUNCTION(gap_strict)
{
	struct pair p;

	pair_init(&p, false, PAYLOAD, 4 * PAYLOAD);
	pair_enq(&p, 3);
	pair_seq(&p, 0, 2);
	pair_seq(&p, 3, 6); /* 2 is lost */

	TEST_ASSERT_EQ(STATE(&p, 0), DQ_BLK_ERROR, "the block with the gap fails");
	TEST_ASSERT_EQ(ERR(&p, 0), -EIO, "with -EIO");
	TEST_ASSERT_EQ(STATE(&p, 1), DQ_BLK_DONE, "the next block is done");
	TEST_ASSERT(blks_stream(&p.r, 1, 1, 3), "and starts at the datagram after the gap");
	TEST_ASSERT_EQ(STATE(&p, 2), DQ_BLK_FILLING, "the third block is filling");
	TEST_ASSERT_EQ(p.r.c.rx.c.lost_packets, 1, "lost");
	TEST_ASSERT_EQ(p.r.c.rx.c.gap_events, 1, "gap events");
	TEST_ASSERT_EQ(p.r.c.blocks_failed, 1, "blocks failed");
	TEST_ASSERT_EQ(p.r.c.blocks_with_gaps, 1, "blocks with gaps");
	TEST_ASSERT_EQ(p.r.c.last_error, -EIO, "last error");
	pair_same(&p, "gap, lossy=0: same blocks");
	pair_fini(&p);
}

TEST_FUNCTION(gap_lossy)
{
	struct pair p;

	pair_init(&p, true, PAYLOAD, 4 * PAYLOAD);
	pair_enq(&p, 3);
	pair_seq(&p, 0, 2);
	pair_seq(&p, 3, 9); /* 2 is lost */

	TEST_ASSERT(STATE(&p, 0) == DQ_BLK_DONE && STATE(&p, 1) == DQ_BLK_DONE &&
					STATE(&p, 2) == DQ_BLK_DONE,
			"three blocks done");
	TEST_ASSERT(blk_is(&p.r, 0, 0, PAYLOAD, 0, 0) && blk_is(&p.r, 0, PAYLOAD, PAYLOAD, 1, 0),
			"datagrams 0 and 1");
	TEST_ASSERT(blk_fill(&p.r, 0, 2 * PAYLOAD, PAYLOAD, 0), "zeros for datagram 2");
	TEST_ASSERT(blk_is(&p.r, 0, 3 * PAYLOAD, PAYLOAD, 3, 0), "datagram 3 in its place");
	TEST_ASSERT(blks_stream(&p.r, 1, 2, 4), "the stream goes on");
	TEST_ASSERT_EQ(p.r.c.as.zero_filled, PAYLOAD, "zero-filled bytes");
	TEST_ASSERT_EQ(p.r.c.blocks_with_gaps, 1, "blocks with gaps");
	TEST_ASSERT_EQ(p.r.c.blocks_failed, 0, "blocks failed");
	pair_same(&p, "gap, lossy=1: same blocks");
	pair_fini(&p);
}

/* Zeros of a gap fill a block and more: the blocks behind it complete at
 * once, without waiting for another datagram */
TEST_FUNCTION(gap_lossy_across_blocks)
{
	struct pair p;

	pair_init(&p, true, PAYLOAD, 2 * PAYLOAD);
	pair_enq(&p, 4);
	pair_seq(&p, 0, 1);
	pair_seq(&p, 4, 1); /* 1, 2 and 3 are lost */

	TEST_ASSERT_EQ(STATE(&p, 0), DQ_BLK_DONE, "block 0 done");
	TEST_ASSERT(blk_is(&p.r, 0, 0, PAYLOAD, 0, 0) && blk_fill(&p.r, 0, PAYLOAD, PAYLOAD, 0),
			"datagram 0, zeros for 1");
	TEST_ASSERT_EQ(STATE(&p, 1), DQ_BLK_DONE, "block 1 done by the pending zeros");
	TEST_ASSERT(blk_fill(&p.r, 1, 0, 2 * PAYLOAD, 0), "zeros for 2 and 3");
	TEST_ASSERT_EQ(STATE(&p, 2), DQ_BLK_FILLING, "block 2 has the carried datagram");
	TEST_ASSERT_EQ(p.r.c.as.carry_len, 0, "nothing carried any more");

	pair_seq(&p, 5, 1);
	TEST_ASSERT_EQ(STATE(&p, 2), DQ_BLK_DONE, "block 2 done");
	TEST_ASSERT(blks_stream(&p.r, 2, 1, 4), "datagrams 4 and 5");
	TEST_ASSERT_EQ(p.r.c.rx.c.lost_packets, 3, "lost");
	TEST_ASSERT_EQ(p.r.c.as.zero_filled, 3 * PAYLOAD, "zero-filled bytes");
	TEST_ASSERT_EQ(p.r.c.blocks_with_gaps, 2, "blocks with gaps");
	pair_same(&p, "gap across blocks: same blocks");
	pair_fini(&p);
}

TEST_FUNCTION(duplicate_and_late)
{
	struct pair p;

	pair_init(&p, true, PAYLOAD, 4 * PAYLOAD);
	pair_enq(&p, 2);
	pair_seq(&p, 0, 2);
	pair_seq(&p, 1, 1); /* again */
	pair_seq(&p, 3, 1);
	pair_seq(&p, 2, 1); /* after 3 */
	pair_seq(&p, 4, 1);

	TEST_ASSERT_EQ(p.r.c.rx.c.packets, 4, "packets");
	TEST_ASSERT_EQ(p.r.c.rx.c.duplicates, 1, "duplicates");
	TEST_ASSERT_EQ(p.r.c.rx.c.late, 1, "late");
	TEST_ASSERT_EQ(p.r.c.rx.c.lost_packets, 0, "a late datagram is not lost");
	TEST_ASSERT_EQ(p.r.c.rx.c.gap_events, 1, "gap events");
	TEST_ASSERT_EQ(STATE(&p, 0), DQ_BLK_DONE, "block 0 done");
	TEST_ASSERT(blk_fill(&p.r, 0, 2 * PAYLOAD, PAYLOAD, 0) &&
					blk_is(&p.r, 0, 3 * PAYLOAD, PAYLOAD, 3, 0),
			"the late datagram stays zeros");
	TEST_ASSERT(blk_is(&p.r, 1, 0, PAYLOAD, 4, 0), "datagram 4 starts block 1");
	pair_same(&p, "duplicate and late: same blocks");
	pair_fini(&p);
}

static void overrun(bool lossy)
{
	struct pair p;

	pair_init(&p, lossy, PAYLOAD, 4 * PAYLOAD);
	pair_enq(&p, 1);
	pair_seq(&p, 0, 6); /* 4 and 5 find no block */
	TEST_ASSERT_EQ(STATE(&p, 0), DQ_BLK_DONE, "block 0 done");
	TEST_ASSERT_EQ(p.r.c.dropped_no_block, 2, "dropped with no block");
	TEST_ASSERT_EQ(p.r.c.overrun_events, 1, "one overrun");

	pair_enq(&p, 2);
	pair_seq(&p, 6, 4);
	TEST_ASSERT_EQ(p.r.c.rx.c.packets, 10, "the tracker saw every datagram");
	TEST_ASSERT_EQ(p.r.c.rx.c.lost_packets, 0, "none lost on the way");
	TEST_ASSERT_EQ(p.r.c.blocks_with_gaps, 1, "one block reports the overrun");
	if (lossy) {
		TEST_ASSERT_EQ(STATE(&p, 1), DQ_BLK_DONE, "lossy: flagged, done");
		TEST_ASSERT(blks_stream(&p.r, 1, 1, 6), "with datagrams 6 to 9");
		TEST_ASSERT_EQ(p.r.c.as.zero_filled, 0, "nothing zero-filled");
	} else {
		TEST_ASSERT_EQ(STATE(&p, 1), DQ_BLK_ERROR, "strict: the next block fails");
		TEST_ASSERT_EQ(ERR(&p, 1), -EIO, "with -EIO");
		TEST_ASSERT_EQ(STATE(&p, 2), DQ_BLK_DONE, "and the one after is done");
		TEST_ASSERT(blks_stream(&p.r, 2, 1, 6), "with datagrams 6 to 9");
	}
	pair_same(&p, "overrun: same blocks");
	pair_fini(&p);
}

TEST_FUNCTION(overrun_strict)
{
	overrun(false);
}

TEST_FUNCTION(overrun_lossy)
{
	overrun(true);
}

/* A gap too large to zero-fill fails a block whatever lossy says */
TEST_FUNCTION(resync)
{
	struct pair p;

	pair_init(&p, true, PAYLOAD, 4 * PAYLOAD);
	pair_enq(&p, 2);
	pair_seq(&p, 0, 1);
	pair_seq(&p, 2000, 4);

	TEST_ASSERT_EQ(STATE(&p, 0), DQ_BLK_ERROR, "the current block fails");
	TEST_ASSERT_EQ(ERR(&p, 0), -EIO, "with -EIO");
	TEST_ASSERT_EQ(STATE(&p, 1), DQ_BLK_DONE, "the next block is done");
	TEST_ASSERT(blks_stream(&p.r, 1, 1, 2000), "from the datagram after the loss");
	TEST_ASSERT_EQ(p.r.c.rx.c.lost_packets, 1999, "lost");
	TEST_ASSERT_EQ(p.r.c.as.zero_filled, 0, "nothing zero-filled");
	pair_same(&p, "resync: same blocks");
	pair_fini(&p);
}

/* Disable and enable again: a new stream ID, sequence numbers from 0 */
TEST_FUNCTION(restart)
{
	struct pair p;

	pair_init(&p, false, PAYLOAD, 4 * PAYLOAD);
	pair_enq(&p, 2);
	pair_seq(&p, 0, 6);
	TEST_ASSERT_EQ(STATE(&p, 1), DQ_BLK_FILLING, "block 1 half filled");

	dq_core_stop(&p.s.c);
	dq_core_stop(&p.r.c);
	TEST_ASSERT_EQ(STATE(&p, 1), DQ_BLK_QUEUED, "queued again at the stop");

	rig_start(&p.s, 0x9abcdef0, 1);
	rig_start(&p.r, 0x9abcdef0, 1);
	pair_seq(&p, 0, 4);
	TEST_ASSERT_EQ(STATE(&p, 1), DQ_BLK_DONE, "block 1 done");
	TEST_ASSERT(blks_stream(&p.r, 1, 1, 0), "with the new stream from its first datagram");
	TEST_ASSERT_EQ(p.r.c.blocks_failed, 0, "no block failed");
	TEST_ASSERT_EQ(p.r.c.rx.c.lost_packets, 0, "lost");

	/* The old stream's datagrams are foreign now */
	p.s.stream = p.r.stream = STREAM;
	pair_seq(&p, 7, 1);
	TEST_ASSERT_EQ(p.r.c.rx.c.foreign, 1, "the old stream ID is foreign");
	pair_same(&p, "restart: same blocks");
	pair_fini(&p);
}

/* Blocks of 2.5 payloads, and blocks of half a payload */
TEST_FUNCTION(block_sizes)
{
	struct pair p;

	pair_init(&p, false, PAYLOAD, 5 * PAYLOAD / 2);
	pair_enq(&p, 4);
	pair_seq(&p, 0, 10);
	TEST_ASSERT_EQ(p.r.c.blocks_completed, 4, "four blocks of 2.5 payloads");
	TEST_ASSERT(blks_stream(&p.r, 0, 4, 0), "bit-exact");
	TEST_ASSERT_EQ(p.r.c.as.carry_len, 0, "nothing carried at the end");
	pair_same(&p, "2.5 payloads: same blocks");
	pair_fini(&p);

	pair_init(&p, false, PAYLOAD, PAYLOAD / 2);
	pair_enq(&p, 4);
	pair_seq(&p, 0, 1);
	TEST_ASSERT_EQ(p.r.c.blocks_completed, 2, "one datagram completes two half blocks");
	pair_seq(&p, 1, 1);
	TEST_ASSERT_EQ(p.r.c.blocks_completed, 4, "and the next one two more");
	TEST_ASSERT(blks_stream(&p.r, 0, 4, 0), "bit-exact");
	pair_same(&p, "half payloads: same blocks");
	pair_fini(&p);
}

TEST_FUNCTION(failure_and_cancel)
{
	struct pair p;

	pair_init(&p, false, PAYLOAD, 4 * PAYLOAD);
	pair_enq(&p, 2);
	pair_seq(&p, 0, 1);
	dq_core_fail(&p.s.c, -ENOMEM);
	dq_core_fail(&p.r.c, -ENOMEM);
	TEST_ASSERT(STATE(&p, 0) == DQ_BLK_ERROR && STATE(&p, 1) == DQ_BLK_ERROR,
			"the current and the queued block fail");
	TEST_ASSERT_EQ(ERR(&p, 1), -ENOMEM, "with the stream's error");

	pair_enq(&p, 1);
	TEST_ASSERT_EQ(STATE(&p, 2), DQ_BLK_ERROR, "a block enqueued later fails as well");
	pair_seq(&p, 1, 2);
	TEST_ASSERT_EQ(p.r.c.dropped_no_block, 0, "datagrams of a failed stream go nowhere");

	/* Over at the next enable */
	dq_core_stop(&p.s.c);
	dq_core_stop(&p.r.c);
	rig_start(&p.s, STREAM + 1, 2);
	rig_start(&p.r, STREAM + 1, 2);
	pair_enq(&p, 3);
	pair_seq(&p, 0, 5);
	TEST_ASSERT_EQ(STATE(&p, 3), DQ_BLK_DONE, "the next stream fills a block");

	dq_core_remove(&p.s.c, &p.s.blk[5]);
	dq_core_remove(&p.r.c, &p.r.blk[5]);
	dq_core_cancel(&p.s.c);
	dq_core_cancel(&p.r.c);
	TEST_ASSERT_EQ(STATE(&p, 4), DQ_BLK_CANCELLED, "the block being filled is cancelled");
	TEST_ASSERT_EQ(STATE(&p, 5), DQ_BLK_QUEUED, "a removed block is left alone");
	TEST_ASSERT(!p.r.c.cur && !p.r.c.head && !p.r.c.tail, "nothing queued any more");
	pair_same(&p, "failure and cancel: same blocks");
	pair_fini(&p);
}

/* Datagrams the tracker refuses: both kinds of queue count them alike */
TEST_FUNCTION(malformed)
{
	struct pair p;
	struct fspec s;
	unsigned int i;

	pair_init(&p, false, PAYLOAD, 4 * PAYLOAD);
	pair_enq(&p, 1);
	pair_seq(&p, 0, 1);

	for (i = 0; i < 2; i++) {
		struct rig *r = i ? &p.r : &p.s;

		s = rig_spec(r, 1);
		s.version = 2;
		rig_feed(r, &s);

		s = rig_spec(r, 1);
		s.hdr_payload = PAYLOAD - 16; /* not the stream's payload size */
		rig_feed(r, &s);

		s = rig_spec(r, 1);
		s.payload = PAYLOAD - 16; /* shorter than its header says */
		rig_feed(r, &s);

		s = rig_spec(r, 1);
		s.stream = STREAM ^ 1;
		rig_feed(r, &s);
	}

	TEST_ASSERT_EQ(p.r.c.rx.c.malformed, 3, "malformed");
	TEST_ASSERT_EQ(p.r.c.rx.c.foreign, 1, "another stream ID is foreign");
	TEST_ASSERT_EQ(p.r.c.rx.c.packets, 1, "none accepted");

	pair_seq(&p, 1, 3);
	TEST_ASSERT_EQ(STATE(&p, 0), DQ_BLK_DONE, "the stream is not disturbed");
	TEST_ASSERT(blks_stream(&p.r, 0, 1, 0), "bit-exact");
	pair_same(&p, "malformed: same blocks");
	pair_fini(&p);
}

/* Frames that are not the stream's: counted, never delivered */
TEST_FUNCTION(frames_foreign_and_rejected)
{
	static const struct {
		enum mut mut;
		enum dq_l2_status status;
	} rejects[] = {
		{ MUT_ARP, DQ_L2_NOT_IPV4 },
		{ MUT_TCP, DQ_L2_NOT_UDP },
		{ MUT_FRAG, DQ_L2_FRAGMENT },
		{ MUT_QINQ, DQ_L2_QINQ },
		{ MUT_IPOPT, DQ_L2_BAD_IHL },
		{ MUT_TRUNC, DQ_L2_TRUNCATED },
	};
	struct rig r;
	struct fspec s;
	unsigned int i;

	rig_init(&r, true, false, PAYLOAD, 4 * PAYLOAD);
	dq_core_enqueue(&r.c, &r.blk[0]);
	rig_seq(&r, 0);

	s = rig_spec(&r, 1);
	s.sip = SRC_IP + 1;
	rig_feed(&r, &s);
	s = rig_spec(&r, 1);
	s.sport = SRC_PORT + 1;
	rig_feed(&r, &s);
	s = rig_spec(&r, 1);
	s.dip = DST_IP + 1;
	rig_feed(&r, &s);
	s = rig_spec(&r, 1);
	s.dport = DST_PORT + 1;
	rig_feed(&r, &s);
	TEST_ASSERT_EQ(r.c.rx.c.foreign, 4, "another source or destination is foreign");

	for (i = 0; i < sizeof(rejects) / sizeof(rejects[0]); i++) {
		s = rig_spec(&r, 1);
		s.mut = rejects[i].mut;
		rig_feed(&r, &s);
		TEST_ASSERT_EQ(r.c.l2_rejected, i + 1, "rejected");
		TEST_ASSERT_EQ(r.c.l2_last, rejects[i].status,
				dq_l2_status_name(rejects[i].status));
	}

	TEST_ASSERT_EQ(r.c.rx.c.packets, 1, "none of them accepted");
	TEST_ASSERT_EQ(r.c.rx.c.malformed, 0, "none of them malformed");

	rig_seq(&r, 1);
	rig_seq(&r, 2);
	rig_seq(&r, 3);
	TEST_ASSERT_EQ(r.blk[0].state, DQ_BLK_DONE, "the stream is not disturbed");
	TEST_ASSERT(blks_stream(&r, 0, 1, 0), "bit-exact");
	TEST_ASSERT_EQ(r.c.rx.c.lost_packets, 0, "lost");

	/* The source is not checked when the setup gave none */
	dq_core_filter(&r.c, 0, 0, DST_IP, DST_PORT);
	dq_core_enqueue(&r.c, &r.blk[1]);
	s = rig_spec(&r, 4);
	s.sip = SRC_IP + 1;
	s.sport = SRC_PORT + 1;
	rig_feed(&r, &s);
	TEST_ASSERT_EQ(r.c.rx.c.packets, 5, "any source without a source filter");
	rig_fini(&r);
}

TEST_FUNCTION(frames_vlan_and_padding)
{
	struct rig r;
	struct fspec s;
	unsigned int i;

	rig_init(&r, true, false, PAYLOAD, 4 * PAYLOAD);
	dq_core_enqueue(&r.c, &r.blk[0]);
	for (i = 0; i < 4; i++) {
		s = rig_spec(&r, i);
		s.vlan = 100;
		rig_feed(&r, &s);
	}
	TEST_ASSERT_EQ(r.c.vlan_packets, 4, "VLAN-tagged frames");
	TEST_ASSERT_EQ(r.blk[0].state, DQ_BLK_DONE, "are accepted");
	TEST_ASSERT(blks_stream(&r, 0, 1, 0), "bit-exact");
	rig_fini(&r);

	/* A 2-byte payload: the frame is padded to the Ethernet minimum */
	rig_init(&r, true, false, 2, 8);
	dq_core_enqueue(&r.c, &r.blk[0]);
	for (i = 0; i < 4; i++) {
		s = rig_spec(&r, i);
		s.pad = 4;
		rig_feed(&r, &s);
	}
	TEST_ASSERT_EQ(r.c.rx.c.packets, 4, "padded frames are accepted");
	TEST_ASSERT_EQ(r.c.rx.c.malformed, 0, "the padding is not part of the datagram");
	TEST_ASSERT(blks_stream(&r, 0, 1, 0), "bit-exact");
	rig_fini(&r);
}

/* Header-data split: the frame comes in two segments */
TEST_FUNCTION(frames_split)
{
	static const uint32_t extra[] = { 0, 64, 4096 }; /* payload bytes in segment 0 */
	uint8_t *seg1 = malloc(PAYLOAD);
	struct rig r;
	struct fspec s;
	uint32_t off, len, cut;
	unsigned int i, k;

	if (!seg1)
		abort();

	for (k = 0; k < sizeof(extra) / sizeof(extra[0]); k++) {
		rig_init(&r, true, false, PAYLOAD, 4 * PAYLOAD);
		dq_core_enqueue(&r.c, &r.blk[0]);
		for (i = 0; i < 4; i++) {
			s = rig_spec(&r, i);
			len = build(fbuf, &s, &off);
			cut = off + IIOD_UDP_STREAM_HDR_LEN + extra[k];
			/* Segment 1 is elsewhere: what follows the cut is not read */
			memcpy(seg1, fbuf + cut, len - cut);
			memset(fbuf + cut, 0xa5, len - cut);
			dq_core_frame(&r.c, fbuf, cut, seg1, len - cut);
		}
		TEST_ASSERT_EQ(r.c.hds_packets, 4, "split frames");
		TEST_ASSERT_EQ(r.blk[0].state, DQ_BLK_DONE, "are accepted");
		TEST_ASSERT(blks_stream(&r, 0, 1, 0), "bit-exact");
		TEST_ASSERT_EQ(r.c.rx.c.malformed, 0, "malformed");
		rig_fini(&r);
	}

	/* Segment 0 too short for the headers, and a header cut in two */
	rig_init(&r, true, false, PAYLOAD, 4 * PAYLOAD);
	dq_core_enqueue(&r.c, &r.blk[0]);
	s = rig_spec(&r, 0);
	len = build(fbuf, &s, &off);
	dq_core_frame(&r.c, fbuf, 40, fbuf + 40, len - 40);
	TEST_ASSERT_EQ(r.c.rx.c.malformed, 1, "segment 0 shorter than the headers");
	dq_core_frame(&r.c, fbuf, off + 8, fbuf + off + 8, len - off - 8);
	TEST_ASSERT_EQ(r.c.rx.c.malformed, 2, "a datagram header cut in two");
	TEST_ASSERT_EQ(r.c.rx.c.packets, 0, "neither accepted");
	rig_fini(&r);

	free(seg1);
}

int main(void)
{
	RUN_TEST(in_order);
	RUN_TEST(gap_strict);
	RUN_TEST(gap_lossy);
	RUN_TEST(gap_lossy_across_blocks);
	RUN_TEST(duplicate_and_late);
	RUN_TEST(overrun_strict);
	RUN_TEST(overrun_lossy);
	RUN_TEST(resync);
	RUN_TEST(restart);
	RUN_TEST(block_sizes);
	RUN_TEST(failure_and_cancel);
	RUN_TEST(malformed);
	RUN_TEST(frames_foreign_and_rejected);
	RUN_TEST(frames_vlan_and_padding);
	RUN_TEST(frames_split);
	TEST_SUMMARY();
}
