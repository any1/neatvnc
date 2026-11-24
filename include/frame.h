/*
 * Copyright (c) 2019 - 2025 Andri Yngvason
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

#pragma once

#include <unistd.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <pixman.h>

#include "neatvnc.h"
#include "buffer.h"

#define NVNC_FB_COMPOSITE_MAX 64

struct nvnc_frame_pool;
struct nvnc_desktop_layout;
struct nvnc_pixel_format;

struct nvnc_frame_metadata {
	int ref;
	struct nvnc_desktop_layout* desktop_layout;
};

struct nvnc_frame {
	void* userdata;
	nvnc_cleanup_fn cleanup_fn;
	int ref;
	uint16_t x_off;
	uint16_t y_off;
	uint16_t width;
	uint16_t height;
	uint16_t logical_width;
	uint16_t logical_height;
	uint32_t fourcc_format;
	int32_t stride;
	enum nvnc_transform transform;
	uint64_t pts; // in micro seconds
	struct pixman_region16 damage;

	struct nvnc_buffer* buffer;
};

struct nvnc_composite_fb {
	struct nvnc_frame* fbs[NVNC_FB_COMPOSITE_MAX];
	int n_fbs;
	struct nvnc_frame_metadata* metadata;
};

struct nvnc_frame_copy_options {
	struct { uint16_t x, y, width, height; } crop;
	struct {
		uint8_t* buffer;
		int32_t stride;
		const struct nvnc_pixel_format* format;
	};
};

struct nvnc_frame_metadata* nvnc_frame_metadata_new(void);
void nvnc_frame_metadata_ref(struct nvnc_frame_metadata*);
void nvnc_frame_metadata_unref(struct nvnc_frame_metadata*);

void nvnc_frame_get_effective_logical_size(const struct nvnc_frame* self,
		uint16_t* width, uint16_t* height);

int nvnc_frame_map(struct nvnc_frame* fb);
void nvnc_frame_unmap(struct nvnc_frame* fb);

void nvnc_frame_copy_region(const struct nvnc_frame* frame,
		const struct nvnc_frame_copy_options* options);

void nvnc_composite_fb_init(struct nvnc_composite_fb* self,
		struct nvnc_frame* fbs[]);
void nvnc_composite_fb_ref(struct nvnc_composite_fb* self);
void nvnc_composite_fb_unref(struct nvnc_composite_fb* self);
int nvnc_composite_fb_map(struct nvnc_composite_fb* self);
void nvnc_composite_fb_copy(struct nvnc_composite_fb* dst,
		const struct nvnc_composite_fb* src);

uint16_t nvnc_composite_fb_width(const struct nvnc_composite_fb* self);
uint16_t nvnc_composite_fb_height(const struct nvnc_composite_fb* self);
uint64_t nvnc_composite_fb_pts(const struct nvnc_composite_fb* self);

void nvnc_composite_fb_validate(const struct nvnc_composite_fb* self);

void nvnc_composite_fb_copy_region(const struct nvnc_composite_fb* self,
		const struct nvnc_frame_copy_options* options);
