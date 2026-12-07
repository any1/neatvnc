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

#include "pixels.h"
#include "pixel-conversion.h"

#include <stdlib.h>
#include <assert.h>
#include <string.h>

#define ALWAYS_INLINE inline __attribute__((always_inline))
#define NEVER_INLINE __attribute__((__noinline__))

#define CONCAT_(a, b) a ## b
#define CONCAT(a, b) CONCAT_(a, b)

struct nvnc_format_conversion_recipe {
	const struct nvnc_pixel_format* restrict src;
	const struct nvnc_pixel_format* restrict dst;
};

static ALWAYS_INLINE uint32_t convert_pixel(uint32_t px,
		const struct nvnc_format_conversion_recipe* recipe)
{
	const struct nvnc_pixel_format* s = recipe->src;
	const struct nvnc_pixel_format* d = recipe->dst;

	uint32_t r = ((px >> s->red_shift) & s->red_max)
		<< d->red_size >> s->red_size << d->red_shift;
	uint32_t g = ((px >> s->green_shift) & s->green_max)
		<< d->green_size >> s->green_size << d->green_shift;
	uint32_t b = ((px >> s->blue_shift) & s->blue_max)
		<< d->blue_size >> s->blue_size << d->blue_shift;
	return r | g | b;
}

static ALWAYS_INLINE void convert_pixels_dst4_src(uint32_t src_bpp,
		uint8_t* restrict dst, const uint8_t* restrict src, size_t len,
		const struct nvnc_format_conversion_recipe* recipe)
{
	while (len--) {
		uint32_t px = 0;
		memcpy(&px, src, src_bpp);
		src += src_bpp;

		uint32_t cpx = convert_pixel(px, recipe);

		*dst++ = (cpx >> 0) & 0xff;
		*dst++ = (cpx >> 8) & 0xff;
		*dst++ = (cpx >> 16) & 0xff;
		*dst++ = (cpx >> 24) & 0xff;
	}
}

static ALWAYS_INLINE void convert_pixels_dst4_src3(uint8_t* restrict dst,
		const uint8_t* restrict src, size_t len,
		const struct nvnc_format_conversion_recipe* recipe)
{
	while (len-- > 1) {
		uint32_t px = 0;
		memcpy(&px, src, 4);
		src += 3;

		uint32_t cpx = convert_pixel(px, recipe);

		*dst++ = (cpx >> 0) & 0xff;
		*dst++ = (cpx >> 8) & 0xff;
		*dst++ = (cpx >> 16) & 0xff;
		*dst++ = (cpx >> 24) & 0xff;
	}

	uint32_t px = 0;
	memcpy(&px, src, 3);

	uint32_t cpx = convert_pixel(px, recipe);

	*dst++ = (cpx >> 0) & 0xff;
	*dst++ = (cpx >> 8) & 0xff;
	*dst++ = (cpx >> 16) & 0xff;
	*dst++ = (cpx >> 24) & 0xff;
}

static NEVER_INLINE void convert_pixels_dst4(uint8_t* restrict dst,
		const uint8_t* restrict src, size_t len,
		const struct nvnc_format_conversion_recipe* recipe)
{
	switch (recipe->src->bytes_per_pixel) {
	case 4: convert_pixels_dst4_src(4, dst, src, len, recipe); break;
	case 3: convert_pixels_dst4_src3(dst, src, len, recipe); break;
	case 2: convert_pixels_dst4_src(2, dst, src, len, recipe); break;
	case 1: convert_pixels_dst4_src(1, dst, src, len, recipe); break;
	default: abort();
	}
}

static ALWAYS_INLINE void convert_pixels_dst3_src(uint32_t src_bpp,
		uint8_t* restrict dst, const uint8_t* restrict src, size_t len,
		const struct nvnc_format_conversion_recipe* recipe)
{
	while (len--) {
		uint32_t px = 0;
		memcpy(&px, src, src_bpp);
		src += src_bpp;

		uint32_t cpx = convert_pixel(px, recipe);

		*dst++ = cpx & 0xff;
		*dst++ = (cpx >> 8) & 0xff;
		*dst++ = (cpx >> 16) & 0xff;
	}
}

static ALWAYS_INLINE void convert_pixels_dst3_src3(uint8_t* restrict dst,
		const uint8_t* restrict src, size_t len,
		const struct nvnc_format_conversion_recipe* recipe)
{
	while (len-- > 1) {
		uint32_t px = 0;
		memcpy(&px, src, 4);
		src += 3;

		uint32_t cpx = convert_pixel(px, recipe);

		*dst++ = (cpx >> 0) & 0xff;
		*dst++ = (cpx >> 8) & 0xff;
		*dst++ = (cpx >> 16) & 0xff;
	}

	uint32_t px = 0;
	memcpy(&px, src, 3);

	uint32_t cpx = convert_pixel(px, recipe);

	*dst++ = (cpx >> 0) & 0xff;
	*dst++ = (cpx >> 8) & 0xff;
	*dst++ = (cpx >> 16) & 0xff;
}

static NEVER_INLINE void convert_pixels_dst3(uint8_t* restrict dst,
		const uint8_t* restrict src, size_t len,
		const struct nvnc_format_conversion_recipe* recipe)
{
	switch (recipe->src->bytes_per_pixel) {
	case 4: convert_pixels_dst3_src(4, dst, src, len, recipe); break;
	case 3: convert_pixels_dst3_src3(dst, src, len, recipe); break;
	case 2: convert_pixels_dst3_src(2, dst, src, len, recipe); break;
	case 1: convert_pixels_dst3_src(1, dst, src, len, recipe); break;
	default: abort();
	}
}

static ALWAYS_INLINE void convert_pixels_dst2_src(uint32_t src_bpp,
		uint8_t* restrict dst, const uint8_t* restrict src, size_t len,
		const struct nvnc_format_conversion_recipe* recipe)
{
	while (len--) {
		uint32_t px = 0;
		memcpy(&px, src, src_bpp);
		src += src_bpp;

		uint32_t cpx = convert_pixel(px, recipe);

		*dst++ = cpx & 0xff;
		*dst++ = (cpx >> 8) & 0xff;
	}
}

static ALWAYS_INLINE void convert_pixels_dst2_src3(uint8_t* restrict dst,
		const uint8_t* restrict src, size_t len,
		const struct nvnc_format_conversion_recipe* recipe)
{
	while (len-- > 1) {
		uint32_t px = 0;
		memcpy(&px, src, 4);
		src += 3;

		uint32_t cpx = convert_pixel(px, recipe);

		*dst++ = (cpx >> 0) & 0xff;
		*dst++ = (cpx >> 8) & 0xff;
	}

	uint32_t px = 0;
	memcpy(&px, src, 3);

	uint32_t cpx = convert_pixel(px, recipe);

	*dst++ = (cpx >> 0) & 0xff;
	*dst++ = (cpx >> 8) & 0xff;
}

static NEVER_INLINE void convert_pixels_dst2(uint8_t* restrict dst,
		const uint8_t* restrict src, size_t len,
		const struct nvnc_format_conversion_recipe* recipe)
{
	switch (recipe->src->bytes_per_pixel) {
	case 4: convert_pixels_dst2_src(4, dst, src, len, recipe); break;
	case 3: convert_pixels_dst2_src3(dst, src, len, recipe); break;
	case 2: convert_pixels_dst2_src(2, dst, src, len, recipe); break;
	case 1: convert_pixels_dst2_src(1, dst, src, len, recipe); break;
	default: abort();
	}
}

static ALWAYS_INLINE void convert_pixels_dst1_src(uint32_t src_bpp,
		uint8_t* restrict dst, const uint8_t* restrict src, size_t len,
		const struct nvnc_format_conversion_recipe* recipe)
{
	while (len--) {
		uint32_t px = 0;
		memcpy(&px, src, src_bpp);
		src += src_bpp;

		*dst++ = convert_pixel(px, recipe) & 0xff;
	}
}

static ALWAYS_INLINE void convert_pixels_dst1_src3(uint8_t* restrict dst,
		const uint8_t* restrict src, size_t len,
		const struct nvnc_format_conversion_recipe* recipe)
{
	while (len-- > 1) {
		uint32_t px = 0;
		memcpy(&px, src, 4);
		src += 3;

		*dst++ = convert_pixel(px, recipe) & 0xff;
	}

	uint32_t px = 0;
	memcpy(&px, src, 3);

	*dst++ = convert_pixel(px, recipe) & 0xff;
}

static NEVER_INLINE void convert_pixels_dst1(uint8_t* restrict dst,
		const uint8_t* restrict src, size_t len,
		const struct nvnc_format_conversion_recipe* recipe)
{
	switch (recipe->src->bytes_per_pixel) {
	case 4: convert_pixels_dst1_src(4, dst, src, len, recipe); break;
	case 3: convert_pixels_dst1_src3(dst, src, len, recipe); break;
	case 2: convert_pixels_dst1_src(2, dst, src, len, recipe); break;
	case 1: convert_pixels_dst1_src(1, dst, src, len, recipe); break;
	default: abort();
	}
}

void CONCAT(nvnc_convert_pixels_, SIMD_VARIANT)(uint8_t* restrict dst,
		const struct nvnc_pixel_format* dst_fmt,
		const uint8_t* restrict src,
		const struct nvnc_pixel_format* src_fmt, size_t len)
{
	assert(src_fmt->bytes_per_pixel <= 4);
	assert(dst_fmt->bytes_per_pixel >= 1 && dst_fmt->bytes_per_pixel <= 4);

	struct nvnc_format_conversion_recipe recipe = {
		.src = src_fmt,
		.dst = dst_fmt,
	};

	switch (recipe.dst->bytes_per_pixel) {
	case 4: convert_pixels_dst4(dst, src, len, &recipe); break;
	case 3: convert_pixels_dst3(dst, src, len, &recipe); break;
	case 2: convert_pixels_dst2(dst, src, len, &recipe); break;
	case 1: convert_pixels_dst1(dst, src, len, &recipe); break;
	default: abort();
	}
}
