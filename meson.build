project(
	'neatvnc',
	'c',
	version: '1.1-dev',
	license: 'ISC',
	default_options: [
		'c_std=gnu11',
		'warning_level=2',
	],
)

buildtype = get_option('buildtype')
host_system = host_machine.system()

c_args = [
	'-D_GNU_SOURCE',
	'-fvisibility=hidden',

	'-Wmissing-prototypes',
	'-Wno-unused-parameter',
	'-Wno-format-truncation',
]

if buildtype != 'debug' and buildtype != 'debugoptimized'
	c_args += '-DNDEBUG'
endif

version = '"@0@"'.format(meson.project_version())
fs = import('fs')
git = find_program('git', native: true, required: false)
if git.found() and fs.exists('.git')
	git_commit = run_command([git, 'rev-parse', '--short', 'HEAD'], check: false)
	git_branch = run_command([git, 'rev-parse', '--abbrev-ref', 'HEAD'], check: false)
	if git_commit.returncode() == 0 and git_branch.returncode() == 0
		version = '"v@0@-@1@ (@2@)"'.format(
			meson.project_version(),
			git_commit.stdout().strip(),
			git_branch.stdout().strip(),
		)
	endif
endif
add_project_arguments('-DPROJECT_VERSION=@0@'.format(version), language: 'c')

python3 = find_program('python3', required: false)

libdrm_inc_path = get_option('drm_include_path')
if libdrm_inc_path != ''
	libdrm_inc = declare_dependency(
		include_directories: include_directories(libdrm_inc_path)
	)
else
	libdrm_inc = dependency('libdrm').partial_dependency(compile_args: true)
endif


add_project_arguments(c_args, language: 'c')

cc = meson.get_compiler('c')

libm = cc.find_library('m', required: false)

pixman = dependency('pixman-1')
libturbojpeg = dependency('libturbojpeg', required: get_option('jpeg'))
gnutls = dependency('gnutls', required: get_option('tls'))
nettle = dependency('nettle', required: get_option('nettle'),
                    version: ['>=4.0', '<5.0'])
hogweed = dependency('hogweed', required: get_option('nettle'),
                     version: ['>=4.0', '<5.0'])
gmp = dependency('gmp', required: get_option('nettle'))
zlib = dependency('zlib')
gbm = dependency('gbm', required: get_option('gbm'))
libdrm = dependency('libdrm', required: get_option('h264'))
libsixel = dependency('libsixel', required: false)

libavcodec = dependency('libavcodec', required: get_option('h264'))
libavfilter = dependency('libavfilter', required: get_option('h264'))
libavutil = dependency('libavutil', required: get_option('h264'))

libpng = dependency('libpng', required: false)

aml_version = ['>=1.0.0', '<2.0.0']
aml_project = subproject('aml', required: false, version: aml_version)
if aml_project.found()
	aml = aml_project.get_variable('aml_dep')
else
	aml = dependency('aml1', version: aml_version)
endif

inc = include_directories('include')

sources = [
	'src/auth/common.c',
	'src/server.c',
	'src/vec.c',
	'src/enc/zrle.c',
	'src/enc/raw.c',
	'src/pixels.c',
	'src/buffer.c',
	'src/buffer-pool.c',
	'src/frame.c',
	'src/frame-pool.c',
	'src/rcbuf.c',
	'src/stream/interface.c',
	'src/stream/common.c',
	'src/stream/tcp.c',
	'src/desktop-layout.c',
	'src/display.c',
	'src/enc/tight.c',
	'src/enc/util.c',
	'src/enc/precompressor.c',
	'src/qnum-to-evdev.c',
	'src/transform-util.c',
	'src/damage-refinery.c',
	'src/enc/interface.c',
	'src/cursor.c',
	'src/logging.c',
	'src/base64.c',
	'src/bandwidth.c',
	'src/parallel-deflate.c',
	'src/compositor.c',
	'src/region.c',
	'src/utf8.c',
	'src/audio.c',
	'src/strlcpy.c',
]

dependencies = [
	libm,
	pixman,
	aml,
	zlib,
	libdrm_inc,
]

enable_websocket = false

config = configuration_data()

if libturbojpeg.found()
	dependencies += libturbojpeg
	config.set('HAVE_JPEG', true)
endif

if gnutls.found()
	sources += [
		'src/stream/gnutls.c',
		'src/auth/vencrypt.c',
	]
	dependencies += gnutls
	config.set('ENABLE_TLS', true)
endif

have_random = false

if cc.has_function(
	'getrandom',
	prefix: '#include <stddef.h>\n#include <sys/random.h>',
	args: [ '-D_GNU_SOURCE' ]
)
	config.set('HAVE_GETRANDOM', true)
	have_random = true
endif

if cc.has_function(
	'arc4random_buf',
	prefix: '#include <stdlib.h>'
)
	config.set('HAVE_ARC4RANDOM', true)
	have_random = true
endif


if nettle.found() and hogweed.found() and gmp.found()
	enable_websocket = true
	config.set('HAVE_CRYPTO', true)
	sources += [
		'src/crypto/random.c',
		'src/crypto/nettle/cipher.c',
		'src/crypto/nettle/des-rfb.c',
		'src/crypto/nettle/hash.c',
		'src/crypto/nettle/key.c',
		'src/crypto/nettle/rsa.c',
		'src/stream/rsa-aes.c',
		'src/auth/des-auth.c',
		'src/auth/apple-dh.c',
		'src/auth/rsa-aes.c',
	]
	dependencies += [nettle, hogweed, gmp]
	if not(have_random)
		error('No random generator available')
	endif
endif

if host_system == 'linux' and get_option('systemtap') and cc.has_header('sys/sdt.h')
	config.set('HAVE_USDT', true)
endif

if gbm.found()
	dependencies += gbm
	config.set('HAVE_GBM', true)
endif

have_ffmpeg = gbm.found() and libdrm.found() and libavcodec.found() and libavfilter.found() and libavutil.found()
have_v4l2 = gbm.found() and libdrm.found() and cc.check_header('linux/videodev2.h')

if have_ffmpeg
	sources += 'src/enc/h264/ffmpeg-impl.c'
	dependencies += [
		libdrm,
		libavcodec,
		libavfilter,
		libavutil,
	]
	config.set('HAVE_FFMPEG', true)
	config.set('HAVE_LIBAVUTIL', true)
endif

if have_v4l2
	sources += 'src/enc/h264/v4l2m2m-impl.c'
	config.set('HAVE_V4L2', true)
endif

if have_ffmpeg or have_v4l2
	sources += [
		'src/enc/h264/encoder.c',
		'src/enc/h264/open-h264.c',
	]
	config.set('ENABLE_OPEN_H264', true)
endif

if enable_websocket
	sources += [
		'src/stream/ws/handshake.c',
		'src/stream/ws/framing.c',
		'src/stream/ws/http.c',
		'src/stream/ws/ws.c',
	]
	config.set('ENABLE_WEBSOCKET', true)
endif

if get_option('experimental')
	if buildtype == 'release'
		warning('Experimental features enabled in release build')
	endif
	config.set('ENABLE_EXPERIMENTAL', true)
endif

simd_variants = {
	'default': [],
}

if host_machine.cpu_family() == 'x86_64'
	simd_variants += { 'avx2': ['-mavx2'] }
	config.set('HAVE_SIMD_AVX2', true)
endif

configure_file(
	output: 'config.h',
	configuration: config,
)

library_version = meson.project_version().split('-')[0]

simd_libs = []
foreach variant, args : simd_variants
	simd_libs += static_library(
		'simd-' + variant,
		'src/pixel-conversion.c',
		c_args: args + [
			'-O3',
			'-DSIMD_VARIANT=' + variant,
		],
		dependencies: pixman,
		include_directories: inc,
		pic: true,
	)
endforeach

neatvnc_internal = static_library(
	'neatvnc-internal',
	sources,
	dependencies: dependencies,
	link_whole: simd_libs,
	include_directories: inc,
	pic: true,
)

neatvnc_internal_dep = declare_dependency(
	include_directories: inc,
	link_with: neatvnc_internal,
	dependencies: dependencies,
)

neatvnc = library(
	'neatvnc',
	version: library_version,
	link_whole: neatvnc_internal,
	dependencies: dependencies,
	install: true,
)

neatvnc_dep = declare_dependency(
	include_directories: inc,
	link_with: neatvnc,
)

if libpng.found()
	pngfb = declare_dependency(
		sources: [ 'src/pngfb.c' ],
		dependencies: libpng
	)
endif

gen_test_image = [python3, files('scripts/gen-test-image.py')]
rle_test_image = custom_target('rle-test-image',
	output: 'rle-test-image.png',
	command: [ gen_test_image, '@OUTPUT@' ]
)

if get_option('examples')
	subdir('examples')
endif

if get_option('benchmarks')
	subdir('bench')
endif

if get_option('tests')
	subdir('test')
endif

install_headers('include/neatvnc.h')

pkgconfig = import('pkgconfig')
pkgconfig.generate(
	libraries: neatvnc,
	version: meson.project_version(),
	filebase: meson.project_name(),
	name: meson.project_name(),
	description: 'A Neat VNC server library'
)
