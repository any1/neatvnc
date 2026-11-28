#include "enc/precompressor.h"
#include "pixels.h"

#include <aml.h>
#include <assert.h>
#include <stdbool.h>
#include <libdrm/drm_fourcc.h>

struct nvnc_frame* read_png_file(const char *filename);

const char* test_image = NULL;

static void test_precompressor_format(struct nvnc_composite_fb* cfb,
		uint32_t format)
{
	struct nvnc_pixel_format fmt = { 0 };
	nvnc_pixel_format_from_fourcc(&fmt, format);
	struct precompressor precompressor = { 0 };
	precompressor_init(&precompressor, &fmt);
	precompressor_run(&precompressor, cfb, &cfb->fbs[0]->damage);
	precompressor_deinit(&precompressor);
}

static void do_work(struct aml_work* work)
{
	struct nvnc_frame* frame = read_png_file(test_image);
	assert(frame);

	struct nvnc_composite_fb cfb = {
		.fbs = { frame },
		.n_fbs = 1,
	};

	test_precompressor_format(&cfb, DRM_FORMAT_RGBX1010102);
	test_precompressor_format(&cfb, DRM_FORMAT_RGBX8888);
	test_precompressor_format(&cfb, DRM_FORMAT_RGB888);
	test_precompressor_format(&cfb, DRM_FORMAT_RGB565);
	test_precompressor_format(&cfb, DRM_FORMAT_RGBX5551);
	test_precompressor_format(&cfb, DRM_FORMAT_RGBX4444);
	test_precompressor_format(&cfb, DRM_FORMAT_RGB332);

	// TODO: Check palettes
	// TODO: Check run lengths
	// TODO: Check hashes
	// TODO: Check repeated tiles
	// TODO: Perform multiple runs
	// TODO: Check damage between runs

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
	return 0;
}
