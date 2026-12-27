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
                        cc.find_library('ntdll'),
                        cc.find_library('pathcch')]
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
                                          'video/out/gpu/utils.c')
gl_video = executable('gl-video', 'gl_video.c', objects: gl_video_objects,
                      dependencies: [libavutil, libplacebo], include_directories: incdir,
                      link_with: [img_utils, test_utils])
test('gl-video', gl_video)

aspect_objects = libmpv.extract_objects('video/out/aspect.c')
aspect = executable('aspect', 'aspect.c', objects: aspect_objects,
                    dependencies: [libavutil, libplacebo],
                    include_directories: incdir,
                    link_with: [img_utils, test_utils])
test('aspect', aspect)

json = executable('json', 'json.c', include_directories: [incdir, incdir_public], link_with: test_utils)
test('json', json)

linked_list = executable('linked-list', files('linked_list.c'), include_directories: incdir)
test('linked-list', linked_list)

dxgi_present_sync = executable('dxgi-present-sync',
                               files('../video/out/dxgi_present_sync.c',
                                     'dxgi_present_sync.c'),
                               include_directories: incdir,
                               link_with: test_utils)
test('dxgi-present-sync', dxgi_present_sync)

dxgi_vsync = executable('dxgi-vsync',
                        files('../video/out/dxgi_vsync.c',
                              'dxgi_vsync.c'),
                        include_directories: incdir,
                        link_with: test_utils)
test('dxgi-vsync', dxgi_vsync)

frame_slots = executable('frame-slots', files('frame_slots.c'),
                         include_directories: incdir,
                         dependencies: libplacebo,
                         link_with: test_utils)
test('frame-slots', frame_slots)

late_frames = executable('late-frames', files('late_frames.c',
                                              '../video/out/late_frames.c'),
                         include_directories: incdir,
                         dependencies: libplacebo,
                         link_with: test_utils)
test('late-frames', late_frames)

paused_refresh = executable('paused-refresh',
                            files('paused_refresh.c',
                                  '../video/out/paused_refresh.c'),
                            include_directories: incdir,
                            link_with: test_utils)
test('paused-refresh', paused_refresh)

if features['d3d11']
    # Not a test, TOOLS/d3d12-acceptance.py runs it next to its measurements.
    executable('present-control', 'present_control.c',
               dependencies: [cc.find_library('d3d11'), cc.find_library('dxgi'),
                              cc.find_library('dxguid'), cc.find_library('user32')])
endif

av_phase = executable('av-phase', files('av_phase.c'),
                      include_directories: incdir, link_with: test_utils)
test('av-phase', av_phase)

fg_model = executable('fg-model',
                      files('../video/out/fg/model.c',
                            'fg_model.c'),
                      include_directories: incdir,
                      link_with: test_utils)
test('fg-model', fg_model)

# Defines the libplacebo timer functions itself, so take only its headers.
fg_timing = executable('fg-timing',
                       files('../video/out/fg/timing.c',
                             'fg_timing.c'),
                       include_directories: incdir,
                       dependencies: libplacebo.partial_dependency(
                           compile_args: true, includes: true),
                       link_with: test_utils)
test('fg-timing', fg_timing)

fg_governor = executable('fg-governor',
                         files('../video/out/fg/governor.c',
                               'fg_governor.c'),
                         include_directories: incdir,
                         link_with: test_utils)
test('fg-governor', fg_governor)

w32_edid = executable('w32-edid',
                      files('../video/out/win32/edid.c',
                            'w32_edid.c'),
                      include_directories: incdir,
                      link_with: test_utils)
test('w32-edid', w32_edid)

# Packed VRR range snapshot + monitor identity table (pure helpers shared
# with w32_common.c): layout boundaries, validate-before-cast, clamping,
# identity stability across hotplug-style key churn.
w32_vrr_snapshot = executable('w32-vrr-snapshot',
                              files('../video/out/win32/vrr_snapshot.c',
                                    'w32_vrr_snapshot.c'),
                              include_directories: incdir,
                              link_with: test_utils)
test('w32-vrr-snapshot', w32_vrr_snapshot)

d3d12_vrr = executable('d3d12-vrr',
                       files('../video/out/d3d12/vrr.c',
                             'd3d12_vrr.c'),
                       include_directories: incdir,
                       link_with: test_utils)
test('d3d12-vrr', d3d12_vrr)

vrr_report = executable('vrr-report',
                        files('../video/out/d3d12/vrr_events.c',
                              '../video/out/d3d12/vrr_report.c',
                              'vrr_report.c'),
                        include_directories: incdir,
                        dependencies: [cc.find_library('advapi32'),
                                       cc.find_library('dwmapi'),
                                       cc.find_library('dxguid'),
                                       cc.find_library('user32')],
                        link_with: test_utils)
test('vrr-report', vrr_report)

display_sim = executable('display-sim', files('../video/out/d3d12/display_sim.c',
                                              '../video/out/d3d12/vrr.c',
                                              '../video/out/dxgi_vsync.c',
                                              'display_sim.c'),
                         include_directories: incdir, link_with: test_utils)
test('display-sim', display_sim)

deinterlace_queue = executable('deinterlace-queue',
    files('deinterlace_queue.c'),
    objects: libmpv.extract_objects('filters/filter.c'),
    include_directories: incdir, dependencies: [libavutil, libplacebo],
    link_with: [img_utils, test_utils])
test('deinterlace-queue', deinterlace_queue)

deinterlace_auto = executable('deinterlace-auto',
    files('deinterlace_auto.c', '../filters/deint_auto.c'),
    include_directories: incdir, link_with: test_utils)
test('deinterlace-auto', deinterlace_auto)

deinterlace_state = executable('deinterlace-state',
    files('deinterlace_state.c', '../filters/deint_auto.c'),
    objects: libmpv.extract_objects('filters/filter.c', 'filters/f_utils.c'),
    include_directories: incdir, dependencies: [libavutil, libplacebo],
    link_with: [img_utils, test_utils])
test('deinterlace-state', deinterlace_state)

if features['d3d-hwaccel']
    d3d11vpp_caps = executable('d3d11vpp-caps', files('d3d11vpp_caps.c'),
        include_directories: incdir, link_with: test_utils)
    test('d3d11vpp-caps', d3d11vpp_caps)
endif

hwdec_pool = executable('hwdec-pool', files('hwdec_pool.c'),
    include_directories: incdir, dependencies: [libavutil],
    link_with: test_utils)
test('hwdec-pool', hwdec_pool)

# Guards the static-pool/no-runtime-reinit contract at the source level; the
# genuine VDCTRL_REINIT and seek keyframe waits must remain intact.
test('decoder-pool-source', python, args: files('test_decoder_pool_source.py'))
test('d3d11va-pool', python, args: files('test_d3d11va_pool.py'))

test('aom-build-patches', python, args: files('test_aom_patches.py'))

# Same for the fix of libxml2's thread test.
test('libxml2-test-patch', python, args: files('test_libxml2_patch.py'))

# Guards build-release.py infrastructure: URL sanitization, branch tracking
# derivation, script-owned patch verification, scratch-git refresh safety.
# Starts hundreds of git processes, so split it up to run in parallel.
foreach shard : ['0', '1', '2', '3']
    test('build-release-infra-' + shard, python,
         args: [files('test_build_release.py'), shard + '/4'], timeout: 120)
endforeach

# Guards the shipped input bindings (release archives install this file as
# mpv\input.conf) against drift, forbidden references and typos.
test('input-conf', python, args: files('test_shipped_input.py'))

# Guards that the man page states the compiled defaults (VANILLA_DEFAULT_EXPECTED)
# for the options this fork adds, instead of the shipped etc/mpv-d3d12.conf values.
test('doc-defaults', python, args: files('test_doc_defaults.py'))

# Guards both directions of the shipped/vanilla manifests and the reduced
# precision of floats printed by --list-options.
test('acceptance-defaults', python, args: files('test_acceptance_defaults.py'))

# Pins the VRR auto acceptance post-checks (per-monitor outcome correlation,
# revert-is-a-failure, log-capture dedup, interval-scoped pacing) against
# synthetic log captures, including duplicated log-file+console captures.
test('d3d12-acceptance-vrr', python, args: files('test_d3d12_acceptance_vrr.py'))

# The rest of the harness: when a case ends, the checks that must not depend on the
# speed of the machine, and the hidden desktop.
test('d3d12-acceptance-harness', python,
     args: files('test_d3d12_acceptance_harness.py'), timeout: 60)

# Guards the shader text that the EWA anti-ringing acceptance cases look for
# against the libplacebo source.
test('acceptance-shader-markers', python,
     args: files('test_acceptance_shader_markers.py'))

# Static guards for the release workflow, the CI simulator and the publish
# script: publish step order, asset layout, permissions, pinned actions,
# ccache shape, tag validation and packaging parity.
test('release-workflow', python, args: files('test_release_workflow.py'))

# Scratch-repository tests for TOOLS/subproject-git.py; they run against
# throwaway repositories in a temp dir and never touch the real checkouts.
test('subproject-git', python, args: files('test_subproject_git.py'))

# Behavioral tests for TOOLS/publish-release.sh against a mocked gh (upload
# before edit, view failure distinction, notes hygiene). Skips when no bash
# is available.
test('publish-release', python, args: files('test_publish_release.py'))

if features['d3d12va']
    # This test uses private headers from our maintained FFmpeg subproject.
    ffmpeg_test_fs = import('fs')
    if libavcodec.type_name() == 'internal' and ffmpeg_test_fs.is_file('../subprojects/ffmpeg/libavcodec/d3d12va_mpeg2.c')
        test('ffmpeg-source-patches', python, args: files('test_ffmpeg_patches.py'))
        ffmpeg_private_inc = include_directories('../subprojects/ffmpeg')
        ffmpeg_mpeg2 = executable('ffmpeg-d3d12-mpeg2',
            files('ffmpeg_d3d12_mpeg2.c'),
            include_directories: ffmpeg_private_inc,
            c_args: ['-DHAVE_AV_CONFIG_H'], dependencies: [libavcodec, libavutil])
        test('ffmpeg-d3d12-mpeg2', ffmpeg_mpeg2)
        # Compiles d3d12va_decode.c itself, so take libavcodec's include paths
        # without linking its copy of the same symbols.
        ffmpeg_reference_only = executable('ffmpeg-d3d12-reference-only',
            files('ffmpeg_d3d12_reference_only.c'),
            include_directories: ffmpeg_private_inc, c_args: ['-DHAVE_AV_CONFIG_H'],
            dependencies: [libavcodec.partial_dependency(compile_args: true, includes: true),
                           libavutil])
        test('ffmpeg-d3d12-reference-only', ffmpeg_reference_only)
    endif
    gpu_deinterlace = executable('gpu-deinterlace',
        files('gpu_deinterlace.c', '../video/filter/d3d12_deinterlace.c',
              '../video/filter/d3d12_vpp.c', '../video/out/placebo/utils.c'),
        include_directories: incdir, dependencies: [libavutil, libavcodec, libplacebo],
        link_with: [img_utils, test_utils])
    test('gpu-deinterlace', gpu_deinterlace, timeout: 60)
endif

if features['d3d12']
    gpu_range_conversion = executable('gpu-range-conversion',
        files('gpu_range_conversion.c', '../video/out/gpu/range_conversion.c'),
        include_directories: incdir, dependencies: libplacebo,
        link_with: test_utils)
    test('gpu-range-conversion', gpu_range_conversion, timeout: 60)
    gpu_scaling = executable('gpu-scaling', files('gpu_scaling.c'),
        include_directories: incdir, dependencies: libplacebo,
        link_with: test_utils)
    test('gpu-scaling', gpu_scaling, timeout: 60)
endif

timer = executable('timer', files('timer.c'), include_directories: incdir, link_with: test_utils)
test('timer', timer)

format = executable('format', files('format.c'), include_directories: incdir, link_with: test_utils)
test('format', format)

language = executable('language', files('language.c'), include_directories: incdir, link_with: test_utils)
test('language', language)

codepoint_width = executable('codepoint-width', files('codepoint_width.c'),
                             objects: libmpv.extract_objects('misc/codepoint_width.c'),
                             include_directories: incdir, link_with: test_utils)
test('codepoint-width', codepoint_width)

paths_objects = libmpv.extract_objects('options/path.c', path_source)
paths = executable('paths', 'paths.c', include_directories: incdir,
                   objects: paths_objects, link_with: test_utils)
test('paths', paths)

if features['libcurl']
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
