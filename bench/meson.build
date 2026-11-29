if libpng.found()
	executable('encoder-bench', 'encoder-bench.c',
		include_directories: inc,
		dependencies: [ neatvnc_internal_dep, pngfb ],
	)

endif

if libpng.found() and libsixel.found()
	executable('compositor-bench', 'compositor-bench.c',
		include_directories: inc,
		dependencies: [ neatvnc_internal_dep, pngfb, libsixel ],
	)
endif

executable('parallel-deflate', 'parallel-deflate-bench.c',
        include_directories: inc,
	dependencies: neatvnc_internal_dep,
)

executable('pixel-conversion-bench', 'pixel-conversion-bench.c',
	include_directories: inc,
	dependencies: neatvnc_internal_dep,
)

executable('damage-refinery-bench', 'damage-refinery-bench.c',
	include_directories: inc,
	dependencies: neatvnc_internal_dep,
)
