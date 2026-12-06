/* SPDX-License-Identifier: MIT */
/*
 * libiio - Library for interfacing industrial I/O (IIO) devices
 *
 * Copyright (C) 2026 Analog Devices, Inc.
 *
 * Short input blocks (tfcollins/datax_sdk_sdr#39): an input block the
 * hardware ends early must reach the application with its real length,
 * iio_block_get_bytes_used(), locally and over the binary iiod protocol.
 *
 * The emu backend stands in for the DMA: with IIO_EMU_RX_SHORT_EOF set, an
 * input block that reaches the end of the data file comes back short
 * instead of wrapping. With fmcomms2.xml (a 2019-byte data file) and
 * 1024-byte blocks that is 1024, 995, 1024, 995, ...; without it every
 * block is full.
 *
 * Usage: test_short_block <uri> <xml dir> short|full
 *   <uri> is ip:127.0.0.1 under with_emu.sh, or emu:<xml> directly.
 */

#include <errno.h>
#include <iio/iio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DEV_NAME "cf-ad9361-lpc"
#define DATA_FILE "cf-ad9361-lpc_buf0.bin"
#define NB_BLOCKS 2
#define BLOCK_SIZE 1024
#define NB_CYCLES 8

static unsigned char file_data[1 << 16];
static size_t file_len;

static int load_file(const char *dir)
{
	char path[1024];
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s", dir, DATA_FILE);
	f = fopen(path, "rb");
	if (!f) {
		fprintf(stderr, "cannot open %s\n", path);
		return -1;
	}
	file_len = fread(file_data, 1, sizeof(file_data), f);
	fclose(f);
	return file_len ? 0 : -1;
}

int main(int argc, char **argv)
{
	static const char *const chans[] = { "voltage0", "voltage1" };
	struct iio_block *blocks[NB_BLOCKS] = { 0 };
	struct iio_buffer_stream *stream = NULL;
	struct iio_channels_mask *mask = NULL;
	struct iio_context *ctx;
	const struct iio_device *dev;
	struct iio_channel *chn;
	struct iio_buffer *buf;
	size_t pos = 0, nshort = 0;
	unsigned int i;
	bool want_short;
	int ret = 1;

	if (argc != 4 || (strcmp(argv[3], "short") && strcmp(argv[3], "full"))) {
		fprintf(stderr, "usage: %s <uri> <xml dir> short|full\n", argv[0]);
		return 2;
	}
	want_short = !strcmp(argv[3], "short");
	if (load_file(argv[2]))
		return 1;

	ctx = iio_create_context(NULL, argv[1]);
	if (iio_err(ctx)) {
		fprintf(stderr, "unable to create context %s: %d\n", argv[1], iio_err(ctx));
		return 1;
	}

	dev = iio_context_find_device(ctx, DEV_NAME);
	buf = dev ? iio_device_get_buffer(dev, 0) : NULL;
	mask = dev ? iio_create_channels_mask(iio_device_get_channels_count(dev)) : NULL;
	if (!buf || !mask) {
		fprintf(stderr, "no %s buffer\n", DEV_NAME);
		goto out;
	}
	for (i = 0; i < 2; i++) {
		chn = iio_device_find_channel(dev, chans[i], false);
		if (!chn)
			goto out;
		iio_channel_enable(chn, mask);
	}

	stream = iio_buffer_open(buf, mask);
	if (iio_err(stream)) {
		fprintf(stderr, "unable to open buffer: %d\n", iio_err(stream));
		stream = NULL;
		goto out;
	}
	for (i = 0; i < NB_BLOCKS; i++) {
		blocks[i] = iio_buffer_stream_create_block(stream, BLOCK_SIZE);
		if (iio_err(blocks[i])) {
			blocks[i] = NULL;
			goto out;
		}
		if (iio_block_get_bytes_used(blocks[i]) != BLOCK_SIZE) {
			fprintf(stderr, "FAIL: a new block reports %zu bytes used\n",
					iio_block_get_bytes_used(blocks[i]));
			goto out;
		}
		if (iio_block_enqueue(blocks[i], 0, false))
			goto out;
	}
	if (iio_buffer_stream_start(stream))
		goto out;

	for (i = 0; i < NB_CYCLES; i++) {
		struct iio_block *block = blocks[i % NB_BLOCKS];
		size_t used, want, k;
		int err = iio_block_dequeue(block, false);

		if (err) {
			fprintf(stderr, "FAIL: cycle %u: dequeue returned %d\n", i, err);
			goto out;
		}
		used = iio_block_get_bytes_used(block);
		if (want_short)
			want = file_len - pos < BLOCK_SIZE ? file_len - pos : BLOCK_SIZE;
		else
			want = BLOCK_SIZE;
		if (used != want) {
			fprintf(stderr, "FAIL: cycle %u: %zu bytes used, expected %zu\n", i, used,
					want);
			goto out;
		}
		/* The valid bytes are the file's, in order (wrapping in full mode). */
		for (k = 0; k < used; k++) {
			if (((unsigned char *)iio_block_start(block))[k] != file_data[pos]) {
				fprintf(stderr, "FAIL: cycle %u: byte %zu differs from the file\n",
						i, k);
				goto out;
			}
			pos = (pos + 1) % file_len;
		}
		nshort += used < BLOCK_SIZE;

		if (iio_block_enqueue(block, 0, false)) {
			fprintf(stderr, "FAIL: cycle %u: re-enqueue failed\n", i);
			goto out;
		}
	}

	if (want_short && !nshort) {
		fprintf(stderr, "FAIL: no short block in %u cycles\n", NB_CYCLES);
		goto out;
	}
	printf("PASS: %s, %u blocks, %zu short\n", argv[1], NB_CYCLES, nshort);
	ret = 0;

out:
	for (i = 0; i < NB_BLOCKS; i++)
		if (blocks[i])
			iio_block_destroy(blocks[i]);
	if (stream)
		iio_buffer_close(stream);
	if (mask)
		iio_channels_mask_destroy(mask);
	iio_context_destroy(ctx);

	return ret;
}
