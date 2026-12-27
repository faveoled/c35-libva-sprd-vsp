project('libva-sprd-vsp', 'c',
  version : '0.1.0',
  license : 'MIT',
  default_options : [
    'c_std=gnu11',
    'warning_level=2',
    'buildtype=release',
  ],
)

cc = meson.get_compiler('c')
add_project_arguments(
  '-D_GNU_SOURCE',
  '-fvisibility=hidden',
  language : 'c',
)

inc_src = include_directories('src')

if get_option('build_driver')
  dep_libva = dependency('libva', version : '>= 1.14.0', required : true)
  dep_threads = dependency('threads')
  dep_dl = cc.find_library('dl', required : false)

  driver_dir = get_option('driver_dir')
  if driver_dir == ''
    driver_dir = dep_libva.get_variable(
      pkgconfig : 'driverdir',
      default_value : join_paths(get_option('libdir'), 'dri'),
    )
  endif

  driver_sources = files(
    'src/vsp_drv.c',
    'src/h264_bitstream.c',
    'src/hevc_bitstream.c',
    'src/vsp_backend.c',
  )

  sprd_vsp_drv = shared_module('sprd_vsp_drv_video',
    driver_sources,
    name_prefix : '',
    include_directories : inc_src,
    dependencies : [dep_libva, dep_threads, dep_dl],
    install : true,
    install_dir : driver_dir,
  )

  if get_option('install_symlinks')
    foreach alias : ['sprd_drv_video.so', 'panfrost_drv_video.so']
      install_symlink(alias,
        pointing_to : 'sprd_vsp_drv_video.so',
        install_dir : driver_dir,
      )
    endforeach
  endif
endif

if get_option('build_tests')
  test_h264 = executable('test_h264_bitstream',
    files(
      'src/h264_bitstream.c',
      'tests/test_h264_bitstream.c',
    ),
    include_directories : inc_src,
    c_args : ['-DH264_BITSTREAM_STANDALONE'],
  )
  test('h264_bitstream', test_h264)

  test_hevc = executable('test_hevc_bitstream',
    files(
      'src/hevc_bitstream.c',
      'tests/test_hevc_bitstream.c',
    ),
    include_directories : inc_src,
  )
  test('hevc_bitstream', test_hevc)
endif

parsers = dependency('gstreamer-codecparsers-1.0', version : '>=1.28',
                     required : get_option('hevc_inline'))
if parsers.found()
  executable('p30-hevc-inline', 'tools/p30-hevc-inline.c',
             dependencies : parsers, install : true)
endif
