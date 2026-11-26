/*
 * Copyright (c) 2019 - 2026 Andri Yngvason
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

#include "rfb-proto.h"
#include "vec.h"
#include "neatvnc.h"
#include "pixels.h"
#include "frame.h"
#include "enc/util.h"
#include "enc/precompressor.h"
#include "enc/encoder.h"
#include "parallel-deflate.h"

#include <stdint.h>
#include <unistd.h>
#include <stdlib.h>
#include <stdbool.h>
#include <assert.h>
#include <pixman.h>
#include <aml.h>
#include <zlib.h>

#include <stdio.h>

#define TSL 64

static_assert(TSL == PRECOMPRESSOR_TSL,
		"precompressor tile size must match zrle tile size");

#define UDIV_UP(a, b) (((a) + (b) - 1) / (b))
#define ALIGN_UP(n, a) (UDIV_UP(n, a) * a)

struct encoder* zrle_encoder_new(void);

struct zrle_encoder {
	struct encoder encoder;
	struct precompressor precompressor;

	struct nvnc_pixel_format output_format;

	struct nvnc_composite_fb current_fb;
	struct pixman_region16 current_damage;

	struct encoded_frame* current_result;
	int n_rects;

	struct parallel_deflate* zs;

	struct aml_work* work;
};

struct encoder_impl encoder_impl_zrle;

static inline struct zrle_encoder* zrle_encoder(struct encoder* encoder)
{
	assert(encoder->impl == &encoder_impl_zrle);
	return (struct zrle_encoder*)encoder;
}

static void zrle_encode_unichrome_tile(struct zrle_encoder* self,
		struct vec* dst, struct precompressor_tile* tile)
{
	int bpp = self->precompressor.format.bytes_per_pixel;
	vec_fast_append_8(dst, 1);
	vec_append(dst, &tile->palette.values[0], bpp);
}

static void encode_run_length(struct vec* dst, int run_length)
{
	while (run_length > 255) {
		vec_fast_append_8(dst, 255);
		run_length -= 255;
	}

	vec_fast_append_8(dst, run_length - 1);
}

static void zrle_encode_rle_palette_tile(struct zrle_encoder* self,
		struct precompressor_tile* tile, struct vec* dst)
{
	int bpp = self->precompressor.format.bytes_per_pixel;

	vec_fast_append_8(dst, 128 | tile->palette.size);

	for (uint32_t i = 0; i < tile->palette.size; ++i)
		vec_append(dst, &tile->palette.values[i], bpp);

	int start = 0;
	for (int i = 0; i < tile->n_runs; ++i) {
		int end = tile->runs[i];
		uint32_t colour = 0;
		memcpy(&colour, tile->buffer + start * bpp, bpp);
		int index = hash_table_find(&tile->palette, colour);
		int run_length = end - start;
		if (run_length == 1) {
			vec_fast_append_8(dst, index);
		} else {
			vec_fast_append_8(dst, index | 128);
			encode_run_length(dst, run_length);
		}
		start = end;
	}
}

static void zrle_set_bits(uint8_t* dst, int packing, int index, uint8_t value)
{
	index *= packing;
	dst[index >> 3] |= value << (8 - packing - (index & 7));
}

static void zrle_encode_bit_packed_palette_tile(struct zrle_encoder* self,
		struct precompressor_tile* tile, int width, int height,
		struct vec* dst)
{
	int bpp = self->precompressor.format.bytes_per_pixel;
	int palette_size = tile->palette.size;

	vec_fast_append_8(dst, palette_size);

	for (int i = 0; i < palette_size; ++i)
		vec_append(dst, &tile->palette.values[i], bpp);

	int packing;
	if (palette_size == 2)
		packing = 1;
	else if (palette_size == 3 || palette_size == 4)
		packing = 2;
	else
		packing = 4;

	int row_size = UDIV_UP(width, 8 / packing);

	for (int y = 0; y < height; ++y) {
		uint8_t* row = ((uint8_t*)dst->data) + dst->len;
		vec_append_zero(dst, row_size);

		for (int x = 0; x < width; ++x) {
			uint32_t colour = 0;
			memcpy(&colour, tile->buffer + (y * width + x) * bpp, bpp);
			int index = hash_table_find(&tile->palette, colour);
			zrle_set_bits(row, packing, x, index);
		}
	}
}

static void zrle_encode_rle_tile(struct zrle_encoder* self,
		struct precompressor_tile* tile, struct vec* dst)
		
{
	int bpp = self->precompressor.format.bytes_per_pixel;

	vec_fast_append_8(dst, 128);

	int start = 0;
	for (int i = 0; i < tile->n_runs; ++i) {
		int end = tile->runs[i];
		uint8_t* colour = tile->buffer + (start * bpp);
		vec_append(dst, colour, bpp);
		encode_run_length(dst, end - start);
		start = end;
	}
}

static bool zrle_encode_packed_tile(struct zrle_encoder* self,
		struct vec* dst, struct precompressor_tile* tile, int width,
		int height)
{
	int palette_size = tile->palette.size;
	bool rle_ok = tile->n_runs < PRECOMPRESSOR_MAX_RUNS;

	// TODO: Calculate rle profit limit based on bpp and tile size

	if (palette_size == 1) {
		zrle_encode_unichrome_tile(self, dst, tile);
		return true;
	}

	if (palette_size <= 16) {
		zrle_encode_bit_packed_palette_tile(self, tile, width, height, dst);
		return true;
	}

	if (rle_ok && palette_size <= 127) {
		zrle_encode_rle_palette_tile(self, tile, dst);
		return true;
	}

	if (rle_ok) {
		zrle_encode_rle_tile(self, tile, dst);
		return true;
	}

	return false;
}

static void zrle_encode_tile(struct zrle_encoder* self, struct vec* dst,
		int x, int y, int width, int height)
{
	vec_clear(dst);

	int length = width * height;
	int col = UDIV_UP(x, TSL);
	int row = UDIV_UP(y, TSL);

	struct precompressor_tile* tile =
		precompressor_tile_by_coord(&self->precompressor, col, row);

	int len_before = dst->len;

	int bpp = self->precompressor.format.bytes_per_pixel;
	bool packing_ok = zrle_encode_packed_tile(self, dst, tile, width, height);
	if (packing_ok && dst->len - len_before <= (size_t)1 + bpp * length)
		return;

	// If a packed tile is bigger, we don't want to use it.
	dst->len = len_before;

	vec_fast_append_8(dst, 0);
	vec_append(dst, tile->buffer, bpp * length);
}

static int zrle_encode_box(struct zrle_encoder* self, struct vec* out,
		int x, int y, int width, int height)
{
	int r = -1;
	struct vec in;

	int bpp = self->precompressor.format.bytes_per_pixel;

	if (vec_init(&in, 1 + bpp * width * height + 16 * 4) < 0)
		goto failure;

	r = nvnc__encode_rect_head(out, RFB_ENCODING_ZRLE, x, y, width, height);
	if (r < 0)
		goto failure;

	/* Reserve space for size */
	size_t size_index = out->len;
	vec_append_zero(out, 4);

	int n_columns = UDIV_UP(width, TSL);
	int n_rows = UDIV_UP(height, TSL);
	int n_tiles = n_columns * n_rows;

	for (int i = 0; i < n_tiles; ++i) {
		int tile_x = (i % UDIV_UP(width, TSL)) * TSL;
		int tile_y = (i / UDIV_UP(width, TSL)) * TSL;

		int tile_width = width - tile_x >= TSL ? TSL : width - tile_x;
		int tile_height = height - tile_y >= TSL ? TSL : height - tile_y;

		zrle_encode_tile(self, &in, x + tile_x, y + tile_y,
				tile_width, tile_height);

		parallel_deflate_feed(self->zs, out, in.data, in.len);
	}

	parallel_deflate_sync(self->zs, out);

	uint32_t out_size = htonl(out->len - size_index - 4);
	memcpy(((uint8_t*)out->data) + size_index, &out_size, sizeof(out_size));

failure:
	vec_destroy(&in);
	return r;
#undef CHUNK
}

static int zrle_encode_frame(struct zrle_encoder* self, struct vec* dst,
		struct pixman_region16* region)
{
	int rc = -1;

	int n_rects = 0;
	struct pixman_box16* box = pixman_region_rectangles(region, &n_rects);

	for (int i = 0; i < n_rects; ++i) {
		int x = box[i].x1;
		int y = box[i].y1;
		int box_width = box[i].x2 - x;
		int box_height = box[i].y2 - y;

		rc = zrle_encode_box(self, dst, x, y, box_width, box_height);
		if (rc < 0)
			return -1;
	}

	self->n_rects += n_rects;
	return 0;
}

static int zrle_encoder_alloc_output_buffer(struct zrle_encoder* self,
		struct vec* dst)
{
	int n_rects = pixman_region_n_rects(&self->current_damage);
	size_t bpp = self->output_format.bytes_per_pixel;
	size_t buffer_size = nvnc__calculate_region_area(&self->current_damage)
		* bpp + n_rects * sizeof(struct rfb_server_fb_rect);
	return vec_init(dst, buffer_size);
}

static void fit_damage_to_grid(struct pixman_region16* dst,
		struct pixman_region16* src)
{
	int n_rects = 0;
	struct pixman_box16* rects = pixman_region_rectangles(src, &n_rects);

	for (int i = 0; i < n_rects; ++i) {
		int x1 = (rects[i].x1 / TSL) * TSL;
		int y1 = (rects[i].y1 / TSL) * TSL;
		int x2 = ALIGN_UP(rects[i].x2, TSL);
		int y2 = ALIGN_UP(rects[i].y2, TSL);

		pixman_region_union_rect(dst, dst, x1, y1, x2 - x1, y2 - y1);
	}
}

static void zrle_encoder_do_work(struct aml_work* work)
{
	struct zrle_encoder* self = aml_get_userdata(work);
	int rc;

	struct nvnc_composite_fb* cfb = &self->current_fb;
	assert(cfb->n_fbs != 0);

	struct nvnc_pixel_format cpixel_format;
	nvnc_pixel_format_to_cpixel(&cpixel_format, &self->output_format);

	struct vec dst;
	nvnc_assert(zrle_encoder_alloc_output_buffer(self, &dst) >= 0, "OOM");

	if (memcmp(&self->precompressor.format, &cpixel_format,
				sizeof(cpixel_format)) != 0) {
		precompressor_deinit(&self->precompressor);
		precompressor_init(&self->precompressor, &cpixel_format);
	}

	precompressor_run(&self->precompressor, cfb, &self->current_damage);

	int width = nvnc_composite_fb_width(cfb);
	int height = nvnc_composite_fb_height(cfb);

	self->n_rects = 0;

	rc = zrle_encode_frame(self, &dst, &self->current_damage);
	nvnc_assert(rc == 0, "Failed to encode frame");

	uint64_t pts = nvnc_composite_fb_pts(cfb);

	self->current_result = nvnc__encoded_frame_new(dst.data, dst.len,
			self->n_rects, width, height, pts);
	assert(self->current_result);
}

static void zrle_encoder_on_done(struct aml_work* work)
{
	struct zrle_encoder* self = aml_get_userdata(work);

	assert(self->current_result);

	struct nvnc_frame_metadata* metadata = self->current_fb.metadata;
	if (metadata)
		nvnc_frame_metadata_ref(metadata);

	nvnc_composite_fb_unref(&self->current_fb);
	memset(&self->current_fb, 0, sizeof(self->current_fb));

	pixman_region_clear(&self->current_damage);

	struct encoded_frame* result = self->current_result;
	self->current_result = NULL;

	aml_unref(self->work);
	self->work = NULL;

	result->metadata = metadata;

	encoder_finish_frame(&self->encoder, result);

	nvnc_frame_metadata_unref(metadata);
	encoded_frame_unref(result);
	encoder_unref(&self->encoder);
}

struct encoder* zrle_encoder_new(void)
{
	struct zrle_encoder* self = calloc(1, sizeof(*self));
	if (!self)
		return NULL;

	encoder_init(&self->encoder, &encoder_impl_zrle);

	int level = 1;
	int window_bits = -15;
	int mem_level = 9;
	int strategy = Z_DEFAULT_STRATEGY;

	self->zs = parallel_deflate_new(level, window_bits, mem_level,
			strategy);
	if (!self->zs)
		goto deflate_failure;

	pixman_region_init(&self->current_damage);

	aml_require_workers(aml_get_default(), 2);

	return (struct encoder*)self;

deflate_failure:
	free(self);
	return NULL;
}

static void zrle_encoder_destroy(struct encoder* encoder)
{
	struct zrle_encoder* self = zrle_encoder(encoder);
	pixman_region_fini(&self->current_damage);
	parallel_deflate_destroy(self->zs);
	if (self->work)
		aml_unref(self->work);
	if (self->current_result)
		encoded_frame_unref(self->current_result);
	precompressor_deinit(&self->precompressor);
	free(self);
}

static void zrle_encoder_set_output_format(struct encoder* encoder,
		const struct nvnc_pixel_format* pixfmt)
{
	struct zrle_encoder* self = zrle_encoder(encoder);
	memcpy(&self->output_format, pixfmt, sizeof(self->output_format));
}

static int zrle_encoder_encode(struct encoder* encoder,
		struct nvnc_composite_fb* fb, struct pixman_region16* damage)
{
	struct zrle_encoder* self = zrle_encoder(encoder);

	assert(self->current_fb.n_fbs == 0);

	self->work = aml_work_new(zrle_encoder_do_work, zrle_encoder_on_done,
			self, NULL);
	if (!self->work)
		return -1;

	nvnc_composite_fb_copy(&self->current_fb, fb);

	fit_damage_to_grid(&self->current_damage, damage);

	// grid fitted damage must not extend beyond the frame
	int width = nvnc_composite_fb_width(fb);
	int height = nvnc_composite_fb_height(fb);
	pixman_region_intersect_rect(&self->current_damage,
			&self->current_damage, 0, 0, width, height);

	encoder_ref(&self->encoder);

	int rc = aml_start(aml_get_default(), self->work);
	nvnc_assert(rc == 0, "Failed to start encoding job");

	return rc;
}

struct encoder_impl encoder_impl_zrle = {
	.destroy = zrle_encoder_destroy,
	.set_output_format = zrle_encoder_set_output_format,
	.encode = zrle_encoder_encode,
};
