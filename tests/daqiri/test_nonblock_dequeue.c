/* SPDX-License-Identifier: MIT */
/*
 * libiio - Library for interfacing industrial I/O (IIO) devices
 *
 * Copyright (C) 2026 Analog Devices, Inc.
 *
 * Regression test (tfcollins/datax_sdk_sdr#26): over the binary iiod protocol,
 * iio_block_dequeue(block, true) must eventually return 0 for a block whose
 * data has arrived. It used to return -EBUSY until the block timeout once an
 * earlier call had found the command written but no response yet, because
 * iiod_io_wait_for_command_done() clears the write token and
 * iiod_io_command_is_done() read a NULL token as "not done".
 *
 * Runs against iiod-emu over ip: (see with_emu.sh); needs no DAQIRI.
 */

#include <errno.h>
#include <iio/iio.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define URI "ip:127.0.0.1"
#define DEV_NAME "cf-ad9361-lpc"
#define NB_BLOCKS 4
#define BLOCK_SIZE 4096
#define NB_CYCLES 24
#define POLL_US 100
/* Far below the 5 s context timeout, at which a stuck poll would finally be
 * released. */
#define POLL_MAX_MS 2000

static long elapsed_ms(const struct timespec *start)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return (now.tv_sec - start->tv_sec) * 1000 + (now.tv_nsec - start->tv_nsec) / 1000000;
}

int main(void)
{
	static const char *const chans[] = { "voltage0", "voltage1" };
	struct iio_block *blocks[NB_BLOCKS] = { 0 };
	struct iio_buffer_stream *stream = NULL;
	struct iio_channels_mask *mask = NULL;
	struct iio_context *ctx;
	const struct iio_device *dev;
	struct iio_channel *chn;
	struct iio_buffer *buf;
	unsigned int i, polls_busy = 0;
	int ret = 1, err;

	ctx = iio_create_context(NULL, URI);
	if (iio_err(ctx)) {
		fprintf(stderr, "unable to create context %s: %d\n", URI, iio_err(ctx));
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
		if (iio_block_enqueue(blocks[i], 0, false))
			goto out;
	}

	if (iio_buffer_stream_start(stream))
		goto out;

	for (i = 0; i < NB_CYCLES; i++) {
		struct iio_block *block = blocks[i % NB_BLOCKS];
		struct timespec start;

		clock_gettime(CLOCK_MONOTONIC, &start);

		do {
			err = iio_block_dequeue(block, true);
			if (err != -EBUSY)
				break;
			polls_busy++;
			usleep(POLL_US);
		} while (elapsed_ms(&start) < POLL_MAX_MS);

		if (err) {
			fprintf(stderr,
					"FAIL: cycle %u: non-blocking dequeue returned %d after %ld ms "
					"(%u -EBUSY polls)\n",
					i, err, elapsed_ms(&start), polls_busy);
			goto out;
		}

		if (iio_block_enqueue(block, 0, false)) {
			fprintf(stderr, "FAIL: cycle %u: re-enqueue failed\n", i);
			goto out;
		}
	}

	printf("PASS: %u non-blocking dequeue cycles (%u -EBUSY polls)\n", NB_CYCLES, polls_busy);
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
