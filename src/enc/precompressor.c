#include "enc/precompressor.h"
#include "pixels.h"

#include <assert.h>
#include <string.h>
#include <aml.h>
#include <sys/param.h>

#define UDIV_UP(a, b) (((a) + (b) - 1) / (b))
#define ALIGN_UP(n, a) (UDIV_UP(n, a) * a)

#define TSL PRECOMPRESSOR_TSL
#define CACHE_LINE_SIZE 64
#define ALWAYS_INLINE inline __attribute__((always_inline))

struct precompressor_worker {
	struct precompressor* precompressor;
	int row;
};

struct precompressor_tile *precompressor_tile_by_coord(
		const struct precompressor* self, int col, int row)
{
	int n_columns = UDIV_UP(self->width, TSL);
	return precompressor_tile(self, row * n_columns + col);
}

void precompressor_init(struct precompressor* self,
		const struct nvnc_pixel_format* format)
{
	memset(self, 0, sizeof(*self));
	self->format = *format;

	aml_require_workers(aml_get_default(), 1);

	pthread_mutex_init(&self->mutex, NULL);
	pthread_cond_init(&self->cond, NULL);
}

static void precompressor_reset(struct precompressor* self)
{
	free(self->tiles);
}

void precompressor_deinit(struct precompressor* self)
{
	precompressor_reset(self);
	pthread_mutex_destroy(&self->mutex);
	pthread_cond_destroy(&self->cond);
}

static ALWAYS_INLINE void precompressor_do_tile_rle_inner(
		struct precompressor* self, struct precompressor_tile* tile,
		int width, int height, int bpp)
{
	int i;
	int end = 0;
	for (i = 0; i < PRECOMPRESSOR_MAX_RUNS; ++i) {
		if (end >= width * height)
			break;
		int len = 1;
		uint8_t* first = tile->buffer + end * bpp;
		for (;;) {
			int pos = end + len;
			if (pos >= width * height)
				break;
			uint8_t* candidate = tile->buffer + pos * bpp;
			if (memcmp(first, candidate, bpp) != 0)
				break;
			++len;
		}
		end += len;
		tile->runs[i] = end; // end of run i
	}
	tile->n_runs = i;
}

static void precompressor_do_tile_rle(struct precompressor* self,
		int col, int row, int width, int height, int bpp)
{
	struct precompressor_tile* tile =
		precompressor_tile_by_coord(self, col, row);

	/* This dispatch on bpp makes it so that the compiler generates code
	 * that's specific to each bpp instead of calling memcmp inside the hot
	 * loop.
	 */
	switch (bpp) {
	case 1:
		precompressor_do_tile_rle_inner(self, tile, width, height, 1);
		break;
	case 2:
		precompressor_do_tile_rle_inner(self, tile, width, height, 2);
		break;
	case 3:
		precompressor_do_tile_rle_inner(self, tile, width, height, 3);
		break;
	case 4:
		precompressor_do_tile_rle_inner(self, tile, width, height, 4);
		break;
	default:
		__builtin_unreachable();
	};
}

static void precompressor_build_palette_from_rle(struct precompressor* self,
		int col, int row, int bpp)
{
	struct precompressor_tile* tile =
		precompressor_tile_by_coord(self, col, row);

	int pos = 0;
	for (int i = 0; i < tile->n_runs; ++i) {
		uint32_t colour = 0;
		memcpy(&colour, tile->buffer + pos * bpp, bpp);
		if (hash_table_insert(&tile->palette, colour) < 0)
			break;
		pos = tile->runs[i];
	}
}

static void precompressor_build_palette_from_buffer(struct precompressor* self,
		int col, int row, int width, int height, int bpp)
{
	struct precompressor_tile* tile =
		precompressor_tile_by_coord(self, col, row);

	for (int i = 0; i < width * height; ++i) {
		uint32_t colour = 0;
		memcpy(&colour, tile->buffer + i * bpp, bpp);
		if (hash_table_insert(&tile->palette, colour) < 0)
			break;
	}
}

static void precompress_tile(struct precompressor_worker* worker,
		int col, int row)
{
	struct precompressor* self = worker->precompressor;
	struct precompressor_tile* tile =
		precompressor_tile_by_coord(self, col, row);

	if (!tile->dirty)
		return;

	hash_table_clear(&tile->palette);

	int x_start = col * TSL;
	int x_stop = MIN((col + 1) * TSL, self->width);
	int y_start = row * TSL;
	int y_stop = MIN((row + 1) * TSL, self->height);

	int tile_width = x_stop - x_start;
	int tile_height = y_stop - y_start;
	
	struct nvnc_frame_copy_options options = {
		.crop = { x_start, y_start, tile_width, tile_height },
		.buffer = tile->buffer,
		.stride = tile_width,
		.format = &self->format,
	};
	nvnc_composite_fb_copy_region(self->frame, &options);

	int bpp = self->format.bytes_per_pixel;

	precompressor_do_tile_rle(self, col, row, tile_width, tile_height, bpp);

	if (tile->n_runs == PRECOMPRESSOR_MAX_RUNS) {
		precompressor_build_palette_from_buffer(self, col, row, tile_width,
				tile_height, bpp);
	} else {
		precompressor_build_palette_from_rle(self, col, row, bpp);
	}

	tile->dirty = false;
}

static void do_row_work(struct aml_work* work)
{
	struct precompressor_worker* worker = aml_get_userdata(work);
	struct precompressor* self = worker->precompressor;

	int n_columns = UDIV_UP(self->width, TSL);

	for (int col = 0; col < n_columns; ++col)
		precompress_tile(worker, col, worker->row);

	pthread_mutex_lock(&self->mutex);
	if (--self->n_busy == 0)
		pthread_cond_signal(&self->cond);
	pthread_mutex_unlock(&self->mutex);
}

static int precompressor_resize(struct precompressor* self, uint16_t width,
		uint16_t height)
{
	if (self->width == width && self->height == height)
		return 0;

	precompressor_reset(self);

	self->width = width;
	self->height = height;

	uint32_t twidth = UDIV_UP(width, TSL);
	uint32_t theight = UDIV_UP(height, TSL);

	uint32_t bpp = self->format.bytes_per_pixel;
	uint32_t tile_size = sizeof(struct precompressor_tile) + TSL * TSL * bpp;
	size_t aligned_tile_size = ALIGN_UP(tile_size, CACHE_LINE_SIZE);
	size_t total_size = aligned_tile_size * twidth * theight;

	self->tile_size = aligned_tile_size;

	self->tiles = aligned_alloc(CACHE_LINE_SIZE, total_size);
	if (!self->tiles) {
		return -1;
	}

	memset(self->tiles, 0, total_size);

	return 0;
}

static void precompressor_mark_tile_dirty(struct precompressor* self,
		int col, int row)
{
	precompressor_tile_by_coord(self, col, row)->dirty = true;
}

static void precompressor_apply_damage(struct precompressor* self,
		struct pixman_region16* damage)
{
	int n_rects = 0;
	struct pixman_box16* rects =
		pixman_region_rectangles(damage, &n_rects);

	for (int i = 0; i < n_rects; ++i) {
		int x1 = rects[i].x1 / TSL;
		int y1 = rects[i].y1 / TSL;
		int x2 = UDIV_UP(rects[i].x2, TSL);
		int y2 = UDIV_UP(rects[i].y2, TSL);

		for (int y = y1; y < y2; ++y)
			for (int x = x1; x < x2; ++x)
				precompressor_mark_tile_dirty(self, x, y);
	}
}

static bool precompressor_is_row_dirty(struct precompressor* self, int row)
{
	int n_columns = UDIV_UP(self->width, TSL);
	for (int col = 0; col < n_columns; ++col)
		if (precompressor_tile_by_coord(self, col, row)->dirty)
			return true;
	return false;
}

static void precompressor_schedule_row_work(struct precompressor* self, int row)
{
	self->n_busy++;
	struct precompressor_worker* worker = calloc(1, sizeof(*worker));
	worker->precompressor = self;
	worker->row = row;
	struct aml_work* job = aml_work_new(do_row_work, NULL, worker, free);
	assert(job);
	aml_start(aml_get_default(), job);
	aml_unref(job);
}

void precompressor_run(struct precompressor* self,
		struct nvnc_composite_fb* frame, struct pixman_region16* damage)
{
	assert(!self->frame);
	assert(self->n_busy == 0);

	precompressor_resize(self, nvnc_composite_fb_width(frame),
			nvnc_composite_fb_height(frame));

	precompressor_apply_damage(self, damage);
	self->frame = frame;

	pthread_mutex_lock(&self->mutex);

	// TODO: This should probably happen on a worker
	nvnc_composite_fb_map(frame);

	int n_rows = UDIV_UP(self->height, TSL);
	for (int row = 0; row < n_rows; ++row)
		if (precompressor_is_row_dirty(self, row))
			precompressor_schedule_row_work(self, row);

	while (self->n_busy != 0)
		pthread_cond_wait(&self->cond, &self->mutex);

	pthread_mutex_unlock(&self->mutex);

	self->frame = NULL;
}
