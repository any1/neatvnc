/*
 * Copyright (c) 2019 - 2024 Andri Yngvason
 *
 * Permission to use, copy, modify, and/or distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES WITH
 * REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY
 * AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY SPECIAL, DIRECT,
 * INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM
 * LOSS OF USE, DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE
 * OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR
 * PERFORMANCE OF THIS SOFTWARE.
 */

#include "enc/encoder.h"
#include "enc/precompressor.h"
#include "frame.h"
#include "rfb-proto.h"
#include "neatvnc.h"
#include "pixels.h"

#include <aml.h>
#include <stdio.h>
#include <stdlib.h>
#include <getopt.h>
#include <string.h>
#include <libdrm/drm_fourcc.h>
#include <pixman.h>
#include <time.h>
#include <inttypes.h>
#include <math.h>
#include <stdbool.h>

struct value_count {
	uint32_t value;
	uint32_t count;
};

struct pair_count {
	uint64_t pair;
	uint32_t count;
};

struct stopwatch {
	uint64_t cpu;
	uint64_t real;
};

static struct encoded_frame* encoded_frame;

static uint64_t gettime_us(clockid_t clock)
{
	struct timespec ts = { 0 };
	clock_gettime(clock, &ts);
	return ts.tv_sec * 1000000ULL + ts.tv_nsec / 1000ULL;
}

static void stopwatch_start(struct stopwatch* self)
{
	self->real = gettime_us(CLOCK_MONOTONIC);
	self->cpu = gettime_us(CLOCK_PROCESS_CPUTIME_ID);
}

static void stopwatch_stop(const struct stopwatch* self, const char* report)
{
	uint64_t real_stop = gettime_us(CLOCK_MONOTONIC);
	uint64_t cpu_stop = gettime_us(CLOCK_PROCESS_CPUTIME_ID);
	uint64_t dt_real = real_stop - self->real;
	uint64_t dt_cpu = cpu_stop - self->cpu;
	double cpu_util = (double)dt_cpu / dt_real;
	printf("\t%s took %"PRIu64" µs with %.0f%% CPU utilisation\n", report,
			dt_real, round(cpu_util * 100.0));
}

#pragma GCC push_options
#pragma GCC optimize ("-O0")
static void memcpy_unoptimized(void* dst, const void* src, size_t len)
{
	memcpy(dst, src, len);
}
#pragma GCC pop_options

static int compare_u32(const void* pa, const void* pb) {
	uint32_t a = *(const uint32_t*)pa;
	uint32_t b = *(const uint32_t*)pb;
	return a < b ? -1 : a > b;
}

static int compare_u64(const void* pa, const void* pb) {
	uint64_t a = *(const uint64_t*)pa;
	uint64_t b = *(const uint64_t*)pb;
	return a < b ? -1 : a > b;
}

static double calc_first_order_entropy(const uint32_t* data, size_t length,
		int* n_unique_colours)
{
	if (length == 0)
		return 0.0;

	uint32_t* data_copy = malloc(length * sizeof(data_copy[0]));
	assert(data_copy);
	memcpy(data_copy, data, length * sizeof(data_copy[0]));
	qsort(data_copy, length, sizeof(data_copy[0]), compare_u32);

	struct value_count* value_counts = malloc(length * sizeof(value_counts[0]));
	assert(value_counts);

	value_counts[0].value = data_copy[0];
	value_counts[0].count = 1;
	size_t value_count_length = 1;

	for (size_t i = 1; i < length; i++) {
		if (value_counts[value_count_length - 1].value == data_copy[i]) {
			value_counts[value_count_length - 1].count++;
		} else {
			value_counts[value_count_length].value = data_copy[i];
			value_counts[value_count_length].count = 1;
			value_count_length++;
		}
	}

	double entropy = 0.0;
	for (size_t i = 0; i < value_count_length; i++) {
		double p = (double)value_counts[i].count / length;
		entropy -= p * log2(p);
	}

	free(value_counts);
	free(data_copy);

	if (n_unique_colours)
		*n_unique_colours = value_count_length;

	return entropy;
}

static double calc_second_order_entropy(const uint32_t* data, size_t length)
{
	if (length < 2)
		return 0.0;

	size_t n_pairs = length - 1;

	uint64_t* pairs = malloc(n_pairs * sizeof(pairs[0]));
	assert(pairs);

	for (size_t i = 0; i < n_pairs; i++)
		pairs[i] = ((uint64_t)data[i] << 32) | data[i + 1];

	qsort(pairs, length - 1, sizeof(pairs[0]), compare_u64);

	struct pair_count* pair_counts = malloc(n_pairs * sizeof(pair_counts[0]));
	assert(pair_counts);

	pair_counts[0].pair = pairs[0];
	pair_counts[0].count = 1;
	size_t pair_count_length = 1;

	for (size_t i = 1; i < n_pairs; i++) {
		if (pair_counts[pair_count_length - 1].pair == pairs[i]) {
			pair_counts[pair_count_length - 1].count++;
		} else {
			pair_counts[pair_count_length].pair = pairs[i];
			pair_counts[pair_count_length].count = 1;
			pair_count_length++;
		}
	}

	double entropy = 0.0;
	for (size_t i = 0; i < pair_count_length; i++) {
		double p = (double)pair_counts[i].count / (length - 1);
		entropy -= p * log2(p);
	}

	free(pairs);
	free(pair_counts);

	return entropy;
}

struct nvnc_frame* read_png_file(const char *filename);

static void on_encoding_done(struct encoder* enc, struct encoded_frame* frame)
{
	encoded_frame = frame;
	encoded_frame_ref(frame);
	aml_exit(aml_get_default());
}

static int bench_encoder(enum rfb_encodings encoding, int quality,
		uint64_t duration_us, struct nvnc_frame* fb)
{
	int rc = -1;

	struct stopwatch stopwatch;

	int width = nvnc_frame_get_width(fb);
	int height = nvnc_frame_get_height(fb);
	int stride = nvnc_frame_get_stride(fb);

	struct nvnc_pixel_format pixfmt;
	nvnc_pixel_format_from_fourcc(&pixfmt, DRM_FORMAT_ARGB8888);

	struct pixman_region16 region;
	pixman_region_init(&region);

	pixman_region_union_rect(&region, &region, 0, 0, width, height);

	struct encoder* enc = encoder_new(encoding, width, height);
	assert(enc);

	encoder_set_quality(enc, quality);

	enc->on_done = on_encoding_done;

	encoder_set_output_format(enc, &pixfmt);

	struct nvnc_composite_fb cfb;
	struct nvnc_frame *fbs[] = { fb, NULL };
	nvnc_composite_fb_init(&cfb, fbs);

	stopwatch_start(&stopwatch);

	uint64_t deadline = gettime_us(CLOCK_MONOTONIC) + duration_us;
	int n_runs = 0;

	for (;;) {
		rc = encoder_encode(enc, &cfb, &region);

		aml_run(aml_get_default());

		assert(encoded_frame);
		n_runs++;

		if (gettime_us(CLOCK_MONOTONIC) >= deadline)
			break;

		encoded_frame_unref(encoded_frame);
	}

	stopwatch_stop(&stopwatch, "Encoding");
	printf("\tNumber of runs: %d\n", n_runs);

	double orig_size = stride * height * 4;
	double compressed_size = encoded_frame->buf.size;

	double reduction = (orig_size - compressed_size) / orig_size;
	printf("\tSize reduction: %.1f%%\n", reduction * 100.0);

	encoder_unref(enc);
	encoded_frame_unref(encoded_frame);
	pixman_region_fini(&region);

	return rc < 0 ? -1 : 0;
}

static void bench_precompressor(uint32_t format, uint64_t duration_us,
		struct nvnc_frame* fb)
{
	struct stopwatch stopwatch;
	struct aml* aml = aml_get_default();

	int width = nvnc_frame_get_width(fb);
	int height = nvnc_frame_get_height(fb);

	pixman_region_union_rect(&fb->damage, &fb->damage, 0, 0, width,
			height);

	struct nvnc_composite_fb frame;
	struct nvnc_frame* frames[] = { fb, NULL };
	nvnc_composite_fb_init(&frame, frames);

	struct nvnc_pixel_format pixfmt;
	nvnc_pixel_format_from_fourcc(&pixfmt, format);

	struct precompressor precompressor;
	precompressor_init(&precompressor, &pixfmt);

	stopwatch_start(&stopwatch);

	uint64_t deadline = gettime_us(CLOCK_MONOTONIC) + duration_us;
	int n_runs = 0;

	for (;;) {
		precompressor_run(&precompressor, &frame, &frame.fbs[0]->damage);
		n_runs++;

		aml_poll(aml, 0);
		aml_dispatch(aml);

		if (gettime_us(CLOCK_MONOTONIC) >= deadline)
			break;
	}

	stopwatch_stop(&stopwatch, "Precompression");
	printf("\tNumber of runs: %d\n", n_runs);

	precompressor_deinit(&precompressor);
}

static void print_entropy_stats(const uint32_t* pixels, size_t n_pixels)
{
	int n_unique_colours;
	double entropy = calc_first_order_entropy(pixels, n_pixels,
			&n_unique_colours);
	double entropy_reduction = 1.0 - entropy / 32.0;
	printf("\tTheoretical first order entropy coding reduction: %.1f%%. (%.1f bits / 32)\n",
			entropy_reduction * 100.0, entropy);

	double second_entropy = calc_second_order_entropy(pixels, n_pixels);
	// A symbol pair is 64 bits long
	double second_reduction = 1.0 - second_entropy / 64.0;
	printf("\tTheoretical second order entropy coding reduction: %.1f%%. (%.1f bits / 64)\n",
			second_reduction * 100.0, second_entropy);

	printf("\tNumber of unique colours: %d\n", n_unique_colours);
}

static int run_benchmark(bool precompress, enum rfb_encodings encoding,
		int quality, uint64_t duration_us, const char *image)
{
	int rc = 0;

	struct nvnc_frame* fb = read_png_file(image);
	if (!fb)
		return -1;

	printf("%s:\n", image);

	struct stopwatch stopwatch;

	void *addr = nvnc_frame_get_addr(fb);
	int height = nvnc_frame_get_height(fb);
	int stride = nvnc_frame_get_stride(fb);

	void* dummy = malloc(stride * height * 4);
	if (!dummy) {
		rc = -1;
		goto failure;
	}

	stopwatch_start(&stopwatch);

	memcpy_unoptimized(dummy, addr, stride * height * 4);

	stopwatch_stop(&stopwatch, "memcpy baseline");

	free(dummy);

	if (precompress)
		bench_precompressor(DRM_FORMAT_RGB888, duration_us, fb);
	else
		rc = bench_encoder(encoding, quality, duration_us, fb);

	print_entropy_stats(addr, stride * height);

	printf("\n");

failure:
	nvnc_frame_unref(fb);
	return rc;
}

static int encoding_from_name(const char* name)
{
	if (strcmp(name, "raw") == 0)
		return RFB_ENCODING_RAW;
	if (strcmp(name, "tight") == 0)
		return RFB_ENCODING_TIGHT;
	if (strcmp(name, "zrle") == 0)
		return RFB_ENCODING_ZRLE;
	return -1;
}

static int usage(const char* self)
{
	fprintf(stderr, "Usage: %s [-q|--quality <0-10>] [-d|--duration <seconds>] <raw|tight|zrle|precompressor> [image]\n",
			self);
	return 1;
}

int main(int argc, char *argv[])
{
	int rc = 0;

	static const struct option long_options[] = {
		{ "quality", required_argument, NULL, 'q' },
		{ "duration", required_argument, NULL, 'd' },
		{ NULL, 0, NULL, 0 },
	};

	int quality = 10;
	uint64_t duration_us = 0;

	int opt;
	while ((opt = getopt_long(argc, argv, "q:d:", long_options, NULL)) != -1) {
		switch (opt) {
		case 'q':
			quality = atoi(optarg);
			break;
		case 'd':
			duration_us = atof(optarg) * 1000000;
			break;
		default:
			return usage(argv[0]);
		}
	}

	if (optind >= argc)
		return usage(argv[0]);

	bool precompress = strcmp(argv[optind], "precompressor") == 0;

	int encoding = encoding_from_name(argv[optind]);
	if (!precompress && encoding < 0) {
		fprintf(stderr, "Unknown encoder: %s\n", argv[optind]);
		return usage(argv[0]);
	}

	char *image = argv[optind + 1];

	struct aml* aml = aml_new();
	aml_set_default(aml);

	aml_require_workers(aml, -1);

	if (image) {
		rc = run_benchmark(precompress, encoding, quality, duration_us,
				image) < 0 ? 1 : 0;
	} else {
		rc |= run_benchmark(precompress, encoding, quality,
				duration_us, "test-images/tv-test-card.png")
				< 0 ? 1 : 0;
		rc |= run_benchmark(precompress, encoding, quality,
				duration_us, "test-images/mandrill.png")
				< 0 ? 1 : 0;
	}

	aml_unref(aml);

	return rc;
}
