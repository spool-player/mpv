# Create core video, audio, and subtitle streams to construct files out of.
video = custom_target('video.mkv',
    output: 'video.mkv',
    command: [ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i',
              'testsrc=duration=2:size=1280x720', '-c:v', 'mpeg2video', '@OUTPUT@'],
)

audio = custom_target('audio.flac',
    output: 'audio.flac',
    command: [ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i',
              'sine=frequency=1000:duration=2', '@OUTPUT@'],
)

seek_restart_sample = custom_target('seek-restart.mkv',
    output: 'seek-restart.mkv',
    depends: [video, audio],
    command: [ffmpeg, '-v', 'error', '-y', '-i', video,
              '-itsoffset', '0.003', '-i', audio, '-map', '0:v:0',
              '-map', '1:a:0', '-c', 'copy', '@OUTPUT@'],
)

sub = join_paths(source_root, 'test', 'samples', 'sub.srt')
img_sub = join_paths(source_root, 'test', 'samples', 'img_sub.idx')

common_args = ['-v', 'error', '-y', '-i', video, '-i', audio,
               '-f', 'srt', '-i', sub, '-c', 'copy',
              '-metadata:s:s:0', 'language=eng']

samples = {
    'eng_default.mkv':
        [ffmpeg, common_args, '-disposition:s:0', 'default', '@OUTPUT@'],
    'eng_default_forced.mkv':
        [ffmpeg, common_args, '-disposition:s:0', 'default+forced', '@OUTPUT@'],
    'eng_forced_matching_audio.mkv':
        [ffmpeg, common_args, '-metadata:s:a:0', 'language=eng',
         '-disposition:s:0', 'forced', '@OUTPUT@'],
    'eng_forced_matching_audio_region.mkv':
        [ffmpeg, common_args, '-metadata:s:a:0', 'language=en-US',
         '-disposition:s:0', 'forced', '@OUTPUT@'],
    'eng_forced_no_matching_audio.mkv':
        [ffmpeg, common_args, '-disposition:s:0', 'forced', '@OUTPUT@'],
    'eng_forced_always_audio.mkv':
        [ffmpeg, common_args, '-metadata:s:a:0', 'language=ger',
         '-disposition:s:0', 'forced', '@OUTPUT@'],
    'eng_no_default.mkv':
        [ffmpeg, common_args, '@OUTPUT@'],
    'locale.mkv':
        [ffmpeg, '-v', 'error', '-y', '-i', video, '-i', audio, '-f', 'srt', '-i', sub, '-i', sub,
         '-c', 'copy', '-map', '0:0', '-map', '1:0', '-map', '2:0', '-map', '3:0', '-metadata:s:s:0',
         'language=ger', '-metadata:s:s:1', 'language=eng', '-disposition:s:0', 'default',
         '-disposition:s:1', 'default', '@OUTPUT@'],
    'locale_forced.mkv':
        [ffmpeg, '-v', 'error', '-y', '-i', video, '-i', audio, '-f', 'srt', '-i', sub, '-i', sub,
         '-c', 'copy', '-map', '0:0', '-map', '1:0', '-map', '2:0', '-map', '3:0', '-metadata:s:s:0',
         'language=ger', '-metadata:s:s:1', 'language=eng', '-disposition:s:0', 'default+forced',
         '-disposition:s:1', 'default+forced', '@OUTPUT@'],
    'locale_complex.mkv':
        [ffmpeg, '-v', 'error', '-y', '-i', video, '-i', audio, '-f', 'srt', '-i', sub, '-c', 'copy',
         '-map', '0:0', '-map', '1:0', '-map', '1:0', '-map', '1:0', '-map', '1:0',
         '-map', '2:0', '-map', '2:0', '-map', '2:0', '-map', '2:0', '-map', '2:0', '-map', '2:0',
         '-metadata:s:a:0', 'language=eng', '-metadata:s:a:1', 'language=jpn',
         '-metadata:s:a:2', 'language=ger', '-metadata:s:a:3', 'language=pol',
         '-metadata:s:s:0', 'language=eng', '-metadata:s:s:1', 'language=jpn', '-metadata:s:s:2', 'language=pol',
         '-metadata:s:s:3', 'language=eng', '-metadata:s:s:4', 'language=ger', '-metadata:s:s:5', 'language=eng',
         '-disposition:s:1', 'forced', '-disposition:s:2', 'default+forced', '-disposition:s:3', 'default+forced',
         '-disposition:s:4', 'default', '-disposition:s:5', 'default+forced', '@OUTPUT@'],
    'multilang.mkv':
        [ffmpeg, '-v', 'error', '-y', '-i', video, '-i', audio, '-i', audio, '-i', audio, '-i', audio,
         '-f', 'srt', '-i', sub, '-i', sub, '-i', sub, '-i', sub, '-c', 'copy', '-map', '0:0',
         '-map', '1:0', '-map', '2:0', '-map', '3:0', '-map', '4:0', '-map', '5:0',
         '-map', '6:0', '-map', '7:0', '-map', '8:0', '-metadata:s:a:0', 'language=eng',
         '-metadata:s:a:1', 'language=jpn', '-metadata:s:a:2', 'language=ger', '-metadata:s:a:3',
         'language=pol', '-metadata:s:s:0', 'language=eng', '-metadata:s:s:1', 'language=jpn',
         '-metadata:s:s:2', 'language=ger', '-metadata:s:s:3', 'language=pol', '-disposition:s:0',
         'default+forced', '-disposition:s:1', 'forced', '-disposition:s:2', 'default', '@OUTPUT@'],
    'multilang2.mkv':
        [ffmpeg, '-v', 'error', '-y', '-i', video, '-i', audio, '-i', audio, '-f', 'srt', '-i', sub,
         '-i', sub, '-i', sub, '-i', sub, '-c', 'copy', '-map', '0:0', '-map', '1:0', '-map', '2:0',
         '-map', '3:0', '-map', '4:0', '-map', '5:0', '-map', '6:0', '-metadata:s:a:0', 'language=eng',
         '-metadata:s:a:1', 'language=jpn', '-metadata:s:s:0', 'language=jpn', '-metadata:s:s:1',
         'language=eng', '-metadata:s:s:2', 'language=eng', '-metadata:s:s:3', 'language=eng',
         '-disposition:s:0', 'default', '-disposition:s:1', 'forced', '-disposition:s:3', 'default',
         '@OUTPUT@'],
    'multiprogram.ts':
        [ffmpeg, '-v', 'error', '-y', '-i', video, '-f', 'vobsub', '-i', img_sub,
         '-c:v', 'copy', '-c:s', 'dvbsub', '-map', '0:0', '-map', '1:0', '-map', '0:0', '-map', '1:0', '-map', '1:0',
         '-metadata:s:s:0', 'language=eng', '-metadata:s:s:1', 'language=jpn', '-metadata:s:s:2', 'language=fra',
         '-program', 'program_num=1:st=0:st=1:st=4', '-program', 'program_num=2:st=2:st=3:st=4', '@OUTPUT@'],
}

foreach name, cmd: samples
    target = custom_target(name,
        output: name,
        depends: [video, audio],
        command: cmd,
    )
    env = name.startswith('locale') ? 'LANG=C' : []
    testname = 'libmpv-test-' + name
    exe = executable(testname, '../libmpv_test_track_selection.c',
                     include_directories: incdir, dependencies: libmpv_dep)
    test(testname, exe, args: [name, target.full_path()],
         depends: target, env: env, suite: 'libmpv')
endforeach

seek_restart = executable('libmpv-test-seek-restart', '../libmpv_test_seek_restart.c',
                          include_directories: incdir, dependencies: libmpv_dep)
test('libmpv-test-seek-restart', seek_restart,
     args: seek_restart_sample.full_path(), depends: seek_restart_sample,
     suite: 'libmpv')

# A long line every 30 seconds, and one that changes every second.
write_srt = '''
import sys
step, length = int(sys.argv[2]), int(sys.argv[3])
with open(sys.argv[1], 'w') as f:
    for t in range(5, 115, step):
        start, end = ('00:%02d:%02d,000' % divmod(x, 60) for x in (t, t + length))
        print(t, start + ' --> ' + end, 'line %d' % t, '', sep=chr(10), file=f)
'''

sub_long = custom_target('sub-long.srt', output: 'sub-long.srt',
    command: [python, '-c', write_srt, '@OUTPUT@', '30', '12'])
sub_dense = custom_target('sub-dense.srt', output: 'sub-dense.srt',
    command: [python, '-c', write_srt, '@OUTPUT@', '1', '1'])

sub_cache_sample = custom_target('subtitle-cache.mkv',
    output: 'subtitle-cache.mkv',
    depends: [sub_long, sub_dense],
    command: [ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc=duration=120:size=128x72',
              '-f', 'lavfi', '-i', 'sine=frequency=1000:duration=120:sample_rate=8000',
              '-i', sub_long, '-i', sub_dense,
              '-map', '0', '-map', '1', '-map', '2', '-map', '3', '-g', '25',
              '-c:v', 'mpeg2video', '-c:a', 'flac', '-c:s', 'srt', '@OUTPUT@'],
)

subtitle_cache = executable('libmpv-test-subtitle-cache', '../libmpv_test_subtitle_cache.c',
                            include_directories: incdir, dependencies: libmpv_dep)
test('libmpv-test-subtitle-cache', subtitle_cache,
     args: sub_cache_sample.full_path(), depends: sub_cache_sample,
     suite: 'libmpv', timeout: 60)

render_timeout = executable('libmpv-test-render-timeout', '../libmpv_render_timeout.c',
                            include_directories: incdir, dependencies: libmpv_dep)
test('libmpv-test-render-timeout', render_timeout,
     args: video.full_path(), depends: video, suite: 'libmpv')


sdh_default = join_paths(source_root, 'test', 'samples', 'sdh_default.srt')
sdh_mixed = join_paths(source_root, 'test', 'samples', 'sdh_mixed.srt')
sdh_all = join_paths(source_root, 'test', 'samples', 'sdh_all.srt')
sdh_mismatch = join_paths(source_root, 'test', 'samples', 'sdh_mismatch.srt')
sdh_null = join_paths(source_root, 'test', 'samples', 'sdh_null.srt')
sdh_null_text = join_paths(source_root, 'test', 'samples', 'sdh_null_text.srt')

patch_null = '''
import subprocess, sys
out, needle, pos = sys.argv[1], sys.argv[2].encode(), int(sys.argv[3])
subprocess.check_call(sys.argv[4:])
with open(out, 'r+b') as f:
    data = f.read()
    f.seek(0)
    f.write(data.replace(needle, needle[:pos] + bytes(1) + needle[pos + 1:], 1))
'''

sdh_samples = {
    'sdh_default':
        [ffmpeg, '-v', 'error', '-y', '-i', audio, '-f', 'srt',
        '-i', sdh_default, '-map', '0:0', '-map', '1:0', '-disposition:s:0',
        'default', '@OUTPUT@'],
    'sdh_mixed':
        [ffmpeg, '-v', 'error', '-y', '-i', audio, '-f', 'srt',
        '-i', sdh_mixed, '-map', '0:0', '-map', '1:0', '-disposition:s:0',
        'default', '@OUTPUT@'],
    'sdh_all':
        [ffmpeg, '-v', 'error', '-y', '-i', audio, '-f', 'srt',
        '-i', sdh_all, '-map', '0:0', '-map', '1:0', '-disposition:s:0',
        'default', '@OUTPUT@'],
    'sdh_mismatch':
        [ffmpeg, '-v', 'error', '-y', '-i', audio, '-f', 'srt',
        '-i', sdh_mismatch, '-map', '0:0', '-map', '1:0', '-disposition:s:0',
        'default', '@OUTPUT@'],
    'sdh_null':
        [python, '-c', patch_null, '@OUTPUT@', '0,0,Default,,', '7',
        ffmpeg, '-v', 'error', '-y', '-i', audio, '-f', 'srt',
        '-i', sdh_null, '-map', '0:0', '-map', '1:0', '-disposition:s:0',
        'default', '@OUTPUT@'],
    'sdh_null_text':
        [python, '-c', patch_null, '@OUTPUT@', 'real text', '4',
        ffmpeg, '-v', 'error', '-y', '-i', audio, '-f', 'srt',
        '-i', sdh_null_text, '-map', '0:0', '-map', '1:0', '-disposition:s:0',
        'default', '@OUTPUT@'],
}

foreach name, cmd: sdh_samples
    target = custom_target(name,
        output: name + '.mkv',
        depends: [audio],
        command: cmd,
    )
    defaultname = 'libmpv-test-' + name
    exe = executable(defaultname, '../libmpv_test_sdh_filter.c',
                     include_directories: incdir, dependencies: libmpv_dep)
    hardername = 'libmpv-test-' + name + '_harder'
    test(defaultname, exe, args: [name, target.full_path()],
         depends: target, suite: 'libmpv')
    test(hardername, exe, args: [name, target.full_path(), 'yes'],
         depends: target, suite: 'libmpv')
endforeach
