pixels = executable('pixels', 'test-pixels.c',
	include_directories: inc,
	dependencies: neatvnc_internal_dep
)
test('pixels', pixels)

base64 = executable('base64', 'test-base64.c',
	include_directories: inc,
	dependencies: neatvnc_internal_dep
)
test('base64', base64)

utf8 = executable('utf8', 'test-utf8.c',
	include_directories: inc,
	dependencies: neatvnc_internal_dep
)
test('utf8', utf8)

http = executable('http', 'test-http.c',
	include_directories: inc,
	dependencies: neatvnc_internal_dep
)
test('http', http)

hash_table = executable('hash-table', 'test-hash-table.c',
	include_directories: inc,
	dependencies: dependencies
)
test('hash-table', hash_table)

if libpng.found()
	precompressor = executable('precompressor', 'test-precompressor.c',
		include_directories: inc,
		dependencies: [ neatvnc_internal_dep, pngfb ],
	)
	test('precompressor', precompressor, args: [ rle_test_image ])

	zrle = executable('zrle', 'test-zrle.c',
		include_directories: inc,
		dependencies: [ neatvnc_internal_dep, pngfb ],
	)
	test('zrle', zrle, args: [ rle_test_image ])
endif

if nettle.found() and python3.found()
	rfb_test_server = executable('rfb-test-server', 'rfb-test-server.c',
		include_directories: inc,
		dependencies: neatvnc_internal_dep,
	)

	test('rfb-handshake', python3,
		args: [files('test_rfb_handshake.py'), rfb_test_server.full_path()],
		depends: [rfb_test_server],
		timeout: 30,
	)
endif
