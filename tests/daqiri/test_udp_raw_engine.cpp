// SPDX-License-Identifier: MIT
/*
 * libiio - Library for interfacing industrial I/O (IIO) devices
 *
 * Copyright (C) 2026 Analog Devices, Inc.
 *
 * UDP sample mode through a raw DAQIRI engine (dpdk, ibverbs), end to end and
 * without a second machine: a data=udp buffer of a daqiri: context, opened
 * against iiod-emu's mock UDP provider, receives the Ethernet frames that this
 * program sends itself on a TX queue of the same engine. The engine's loopback
 * brings them back to the buffer's RX queue:
 *
 *  - loopback: "sw" of the DPDK engine needs no NIC: every burst sent comes
 *    back as one burst, whatever the frames hold;
 *  - loopback: "hw" of the ibverbs engine loops inside a ConnectX port, cable
 *    or not: the frames pass the port's flow rules.
 *
 * The mock (iiod-emu/udp-mock.c) advertises UDP sample mode and answers every
 * setup with stream ID 0x12345678, the largest payload asked for rounded down
 * to 16 bytes and the source 127.0.0.1:25102, and sends nothing: the frames
 * sent here say they come from there. They go to the address given as
 * udp_dst= in the URI (--dst), on the UDP port of the YAML's flow.
 *
 * Without --rate, the functional cases, which leave nothing to timing: blocks
 * hold the payloads byte for byte; a gap fails a block (-EIO) or, with
 * lossy=1, is zero-filled; duplicates, late and foreign datagrams, malformed
 * ones and frames that are no UDP sample mode datagrams at all are dropped
 * and counted, as the socket engine's are; a block spans datagrams; a new
 * enable restarts the sequence. With a software loopback also what a NIC's
 * flow rules would keep away: frames of other protocols, and a VLAN tag.
 *
 * With --rate <datagrams/s> --seconds <n>, the qualification run: a sender
 * thread paces rate * seconds datagrams of a continuous ramp (ramp16_le,
 * tests/daqiri/gen_golden.py), the main thread dequeues every block, checks
 * every sample and queues the block again. It passes when every datagram sent
 * was received in order (rx_packets == sent, every loss counter 0), every
 * block arrived whole and the sender held the rate. --json writes the
 * counters of each stage.
 *
 * Exit status: 0 passed, 1 failed, 77 skipped: the DAQIRI this was built
 * against lacks the YAML's engine, or the host has too few free 2 MB
 * hugepages. DAQIRI_REQUIRE_RAW_ENGINES=1 makes a skip a failure.
 *
 * Usage: test_udp_raw_engine --yaml <file> [--dst <ipv4>] [--payload <bytes>]
 *            [--rate <datagrams/s> --seconds <n> [--block-datagrams <n>]
 *             [--blocks <n>] [--tx-core <cpu>] [--rx-core <cpu>] [--app-core <cpu>]
 *             [--json <file>]]
 */

#include <arpa/inet.h>
#include <daqiri/daqiri.h>
#include <iio/iio.h>
#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cinttypes>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

extern "C" {
#include "../../iiod-udp-stream.h"
}

#define DEV_NAME "cf-ad9361-lpc"

#define SKIP_EXIT 77

/* DAQIRI's DPDK engine gives a memory region with fewer buffers than its
 * 8192-descriptor rings need this many instead */
#define DPDK_FLOOR_BUFS 12288
#define DPDK_RAISED_BUFS 24576

/* What the mock answers (iiod-emu/udp-mock.c) */
#define MOCK_STREAM_ID 0x12345678u
#define MOCK_SRC_IP 0x7f000001u /* 127.0.0.1 */
#define MOCK_SRC_PORT 25102

#define ETH_HDR 14
#define VLAN_TAG 4
#define IP_HDR 20
#define UDP_HDR 8
#define L2_HDR (ETH_HDR + IP_HDR + UDP_HDR)

/* ramp16_le repeats after this many samples (Q = 0x8000 - n, 16 bits) */
#define RAMP_PERIOD 65536u

namespace
{

int nb_checks, nb_failed;

void check(bool ok, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

void check(bool ok, const char *fmt, ...)
{
	va_list ap;

	nb_checks++;
	if (!ok)
		nb_failed++;

	std::printf("  %s: ", ok ? "PASS" : "FAIL");
	va_start(ap, fmt);
	std::vprintf(fmt, ap);
	va_end(ap);
	std::printf("\n");
	std::fflush(stdout);
}

void check_eq(long long got, long long want, const char *what)
{
	check(got == want, "%s (got %lld, expected %lld)", what, got, want);
}

uint64_t now_ns()
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

void sleep_ms(unsigned int ms)
{
	struct timespec ts = { (time_t)(ms / 1000), (long)(ms % 1000) * 1000000L };

	nanosleep(&ts, nullptr);
}

struct options {
	std::string yaml, dst = "192.0.2.2", json;
	unsigned int payload = 8944;
	double rate = 0;
	unsigned int seconds = 0;
	unsigned int block_datagrams = 256, blocks = 64;
	int tx_core = -1, rx_core = -1, app_core = -1;
};

/* What the frames are made of, from the YAML and the engine */
struct wire {
	int port = -1;
	uint16_t tx_queue = 0;
	uint16_t udp_dst = 0;
	uint32_t ip_dst = 0; /* host order */
	uint8_t mac_dst[6] = { 0x02, 0, 0, 0, 0, 0x02 };
	uint8_t mac_src[6] = { 0x02, 0, 0, 0, 0, 0x01 };
	bool sw = false; /* software loopback: nothing filters the frames */
	const char *engine = "";
	unsigned int payload = 0, spd = 0; /* bytes, samples per datagram */
};

/* One period of the ramp and one datagram more: the payload of any datagram,
 * and what any stretch of a block must hold, is a slice of it */
std::vector<uint8_t> ramp;

void ramp_init(unsigned int spd)
{
	size_t n, nb = (size_t)RAMP_PERIOD + spd;

	ramp.resize(nb * 4);
	for (n = 0; n < nb; n++) {
		uint16_t i = (uint16_t)(n & 0x7FFF), q = (uint16_t)((0x8000 - n) & 0xFFFF);

		ramp[4 * n] = (uint8_t)i;
		ramp[4 * n + 1] = (uint8_t)(i >> 8);
		ramp[4 * n + 2] = (uint8_t)q;
		ramp[4 * n + 3] = (uint8_t)(q >> 8);
	}
}

/* The payload of datagram <seq>: samples seq * spd onwards */
const uint8_t *ramp_payload(const wire &l, uint64_t seq)
{
	return ramp.data() + (size_t)((seq * l.spd) % RAMP_PERIOD) * 4;
}

/* Whether <len> bytes at <p> are the samples of the stream from sample
 * <first> on; says where they are not */
bool ramp_is(const uint8_t *p, size_t len, uint64_t first, bool say = true)
{
	size_t done = 0;

	while (done < len) {
		size_t at = (size_t)((first + done / 4) % RAMP_PERIOD) * 4;
		size_t n = (size_t)RAMP_PERIOD * 4 - at;

		if (n > len - done)
			n = len - done;
		if (std::memcmp(p + done, ramp.data() + at, n)) {
			size_t i = 0;

			if (!say)
				return false;

			while (p[done + i] == ramp[at + i])
				i++;
			std::printf("  byte %zu (sample %" PRIu64 "): %02x, expected %02x\n",
					done + i, first + (done + i) / 4, p[done + i],
					ramp[at + i]);
			return false;
		}
		done += n;
	}

	return true;
}

void put16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)v;
}

void put32(uint8_t *p, uint32_t v)
{
	put16(p, (uint16_t)(v >> 16));
	put16(p + 2, (uint16_t)v);
}

uint16_t ip_checksum(const uint8_t *p)
{
	uint32_t sum = 0;
	int i;

	for (i = 0; i < IP_HDR; i += 2)
		sum += ((uint32_t)p[i] << 8) | p[i + 1];
	while (sum >> 16)
		sum = (sum & 0xffff) + (sum >> 16);

	return (uint16_t)~sum;
}

/* What a frame differs in from a datagram of the stream */
struct frame_spec {
	uint64_t seq = 0;
	uint32_t stream_id = MOCK_STREAM_ID;
	uint8_t version = IIOD_UDP_STREAM_VERSION;
	uint32_t ip_src = MOCK_SRC_IP;
	uint16_t udp_src = MOCK_SRC_PORT;
	uint32_t ip_dst = 0;	/* 0: the stream's */
	uint16_t udp_dst = 0;	/* 0: the stream's */
	int payload_field = -1; /* payload_length of the header; -1: the payload's */
	int cut = 0;		/* bytes of payload left out of the datagram */
	uint16_t ethertype = 0x0800;
	uint8_t ip_proto = 17;
	uint16_t frag = 0;   /* flags and fragment offset */
	bool ip_options = false; /* IHL 6 */
	int vlans = 0;	     /* 802.1Q tags, 2: QinQ */
};

/* Writes the frame at <p>; returns its length */
size_t build_frame(const wire &l, const frame_spec &s, uint8_t *p)
{
	size_t payload = l.payload - (size_t)s.cut;
	size_t ihl = s.ip_options ? IP_HDR + 4 : IP_HDR;
	size_t udp_len = UDP_HDR + IIOD_UDP_STREAM_HDR_LEN + payload;
	struct iiod_udp_stream_hdr hdr = {};
	uint8_t *ip, *udp, *q = p;
	int i;

	std::memcpy(q, l.mac_dst, 6);
	std::memcpy(q + 6, l.mac_src, 6);
	q += 12;
	for (i = 0; i < s.vlans; i++) {
		/* The outer tag of a stacked pair is 802.1ad */
		put16(q, s.vlans == 2 && i == 0 ? 0x88a8 : 0x8100);
		put16(q + 2, 100 + i);
		q += VLAN_TAG;
	}
	put16(q, s.ethertype);
	q += 2;

	ip = q;
	std::memset(ip, 0, ihl);
	ip[0] = (uint8_t)(0x40 | (ihl / 4));
	put16(ip + 2, (uint16_t)(ihl + udp_len));
	put16(ip + 6, s.frag);
	ip[8] = 64;
	ip[9] = s.ip_proto;
	put32(ip + 12, s.ip_src);
	put32(ip + 16, s.ip_dst ? s.ip_dst : l.ip_dst);
	if (s.ip_options)
		ip[IP_HDR] = 1; /* NOP, then end of options */
	put16(ip + 10, 0);
	if (!s.ip_options)
		put16(ip + 10, ip_checksum(ip));

	udp = ip + ihl;
	put16(udp, s.udp_src);
	put16(udp + 2, s.udp_dst ? s.udp_dst : l.udp_dst);
	put16(udp + 4, (uint16_t)udp_len);
	put16(udp + 6, 0); /* no checksum */

	hdr.version = s.version;
	hdr.payload_length = (uint16_t)(s.payload_field < 0 ? (int)l.payload : s.payload_field);
	hdr.stream_id = s.stream_id;
	hdr.sequence = s.seq;
	iiod_udp_stream_hdr_pack(&hdr, udp + UDP_HDR);
	std::memcpy(udp + UDP_HDR + IIOD_UDP_STREAM_HDR_LEN, ramp_payload(l, s.seq), payload);

	return (size_t)(udp - p) + udp_len;
}

/* Sends the frames as one burst of the TX queue: with a software loopback
 * they arrive as one burst, in this order. Waits for free TX buffers. */
bool send_frames(const wire &l, const std::vector<frame_spec> &frames)
{
	uint64_t deadline = now_ns() + 5000000000ull;
	daqiri::BurstParams *msg;
	size_t i;

	for (;;) {
		msg = daqiri::create_tx_burst_params();
		daqiri::set_header(msg, (uint16_t)l.port, l.tx_queue, (int64_t)frames.size(), 1);
		if (daqiri::is_tx_burst_available(msg) &&
				daqiri::get_tx_packet_burst(msg) == daqiri::Status::SUCCESS)
			break;

		daqiri::free_tx_metadata(msg);
		if (now_ns() > deadline) {
			std::printf("  no TX buffers for %zu frames\n", frames.size());
			return false;
		}
		sleep_ms(1);
	}

	for (i = 0; i < frames.size(); i++) {
		auto *p = static_cast<uint8_t *>(daqiri::get_segment_packet_ptr(msg, 0, (int)i));
		size_t len = build_frame(l, frames[i], p);

		daqiri::set_packet_lengths(msg, (int)i, { (int)len });
	}

	if (daqiri::send_tx_burst(msg) != daqiri::Status::SUCCESS) {
		std::printf("  send_tx_burst failed\n");
		return false;
	}

	return true;
}

bool send_seqs(const wire &l, const std::vector<uint64_t> &seqs)
{
	std::vector<frame_spec> frames(seqs.size());
	size_t i;

	for (i = 0; i < seqs.size(); i++)
		frames[i].seq = seqs[i];

	return send_frames(l, frames);
}

/* The buffer under test */
struct rx {
	struct iio_context *ctx = nullptr;
	const struct iio_device *dev = nullptr;
	struct iio_buffer *buf = nullptr;
	struct iio_channels_mask *mask = nullptr;
	struct iio_buffer_stream *stream = nullptr;
	std::vector<struct iio_block *> blocks;
};

std::string attr_str(const rx &r, const char *name)
{
	const struct iio_attr *attr = iio_buffer_find_attr(r.buf, name);
	char val[64];
	ssize_t ret;

	if (!attr)
		return "(missing)";

	ret = iio_attr_read_raw(attr, val, sizeof(val));
	if (ret < 0)
		return "(error " + std::to_string(ret) + ")";

	return val;
}

long long attr_ll(const rx &r, const char *name)
{
	const struct iio_attr *attr = iio_buffer_find_attr(r.buf, name);
	long long val;

	if (!attr || iio_attr_read_longlong(attr, &val))
		return -1;

	return val;
}

/* Waits until the attribute reads <val>; returns what it reads last */
long long wait_attr(const rx &r, const char *name, long long val, unsigned int timeout_ms)
{
	uint64_t deadline = now_ns() + (uint64_t)timeout_ms * 1000000ull;
	long long cur;

	while ((cur = attr_ll(r, name)) != val && now_ns() < deadline)
		sleep_ms(1);

	return cur;
}

void rx_drop_blocks(rx &r)
{
	for (auto *b : r.blocks)
		iio_block_destroy(b);
	r.blocks.clear();
}

void rx_close(rx &r)
{
	rx_drop_blocks(r);
	if (r.stream)
		iio_buffer_close(r.stream);
	r.stream = nullptr;
	if (r.mask)
		iio_channels_mask_destroy(r.mask);
	r.mask = nullptr;
	if (r.ctx)
		iio_context_destroy(r.ctx);
	r.ctx = nullptr;
}

int rx_blocks(rx &r, unsigned int nb, size_t size)
{
	rx_drop_blocks(r);
	while (r.blocks.size() < nb) {
		struct iio_block *b = iio_buffer_stream_create_block(r.stream, size);
		int ret = iio_err(b);

		if (ret)
			return ret;
		r.blocks.push_back(b);
	}

	return 0;
}

/* voltage0 + voltage1 of the device: 4-byte sample sets, as the ramp's */
int rx_open(rx &r, const options &o)
{
	static const char *const chans[] = { "voltage0", "voltage1" };
	std::string uri = "daqiri:127.0.0.1,data=udp,udp_dst=" + o.dst + ",yaml=" + o.yaml;
	int ret;

	if (o.rx_core >= 0)
		uri += ",cpu=" + std::to_string(o.rx_core);

	r.ctx = iio_create_context(nullptr, uri.c_str());
	ret = iio_err(r.ctx);
	if (ret) {
		r.ctx = nullptr;
		return ret;
	}

	r.dev = iio_context_find_device(r.ctx, DEV_NAME);
	if (!r.dev)
		return -ENODEV;

	r.mask = iio_create_channels_mask(iio_device_get_channels_count(r.dev));
	if (!r.mask)
		return -ENOMEM;

	for (const char *name : chans) {
		struct iio_channel *chn = iio_device_find_channel(r.dev, name, false);

		if (!chn)
			return -ENOENT;
		iio_channel_enable(chn, r.mask);
	}

	r.buf = iio_device_get_buffer(r.dev, 0);
	if (!r.buf)
		return -ENODEV;

	r.stream = iio_buffer_open(r.buf, r.mask);
	ret = iio_err(r.stream);
	if (ret)
		r.stream = nullptr;

	return ret;
}

/* Free 2 MB hugepages of the host; -1 when it has none configured */
long hugepages_free()
{
	std::FILE *f = std::fopen("/sys/kernel/mm/hugepages/hugepages-2048kB/free_hugepages", "r");
	long n = -1;

	if (!f)
		return -1;
	if (std::fscanf(f, "%ld", &n) != 1)
		n = -1;
	std::fclose(f);

	return n;
}

/* The YAML's engine, interface, TX queue and UDP port, and what a run needs
 * of the host. Returns 0, SKIP_EXIT or 1. */
int link_init(const options &o, wire &l, daqiri::NetworkConfig &cfg)
{
	bool required = false;
	const char *env = std::getenv("DAQIRI_REQUIRE_RAW_ENGINES");
	long pages, need;
	uint64_t bytes = 0;
	struct in_addr a;

	if (env && env[0] && std::strcmp(env, "0"))
		required = true;

	/* Before the YAML is parsed: DAQIRI refuses one whose engine its build
	 * left out. The file says which engine in one line. */
	{
		std::FILE *f = std::fopen(o.yaml.c_str(), "r");
		char line[256];
		bool dpdk = false, ibverbs = false;

		if (!f) {
			std::perror(o.yaml.c_str());
			return 1;
		}
		while (std::fgets(line, sizeof(line), f)) {
			if (std::strstr(line, "engine:") && std::strstr(line, "dpdk"))
				dpdk = true;
			if (std::strstr(line, "engine:") && std::strstr(line, "ibverbs"))
				ibverbs = true;
		}
		std::fclose(f);

#if !DAQIRI_ENGINE_DPDK
		if (dpdk) {
			std::printf("this DAQIRI build has no dpdk engine\n");
			return required ? 1 : SKIP_EXIT;
		}
#endif
#if !DAQIRI_ENGINE_IBVERBS
		if (ibverbs) {
			std::printf("this DAQIRI build has no ibverbs engine\n");
			return required ? 1 : SKIP_EXIT;
		}
#endif
		(void)dpdk;
		(void)ibverbs;
	}

	if (daqiri::parse_network_config_from_yaml_file(o.yaml, cfg) != daqiri::Status::SUCCESS) {
		std::printf("%s: rejected by the DAQIRI parser\n", o.yaml.c_str());
		return 1;
	}
	if (cfg.ifs_.size() != 1 || cfg.ifs_[0].tx_.queues_.empty() ||
			cfg.ifs_[0].rx_.queues_.empty()) {
		std::printf("%s: one interface with a TX and an RX queue is needed\n",
				o.yaml.c_str());
		return 1;
	}

	const auto &ifc = cfg.ifs_[0];

	l.sw = cfg.common_.loopback_ == daqiri::LoopbackType::LOOPBACK_TYPE_SW;
	l.engine = (daqiri::is_explicit_engine_type(cfg.common_.engine_type)
				       ? cfg.common_.engine_type
				       : cfg.common_.engine) == daqiri::EngineType::DPDK
			? "dpdk"
			: "ibverbs";
	l.tx_queue = (uint16_t)ifc.tx_.queues_[0].common_.id_;
	for (const auto &f : ifc.rx_.flows_)
		if (f.match_.udp_dst_ && !l.udp_dst)
			l.udp_dst = f.match_.udp_dst_;
	if (!l.udp_dst) {
		std::printf("%s: no flow with a UDP destination port\n", o.yaml.c_str());
		return 1;
	}

	if (inet_pton(AF_INET, o.dst.c_str(), &a) != 1) {
		std::printf("--dst %s is not an IPv4 address\n", o.dst.c_str());
		return 1;
	}
	l.ip_dst = ntohl(a.s_addr);
	l.payload = o.payload;
	l.spd = o.payload / 4;

	/* The engine's packet buffers come from 2 MB hugepages, and so do the
	 * blocks of the qualification run. The DPDK engine takes a region's
	 * memory twice, for the region and for the pool of its queue, after
	 * it has raised a region that is too small for its rings. */
	for (const auto &mr : cfg.mrs_) {
		uint64_t n = mr.second.num_bufs_;

		if (!std::strcmp(l.engine, "dpdk"))
			n = 2 * (n < DPDK_FLOOR_BUFS ? DPDK_RAISED_BUFS : n);
		bytes += n * (mr.second.buf_size_ + 256);
	}
	if (o.rate > 0)
		bytes += (uint64_t)o.blocks * o.block_datagrams * o.payload;
	need = (long)(bytes >> 21) + 32;
	pages = hugepages_free();
	if (pages < need) {
		std::printf("%ld free 2 MB hugepages, some %ld needed\n", pages < 0 ? 0 : pages,
				need);
		return required ? 1 : SKIP_EXIT;
	}

	return 0;
}

/* Once the buffer is open, the engine runs: its port and MAC address */
bool link_start(const options &o, wire &l, const daqiri::NetworkConfig &cfg, const rx &r)
{
	const auto &ifc = cfg.ifs_[0];
	char mac[6];

	l.port = daqiri::get_port_id(ifc.name_.empty() ? ifc.address_ : ifc.name_);
	if (l.port < 0) {
		std::printf("no DAQIRI port for interface '%s'\n", ifc.name_.c_str());
		return false;
	}

	/* A port that loops in hardware takes back what is addressed to it */
	if (!l.sw) {
		if (daqiri::get_mac_addr(l.port, mac) != daqiri::Status::SUCCESS) {
			std::printf("no MAC address for port %d\n", l.port);
			return false;
		}
		std::memcpy(l.mac_dst, mac, 6);
		std::memcpy(l.mac_src, mac, 6);
	}

	(void)o;
	(void)r;

	return true;
}

/* Dequeues block <idx>, which must hold datagram <seq> */
void expect_block(const wire &l, rx &r, unsigned int idx, uint64_t seq, const char *what)
{
	int ret = iio_block_dequeue(r.blocks[idx], false);

	check(!ret, "%s: block dequeued (%d)", what, ret);
	if (ret)
		return;

	check(ramp_is(static_cast<const uint8_t *>(iio_block_start(r.blocks[idx])), l.payload,
			      seq * l.spd),
			"%s: the payload of datagram %" PRIu64 ", unchanged", what, seq);
}

void enqueue(rx &r, unsigned int first, unsigned int nb)
{
	unsigned int i;

	for (i = first; i < first + nb; i++) {
		int ret = iio_block_enqueue(r.blocks[i], 0, false);

		if (ret)
			check(false, "enqueue block %u (%d)", i, ret);
	}
}

void functional(const options &o, wire &l, rx &r)
{
	long long lost, gaps, failed, foreign, malformed, l2;
	const uint8_t *p;
	unsigned int i;
	int ret;

	std::printf("engine %s, %s loopback, %u-byte payloads\n", l.engine,
			l.sw ? "software" : "hardware", l.payload);

	check(attr_str(r, "daqiri_data_path") == "udp", "the buffer streams over UDP");
	check(attr_str(r, "daqiri_engine_kind") == l.engine,
			"daqiri_engine_kind names the YAML's engine (%s)",
			attr_str(r, "daqiri_engine_kind").c_str());
	check_eq(attr_ll(r, "daqiri_rx_socket_buffer"), 0, "no socket: daqiri_rx_socket_buffer 0");

	ret = rx_blocks(r, 8, l.payload);
	check(!ret, "8 blocks of one payload (%d)", ret);
	if (ret)
		return;

	std::printf("clean stream\n");
	enqueue(r, 0, 4);
	ret = iio_buffer_stream_start(r.stream);
	check(!ret, "enable (%d)", ret);
	if (ret)
		return;
	check(attr_str(r, "daqiri_stream_id") == "0x12345678", "the mock's stream ID");

	check(send_seqs(l, { 0, 1, 2, 3 }), "datagrams 0 to 3 sent as one burst");
	for (i = 0; i < 4; i++)
		expect_block(l, r, i, i, "clean");
	check_eq(attr_ll(r, "daqiri_rx_packets"), 4, "rx_packets");
	check_eq(attr_ll(r, "daqiri_rx_bytes"), 4LL * l.payload, "rx_bytes");
	check_eq(attr_ll(r, "daqiri_rx_lost_packets"), 0, "rx_lost_packets");
	check_eq(attr_ll(r, "daqiri_rx_l2_rejected"), 0, "rx_l2_rejected");
	check_eq(attr_ll(r, "daqiri_rx_hds_packets"), 0, "rx_hds_packets");
	check_eq(attr_ll(r, "daqiri_blocks_completed"), 4, "blocks_completed");

	std::printf("a gap fails one block, the datagram after it starts the next\n");
	enqueue(r, 0, 3);
	check(send_seqs(l, { 4, 6 }), "datagrams 4 and 6 sent");
	expect_block(l, r, 0, 4, "before the gap");
	check_eq(iio_block_dequeue(r.blocks[1], false), -EIO, "the block at the gap");
	expect_block(l, r, 2, 6, "after the gap");
	check_eq(attr_ll(r, "daqiri_rx_lost_packets"), 1, "rx_lost_packets");
	check_eq(attr_ll(r, "daqiri_rx_gap_events"), 1, "rx_gap_events");
	check_eq(attr_ll(r, "daqiri_blocks_failed"), 1, "blocks_failed");
	check_eq(attr_ll(r, "daqiri_last_error"), -EIO, "last_error");

	std::printf("lossy=1 zero-fills the gap\n");
	{
		const struct iio_attr *attr = iio_buffer_find_attr(r.buf, "daqiri_lossy");

		check(attr && iio_attr_write_string(attr, "1") > 0, "daqiri_lossy written 1");
		enqueue(r, 0, 3);
		check(send_seqs(l, { 7, 9 }), "datagrams 7 and 9 sent");
		expect_block(l, r, 0, 7, "before the gap");
		ret = iio_block_dequeue(r.blocks[1], false);
		check(!ret, "the block of the lost datagram (%d)", ret);
		p = static_cast<const uint8_t *>(iio_block_start(r.blocks[1]));
		for (i = 0; !ret && i < l.payload && !p[i]; i++)
			;
		check(!ret && i == l.payload, "holds zeros");
		expect_block(l, r, 2, 9, "after the gap");
		check_eq(attr_ll(r, "daqiri_rx_zero_filled_bytes"), l.payload,
				"rx_zero_filled_bytes");
		check_eq(attr_ll(r, "daqiri_blocks_with_gaps"), 2, "blocks_with_gaps");
		check(attr && iio_attr_write_string(attr, "0") > 0, "daqiri_lossy written 0");
	}

	std::printf("a duplicate and a late datagram are dropped\n");
	enqueue(r, 0, 4);
	check(send_seqs(l, { 10, 10, 12, 11, 13 }), "datagrams 10, 10, 12, 11, 13 sent");
	expect_block(l, r, 0, 10, "first copy");
	check_eq(iio_block_dequeue(r.blocks[1], false), -EIO, "the block at the gap before 12");
	expect_block(l, r, 2, 12, "after the gap");
	expect_block(l, r, 3, 13, "after the late one");
	check_eq(attr_ll(r, "daqiri_rx_duplicate_packets"), 1, "rx_duplicate_packets");
	check_eq(attr_ll(r, "daqiri_rx_late_packets"), 1, "rx_late_packets");
	lost = attr_ll(r, "daqiri_rx_lost_packets");
	check_eq(lost, 2, "rx_lost_packets: 5 and 8, 11 taken back");
	gaps = attr_ll(r, "daqiri_rx_gap_events");
	check_eq(gaps, 3, "rx_gap_events");
	failed = attr_ll(r, "daqiri_blocks_failed");

	std::printf("datagrams of another stream are foreign\n");
	{
		std::vector<frame_spec> f(4);

		f[0].seq = f[1].seq = f[2].seq = f[3].seq = 14;
		f[0].ip_src = 0x7f000009;
		f[1].udp_src = MOCK_SRC_PORT + 1;
		f[2].stream_id = MOCK_STREAM_ID + 1;
		f[3].udp_dst = (uint16_t)(l.udp_dst + 1);
		/* A port's flow rule keeps the last one away */
		if (!l.sw)
			f.pop_back();
		foreign = (long long)f.size();

		enqueue(r, 0, 1);
		check(send_frames(l, f),
				"sent from another address, another port, with another stream ID%s",
				l.sw ? ", to another port" : "");
		check_eq(wait_attr(r, "daqiri_rx_foreign_packets", foreign, 2000), foreign,
				"rx_foreign_packets");
		check_eq(iio_block_dequeue(r.blocks[0], true), -EBUSY, "nothing delivered");
		check(send_seqs(l, { 14 }), "datagram 14 sent");
		expect_block(l, r, 0, 14, "the stream goes on");
	}

	std::printf("malformed datagrams are dropped\n");
	{
		std::vector<frame_spec> f(3);

		f[0].seq = f[1].seq = f[2].seq = 15;
		f[0].version = IIOD_UDP_STREAM_VERSION + 1;
		f[1].payload_field = (int)l.payload - 16;
		f[2].cut = 16;
		malformed = (long long)f.size();

		enqueue(r, 0, 1);
		check(send_frames(l, f),
				"sent with another version, another payload_length, 16 bytes short");
		check_eq(wait_attr(r, "daqiri_rx_malformed", malformed, 2000), malformed,
				"rx_malformed");
		check_eq(iio_block_dequeue(r.blocks[0], true), -EBUSY, "nothing delivered");
		check(send_seqs(l, { 15 }), "datagram 15 sent");
		expect_block(l, r, 0, 15, "the stream goes on");
	}

	if (l.sw) {
		/* What a NIC's flow rules never hand to the queue */
		std::vector<frame_spec> f(5);
		frame_spec tagged;

		std::printf("frames that are not IPv4/UDP datagrams are rejected\n");
		for (auto &s : f)
			s.seq = 16;
		f[0].ethertype = 0x0806;
		f[1].ip_proto = 6;
		f[2].frag = 0x2000;
		f[3].vlans = 2;
		f[4].ip_options = true;
		l2 = (long long)f.size();

		enqueue(r, 0, 1);
		check(send_frames(l, f),
				"sent an ARP EtherType, TCP, a fragment, QinQ, IPv4 options");
		check_eq(wait_attr(r, "daqiri_rx_l2_rejected", l2, 2000), l2, "rx_l2_rejected");
		check(attr_str(r, "daqiri_rx_l2_last_reason") == "bad-ihl",
				"rx_l2_last_reason is the last one's (%s)",
				attr_str(r, "daqiri_rx_l2_last_reason").c_str());
		check_eq(iio_block_dequeue(r.blocks[0], true), -EBUSY, "nothing delivered");

		tagged.seq = 16;
		tagged.vlans = 1;
		check(send_frames(l, { tagged }), "datagram 16 sent with a VLAN tag");
		expect_block(l, r, 0, 16, "tagged");
		check_eq(attr_ll(r, "daqiri_rx_vlan_packets"), 1, "rx_vlan_packets");
	} else {
		enqueue(r, 0, 1);
		check(send_seqs(l, { 16 }), "datagram 16 sent");
		expect_block(l, r, 0, 16, "the stream goes on");
	}

	check_eq(attr_ll(r, "daqiri_rx_lost_packets"), lost, "no loss since");
	check_eq(attr_ll(r, "daqiri_rx_gap_events"), gaps, "no gap since");
	check_eq(attr_ll(r, "daqiri_blocks_failed"), failed, "no block failed since");

	std::printf("a new enable starts a new stream at sequence 0\n");
	ret = iio_buffer_stream_stop(r.stream);
	check(!ret, "disable (%d)", ret);

	/* Blocks of two and a half payloads: a block spans datagrams */
	ret = rx_blocks(r, 2, (size_t)l.payload * 5 / 2);
	check(!ret, "2 blocks of 2.5 payloads (%d)", ret);
	if (ret)
		return;
	enqueue(r, 0, 2);
	ret = iio_buffer_stream_start(r.stream);
	check(!ret, "enable (%d)", ret);
	if (ret)
		return;

	check(send_seqs(l, { 0, 1, 2, 3, 4 }), "datagrams 0 to 4 sent");
	for (i = 0; i < 2; i++) {
		ret = iio_block_dequeue(r.blocks[i], false);
		check(!ret, "block %u dequeued (%d)", i, ret);
		if (ret)
			continue;
		check(ramp_is(static_cast<const uint8_t *>(iio_block_start(r.blocks[i])),
				      (size_t)l.payload * 5 / 2,
				      (uint64_t)i * (l.spd * 5 / 2)),
				"block %u holds its 2.5 payloads, in order", i);
	}
	check_eq(attr_ll(r, "daqiri_rx_lost_packets"), lost, "the restart is no loss");

	std::printf("256 datagrams in bursts of 32, 8 blocks queued over and over\n");
	ret = iio_buffer_stream_stop(r.stream);
	check(!ret, "disable (%d)", ret);
	ret = rx_blocks(r, 8, (size_t)l.payload * 4);
	check(!ret, "8 blocks of 4 payloads (%d)", ret);
	if (ret)
		return;
	enqueue(r, 0, 8);
	ret = iio_buffer_stream_start(r.stream);
	check(!ret, "enable (%d)", ret);
	if (ret)
		return;
	{
		long long before = attr_ll(r, "daqiri_rx_packets");
		unsigned int bad = 0, burst, blk;

		/* One burst is a block's worth times 8: the queued blocks take
		 * it, and are queued again before the next */
		for (burst = 0; burst < 8 && !bad; burst++) {
			std::vector<uint64_t> seqs(32);

			for (i = 0; i < 32; i++)
				seqs[i] = (uint64_t)burst * 32 + i;
			if (!send_seqs(l, seqs))
				bad++;
			for (blk = 0; blk < 8 && !bad; blk++) {
				ret = iio_block_dequeue(r.blocks[blk], false);
				if (ret || !ramp_is(static_cast<const uint8_t *>(iio_block_start(
								    r.blocks[blk])),
							    (size_t)l.payload * 4,
							    ((uint64_t)burst * 32 + blk * 4) *
									    l.spd))
					bad++;
				else if (iio_block_enqueue(r.blocks[blk], 0, false))
					bad++;
			}
		}
		check(!bad, "64 blocks, each its 4 payloads in order");
		check_eq(attr_ll(r, "daqiri_rx_packets") - before, 256, "rx_packets");
		check_eq(attr_ll(r, "daqiri_rx_lost_packets"), lost, "rx_lost_packets");
		check_eq(attr_ll(r, "daqiri_rx_dropped_no_block"), 0, "rx_dropped_no_block");
	}

	ret = iio_buffer_stream_stop(r.stream);
	check(!ret, "disable (%d)", ret);
	(void)o;
}

struct tx_result {
	uint64_t sent = 0, bursts = 0, stalls = 0, late_ns = 0;
	double seconds = 0;
	bool failed = false;
};

void pin(int cpu)
{
	cpu_set_t set;

	if (cpu < 0)
		return;
	CPU_ZERO(&set);
	CPU_SET(cpu, &set);
	pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
}

/* Sends <total> datagrams of the stream at <rate> per second, in bursts */
void tx_run(const wire &l, double rate, uint64_t total, int cpu, std::atomic<bool> &stop,
		tx_result &res)
{
	const unsigned int burst = 32;
	uint8_t hdr[L2_HDR + IIOD_UDP_STREAM_HDR_LEN];
	frame_spec spec;
	uint64_t t0, seq = 0, now;
	size_t frame_len;

	pin(cpu);

	/* Every frame has the same headers but for the sequence number: built
	 * once, in a buffer the size of a frame */
	{
		std::vector<uint8_t> tmp(L2_HDR + IIOD_UDP_STREAM_HDR_LEN + l.payload);

		frame_len = build_frame(l, spec, tmp.data());
		std::memcpy(hdr, tmp.data(), sizeof(hdr));
	}

	t0 = now_ns();
	while (seq < total && !stop.load(std::memory_order_relaxed)) {
		unsigned int n = total - seq < burst ? (unsigned int)(total - seq) : burst, i;
		uint64_t due = t0 + (uint64_t)((double)seq * 1e9 / rate);
		daqiri::BurstParams *msg;

		while ((now = now_ns()) < due)
			;
		if (now - due > res.late_ns)
			res.late_ns = now - due;

		msg = daqiri::create_tx_burst_params();
		daqiri::set_header(msg, (uint16_t)l.port, l.tx_queue, n, 1);
		if (!daqiri::is_tx_burst_available(msg) ||
				daqiri::get_tx_packet_burst(msg) != daqiri::Status::SUCCESS) {
			daqiri::free_tx_metadata(msg);
			res.stalls++;
			continue;
		}

		for (i = 0; i < n; i++) {
			auto *p = static_cast<uint8_t *>(
					daqiri::get_segment_packet_ptr(msg, 0, (int)i));
			uint64_t s = seq + i;
			uint8_t *sq = p + L2_HDR + 8;
			int b;

			std::memcpy(p, hdr, sizeof(hdr));
			for (b = 0; b < 8; b++)
				sq[b] = (uint8_t)(s >> (56 - 8 * b));
			std::memcpy(p + sizeof(hdr), ramp_payload(l, s), l.payload);
			daqiri::set_packet_lengths(msg, (int)i, { (int)frame_len });
		}

		if (daqiri::send_tx_burst(msg) != daqiri::Status::SUCCESS) {
			res.failed = true;
			break;
		}
		seq += n;
		res.bursts++;
	}

	res.seconds = (double)(now_ns() - t0) / 1e9;
	res.sent = seq;
}

const char *const counters[] = {
	"daqiri_rx_packets",	      "daqiri_rx_bytes",	  "daqiri_rx_lost_packets",
	"daqiri_rx_gap_events",	      "daqiri_rx_dropped_no_block", "daqiri_rx_overrun_events",
	"daqiri_rx_foreign_packets",  "daqiri_rx_malformed",	  "daqiri_rx_late_packets",
	"daqiri_rx_duplicate_packets", "daqiri_rx_l2_rejected",	  "daqiri_rx_vlan_packets",
	"daqiri_rx_hds_packets",      "daqiri_rx_zero_filled_bytes", "daqiri_blocks_completed",
	"daqiri_blocks_failed",	      "daqiri_blocks_with_gaps",
};

/* The counters that must stay 0 for a run without loss */
const char *const loss_counters[] = {
	"daqiri_rx_lost_packets",     "daqiri_rx_gap_events",	   "daqiri_rx_dropped_no_block",
	"daqiri_rx_overrun_events",   "daqiri_rx_foreign_packets", "daqiri_rx_malformed",
	"daqiri_rx_late_packets",     "daqiri_rx_duplicate_packets", "daqiri_rx_l2_rejected",
	"daqiri_rx_zero_filled_bytes", "daqiri_blocks_failed",	   "daqiri_blocks_with_gaps",
};

void qualification(const options &o, wire &l, rx &r)
{
	size_t block_bytes = (size_t)o.block_datagrams * l.payload;
	uint64_t total, nb_blocks, done = 0, bad_blocks = 0, errors = 0, t_first = 0, t_last = 0;
	uint64_t expect = 0; /* the sample the next block starts with */
	/* Where the consumer's time went, and its longest calls */
	uint64_t t, t_deq = 0, t_check = 0, t_enq = 0, max_deq = 0, max_enq = 0;
	bool resync = false;
	std::atomic<bool> stop{ false };
	double rate_sent, rx_seconds, gbps;
	tx_result tx;
	unsigned int i;
	long long v;
	int ret;

	/* Whole blocks: the last datagram completes the last block */
	total = (uint64_t)(o.rate * o.seconds);
	total -= total % o.block_datagrams;
	nb_blocks = total / o.block_datagrams;

	std::printf("engine %s, %s loopback: %" PRIu64 " datagrams of %u bytes at %.1f /s, "
		    "%.3f Gb/s of samples, %" PRIu64 " blocks of %zu bytes, %u queued\n",
			l.engine, l.sw ? "software" : "hardware", total, l.payload, o.rate,
			o.rate * l.payload * 8 / 1e9, nb_blocks, block_bytes, o.blocks);

	ret = rx_blocks(r, o.blocks, block_bytes);
	check(!ret, "%u blocks of %zu bytes (%d)", o.blocks, block_bytes, ret);
	if (ret)
		return;

	/* The buffer's receive thread is on the CPU of cpu= (--rx-core) */
	pin(o.app_core);

	enqueue(r, 0, o.blocks);
	ret = iio_buffer_stream_start(r.stream);
	check(!ret, "enable (%d)", ret);
	if (ret)
		return;

	std::thread sender(tx_run, std::cref(l), o.rate, total, o.tx_core, std::ref(stop),
			std::ref(tx));

	for (i = 0; done < nb_blocks; i = (i + 1) % o.blocks) {
		t = now_ns();
		ret = iio_block_dequeue(r.blocks[i], false);
		t_last = now_ns();
		if (done) {
			t_deq += t_last - t;
			if (t_last - t > max_deq)
				max_deq = t_last - t;
		}
		if (ret == -ETIMEDOUT) {
			std::printf("  block %" PRIu64 ": no data within the context timeout\n",
					done);
			errors++;
			break;
		}

		if (!done)
			t_first = t_last;

		if (ret) {
			/* Lost data: the next block starts somewhere else */
			if (errors < 3)
				std::printf("  block %" PRIu64 ": dequeue error %d\n", done, ret);
			errors++;
			resync = true;
		} else {
			auto *p = static_cast<const uint8_t *>(iio_block_start(r.blocks[i]));

			/* Where in the ramp the block starts, from its first Q */
			if (resync)
				expect = (0x8000u - (p[2] | ((unsigned int)p[3] << 8))) & 0xFFFF;
			resync = false;

			if (!ramp_is(p, block_bytes, expect, bad_blocks < 3)) {
				if (bad_blocks < 3)
					std::printf("  block %" PRIu64
						    " does not hold its samples\n",
							done);
				bad_blocks++;
				resync = true;
			}
			expect += block_bytes / 4;
		}
		done++;

		t = now_ns();
		t_check += t - t_last;
		ret = iio_block_enqueue(r.blocks[i], 0, false);
		t = now_ns() - t;
		t_enq += t;
		if (t > max_enq)
			max_enq = t;
		if (ret) {
			std::printf("  enqueue failed (%d)\n", ret);
			errors++;
			break;
		}
	}

	stop.store(true);
	sender.join();

	/* Everything sent has arrived, or never will */
	wait_attr(r, "daqiri_rx_packets", (long long)tx.sent, 2000);

	rate_sent = tx.seconds > 0 ? (double)tx.sent / tx.seconds : 0;
	rx_seconds = (double)(t_last - t_first) / 1e9;
	rx_seconds = done > 1 ? rx_seconds : 0;
	gbps = rx_seconds > 0 ? (double)(done - 1) * block_bytes * 8 / rx_seconds / 1e9 : 0;

	std::printf("sender: %" PRIu64 " datagrams in %.3f s, %.1f /s, %" PRIu64 " bursts, %" PRIu64
		    " waits for TX buffers, at most %.3f ms behind\n",
			tx.sent, tx.seconds, rate_sent, tx.bursts, tx.stalls,
			(double)tx.late_ns / 1e6);
	std::printf("receiver: %" PRIu64 " blocks, %.3f Gb/s of samples over %.3f s\n", done, gbps,
			rx_seconds);
	std::printf("consumer: %.1f %% of its time waiting for a block (at most %.3f ms), %.1f %% "
		    "checking samples, %.1f %% queuing blocks again (at most %.3f ms)\n",
			rx_seconds > 0 ? (double)t_deq / rx_seconds / 1e7 : 0, (double)max_deq / 1e6,
			rx_seconds > 0 ? (double)t_check / rx_seconds / 1e7 : 0,
			rx_seconds > 0 ? (double)t_enq / rx_seconds / 1e7 : 0, (double)max_enq / 1e6);
	for (const char *name : counters)
		std::printf("  %s %lld\n", name, attr_ll(r, name));

	check(!tx.failed && tx.sent == total, "the sender sent every datagram (%" PRIu64 ")",
			tx.sent);
	check(rate_sent >= o.rate * 0.999 && rate_sent <= o.rate * 1.001,
			"at the rate asked for, within 0.1 %% (%.1f /s)", rate_sent);
	v = attr_ll(r, "daqiri_rx_packets");
	check(v == (long long)tx.sent, "every datagram sent was received (%lld of %" PRIu64 ")", v,
			tx.sent);
	check_eq(attr_ll(r, "daqiri_rx_bytes"), (long long)(tx.sent * l.payload), "rx_bytes");
	for (const char *name : loss_counters)
		check_eq(attr_ll(r, name), 0, name);
	check(done == nb_blocks && !errors,
			"every block dequeued (%" PRIu64 " of %" PRIu64 ", %" PRIu64 " errors)", done,
			nb_blocks, errors);
	check(!bad_blocks, "every sample of every block is the ramp's (%" PRIu64 " bad blocks)",
			bad_blocks);
	check_eq(attr_ll(r, "daqiri_blocks_completed"), (long long)nb_blocks, "blocks_completed");

	if (!o.json.empty()) {
		std::FILE *f = std::fopen(o.json.c_str(), "w");

		if (!f) {
			std::perror(o.json.c_str());
			nb_failed++;
		} else {
			std::fprintf(f,
					"{\n  \"schema_version\": 1,\n  \"engine\": \"%s\",\n"
					"  \"loopback\": \"%s\",\n  \"payload_bytes\": %u,\n"
					"  \"rate_asked\": %.3f,\n  \"seconds_asked\": %u,\n"
					"  \"sender\": {\"datagrams\": %" PRIu64
					", \"seconds\": %.6f, \"rate\": %.3f, \"bursts\": %" PRIu64
					", \"tx_buffer_waits\": %" PRIu64 ", \"max_late_ms\": %.3f},\n"
					"  \"receiver\": {\"blocks\": %" PRIu64 ", \"block_bytes\": %zu"
					", \"seconds\": %.6f, \"gbps\": %.6f, \"dequeue_errors\": %" PRIu64
					", \"bad_blocks\": %" PRIu64 "},\n"
					"  \"consumer_ms\": {\"dequeue\": %.3f, \"check\": %.3f"
					", \"enqueue\": %.3f, \"max_dequeue\": %.3f"
					", \"max_enqueue\": %.3f},\n  \"counters\": {",
					l.engine, l.sw ? "sw" : "hw", l.payload, o.rate, o.seconds,
					tx.sent, tx.seconds, rate_sent, tx.bursts, tx.stalls,
					(double)tx.late_ns / 1e6, done, block_bytes, rx_seconds, gbps,
					errors, bad_blocks, (double)t_deq / 1e6,
					(double)t_check / 1e6, (double)t_enq / 1e6,
					(double)max_deq / 1e6, (double)max_enq / 1e6);
			for (i = 0; i < sizeof(counters) / sizeof(counters[0]); i++)
				std::fprintf(f, "%s\n    \"%s\": %lld", i ? "," : "", counters[i],
						attr_ll(r, counters[i]));
			std::fprintf(f, "\n  },\n  \"passed\": %s\n}\n", nb_failed ? "false" : "true");
			std::fclose(f);
		}
	}

	ret = iio_buffer_stream_stop(r.stream);
	check(!ret, "disable (%d)", ret);
}

int usage(const char *prog)
{
	std::fprintf(stderr,
			"usage: %s --yaml <file> [--dst <ipv4>] [--payload <bytes>]\n"
			"       [--rate <datagrams/s> --seconds <n> [--block-datagrams <n>]\n"
			"        [--blocks <n>] [--tx-core <cpu>] [--rx-core <cpu>] [--app-core <cpu>]\n"
			"        [--json <file>]]\n",
			prog);
	return 2;
}

} // namespace

int main(int argc, char **argv)
{
	daqiri::NetworkConfig cfg{};
	options o;
	wire l;
	rx r;
	int i, ret;

	for (i = 1; i < argc; i++) {
		std::string a = argv[i];
		const char *v = i + 1 < argc ? argv[i + 1] : nullptr;

		if (!v)
			return usage(argv[0]);
		i++;

		if (a == "--yaml")
			o.yaml = v;
		else if (a == "--dst")
			o.dst = v;
		else if (a == "--payload")
			o.payload = (unsigned int)std::strtoul(v, nullptr, 0);
		else if (a == "--rate")
			o.rate = std::strtod(v, nullptr);
		else if (a == "--seconds")
			o.seconds = (unsigned int)std::strtoul(v, nullptr, 0);
		else if (a == "--block-datagrams")
			o.block_datagrams = (unsigned int)std::strtoul(v, nullptr, 0);
		else if (a == "--blocks")
			o.blocks = (unsigned int)std::strtoul(v, nullptr, 0);
		else if (a == "--tx-core")
			o.tx_core = std::atoi(v);
		else if (a == "--json")
			o.json = v;
		else if (a == "--rx-core")
			o.rx_core = std::atoi(v);
		else if (a == "--app-core")
			o.app_core = std::atoi(v);
		else
			return usage(argv[0]);
	}

	if (o.yaml.empty() || !o.payload || o.payload % 16 || (o.rate > 0) != (o.seconds > 0) ||
			!o.block_datagrams || !o.blocks)
		return usage(argv[0]);

	ret = link_init(o, l, cfg);
	if (ret) {
		std::printf("%s\n", ret == SKIP_EXIT ? "SKIPPED" : "FAILED");
		return ret;
	}
	ramp_init(l.spd);

	ret = rx_open(r, o);
	check(!ret, "data=udp buffer opened on the raw queue (%d)", ret);
	if (!ret && link_start(o, l, cfg, r)) {
		if (o.rate > 0)
			qualification(o, l, r);
		else
			functional(o, l, r);
	} else if (!ret) {
		nb_failed++;
	}

	rx_close(r);

	std::printf("%d checks, %d failed\n", nb_checks, nb_failed);

	return nb_failed ? 1 : 0;
}
