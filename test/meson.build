# So we don't have to reorganize the entire directory tree.
incdir = include_directories('../')
outdir = join_paths(build_root, 'test', 'out')
refdir = ''

# Convenient testing libraries. An adhoc collection of
# mpv objects that test_utils.c needs. Stuff will probably
# break if core things are carelessly moved around.
test_utils_args = []
test_utils_files = [
    'audio/chmap.c',
    'audio/format.c',
    'common/common.c',
    'misc/bstr.c',
    'misc/dispatch.c',
    'misc/json.c',
    'misc/language.c',
    'misc/node.c',
    'misc/path_utils.c',
    'misc/random.c',
    'misc/thread_tools.c',
    'options/m_config_core.c',
    'options/m_config_frontend.c',
    'options/m_option.c',
    'osdep/io.c',
    'osdep/timer.c',
    timer_source,
    'ta/ta.c',
    'ta/ta_talloc.c',
    'ta/ta_utils.c'
]

test_utils_deps = [libavutil, libm]

if win32
    test_utils_files += 'osdep/windows_utils.c'
endif

if features['pthread-debug']
    test_utils_files += 'osdep/threads-posix.c'
endif

# The zimg code requires using threads.
if not features['win32-threads']
    test_utils_deps += pthreads
endif

if features['win32-desktop']
    test_utils_deps += [cc.find_library('imm32'),
                        cc.find_library('pathcch'),
                        cc.find_library('winmm')]
endif
test_utils_objects = libmpv.extract_objects(test_utils_files)
test_utils = static_library('test-utils', 'test_utils.c', include_directories: incdir,
                            c_args: test_utils_args, objects: test_utils_objects,
                            dependencies: test_utils_deps)

# For getting imgfmts and stuff.
img_utils_files = [
    'misc/thread_pool.c',
    'video/csputils.c',
    'video/fmt-conversion.c',
    'video/img_format.c',
    'video/mp_image.c',
    'video/sws_utils.c'
]
if features['zimg']
    img_utils_files += ['video/repack.c', 'video/zimg.c']
endif

img_utils_objects = libmpv.extract_objects(img_utils_files)
img_utils = static_library('img-utils', 'img_utils.c', include_directories: incdir,
                           dependencies: [libavcodec, libplacebo], objects: img_utils_objects)

# The actual tests.
if features['alsa']
    ao_alsa = executable('ao-alsa', 'ao_alsa.c', include_directories: [incdir, incdir_public],
                         objects: libmpv.extract_all_objects(recursive: true),
                         dependencies: dependencies)
    test('ao-alsa', ao_alsa)
endif

chmap_files = [
    'audio/chmap_avchannel.c',
    'audio/chmap_sel.c',
]
chmap_objects = libmpv.extract_objects(chmap_files)
chmap = executable('chmap', 'chmap.c', include_directories: incdir,
                   dependencies: [libavutil], objects: chmap_objects,
                   link_with: test_utils)
test('chmap', chmap)

swresample_files = [
    'audio/aframe.c',
    'audio/chmap_avchannel.c',
    'audio/fmt-conversion.c',
    'demux/packet.c',
    'demux/packet_pool.c',
    'filters/f_swresample.c',
    'filters/filter.c',
    'filters/frame.c',
]
swresample_objects = libmpv.extract_objects(swresample_files)
swresample = executable('swresample', 'swresample.c', include_directories: incdir,
                        dependencies: [libavcodec, libavutil, libswresample, libplacebo],
                        objects: swresample_objects, link_with: [img_utils, test_utils])
test('swresample', swresample)

gl_video_objects = libmpv.extract_objects('video/out/gpu/ra.c',
                                          'video/out/gpu/utils.c',
                                          'video/out/filter_kernels.c')
gl_video = executable('gl-video', 'gl_video.c', objects: gl_video_objects,
                      dependencies: [libavutil, libplacebo], include_directories: incdir,
                      link_with: [img_utils, test_utils])
test('gl-video', gl_video)

json = executable('json', 'json.c', include_directories: [incdir, incdir_public], link_with: test_utils)
test('json', json)

linked_list = executable('linked-list', files('linked_list.c'), include_directories: incdir)
test('linked-list', linked_list)

timer = executable('timer', files('timer.c'), include_directories: incdir, link_with: test_utils)
test('timer', timer)

starfish_clock = executable('starfish-clock', 'starfish_clock.c', include_directories: incdir)
test('starfish-clock', starfish_clock)

format = executable('format', files('format.c'), include_directories: incdir, link_with: test_utils)
test('format', format)

language = executable('language', files('language.c'), include_directories: incdir, link_with: test_utils)
test('language', language)

codepoint_width = executable('codepoint-width', files('codepoint_width.c'),
                             objects: libmpv.extract_objects('misc/codepoint_width.c'),
                             include_directories: incdir, link_with: test_utils)
test('codepoint-width', codepoint_width)

sub_recolor = executable('sub-recolor', files('sub_recolor.c'), include_directories: incdir,
                         objects: libmpv.extract_objects('sub/sub_recolor.c'),
                         link_with: test_utils)
test('sub-recolor', sub_recolor)
sub_sdf_scale = executable('sub-sdf-scale', files('sub_sdf_scale.c'),
                           include_directories: incdir,
                           objects: libmpv.extract_objects('sub/sub_sdf_scale.c'),
                           link_with: test_utils)
test('sub-sdf-scale', sub_sdf_scale)


sub_ass_color = executable('sub-ass-color', files('sub_ass_color.c'),
                           include_directories: incdir,
                           dependencies: libass,
                           objects: libmpv.extract_objects('sub/sub_ass_color.c'),
                           link_with: test_utils)
test('sub-ass-color', sub_ass_color)

sub_image_geometry = executable('sub-image-geometry', files('sub_image_geometry.c'),
                                include_directories: incdir,
                                dependencies: libplacebo,
                                objects: libmpv.extract_objects(
                                    'sub/sub_image_geometry.c',
                                    'sub/sub_image_segmentation.c'),
                                link_with: test_utils)
test('sub-image-geometry', sub_image_geometry)

paths_objects = libmpv.extract_objects('options/path.c', path_source)
paths = executable('paths', 'paths.c', include_directories: incdir,
                   objects: paths_objects, link_with: test_utils)
test('paths', paths)

if features['libcurl']
    curl_budget = executable('curl-budget', files('curl_budget.c', '../stream/curl_budget.c'), include_directories: incdir)
    test('curl-budget', curl_budget)
    curl_range = executable('curl-range', files('curl_range.c', '../stream/curl_range.c'), include_directories: incdir)
    test('curl-range', curl_range)
    curl_controller = executable('curl-controller', files('curl_controller.c', '../stream/curl_controller.c'), include_directories: incdir, dependencies: libm)
    test('curl-controller', curl_controller)
    curl_home = executable('curl-home', files('curl_home.c'), include_directories: incdir)
    test('curl-home', curl_home)
    curl_policy = executable('curl-policy', files('curl_policy.c', '../stream/curl_policy.c'), include_directories: incdir, dependencies: libm)
    test('curl-policy', curl_policy)
    avio_crypto_objects = libmpv.extract_objects('demux/avio_crypto.c')
    avio_crypto = executable('avio-crypto', files('avio_crypto.c'),
                             include_directories: incdir,
                             dependencies: [libavformat, libavutil],
                             objects: avio_crypto_objects,
                             link_with: test_utils)
    test('avio-crypto', avio_crypto)
endif

if get_option('libmpv')
    file = join_paths(source_root, 'etc', 'mpv-icon-8bit-16x16.png')

    exe = executable('libmpv-test-file-loading', 'libmpv_test_file_loading.c',
                     include_directories: incdir, dependencies: libmpv_dep)
    test('libmpv-test-file-loading', exe, args: file, suite: 'libmpv')

    exe = executable('libmpv-test-lavfi-complex', 'libmpv_test_lavfi_complex.c',
                     include_directories: incdir, dependencies: libmpv_dep)
    test('libmpv-test-lavfi-complex', exe, args: file, suite: 'libmpv')

    exe = executable('libmpv-test-options', 'libmpv_test_options.c',
                     include_directories: incdir, dependencies: libmpv_dep)
    test('libmpv-test-options', exe, suite: 'libmpv')

    exe = executable('libmpv-test-aes-ctr', 'libmpv_test_aes_ctr.c',
                     include_directories: incdir,
                     dependencies: [libmpv_dep, libavutil])
    test('libmpv-test-aes-ctr', exe, suite: 'libmpv')

    # Old versions of ffmpeg are bugged when setting forced tracks and older
    # versions of meson don't support the custom version checking argument.
    if meson.version().version_compare('>= 1.5.0')
        ffmpeg = find_program('ffmpeg', required: false, version: '>= 6.1', version_argument: '-version')
        if ffmpeg.found()
            subdir('samples')
        endif
    endif

    exe = executable('libmpv-encode', 'libmpv_encode.c',
                     include_directories: incdir, dependencies: libmpv_dep)
    test('libmpv-encode', exe, suite: 'libmpv')

    mpvlib = libmpv
    shared = get_option('default_library') == 'shared'
    if get_option('default_library') == 'both'
        mpvlib = libmpv.get_shared_lib()
        shared = true
    endif
    if shared
        exe = executable('libmpv-lifetime', sources: 'libmpv_lifetime.c',
                         include_directories: incdir_public)
        test('libmpv-lifetime', exe, depends: mpvlib, suite: 'libmpv')
        address_sanitized = get_option('b_sanitize').split(',').contains('address')
        # ctypes needs the target ABI and a sanitizer that can initialize
        # before Python and its dependencies. The Windows and FreeBSD jobs
        # exercise this test with an uninstrumented shared library.
        ctypes_asan_unsupported = address_sanitized and host_machine.system() in ['windows', 'freebsd']
        if features['libcurl'] and not meson.is_cross_build() and not ctypes_asan_unsupported
            transport_env = environment()
            if host_machine.system() == 'linux' and address_sanitized
                # Python loads libmpv with ctypes. Preload the compiler's ASan
                # runtime so it initializes before Python and the shared library.
                arch = host_machine.cpu_family() == 'x86' ? 'i386' : host_machine.cpu_family()
                runtime = cc.get_id() == 'gcc' ? 'libasan.so' : 'libclang_rt.asan-' + arch + '.so'
                asan = run_command(cc.cmd_array(), '-print-file-name=' + runtime, check: true).stdout().strip()
                if not import('fs').is_file(asan)
                    error('ASan runtime for curl-transport not found: ' + asan)
                endif
                transport_env.prepend('LD_PRELOAD', asan, separator: ':')
            endif
            # Twenty minutes of playback, mostly waiting. Each part has its
            # own servers and takes up to 90 s on a desktop.
            transport_parts = ['alone']
            foreach n : range(1, 17)
                transport_parts += '@0@/16'.format(n)
            endforeach
            foreach part : transport_parts
                test('curl-transport-' + part.replace('/', '-of-'), python,
                     args: [files('curl_transport.py'), '--libmpv', mpvlib.full_path(), '--part', part],
                     depends: mpvlib, env: transport_env, suite: 'libmpv', timeout: 400,
                     is_parallel: part != 'alone')
            endforeach
            test('byte-profile', python,
                 args: [files('byte_profile.py'), '--libmpv', mpvlib.full_path()],
                 depends: mpvlib, env: transport_env, suite: 'libmpv', timeout: 120)
        endif
    endif
endif

# Supported libavutil versions that work with these tests.
# Will need to be manually updated when ffmpeg adds/removes more formats in the future.
if libavutil.version().version_compare('>= 60.8.100') and libavutil.version().version_compare('< 61.0.100')
    refdir = join_paths(source_root, 'test', 'ref', 'ffmpeg8')
elif libavutil.version().version_compare('>= 59.0.100') and libavutil.version().version_compare('< 60.0.100')
    refdir = join_paths(source_root, 'test', 'ref', 'ffmpeg7')
elif libavutil.version().version_compare('>= 58.27.100') and libavutil.version().version_compare('< 59.0.100')
    refdir = join_paths(source_root, 'test', 'ref', 'ffmpeg6')
endif

if refdir != ''
# The CI can randomly fail if libavutil isn't explicitly linked again here.
    img_format = executable('img-format', 'img_format.c', include_directories: incdir,
                            dependencies: [libavutil, libplacebo], link_with: [img_utils, test_utils])
    test('img-format', img_format, args: [refdir, outdir], suite: 'ffmpeg')


    scale_sws_objects = libmpv.extract_objects('video/image_writer.c',
                                               'video/repack.c')
    scale_sws = executable('scale-sws', ['scale_sws.c', 'scale_test.c'], include_directories: incdir,
                           objects: scale_sws_objects, dependencies: [libavutil, libavformat, libswscale, jpeg, zimg, libplacebo],
                           link_with: [img_utils, test_utils])
    test('scale-sws', scale_sws, args: [refdir, outdir], suite: 'ffmpeg')

    if features['zimg']
        repack_objects = libmpv.extract_objects('sub/draw_bmp.c')
        repack = executable('repack', 'repack.c', include_directories: incdir, objects: repack_objects,
                            dependencies: [libavutil, libswscale, zimg, libplacebo], link_with: [img_utils, test_utils])
        test('repack', repack, args: [refdir, outdir], suite: 'ffmpeg')

        scale_zimg_objects = libmpv.extract_objects('video/image_writer.c')
        scale_zimg = executable('scale-zimg', ['scale_test.c', 'scale_zimg.c'], include_directories: incdir,
                                objects: scale_zimg_objects, dependencies:[libavutil, libavformat, libswscale, jpeg, zimg, libplacebo],
                                link_with: [img_utils, test_utils])
        test('scale-zimg', scale_zimg, args: [refdir, outdir], suite: 'ffmpeg')
    endif
endif

if host_machine.system() == 'linux' and not meson.is_cross_build()
    if add_languages('cpp', native: false, required: false)
        subdir('starfish')
    endif
endif
