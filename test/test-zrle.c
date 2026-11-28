#include "tst.h"
#include "enc/encoder.h"
#include "enc/precompressor.h"
#include "frame.h"
#include "pixels.h"
#include "rfb-proto.h"

#include <aml.h>
#include <assert.h>
#include <stdbool.h>
#include <stdlib.h>
#include <pixman.h>
#include <zlib.h>
#include <arpa/inet.h>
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

enum zrle_subencoding {
	ZRLE_RAW = 0,
	ZRLE_SOLID = 1,
	ZRLE_MAX_PACKED_PALETTE = 16,
	ZRLE_RLE = 128,
	ZRLE_MAX_RLE_PALETTE = 127,
};

enum test_tile_kind {
	TEST_TILE_HORIZONTAL_BANDS = 0,
	TEST_TILE_VERTICAL_BANDS,
	TEST_TILE_NOISE,
	TEST_TILE_RUNS,
	TEST_TILE_N_KINDS,
};

struct test_tile {
	enum test_tile_kind kind;
	int width;
	int height;
	int n_bands;
	int band_size;
};

struct reader {
	const uint8_t* data;
	size_t len;
	size_t pos;
};

struct client {
	z_stream zs;
	struct nvnc_pixel_format format;
	int bpp;
	int width;
	int height;
	int n_columns;
	int n_rows;
	uint8_t* image;
	uint8_t* subencodings;
};

struct expectation {
	const uint8_t* image;
	const uint8_t* solid_image;
	struct pixman_region16* updated_region;
	struct pixman_region16* solid_region;
	bool are_hues_distinct;
};

struct nvnc_frame* read_png_file(const char *filename);

static struct nvnc_frame* frame;
static struct nvnc_frame* solid_frame;

static int tile_extent(int size, int index)
{
	return MIN(TSL, size - index * TSL);
}

static bool are_hues_distinct(const struct nvnc_pixel_format* format)
{
	return format->red_size >= MIN_DISTINCT_HUE_CHANNEL_SIZE &&
		format->green_size >= MIN_DISTINCT_HUE_CHANNEL_SIZE &&
		format->blue_size >= MIN_DISTINCT_HUE_CHANNEL_SIZE;
}

static struct test_tile get_test_tile(const struct client* client, int col,
		int row)
{
	int index = row * client->n_columns + col;
	int n_bands = 1 + (index / TEST_TILE_N_KINDS) % TSL;

	return (struct test_tile){
		.kind = index % TEST_TILE_N_KINDS,
		.width = tile_extent(client->width, col),
		.height = tile_extent(client->height, row),
		.n_bands = n_bands,
		.band_size = TSL / n_bands,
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

static int n_band_runs(const struct test_tile* t)
{
	if (t->kind == TEST_TILE_HORIZONTAL_BANDS)
		return n_visible_bands(t, t->height);

	int n_bands = n_visible_bands(t, t->width);
	int n_runs = n_bands * t->height;
	if (band_hue(t, n_bands - 1) == band_hue(t, 0))
		n_runs -= t->height - 1;
	return n_runs;
}

static int n_band_colours(const struct test_tile* t)
{
	int extent = t->kind == TEST_TILE_HORIZONTAL_BANDS ?
		t->height : t->width;
	return n_distinct_hues(t, n_visible_bands(t, extent));
}

static int expected_subencoding(int n_colours, int n_runs)
{
	if (n_colours == 1)
		return ZRLE_SOLID;
	if (n_colours <= ZRLE_MAX_PACKED_PALETTE)
		return n_colours;
	if (n_runs >= MAX_RUNS)
		return ZRLE_RAW;
	if (n_colours <= ZRLE_MAX_RLE_PALETTE)
		return ZRLE_RLE + n_colours;
	return ZRLE_RLE;
}

static int expected_tile_subencoding(const struct test_tile* t)
{
	int n_runs;

	switch (t->kind) {
	case TEST_TILE_HORIZONTAL_BANDS:
	case TEST_TILE_VERTICAL_BANDS:
		return expected_subencoding(n_band_colours(t), n_band_runs(t));
	case TEST_TILE_RUNS:
		n_runs = t->width / TEST_IMAGE_RUN_LENGTH * t->height;
		return expected_subencoding(n_runs, n_runs);
	case TEST_TILE_NOISE:
	case TEST_TILE_N_KINDS:
		break;
	}
	return ZRLE_RAW;
}

static int read_bytes(struct reader* self, void* dst, size_t len)
{
	ASSERT_TRUE(self->pos + len <= self->len);
	memcpy(dst, self->data + self->pos, len);
	self->pos += len;
	return 0;
}

static int read_run_length(struct reader* self, int* length)
{
	uint8_t byte;
	*length = 1;
	do {
		ASSERT_INT_EQ(0, read_bytes(self, &byte, 1));
		*length += byte;
	} while (byte == 255);
	return 0;
}

static void fill_pixels(uint8_t* dst, const uint8_t* pixel, int n, int bpp)
{
	for (int i = 0; i < n; ++i)
		memcpy(dst + i * bpp, pixel, bpp);
}

static int decode_solid_tile(struct reader* reader, uint8_t* dst,
		int n_pixels, int bpp)
{
	uint8_t pixel[4];
	ASSERT_INT_EQ(0, read_bytes(reader, pixel, bpp));
	fill_pixels(dst, pixel, n_pixels, bpp);
	return 0;
}

static int decode_packed_palette_tile(struct reader* reader, uint8_t* dst,
		int width, int height, int bpp, int palette_size)
{
	uint8_t palette[ZRLE_MAX_PACKED_PALETTE * 4];
	ASSERT_INT_EQ(0, read_bytes(reader, palette, palette_size * bpp));

	int packing = 4;
	if (palette_size == 2)
		packing = 1;
	else if (palette_size <= 4)
		packing = 2;

	int mask = (1 << packing) - 1;
	int row_size = UDIV_UP(width * packing, 8);

	for (int y = 0; y < height; ++y) {
		uint8_t row[TSL];
		ASSERT_INT_EQ(0, read_bytes(reader, row, row_size));

		for (int x = 0; x < width; ++x) {
			int bit = x * packing;
			int shift = 8 - packing - (bit & 7);
			int index = (row[bit >> 3] >> shift) & mask;
			ASSERT_INT_LT(palette_size, index);
			memcpy(dst + (y * width + x) * bpp,
					palette + index * bpp, bpp);
		}
	}

	return 0;
}

static int decode_rle_tile(struct reader* reader, uint8_t* dst, int n_pixels,
		int bpp)
{
	int pos = 0;
	while (pos < n_pixels) {
		uint8_t pixel[4];
		int length;
		ASSERT_INT_EQ(0, read_bytes(reader, pixel, bpp));
		ASSERT_INT_EQ(0, read_run_length(reader, &length));
		ASSERT_INT_LE(n_pixels, pos + length);
		fill_pixels(dst + pos * bpp, pixel, length, bpp);
		pos += length;
	}
	return 0;
}

static int decode_palette_rle_tile(struct reader* reader, uint8_t* dst,
		int n_pixels, int bpp, int palette_size)
{
	uint8_t palette[ZRLE_MAX_RLE_PALETTE * 4];
	ASSERT_INT_EQ(0, read_bytes(reader, palette, palette_size * bpp));

	int pos = 0;
	while (pos < n_pixels) {
		uint8_t byte;
		int length = 1;
		ASSERT_INT_EQ(0, read_bytes(reader, &byte, 1));
		int index = byte & 127;
		ASSERT_INT_LT(palette_size, index);
		if (byte & 128)
			ASSERT_INT_EQ(0, read_run_length(reader, &length));
		ASSERT_INT_LE(n_pixels, pos + length);
		fill_pixels(dst + pos * bpp, palette + index * bpp, length,
				bpp);
		pos += length;
	}
	return 0;
}

static int decode_tile(struct reader* reader, uint8_t* dst, int width,
		int height, int bpp, uint8_t* subencoding)
{
	int n_pixels = width * height;

	ASSERT_INT_EQ(0, read_bytes(reader, subencoding, 1));
	int type = *subencoding;

	if (type == ZRLE_RAW)
		return read_bytes(reader, dst, n_pixels * bpp);
	if (type == ZRLE_SOLID)
		return decode_solid_tile(reader, dst, n_pixels, bpp);
	if (type <= ZRLE_MAX_PACKED_PALETTE)
		return decode_packed_palette_tile(reader, dst, width, height,
				bpp, type);
	if (type == ZRLE_RLE)
		return decode_rle_tile(reader, dst, n_pixels, bpp);
	if (type > ZRLE_RLE + 1)
		return decode_palette_rle_tile(reader, dst, n_pixels, bpp,
				type - ZRLE_RLE);

	fprintf(stderr, "Invalid subencoding: %d\n", type);
	return 1;
}

static void client_put_tile(struct client* self, const uint8_t* tile, int x,
		int y, int width, int height)
{
	for (int row = 0; row < height; ++row)
		memcpy(self->image + ((y + row) * self->width + x) * self->bpp,
				tile + row * width * self->bpp,
				width * self->bpp);
}

static int client_decode_tiles(struct client* self, struct reader* reader,
		int x, int y, int width, int height)
{
	int n_columns = UDIV_UP(width, TSL);
	int n_rows = UDIV_UP(height, TSL);

	for (int row = 0; row < n_rows; ++row)
		for (int col = 0; col < n_columns; ++col) {
			int tile_x = x + col * TSL;
			int tile_y = y + row * TSL;
			int tile_width = MIN(TSL, width - col * TSL);
			int tile_height = MIN(TSL, height - row * TSL);
			int index = (tile_y / TSL) * self->n_columns +
				tile_x / TSL;
			uint8_t tile[TSL * TSL * 4];

			ASSERT_INT_EQ(0, decode_tile(reader, tile, tile_width,
						tile_height, self->bpp,
						&self->subencodings[index]));
			client_put_tile(self, tile, tile_x, tile_y, tile_width,
					tile_height);
		}

	ASSERT_TRUE(reader->pos == reader->len);
	return 0;
}

static int client_decode_rect(struct client* self, int x, int y, int width,
		int height, const uint8_t* data, size_t len)
{
	ASSERT_INT_EQ(x, x / TSL * TSL);
	ASSERT_INT_EQ(y, y / TSL * TSL);
	ASSERT_INT_LE(self->width, x + width);
	ASSERT_INT_LE(self->height, y + height);

	int n_tiles = UDIV_UP(width, TSL) * UDIV_UP(height, TSL);
	size_t max_len = (size_t)width * height * self->bpp + n_tiles;
	size_t cap = max_len + 1;
	uint8_t* inflated = malloc(cap);
	assert(inflated);

	self->zs.next_in = (Bytef*)data;
	self->zs.avail_in = len;
	self->zs.next_out = inflated;
	self->zs.avail_out = cap;

	int rc = inflate(&self->zs, Z_SYNC_FLUSH);
	struct reader reader = {
		.data = inflated,
		.len = cap - self->zs.avail_out,
	};

	int r = 1;
	if (rc != Z_OK || self->zs.avail_in != 0 || reader.len > max_len)
		fprintf(stderr, "Failed to inflate rect: %d\n", rc);
	else
		r = client_decode_tiles(self, &reader, x, y, width, height);

	free(inflated);
	return r;
}

static int client_decode_frame(struct client* self,
		const struct encoded_frame* frame)
{
	const uint8_t* data = frame->buf.payload;
	size_t len = frame->buf.size;
	size_t pos = 0;

	memset(self->subencodings, 0xff, self->n_columns * self->n_rows);

	for (int i = 0; i < frame->n_rects; ++i) {
		struct rfb_server_fb_rect head;
		uint32_t compressed_len;

		ASSERT_TRUE(pos + sizeof(head) + sizeof(compressed_len) <= len);
		memcpy(&head, data + pos, sizeof(head));
		pos += sizeof(head);
		memcpy(&compressed_len, data + pos, sizeof(compressed_len));
		pos += sizeof(compressed_len);
		compressed_len = ntohl(compressed_len);

		ASSERT_INT_EQ(RFB_ENCODING_ZRLE, (int32_t)ntohl(head.encoding));
		ASSERT_TRUE(pos + compressed_len <= len);
		ASSERT_INT_EQ(0, client_decode_rect(self, ntohs(head.x),
					ntohs(head.y), ntohs(head.width),
					ntohs(head.height), data + pos,
					compressed_len));
		pos += compressed_len;
	}

	ASSERT_TRUE(pos == len);
	return 0;
}

static void client_init(struct client* self,
		const struct nvnc_pixel_format* format, int width, int height)
{
	memset(self, 0, sizeof(*self));
	int rc = inflateInit(&self->zs);
	assert(rc == Z_OK);

	nvnc_pixel_format_to_cpixel(&self->format, format);
	self->bpp = self->format.bytes_per_pixel;
	self->width = width;
	self->height = height;
	self->n_columns = UDIV_UP(width, TSL);
	self->n_rows = UDIV_UP(height, TSL);
	self->image = calloc(1, width * height * self->bpp);
	self->subencodings = calloc(1, self->n_columns * self->n_rows);
	assert(self->image && self->subencodings);
}

static void client_deinit(struct client* self)
{
	inflateEnd(&self->zs);
	free(self->subencodings);
	free(self->image);
}

static uint8_t* convert_frame(struct nvnc_frame* source,
		const struct client* client)
{
	uint8_t* image = malloc(client->width * client->height * client->bpp);
	assert(image);

	struct nvnc_composite_fb cfb = {
		.fbs = { source },
		.n_fbs = 1,
	};
	struct nvnc_frame_copy_options options = {
		.crop = { 0, 0, client->width, client->height },
		.buffer = image,
		.stride = client->width,
		.format = &client->format,
	};
	nvnc_composite_fb_copy_region(&cfb, &options);

	return image;
}

static int check_tile_pixels(const struct client* client,
		const uint8_t* expected, int col, int row)
{
	int x = col * TSL;
	int width = tile_extent(client->width, col);
	int height = tile_extent(client->height, row);

	for (int y = row * TSL; y < row * TSL + height; ++y) {
		size_t offset = (y * client->width + x) * client->bpp;
		ASSERT_INT_EQ(0, memcmp(client->image + offset,
					expected + offset, width * client->bpp));
	}

	return 0;
}

static int check_tile_subencoding(const struct client* client, int col,
		int row, bool is_solid, bool are_hues_distinct)
{
	struct test_tile t = get_test_tile(client, col, row);
	int subencoding = client->subencodings[row * client->n_columns + col];

	if (is_solid)
		ASSERT_INT_EQ(ZRLE_SOLID, subencoding);
	else if (t.kind == TEST_TILE_NOISE)
		ASSERT_INT_EQ(ZRLE_RAW, subencoding);
	else if (are_hues_distinct)
		ASSERT_INT_EQ(expected_tile_subencoding(&t), subencoding);

	return 0;
}

static bool is_tile_in_region(const struct client* client,
		struct pixman_region16* region, int col, int row)
{
	struct pixman_box16 box = {
		.x1 = col * TSL,
		.y1 = row * TSL,
		.x2 = col * TSL + tile_extent(client->width, col),
		.y2 = row * TSL + tile_extent(client->height, row),
	};
	return pixman_region_contains_rectangle(region, &box) !=
		PIXMAN_REGION_OUT;
}

static int check_tile(const struct client* client,
		const struct expectation* expectation, int col, int row)
{
	int index = row * client->n_columns + col;
	bool is_updated = is_tile_in_region(client,
			expectation->updated_region, col, row);
	bool is_solid = is_tile_in_region(client, expectation->solid_region,
			col, row);
	const uint8_t* expected = is_solid ?
		expectation->solid_image : expectation->image;

	ASSERT_INT_EQ(0, check_tile_pixels(client, expected, col, row));

	if (!is_updated) {
		ASSERT_INT_EQ(0xff, client->subencodings[index]);
		return 0;
	}

	return check_tile_subencoding(client, col, row, is_solid,
			expectation->are_hues_distinct);
}

static int check_client(const struct client* client,
		const struct expectation* expectation)
{
	for (int row = 0; row < client->n_rows; ++row)
		for (int col = 0; col < client->n_columns; ++col)
			if (check_tile(client, expectation, col, row) != 0) {
				fprintf(stderr, "Tile at column %d, row %d is incorrect\n",
						col, row);
				return 1;
			}

	return 0;
}

static void on_encoded(struct encoder* encoder, struct encoded_frame* result)
{
	struct encoded_frame** dst = encoder->userdata;
	encoded_frame_ref(result);
	*dst = result;
}

static int encode_and_decode(struct encoder* encoder, struct client* client,
		struct nvnc_frame* source, struct pixman_region16* damage)
{
	struct nvnc_composite_fb cfb = {
		.fbs = { source },
		.n_fbs = 1,
	};

	struct encoded_frame* result = NULL;
	encoder->userdata = &result;

	ASSERT_INT_EQ(0, encoder_encode(encoder, &cfb, damage));

	while (!result) {
		aml_poll(aml_get_default(), -1);
		aml_dispatch(aml_get_default());
	}

	int r = client_decode_frame(client, result);
	encoded_frame_unref(result);
	return r;
}

static struct encoder* create_encoder(const struct nvnc_pixel_format* format)
{
	struct encoder* encoder =
		encoder_new(RFB_ENCODING_ZRLE, frame->width, frame->height);
	assert(encoder);
	encoder->on_done = on_encoded;
	encoder_set_output_format(encoder, format);
	return encoder;
}

static int test_full_frame(const struct nvnc_pixel_format* format)
{
	struct client client;
	client_init(&client, format, frame->width, frame->height);
	struct encoder* encoder = create_encoder(format);

	struct pixman_region16 no_region;
	pixman_region_init(&no_region);

	struct expectation expectation = {
		.image = convert_frame(frame, &client),
		.updated_region = &frame->damage,
		.solid_region = &no_region,
		.are_hues_distinct = are_hues_distinct(format),
	};

	ASSERT_INT_EQ(0, encode_and_decode(encoder, &client, frame,
				&frame->damage));
	ASSERT_INT_EQ(0, check_client(&client, &expectation));

	free((uint8_t*)expectation.image);
	pixman_region_fini(&no_region);
	encoder_unref(encoder);
	client_deinit(&client);
	return 0;
}

static int test_damage_between_frames(const struct nvnc_pixel_format* format)
{
	struct client client;
	client_init(&client, format, frame->width, frame->height);
	struct encoder* encoder = create_encoder(format);

	struct pixman_region16 no_region;
	pixman_region_init(&no_region);

	struct pixman_region16 damage;
	pixman_region_init_rect(&damage, 100, 70, 150, 60);
	pixman_region_union_rect(&damage, &damage, frame->width - 10,
			frame->height - 5, 10, 5);

	struct expectation expectation = {
		.image = convert_frame(frame, &client),
		.solid_image = convert_frame(solid_frame, &client),
		.updated_region = &damage,
		.solid_region = &damage,
		.are_hues_distinct = are_hues_distinct(format),
	};

	ASSERT_INT_EQ(0, encode_and_decode(encoder, &client, frame,
				&frame->damage));

	ASSERT_INT_EQ(0, encode_and_decode(encoder, &client, solid_frame,
				&damage));
	ASSERT_INT_EQ(0, check_client(&client, &expectation));

	expectation.solid_region = &no_region;
	ASSERT_INT_EQ(0, encode_and_decode(encoder, &client, frame, &damage));
	ASSERT_INT_EQ(0, check_client(&client, &expectation));

	free((uint8_t*)expectation.solid_image);
	free((uint8_t*)expectation.image);
	pixman_region_fini(&damage);
	pixman_region_fini(&no_region);
	encoder_unref(encoder);
	client_deinit(&client);
	return 0;
}

static int test_format(uint32_t fourcc)
{
	int r = 0;

	struct nvnc_pixel_format format = { 0 };
	nvnc_pixel_format_from_fourcc(&format, fourcc);

	RUN_FORMAT_TEST(test_full_frame, &format);
	RUN_FORMAT_TEST(test_damage_between_frames, &format);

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

int main(int argc, char* argv[])
{
	int r = 0;

	struct aml* aml = aml_new();
	aml_set_default(aml);
	aml_require_workers(aml, -1);

	frame = read_png_file(argv[1]);
	assert(frame);

	solid_frame = create_solid_frame(frame->width, frame->height,
			SOLID_COLOUR);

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
		if (test_format(formats[i]) != 0)
			r = 1;

	nvnc_frame_unref(solid_frame);
	nvnc_frame_unref(frame);
	aml_unref(aml);
	return r;
}
