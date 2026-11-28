#include "tst.h"
#include "enc/precompressor.h"
#include "frame.h"
#include "pixels.h"
#include "hash-table.h"

#include <aml.h>
#include <assert.h>
#include <stdbool.h>
#include <pixman.h>
#include <sys/param.h>
#include <libdrm/drm_fourcc.h>

#define TSL PRECOMPRESSOR_TSL
#define MAX_RUNS PRECOMPRESSOR_MAX_RUNS
#define UDIV_UP(a, b) (((a) + (b) - 1) / (b))
#define MIN_DISTINCT_HUE_CHANNEL_SIZE 5
#define TEST_IMAGE_RUN_LENGTH 8
#define SOLID_COLOUR 0xff336699

#define RUN_FORMAT_TEST(test, ...) do { \
	if (test(__VA_ARGS__) == 0) \
		fprintf(stderr, XSTR(test) " passed for %.4s\n", \
				(const char*)&fourcc); \
	else \
		r = 1; \
} while (0)

enum test_tile_kind {
	TEST_TILE_HORIZONTAL_BANDS = 0,
	TEST_TILE_VERTICAL_BANDS,
	TEST_TILE_NOISE,
	TEST_TILE_RUNS,
	TEST_TILE_N_KINDS,
};

struct test_tile {
	const struct precompressor_tile* tile;
	enum test_tile_kind kind;
	int width;
	int height;
	int bpp;
	int n_bands;
	int band_size;
	bool are_hues_distinct;
};

struct nvnc_frame* read_png_file(const char *filename);

const char* test_image = NULL;
static int test_result = 0;

static int tile_width(const struct precompressor* precompressor, int col)
{
	return MIN(TSL, precompressor->width - col * TSL);
}

static int tile_height(const struct precompressor* precompressor, int row)
{
	return MIN(TSL, precompressor->height - row * TSL);
}

static enum test_tile_kind test_tile_kind(int index)
{
	return index % TEST_TILE_N_KINDS;
}

static bool are_hues_distinct(const struct nvnc_pixel_format* format)
{
	return format->red_size >= MIN_DISTINCT_HUE_CHANNEL_SIZE &&
		format->green_size >= MIN_DISTINCT_HUE_CHANNEL_SIZE &&
		format->blue_size >= MIN_DISTINCT_HUE_CHANNEL_SIZE;
}

static struct test_tile get_test_tile(const struct precompressor* precompressor,
		int col, int row)
{
	int n_columns = UDIV_UP(precompressor->width, TSL);
	int index = row * n_columns + col;
	int n_bands = 1 + (index / TEST_TILE_N_KINDS) % TSL;

	return (struct test_tile){
		.tile = precompressor_tile_by_coord(precompressor, col, row),
		.kind = test_tile_kind(index),
		.width = tile_width(precompressor, col),
		.height = tile_height(precompressor, row),
		.bpp = precompressor->format.bytes_per_pixel,
		.n_bands = n_bands,
		.band_size = TSL / n_bands,
		.are_hues_distinct = are_hues_distinct(&precompressor->format),
	};
}

static int round_half_to_even_div(int a, int b)
{
	int quotient = a / b;
	int remainder = a % b;
	if (2 * remainder > b || (2 * remainder == b && quotient % 2 == 1))
		++quotient;
	return quotient;
}

static int band_hue(const struct test_tile* t, int band)
{
	return (band * round_half_to_even_div(360, t->n_bands)) % 360;
}

static int band_end(const struct test_tile* t, int band)
{
	if (band == t->n_bands - 1)
		return TSL;
	return (band + 1) * t->band_size;
}

static int n_visible_bands(const struct test_tile* t, int extent)
{
	return MIN(t->n_bands, UDIV_UP(extent, t->band_size));
}

static int n_distinct_hues(const struct test_tile* t, int n_bands)
{
	int n_distinct = 0;
	for (int i = 0; i < n_bands; ++i) {
		bool is_repeated = false;
		for (int j = 0; j < i; ++j)
			if (band_hue(t, i) == band_hue(t, j))
				is_repeated = true;
		if (!is_repeated)
			++n_distinct;
	}
	return n_distinct;
}

static int check_colour_in_palette(const struct test_tile* t, int pixel)
{
	uint32_t colour = 0;
	memcpy(&colour, t->tile->buffer + pixel * t->bpp, t->bpp);
	ASSERT_INT_GE(0, hash_table_find(&t->tile->palette, colour));
	return 0;
}

static int check_last_run_end(const struct test_tile* t)
{
	if (t->tile->n_runs == MAX_RUNS)
		return 0;
	ASSERT_INT_EQ(t->width * t->height, t->tile->runs[t->tile->n_runs - 1]);
	return 0;
}

static int check_tile_counts(const struct test_tile* t, int n_runs,
		int n_colours)
{
	if (t->are_hues_distinct) {
		ASSERT_INT_EQ(MIN(n_runs, MAX_RUNS), t->tile->n_runs);
		ASSERT_INT_EQ(n_colours, t->tile->palette.size);
	} else {
		ASSERT_INT_GT(0, t->tile->n_runs);
		ASSERT_INT_LE(MIN(n_runs, MAX_RUNS), t->tile->n_runs);
		ASSERT_UINT_GT(0, t->tile->palette.size);
		ASSERT_INT_LE(n_colours, t->tile->palette.size);
	}
	ASSERT_INT_EQ(0, check_last_run_end(t));
	return 0;
}

static int check_horizontal_band_tile(const struct test_tile* t)
{
	int n_bands = n_visible_bands(t, t->height);
	int n_colours = n_distinct_hues(t, n_bands);

	ASSERT_INT_EQ(0, check_tile_counts(t, n_bands, n_colours));

	for (int i = 0; i < n_bands; ++i) {
		int start = i * t->band_size * t->width;
		int end = MIN(band_end(t, i), t->height) * t->width;
		ASSERT_INT_EQ(0, check_colour_in_palette(t, start));
		if (t->are_hues_distinct)
			ASSERT_INT_EQ(end, t->tile->runs[i]);
	}

	return 0;
}

static int check_vertical_band_tile(const struct test_tile* t)
{
	int n_bands = n_visible_bands(t, t->width);
	int n_colours = n_distinct_hues(t, n_bands);
	bool is_wrapped = band_hue(t, n_bands - 1) == band_hue(t, 0);

	int n_runs = n_bands * t->height;
	if (is_wrapped)
		n_runs -= t->height - 1;

	ASSERT_INT_EQ(0, check_tile_counts(t, n_runs, n_colours));

	for (int i = 0; i < n_bands; ++i) {
		ASSERT_INT_EQ(0, check_colour_in_palette(t, i * t->band_size));
		if (t->are_hues_distinct && i < n_bands - 1)
			ASSERT_INT_EQ(band_end(t, i), t->tile->runs[i]);
	}

	return 0;
}

static int check_noise_tile(const struct test_tile* t)
{
	int n_pixels = t->width * t->height;

	ASSERT_INT_GE(MIN(MAX_RUNS, n_pixels / 2), t->tile->n_runs);
	ASSERT_INT_EQ(0, check_last_run_end(t));

	if (t->are_hues_distinct)
		ASSERT_UINT_EQ(256, t->tile->palette.size);
	else
		ASSERT_UINT_GT(127, t->tile->palette.size);

	return 0;
}

static int check_run_tile(const struct test_tile* t)
{
	int n_runs = t->width / TEST_IMAGE_RUN_LENGTH * t->height;

	ASSERT_INT_EQ(0, check_tile_counts(t, n_runs, MIN(n_runs, 256)));

	for (int i = 0; i < n_runs; ++i) {
		int start = i * TEST_IMAGE_RUN_LENGTH;
		if (i < 256)
			ASSERT_INT_EQ(0, check_colour_in_palette(t, start));
		if (t->are_hues_distinct)
			ASSERT_INT_EQ(start + TEST_IMAGE_RUN_LENGTH,
					t->tile->runs[i]);
	}

	return 0;
}

static int check_solid_tile(const struct test_tile* t)
{
	ASSERT_INT_EQ(1, t->tile->n_runs);
	ASSERT_INT_EQ(t->width * t->height, t->tile->runs[0]);
	ASSERT_UINT_EQ(1, t->tile->palette.size);
	ASSERT_INT_EQ(0, check_colour_in_palette(t, 0));
	return 0;
}

static int check_image_tile(const struct test_tile* t)
{
	switch (t->kind) {
	case TEST_TILE_HORIZONTAL_BANDS: return check_horizontal_band_tile(t);
	case TEST_TILE_VERTICAL_BANDS: return check_vertical_band_tile(t);
	case TEST_TILE_NOISE: return check_noise_tile(t);
	case TEST_TILE_RUNS: return check_run_tile(t);
	case TEST_TILE_N_KINDS: break;
	}
	return 1;
}

static int check_tile(const struct test_tile* t, bool is_solid)
{
	ASSERT_FALSE(t->tile->dirty);
	if (is_solid)
		return check_solid_tile(t);
	return check_image_tile(t);
}

static int check_tiles(const struct precompressor* precompressor,
		struct pixman_region16* solid_region)
{
	int n_columns = UDIV_UP(precompressor->width, TSL);
	int n_rows = UDIV_UP(precompressor->height, TSL);

	for (int row = 0; row < n_rows; ++row)
		for (int col = 0; col < n_columns; ++col) {
			struct test_tile t =
				get_test_tile(precompressor, col, row);
			struct pixman_box16 box = {
				.x1 = col * TSL,
				.y1 = row * TSL,
				.x2 = col * TSL + t.width,
				.y2 = row * TSL + t.height,
			};
			bool is_solid = pixman_region_contains_rectangle(
					solid_region, &box) != PIXMAN_REGION_OUT;

			if (check_tile(&t, is_solid) != 0) {
				fprintf(stderr, "Tile at column %d, row %d is incorrect\n",
						col, row);
				return 1;
			}
		}

	return 0;
}

static int check_all_tiles(const struct precompressor* precompressor)
{
	struct pixman_region16 no_region;
	pixman_region_init(&no_region);
	int r = check_tiles(precompressor, &no_region);
	pixman_region_fini(&no_region);
	return r;
}

static int test_single_run(struct nvnc_composite_fb* cfb,
		const struct nvnc_pixel_format* format)
{
	struct precompressor precompressor;
	precompressor_init(&precompressor, format);
	precompressor_run(&precompressor, cfb, &cfb->fbs[0]->damage);

	ASSERT_INT_EQ(0, check_all_tiles(&precompressor));

	precompressor_deinit(&precompressor);
	return 0;
}

static int test_multiple_runs(struct nvnc_composite_fb* cfb,
		const struct nvnc_pixel_format* format)
{
	struct precompressor precompressor;
	precompressor_init(&precompressor, format);

	precompressor_run(&precompressor, cfb, &cfb->fbs[0]->damage);
	precompressor_run(&precompressor, cfb, &cfb->fbs[0]->damage);
	ASSERT_INT_EQ(0, check_all_tiles(&precompressor));

	struct pixman_region16 no_damage;
	pixman_region_init(&no_damage);
	precompressor_run(&precompressor, cfb, &no_damage);
	pixman_region_fini(&no_damage);
	ASSERT_INT_EQ(0, check_all_tiles(&precompressor));

	precompressor_deinit(&precompressor);
	return 0;
}

static int test_damage_between_runs(struct nvnc_composite_fb* cfb,
		struct nvnc_composite_fb* solid_cfb,
		const struct nvnc_pixel_format* format)
{
	int width = nvnc_composite_fb_width(cfb);
	int height = nvnc_composite_fb_height(cfb);

	struct pixman_region16 damage;
	pixman_region_init_rect(&damage, 100, 70, 150, 60);
	pixman_region_union_rect(&damage, &damage, width - 10, height - 5, 10,
			5);

	struct precompressor precompressor;
	precompressor_init(&precompressor, format);

	precompressor_run(&precompressor, cfb, &cfb->fbs[0]->damage);
	precompressor_run(&precompressor, solid_cfb, &damage);

	ASSERT_INT_EQ(0, check_tiles(&precompressor, &damage));

	precompressor_deinit(&precompressor);
	pixman_region_fini(&damage);
	return 0;
}

static int test_format(struct nvnc_composite_fb* cfb,
		struct nvnc_composite_fb* solid_cfb, uint32_t fourcc)
{
	int r = 0;

	struct nvnc_pixel_format format = { 0 };
	nvnc_pixel_format_from_fourcc(&format, fourcc);

	RUN_FORMAT_TEST(test_single_run, cfb, &format);
	RUN_FORMAT_TEST(test_multiple_runs, cfb, &format);
	RUN_FORMAT_TEST(test_damage_between_runs, cfb, solid_cfb, &format);

	return r;
}

static struct nvnc_frame* create_solid_frame(uint16_t width, uint16_t height,
		uint32_t colour)
{
	struct nvnc_frame* frame =
		nvnc_frame_new(width, height, DRM_FORMAT_ABGR8888, 0);
	assert(frame);

	uint32_t* pixels = nvnc_frame_get_addr(frame);
	int32_t stride = nvnc_frame_get_stride(frame);

	for (int i = 0; i < stride * height; ++i)
		pixels[i] = colour;

	return frame;
}

static void do_work(struct aml_work* work)
{
	struct nvnc_frame* frame = read_png_file(test_image);
	assert(frame);

	struct nvnc_frame* solid_frame =
		create_solid_frame(frame->width, frame->height, SOLID_COLOUR);

	struct nvnc_composite_fb cfb = {
		.fbs = { frame },
		.n_fbs = 1,
	};

	struct nvnc_composite_fb solid_cfb = {
		.fbs = { solid_frame },
		.n_fbs = 1,
	};

	static const uint32_t formats[] = {
		DRM_FORMAT_RGBX1010102,
		DRM_FORMAT_RGBX8888,
		DRM_FORMAT_RGB888,
		DRM_FORMAT_RGB565,
		DRM_FORMAT_RGBX5551,
		DRM_FORMAT_RGBX4444,
		DRM_FORMAT_RGB332,
	};

	int n_formats = sizeof(formats) / sizeof(formats[0]);
	for (int i = 0; i < n_formats; ++i)
		if (test_format(&cfb, &solid_cfb, formats[i]) != 0)
			test_result = 1;

	nvnc_composite_fb_unref(&solid_cfb);
	nvnc_composite_fb_unref(&cfb);
}

static void on_done(struct aml_work* work)
{
	bool* done = aml_get_userdata(work);
	*done = true;
}

int main(int argc, char* argv[])
{
	test_image = argv[1];

	struct aml* aml = aml_new();
	aml_set_default(aml);

	aml_require_workers(aml, -1);
	aml_require_workers(aml, 2);

	bool done = false;
	struct aml_work* work = aml_work_new(do_work, on_done, &done, NULL);
	aml_start(aml, work);
	aml_unref(work);

	while (!done) {
		aml_poll(aml, -1);
		aml_dispatch(aml);
	}

	aml_unref(aml);
	return test_result;
}
