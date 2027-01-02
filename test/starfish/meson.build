# Build the real session and SDK adapter against a small stand-in on Linux.
session = executable('starfish-session', 'session.cpp',
                     '../../video/out/starfish/starfish_backend.cpp',
                     '../../video/out/starfish/starfish_ctx.cpp',
                     '../../video/out/starfish/starfish_json.cpp',
                     include_directories: [incdir, incdir_public],
                     dependencies: [libavcodec, libavutil, libplacebo, pthreads],
                     link_with: test_utils)
foreach scenario : [
    'still', 'skip-still', 'dry', 'dry-control', 'dry-stale', 'dry-start', 'dry-debt', 'dry-sdk', 'dry-seek', 'dry-audio-empty',
    'rate', 'refused', 'ignored', 'ignored-always', 'superseded', 'rate-play', 'rate-seek',
    'rate-error',
    'no-audio', 'audio-open-failed',
    'smoke', 'late', 'feed-error', 'load-error', 'acb', 'play-error', 'pause-error',
    'seek-pause-error', 'seek-gap', 'backward', 'second', 'eos-error', 'empty', 'short', 'late-eos', 'unload-delay',
]
    test('starfish-' + scenario, session, args: [scenario], timeout: 10)
endforeach
