#pragma once

#include "frame.h"
#include "pixels.h"
#include "hash-table.h"

#include <stdint.h>
#include <stdbool.h>

#define PRECOMPRESSOR_TSL 64 /* Tile Side Length */

/* If there are many runs, we can assume them to be small, so their overhead is
 * 1 byte.
 *
 * Assuming a pixel size of 1 (palette), a tile composed only of runs of 2
 * would take the same space as a non-rle tile, so in that case, the max should
 * be TSL * TSL / 2.
 *
 * If the pixel size is 3, we have 4 bytes, so we have a 4/3 compression ratio
 * int the run-lengths of 2 case. This is less profitable, so the 1 byte case
 * is the max.
 */
#define PRECOMPRESSOR_MAX_RUNS (PRECOMPRESSOR_TSL * PRECOMPRESSOR_TSL / 2)

struct precompressor_worker;
struct pixman_region16;

struct precompressor_tile {
	struct hash_table palette;
	bool dirty;
	uint16_t runs[PRECOMPRESSOR_MAX_RUNS];
	uint16_t n_runs;
	uint8_t buffer[0]; // in destination format
};

struct precompressor {
	struct nvnc_pixel_format format; // target format
	uint16_t width;
	uint16_t height;
	uint32_t tile_size;
	uint8_t* tiles;
	int n_busy;
	const struct nvnc_composite_fb* frame;

	pthread_mutex_t mutex;
	pthread_cond_t cond;
};

static inline struct precompressor_tile* precompressor_tile(
		const struct precompressor* self, int index)
{
	return (struct precompressor_tile*)&self->tiles[self->tile_size * index];
}

struct precompressor_tile *precompressor_tile_by_coord(
		const struct precompressor* self, int col, int row);

void precompressor_init(struct precompressor* self,
		const struct nvnc_pixel_format* format);
void precompressor_deinit(struct precompressor* self);

void precompressor_run(struct precompressor* self,
		struct nvnc_composite_fb* frame,
		struct pixman_region16* damage);
