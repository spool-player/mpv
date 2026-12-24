OPTIONS
``--curl-max-redirects=<0-100>``
    Maximum number of HTTP redirects to follow before reporting an error
    (default: 16).

``--curl-max-retries=<0-100>``
    Number of times a single seekable transfer may be transparently
    re-attempted after a recoverable error (timeout, connection drop,
    HTTP/2 stream reset, ...) before the stream gives up (default: 5).
    Non-seekable transfers cannot be retried and ignore this option.
    Dropped connections back off from 250 ms to 4 seconds. HTTP 429 and 5xx
    responses also retry the initial request and ignore the attempt count.
    They honor Retry-After, limiting a wait to 4 seconds if it would exceed
    the remaining budget. Retries stop after 15 seconds of waiting for data,
    excluding user pauses. A parallel range refused with 429, or with 503
    while other lanes receive data, lowers the concurrency limit. It rises
    one lane at a time, with longer waits on repeated refusals (up to
    30 seconds). For HLS, a missing file or one failed segment is skipped.
    If a different segment also fails, playback reports a network error.

``--curl-connect-timeout=<seconds>``
    TCP/TLS connect timeout in seconds (default: 30, range 0-600). 0 lets
    libcurl use its built-in default. A transfer that then receives nothing
    for ``--network-timeout`` seconds is aborted and retried from the next
    missing byte (see ``--curl-max-retries``).

``--curl-buffer-size=<bytes>``
    Baseline allowance for buffered media data shared by streams in one
    player core (default: 8 MiB, minimum: 32 KiB). The host can grant extra
    memory through ``curl-transport-control``.

``--curl-read-size=<bytes>``
    Preferred libcurl receive buffer size (default: 256KiB, 16KiB to 10MiB).
    Larger values may reduce receive calls, but body write callbacks remain
    capped by libcurl's ``CURL_MAX_WRITE_SIZE``. The easy handles in one multi
    handle share a transfer buffer.

``--curl-max-request-size=<bytes>``
    Limit the size of chunked Range requests for seekable streams (default:
    16 MiB). Set this to 0 to use an open-ended request instead.
    A non-zero value can help with very long-running connections that some
    CDNs or proxies recycle aggressively, and is also a common workaround for
    per-connection bandwidth throttling employed by some CDNs (notably some
    video hosting services), where each individual Range request is served at
    full speed but a single long-lived connection is rate-limited. Ignored for
    non-seekable streams.

``--curl-parallel-requests=<1-16>``
    Hard maximum concurrent requests per stream (default: 4). Requests share one
    worker; HTTP/2 and HTTP/3 can multiplex them over one physical connection.
    All streams share the core's raw-memory allowance. Up to 32 independent
    range descriptors retain only admitted bytes, including across seeks.

``--curl-fixed-requests=<0-16>``
    Fix the request-count target, capped by the maximum above (default: 0,
    automatic). Memory, EOF and protocol safety can reduce the effective count.
    Count restrictions do not disable safety, range or protocol measurements.

``--curl-explore=<yes|no>``
    Permit comfortable-cache comparisons (default: yes). Recovery remains
    enabled. Count comparisons use adjacent equal-byte baseline/candidate/
    baseline intervals; changed paths, retries, pauses and short EOF batches
    invalidate the comparison. The smallest count within 90% of a demonstrated
    matching profile wins near ties. Learning survives seek.

``--curl-http-mode=<auto|tcp|http1|prefer-h3>``
    Automatic starts with negotiated HTTPS HTTP/2 or HTTP/1.1. HTTP/3 requires
    measured path benefit, CPU/crypto, verified batching and admitted UDP buffer
    capacity. TCP disables HTTP/3, HTTP1 forces HTTP/1.1, and prefer-H3 requests
    HTTP/3 with curl's TCP connection race. A sustained HTTP/3 shortfall
    can return this stream to TCP without penalizing future loads. TCP
    can spread large transfers over separate HTTP/2 connections on long
    paths. Plain HTTP always uses HTTP/1.1.

    Protocol failures downgrade an unfinished validated suffix over a fresh
    connection, including one retry beyond the ordinary retry budget. HTTP/3
    falls back to TCP, then failed HTTP/2 falls back to HTTP/1.1. A process-wide
    bounded origin table avoids the failed protocol for ten minutes, without
    persisting or exposing origin addresses. TLS verification remains enabled.

The read-only ``curl-transport-capabilities`` property reports build features.
``curl-transport-metrics/connections`` identifies active sockets by generation.
TCP rows report ``tcp-rtt-ms``, advertised ``receive-window-bytes``, unread
socket data in ``unread-bytes``, and cumulative ``tcp-bytes-received`` and
``tcp-out-of-order-packets`` where the kernel supplies them. Unavailable
readings are -1. Reordering alone does not prove loss. The ``idle-reason``
field is 0 for recent body data, 1 before the first byte, 2 after at least
250 ms without progress, 3 for a full ring and 4 for a discarded warm tail.
On multiplexed connections the lowest code among active requests wins.

``curl-transport-metrics`` reports bounded numeric stream, connection, profile,
origin-cooldown and desired/committed memory state. Socket reservations are
conservative charges and raw-memory limits do not claim to cap process RSS or
curl/TLS/QUIC internals. Embedders configure restrictions, media facts, matching
priors and current-epoch memory grants with ``curl-transport-control`` format 2.
Configure epochs must increase; stale or duplicate controls fail atomically.

DVB
---

``--dvbin-prog=<string>``
    This defines the program to tune to. Usually, you may specify this
    by using a stream URI like ``"dvb://ZDF HD"``, but you can tune to a
    different channel by writing to this property at runtime.
    Also see ``dvbin-channel-switch-offset`` for more useful channel
    switching functionality.

``--dvbin-card=<0-15>``
    Specifies using card number 0-15 (default: 0).

``--dvbin-file=<filename>``
    Instructs mpv to read the channels list from ``<filename>``. The default is
    in the mpv configuration directory (usually ``~/.config/mpv``) with the
    filename ``channels.conf.{sat,sat1,ter,ter1,cbl,atsc,isdbt}`` (based on your
    card type) or ``channels.conf`` as a last resort.
    For cards supporting multiple delivery systems of the same kind, i.e.
    DVB-T/T2 or DVB-S/S2, T2/S2 is assumed, unless the file extension
    is ``ter1`` or ``sat1``.
    Please note that using specific file name with card type is recommended,
    since the legacy channel format is not fully standardized
    so autodetection of the delivery system may fail otherwise.
    For DVB-S/2 cards, a VDR 1.7.x format channel list is recommended
    as it allows tuning to DVB-S2 channels, enabling subtitles and
    decoding the PMT (which largely improves the demuxing).
    Classic mplayer format channel lists are still supported (without
    these improvements), and for other card types, only limited VDR
    format channel list support is implemented (patches welcome).
    For channels with dynamic PID switching or incomplete
    ``channels.conf``, ``--dvbin-full-transponder`` or the magic PID
    ``8192`` are recommended.

``--dvbin-timeout=<seconds>``
    Maximum number of seconds to wait when trying to tune a frequency before
    giving up (default: 30).

``--dvbin-full-transponder=<yes|no>``
    Apply no filters on program PIDs, only tune to frequency and pass full
    transponder to demuxer.
    The player frontend selects the streams from the full TS in this case,
    so the program which is shown initially may not match the chosen channel.
    Switching between the programs is possible by cycling the ``program``
    property.
    This is useful to record multiple programs on a single transponder,
    or to work around issues in the ``channels.conf``.
    It is also recommended to use this for channels which switch PIDs
    on-the-fly, e.g. for regional news.

    Default: ``no``

``--dvbin-channel-switch-offset=<integer>``
    This value is not meant for setting via configuration, but used in channel
    switching. An ``input.conf`` can ``cycle`` this value ``up`` and ``down``
    to perform channel switching. This number effectively gives the offset
    to the initially tuned to channel in the channel list.

    An example ``input.conf`` could contain:
    ``H cycle dvbin-channel-switch-offset up``, ``K cycle dvbin-channel-switch-offset down``


GPU renderer options
-----------------------

The following video options are currently all specific to ``--vo=gpu``,
``--vo=libmpv`` and ``--vo=gpu-next``, which are the only VOs that implement
them.

``--scale=<filter>``
    The filter function to use when upscaling video.

    ``bilinear``
        Bilinear hardware texture filtering (fastest, very low quality). This is
        the default when using the ``fast`` profile.

    ``lanczos``
        Lanczos scaling. Provides good balance between quality and performance.
        This is the default for ``scale``. The number of taps can be controlled
        with ``scale-radius``, but is best left unchanged.

        (This filter is an alias for ``sinc``-windowed ``sinc``)

    ``ewa_lanczos``
        Elliptic weighted average Lanczos scaling. Also known as Jinc.
        Relatively slow, but very good quality. The radius can be controlled
        with ``scale-radius``. Increasing the radius makes the filter sharper
        but adds more ringing.

        (This filter is an alias for ``jinc``-windowed ``jinc``)

    ``ewa_lanczossharp``
        A slightly sharpened version of ``ewa_lanczos``. This is the default
        when using the ``high-quality`` profile. Blur value determined by method
        originally developed by Nicolas Robidoux for Image Magick, see:
        https://www.imagemagick.org/discourse-server/viewtopic.php?p=89068#p89068

    ``ewa_lanczos4sharpest``
        Very sharp scaler, but also slightly slower than ``ewa_lanczossharp``.
        Prone to ringing, so it's recommended to combine this with an
        anti-ringing shader. On ``--vo=gpu-next``, setting this filter enables
        built-in anti-ringing, so no extra action needs to be taken.

        For more details, see:
        https://www.imagemagick.org/discourse-server/viewtopic.php?p=128587#p128587

    ``mitchell``
        Mitchell-Netravali. Piecewise cubic filter with a support of radius 2.0.
        Provides a balanced compromise of all scaling artifacts. This filter has
        both ``B`` and ``C`` set to ``1/3``. The ``B`` and ``C`` parameters can
        be controlled with ``--scale-param1`` and ``--scale-param2``.

    ``hermite``
        Hermite spline. Similar to ``bicubic`` but with ``B`` set to ``0.0``.
        This filter has the special property of having a support of radius 1.0,
        making it very fast in comparison, but prone to blocking. This is the
        default for ``--dscale``.

    ``catmull_rom``
        Catmull-Rom spline. Similar to ``mitchell``, but with ``B`` and ``C``
        set to ``0.0`` and ``0.5`` respectively. This filter is sharper than
        ``mitchell``, but prone to ringing.

    ``oversample``
        A version of nearest neighbour that (naively) oversamples pixels, so
        that pixels overlapping edges get linearly interpolated instead of
        rounded. This essentially removes the small imperfections and judder
        artifacts caused by nearest-neighbour interpolation, in exchange for
        adding some blur. This can also be used for frame mixing, where it
        is commonly known as "smoothmotion" (see ``--tscale``).

    ``linear``
        A ``--tscale`` filter.

    There are some more filters, but most are not as useful. For a complete
    list, pass ``help`` as value, e.g.::

        mpv --scale=help

``--cscale=<filter>``
    As ``--scale``, but for interpolating chroma information. If the image is
    not subsampled, this option is ignored entirely. If this option is unset,
    the filter implied by ``--scale`` will be applied.

``--dscale=<filter>``
    Like ``--scale``, but apply these filters on downscaling instead.

``--tscale=<filter>``
    The filter used for interpolating the temporal axis (frames). This is only
    used if ``--interpolation`` is enabled. The only valid choices for
    ``--tscale`` are separable convolution filters (use ``--tscale=help`` to
    get a list). The default is ``oversample``.

    Common ``--tscale`` choices include ``oversample``, ``linear``,
    ``catmull_rom``, ``mitchell``, ``gaussian``, or ``bicubic``. These are
    listed in increasing order of smoothness/blurriness, with ``bicubic``
    being the smoothest/blurriest and ``oversample`` being the sharpest/least
    smooth.

    Switching to a filter with a larger radius at runtime may require setting
    ``--hwdec-extra-frames``, as the hardware decoder's surface pool is sized
    at decoder initialization.

``--scale-param1=<value>``, ``--scale-param2=<value>``, ``--cscale-param1=<value>``, ``--cscale-param2=<value>``, ``--dscale-param1=<value>``, ``--dscale-param2=<value>``, ``--tscale-param1=<value>``, ``--tscale-param2=<value>``
    Set filter parameters. By default, these are set to the special string
    ``default``, which maps to a scaler-specific default value. Ignored if the
    filter is not tunable. Currently, this affects the following filter
    parameters:

    bicubic
        Spline parameters (``B`` and ``C``). Defaults to B=1 and C=0.

    gaussian
        Scale parameter (``t``). Increasing this makes the result blurrier.
        Defaults to 1.

    oversample
        Minimum distance to an edge before interpolation is used. Setting this
        to 0 will always interpolate edges, whereas setting it to 0.5 will
        never interpolate, thus behaving as if the regular nearest neighbour
        algorithm was used. Defaults to 0.0.

``--scale-blur=<value>``, ``--cscale-blur=<value>``, ``--dscale-blur=<value>``, ``--tscale-blur=<value>``
    Kernel scaling factor (also known as a blur factor). Decreasing this makes
    the result sharper, increasing it makes it blurrier (default 0). If set to
    0, the kernel's preferred blur factor is used. Note that setting this too
    low (eg. 0.5) leads to bad results. It's generally recommended to stick to
    values between 0.8 and 1.2.

``--scale-clamp=<0.0-1.0>``, ``--cscale-clamp``, ``--dscale-clamp``, ``--tscale-clamp``
    Specifies a weight bias to multiply into negative coefficients. Specifying
    ``--scale-clamp=1`` has the effect of removing negative weights completely,
    thus effectively clamping the value range to [0-1]. Values between 0.0 and
    1.0 can be specified to apply only a moderate diminishment of negative
    weights. This is especially useful for ``--tscale``, where it reduces
    excessive ringing artifacts in the temporal domain (which typically
    manifest themselves as short flashes or fringes of black, mostly around
    moving edges) in exchange for potentially adding more blur. The default for
    ``--tscale-clamp`` is 1.0, the others default to 0.0.

``--scale-taper=<value>``, ``--scale-wtaper=<value>``, ``--dscale-taper=<value>``, ``--dscale-wtaper=<value>``, ``--cscale-taper=<value>``, ``--cscale-wtaper=<value>``, ``--tscale-taper=<value>``, ``--tscale-wtaper=<value>``
    Kernel/window taper factor. Increasing this flattens the filter function.
    Value range is 0 to 1. A value of 0 (the default) means no flattening, a
    value of 1 makes the filter completely flat (equivalent to a box function).
    Values in between mean that some portion will be flat and the actual filter
    function will be squeezed into the space in between.

``--scale-radius=<value>``, ``--cscale-radius=<value>``, ``--dscale-radius=<value>``, ``--tscale-radius=<value>``
    Set radius for tunable filters, must be a float number between 0.5 and
    16.0. Defaults to the filter's preferred radius if not specified. Doesn't
    work for every scaler and VO combination.

    Note that depending on filter implementation details and video scaling
    ratio, the radius that actually being used might be different (most likely
    being increased a bit).

``--scale-antiring=<value>``, ``--cscale-antiring=<value>``, ``--dscale-antiring=<value>``, ``--tscale-antiring=<value>``
    Set the antiringing strength. This option tries to eliminate ringing, but can
    introduce other artifacts in the process. The value must be a floating-point
    number between 0.0 and 1.0.

    The default is 0.0. The ``high-quality`` profile sets this to 0.6, which is
    a fairly conservative value and should subtly enhance image quality.

    Note that this doesn't affect the special filters ``bilinear`` and
    ``bicubic_fast``, nor does it affect any polar (EWA) scalers with vo_gpu.

    On ``--vo=gpu-next``, this also affects polar (EWA) scalers. Certain
    filter aliases may also implicitly enable antiringing, regardless of this
    setting (see ``--scale``).

    .. note::

        When downscaling with separable (orthogonal) filters, setting
        ``--dscale-antiring`` to a value other than 0.0 (default) will reduce
        scaler quality and produce aliasing artifacts. On ``--vo=gpu-next``,
        ``--dscale-antiring`` is disabled for separable (orthogonal) filters.

``--scale-window=<window>``, ``--cscale-window=<window>``, ``--dscale-window=<window>``, ``--tscale-window=<window>``
    (Advanced users only) Choose a custom windowing function for the kernel.
    Defaults to the filter's preferred window if unset. Use
    ``--scale-window=help`` to get a list of supported windowing functions.

``--scale-wparam=<window>``, ``--cscale-wparam=<window>``, ``--cscale-wparam=<window>``, ``--tscale-wparam=<window>``
    (Advanced users only) Configure the parameter for the window function given
    by ``--scale-window`` etc. By default, these are set to the special string
    ``default``, which maps to a window-specific default value. Ignored if the
    window is not tunable. Currently, this affects the following window
    parameters:

    kaiser
        Window parameter (alpha). Defaults to 6.33.
    blackman
        Window parameter (alpha). Defaults to 0.16.
    gaussian
        Scale parameter (t). Increasing this makes the window wider. Defaults
        to 1.

``--scaler-resizes-only``
    Disable the scaler if the video image is not resized. In that case,
    ``bilinear`` is used instead of whatever is set with ``--scale``. Bilinear
    will reproduce the source image perfectly if no scaling is performed.
    Enabled by default. Note that this option never affects ``--cscale``.

``--correct-downscaling``
    When using convolution based filters, extend the filter size when
    downscaling. Increases quality, but reduces performance while downscaling.
    Enabled by default.

    This will perform slightly sub-optimally for anamorphic video (but still
    better than without it) since it will extend the size to match only the
    milder of the scale factors between the axes.

    Note: this option is ignored when using bilinear downscaling with ``--vo=gpu``.

``--linear-downscaling``
    Scale in linear light when downscaling. It should only be used with a
    ``--fbo-format`` that has at least 16 bit precision. This option
    has no effect on HDR content. Enabled by default.

``--linear-upscaling``
    Scale in linear light when upscaling. Like ``--linear-downscaling``, it
    should only be used with a ``--fbo-format`` that has at least 16 bits
    precisions. This is not usually recommended except for testing/specific
    purposes. Users are advised to either enable ``--sigmoid-upscaling`` or
    keep both options disabled (i.e. scaling in gamma light).

``--sigmoid-upscaling``
    When upscaling, use a sigmoidal color transform to avoid emphasizing
    ringing artifacts. Enabled by default. This is incompatible with and replaces
    ``--linear-upscaling``. (Note that sigmoidization also requires
    linearization, so the ``LINEAR`` rendering step fires in both cases)

    For more information about sigmoidization, see:
    https://imagemagick.org/Usage/resize/#resize_sigmoidal

``--sigmoid-center``
    The center of the sigmoid curve used for ``--sigmoid-upscaling``, must be a
    float between 0.0 and 1.0. Defaults to 0.75 if not specified.

``--sigmoid-slope``
    The slope of the sigmoid curve used for ``--sigmoid-upscaling``, must be a
    float between 1.0 and 20.0. Defaults to 6.5 if not specified.

``--interpolation=<no|yes|motion>``
    Reduce stuttering caused by mismatches in the video fps and display refresh
    rate (also known as judder).

    .. warning:: This requires setting the ``--video-sync`` option to one
                 of the ``display-`` modes, or it will be silently disabled.

    This essentially attempts to interpolate the missing frames by convoluting
    the video along the temporal axis. The filter used can be controlled using
    the ``--tscale`` setting.

    With ``motion``, the missing frames are interpolated along the motion
    estimated between two video frames instead. Where that is not possible, it
    falls back to ``yes``. (``--vo=gpu-next`` only)

    Enabling this at runtime may require setting ``--hwdec-extra-frames``, as
    the hardware decoder's surface pool is sized at decoder initialization.

``--interpolation-threshold=<0..1,-1>``
    Threshold below which frame ratio interpolation gets disabled (default:
    ``0.01``). This is calculated as ``abs(disphz/vfps - 1) < threshold``,
    where ``vfps`` is the speed-adjusted video FPS, and ``disphz`` the
    display refresh rate. (The speed-adjusted video FPS is roughly equal to
    the normal video FPS, but with slowdown and speedup applied. This matters
    if you use ``--video-sync=display-resample`` to make video run synchronously
    to the display FPS, or if you change the ``speed`` property.)

    The default is intended to enable interpolation in scenarios where
    retiming with the ``--video-sync=display-*`` cannot adjust the speed of
    the video sufficiently for smooth playback. For example if a video is
    60.00 FPS and your display refresh rate is 59.94 Hz, interpolation will
    never be activated, since the mismatch is within 1% of the refresh
    rate. The default also handles the scenario when mpv cannot determine the
    container FPS, such as during certain live streams, and may dynamically
    toggle interpolation on and off. In this scenario, the default would be to
    not use interpolation but rather to allow ``--video-sync=display-*`` to
    retime the video to match display refresh rate. See
    ``--video-sync-max-video-change`` for more information about how mpv
    will retime video.

    Also note that if you use e.g. ``--video-sync=display-vdrop``, small
    deviations in the rate can disable interpolation and introduce a
    discontinuity every other minute.

    Set this to ``-1`` to disable this logic.

``--interpolation-preserve``
    Preserve the previous frames' interpolated results even when renderer
    parameters are changed - with the exception of options related to
    cropping and video placement, which always invalidate the cache. Enabling
    this option makes dynamic updates of renderer settings slightly smoother at
    the cost of slightly higher latency in response to such changes. Defaults
    to on. (Only affects ``--vo=gpu-next``, note that ``--vo=gpu`` always
    invalidates interpolated frames)

``--motion-algo=<gather|visualize>``
    The algorithm used by ``--interpolation=motion`` (default: gather).

    gather
        Gather every pixel from both frames along the motion vectors estimated
        at its position.
    visualize
        Show the motion estimation as selected by ``--motion-visualize``. For
        debugging.

``--motion-visualize=<flow|quality|occlusion>``
    What ``--motion-algo=visualize`` shows (default: flow).

    flow
        The direction and length of the motion vectors, as colors.
    quality
        The quality of the motion estimation, averaged over each region of the
        picture.
    occlusion
        Where the motion vectors are of low quality, the forward ones in
        magenta and the backward ones in cyan.

``--motion-strength=<-1..1>``
    How readily the estimated motion is trusted (default: 0). Where the
    quality of the estimation is too low for this value, the frames are
    blended instead. ``1`` always interpolates along the motion, ``-1`` always
    blends.

``--motion-trace-steps=<0..16>``
    How many steps the ``gather`` algorithm follows the motion vectors from
    one position to the next (default: 3). This finds fast moving small
    objects and costs performance. ``0`` disables it, odd numbers are
    recommended.

``--motion-block-size-coarse=<2..64>``
    Side length in pixels of the blocks that the motion search of
    ``--interpolation=motion`` works on (default: 8). Has to be even. Smaller
    blocks follow finer detail and are slower.

``--motion-block-size-fine=<1..64>``
    Side length in pixels of the squares that the motion vectors are refined
    to after the search (default: 1). The size that is used may be coarser,
    and is never above ``--motion-block-size-coarse``.

``--motion-pyramid-levels=<auto|1..16>``
    Number of resolutions the motion is searched at, each half the size of
    the one before, starting with the full one (default: auto). ``auto``
    derives it from the size of the video and ``--motion-block-size-coarse``.

``--motion-search-radius-coarse=<0..32>``, ``--motion-search-radius-fine=<0..32>``
    Search radius of the motion search in pixels, at the smallest resolution
    (default: 4) and at all the others (default: 1). With a single resolution
    only the fine radius is used.

``--motion-inpaint-threshold=<0..1>``
    Motion vectors whose quality is below this value are blended with those of
    higher quality around them (default: 0.35). ``0`` disables this.

``--motion-scale=<0.5..1>``
    Scale of the resolution the motion is estimated at (default: 1). Lower
    values are faster and less accurate.

``--motion-quality-radius=<0..1>``
    Radius over which the quality of the motion estimation is averaged, as a
    fraction of the video height (default: 0.0625). ``0`` disables the
    averaging, ``1`` reduces it to a single quality for the whole picture.

``--opengl-pbo``
    Enable use of PBOs. On some drivers this can be faster, especially if the
    source video size is huge (e.g. so called "4K" video). On other drivers it
    might be slower or cause latency issues.

``--dither-depth=<N|no|auto>``
    Set dither target depth to N. Default: auto.

    no
        Disable any dithering done by mpv.
    auto
        Automatic selection.
        On ``--vo=gpu``: detected depth or 8 bpc otherwise
        On ``--vo=gpu-next``: detected depth
    8
        Dither to 8 bit output.

    Note that the on-the-wire bit depth cannot be detected except when using
    ``gpu-api=d3d11``. Explicitly setting the value to your display's bit depth
    is recommended, as dithering performed by some LCD panels can be of low
    quality.

``--dither-size-fruit=<2-8>``
    Set the size of the dither matrix (default: 6). The actual size of the
    matrix is ``(2^N) x (2^N)`` for an option value of ``N``, so a value of 6
    gives a size of 64x64. The matrix is generated at startup time, and a large
    matrix can take rather long to compute (seconds).

    Used in ``--dither=fruit`` mode only.

``--dither=<fruit|ordered|error-diffusion|no>``
    Select dithering algorithm (default: fruit). (Normally, the
    ``--dither-depth`` option controls whether dithering is enabled.)

    The ``error-diffusion`` option requires compute shader support. It also
    requires large amount of shared memory to run, the size of which depends on
    both the kernel (see ``--error-diffusion`` option below) and the height of
    video window. It will fallback to ``fruit`` dithering if there is no enough
    shared memory to run the shader.

``--temporal-dither``
    Enable temporal dithering. (Only active if dithering is enabled in
    general.) This changes between 8 different dithering patterns on each frame
    by changing the orientation of the tiled dithering matrix. Unfortunately,
    this can lead to flicker on LCD displays, since these have a high reaction
    time.

``--temporal-dither-period=<1-128>``
    Determines how often the dithering pattern is updated when
    ``--temporal-dither`` is in use. 1 (the default) will update on every video
    frame, 2 on every other frame, etc.

``--error-diffusion=<kernel>``
    The error diffusion kernel to use when ``--dither=error-diffusion`` is set.

    ``simple``
        Propagate error to only two adjacent pixels. Fastest but low quality.

    ``sierra-lite``
        Fast with reasonable quality. This is the default.

    ``floyd-steinberg``
        Most notable error diffusion kernel.

    ``atkinson``
        Looks different from other kernels because only fraction of errors will
        be propagated during dithering. A typical use case of this kernel is
        saving dithered screenshot (in window mode). This kernel produces
        slightly smaller file, with still reasonable dithering quality.

    There are other kernels (use ``--error-diffusion=help`` to list) but most of
    them are much slower and demanding even larger amount of shared memory.
    Among these kernels, ``burkes`` achieves a good balance between performance
    and quality, and probably is the one you want to try first.

``--gpu-debug``
    Enables GPU debugging. What this means depends on the API type. For OpenGL,
    it calls ``glGetError()``, and requests a debug context. For Vulkan, it
    enables validation layers.

``--opengl-swapinterval=<n>``
    Interval in displayed frames between two buffer swaps. 1 is equivalent to
    enable VSYNC, 0 to disable VSYNC. Defaults to 1 if not specified.

    Note that this depends on proper OpenGL vsync support. On some platforms
    and drivers, this only works reliably when in fullscreen mode. It may also
    require driver-specific hacks if using multiple monitors, to ensure mpv
    syncs to the right one. Compositing window managers can also lead to bad
    results, as can missing or incorrect display FPS information (see
    ``--display-fps-override``).

``--egl-config-id=<ID>``
    (EGL only)
    Select EGLConfig with specific EGL_CONFIG_ID.
    Rendering surfaces and contexts will be created using this EGLConfig.
    You can use ``--msg-level=vo=trace`` to obtain a list of available configs.

``--egl-output-format=<auto|rgb8|rgba8|rgb10|rgb10_a2|rgb16|rgba16|rgb16f|rgba16f|rgb32f|rgba32f>``
    (EGL only)
    Select a specific EGL output format to utilize for OpenGL rendering.
    This option is mutually exclusive with ``--egl-config-id``.
    "auto" is the default, which will pick the first usable config
    based on the order given by the driver.

    All formats are not available.
    A fatal error is caused if an unavailable format is selected.

    .. note::

        There is no reliable API to query desktop bit depth in EGL.
        You can manually set this option
        according to the bit depth of your display.
        This option also affects the auto-detection of ``--dither-depth``.

``--vulkan-device=<device name|UUID>``
    The name or UUID of the Vulkan device to use for rendering and presentation. Use
    ``--vulkan-device=help`` to see the list of available devices and their
    names and UUIDs. If left unspecified, the first enumerated hardware Vulkan
    device will be used.

``--vulkan-swap-mode=<mode>``
    Controls the presentation mode of the vulkan swapchain. This is similar
    to the ``--opengl-swapinterval`` option.

    auto
        Use the preferred swapchain mode for the vulkan context. (Default)
    fifo
        Non-tearing, vsync blocked. Similar to "VSync on".
    fifo-relaxed
        Tearing, vsync blocked. Late frames will tear instead of stuttering.
    mailbox
        Non-tearing, not vsync blocked. Similar to "triple buffering".
    immediate
        Tearing, not vsync blocked. Similar to "VSync off".

``--vulkan-queue-count=<1..8>``
    Controls the number of VkQueues used for rendering (limited by how many
    your device supports). In theory, using more queues could enable some
    parallelism between frames (when using a ``--swapchain-depth`` higher than
    1), but it can also slow things down on hardware where there's no true
    parallelism between queues. (Default: 1)

``--vulkan-async-transfer``
    Enables the use of async transfer queues on supported vulkan devices. Using
    them allows transfer operations like texture uploads and blits to happen
    concurrently with the actual rendering, thus improving overall throughput
    and power consumption. Enabled by default, and should be relatively safe.

``--vulkan-async-compute``
    Enables the use of async compute queues on supported vulkan devices. Using
    this, in theory, allows out-of-order scheduling of compute shaders with
    graphics shaders, thus enabling the hardware to do more effective work while
    waiting for pipeline bubbles and memory operations. Not beneficial on all
    GPUs. It's worth noting that if async compute is enabled, and the device
    supports more compute queues than graphics queues (bound by the restrictions
    set by ``--vulkan-queue-count``), mpv will internally try and prefer the
    use of compute shaders over fragment shaders wherever possible. Enabled by
    default, although Nvidia users may want to disable it.

``--vulkan-display-display=<n>``
    The index of the display, on the selected Vulkan device, to present on when
    using the ``displayvk`` GPU context. Use ``--vulkan-display-display=help``
    to see the list of available displays. If left unspecified, the first
    enumerated display will be used.


``--vulkan-display-mode=<n>``
    The index of the display mode, of the selected Vulkan display, to use when
    using the ``displayvk`` GPU context. Use ``--vulkan-display-mode=help``
    to see the list of available modes. If left unspecified, the first
    enumerated mode will be used.

``--vulkan-display-plane=<n>``
    The index of the plane, on the selected Vulkan device, to present on when
    using the ``displayvk`` GPU context. Use ``--vulkan-display-plane=help``
    to see the list of available planes. If left unspecified, the first
    enumerated plane will be used.

``--d3d11-exclusive-fs=<yes|no>``
    Switches the D3D11 swap chain fullscreen state to 'fullscreen' when
    fullscreen video is requested. Also known as "exclusive fullscreen" or
    "D3D fullscreen" in other applications. Gives mpv full control of
    rendering on the swap chain's screen. Off by default.

``--d3d11-warp=<yes|no|auto>``
    Use WARP (Windows Advanced Rasterization Platform) with the D3D11 GPU
    backend (default: auto). This is a high performance software renderer. By
    default, it is only used when the system has no hardware adapters that
    support D3D11. While the extended GPU features will work with WARP, they
    can be very slow.

``--d3d11-output-mode=<auto|window|composition>``
    Use a specific output mode for creating the D3D11 swapchain. "composition"
    will not create a window. If you want to use the D3D11 GPU backend in WinUI
    applications, you need to set this to "composition". "window" will create
    a window and use the DWM to present the video. "auto" is the same as
    "window". After creating the swapchain, you can get the swapchain address
    (int64 type value) by getting the ``display-swapchain`` property.

``--d3d11-feature-level=<12_1|12_0|11_1|11_0|10_1|10_0|9_3|9_2|9_1>``
    Select a specific feature level when using the D3D11 GPU backend. By
    default, the highest available feature level is used. This option can be
    used to select a lower feature level, which is mainly useful for debugging.
    Most extended GPU features will not work at 9_x feature levels.

``--d3d11-flip=<yes|no>``
    Enable flip-model presentation, which avoids unnecessarily copying the
    backbuffer by sharing surfaces with the DWM (default: yes). This may cause
    performance issues with older drivers. If flip-model presentation is not
    supported (for example, on Windows 7 without the platform update), mpv will
    automatically fall back to the older bitblt presentation model.

    flip-model needs presentation needs to be disabled for background
    transparency to work.

``--d3d11-sync-interval=<0..4>``
    Schedule each frame to be presented for this number of VBlank intervals.
    (default: 1) Setting to 1 will enable VSync, setting to 0 will disable it.

``--d3d11-adapter=<adapter name|help>``
    Select a specific D3D11 adapter to utilize for D3D11 rendering.
    Will pick the default adapter if unset. Alternatives are listed
    when the name "help" is given.

    Checks for matches based on the start of the string, case
    insensitive. Thus, if the description of the adapter starts with
    the vendor name, that can be utilized as the selection parameter.

    Hardware decoders utilizing the D3D11 rendering abstraction's helper
    functionality to receive a device, such as D3D11VA or DXVA2's DXGI
    mode, will be affected by this choice.

``--d3d11-output-format=<auto|rgba8|bgra8|rgb10_a2|rgba16f>``
    Select a specific D3D11 output format to utilize for D3D11 rendering.
    "auto" is the default, which will pick either rgba8 or rgb10_a2 depending
    on the configured desktop bit depth. rgba16f and bgra8 are left out of
    the autodetection logic, and are available for manual testing.

    .. note::

        Desktop bit depth querying is only available from an API available
        from Windows 10. Thus on older systems it will only automatically
        utilize the rgba8 output format.

    .. note::

        For ``--vo=gpu-next``, this is used as a best-effort hint and
        libplacebo has the last say on which format is utilized.

    .. note::

        For ``--vo=gpu-next``, ``rgba16f`` enables scRGB output. Alternatively,
        ``--target-trc=scrgb`` can be used to request scRGB output.

``--d3d11-output-csp=<auto|srgb|linear|pq|bt.2020>``
    Select a specific D3D11 output color space to utilize for D3D11 rendering.
    "auto" is the default, which will select the color space of the desktop
    on which the swap chain is located.

    Values other than "srgb" and "pq" have had issues in testing, so they
    are mostly available for manual testing.

    .. note::

        Swap chain color space configuration is only available from an API
        available from Windows 10. Thus on older systems it will not work.

``--d3d11va-zero-copy=<yes|no>``
    By default, when using hardware decoding with ``--gpu-api=d3d11``, the
    video image will be copied (GPU-to-GPU) from the decoder surface to a
    shader resource. Set this option to avoid that copy by sampling directly
    from the decoder image. This may increase performance and reduce power
    usage, but can cause the image to be sampled incorrectly on the bottom and
    right edges due to padding, and may invoke driver bugs, since Direct3D 11
    technically does not allow sampling from a decoder surface (though most
    drivers support it.)

    Currently only relevant for ``--gpu-api=d3d11``.

``--wayland-app-id=<string>``
    Set the client app id for Wayland-based video output methods (default: ``mpv``).

``--wayland-configure-bounds=<auto|yes|no>``
    Controls whether or not mpv opts into the configure bounds event if sent by the
    compositor (default: auto). This restricts the initial size of the mpv window to
    a certain maximum size intended by the compositor. In most cases, this simply
    just prevents the mpv window from being larger than the size of the monitor when
    it first renders. With the default value of ``auto``, configure-bounds will
    silently be ignored if any ``autofit`` or ``geometry`` type option is also set.

``--wayland-content-type=<auto|none|photo|video|game>``
    If supported by the compositor, mpv will send a hint using the content-type
    protocol telling the compositor what type of content is being displayed. ``auto``
    (default) will automatically switch between telling the compositor the content
    is a photo, video or possibly none depending on internal heuristics.

``--wayland-edge-pixels-pointer=<value>``
    Defines the size of an edge border (default: 16) to initiate client side
    resize events in the wayland contexts with the mouse or tablet. This is only
    active if there are no server side decorations from the compositor.

``--wayland-edge-pixels-touch=<value>``
    Defines the size of an edge border (default: 32) to initiate client side
    resizes events in the wayland contexts with touch events. This is only
    active if there are no server side decorations from the compositor.

``--wayland-internal-vsync=<no|auto|yes>``
    Controls whether to use mpv's internal vsync for Wayland-base video outputs
    (default: ``auto``). This is mainly useful for benchmarking wayland VOs when
    combined with ``video-sync=display-desync``, ``--audio=no``, and
    ``--untimed=yes``. The special ``auto`` value will disable the internal
    vsync if the compositor supports the fifo protocol and version 2 of the
    presentation time protocol when using ``--gpu-api=vulkan``. In any other
    situation, it is exactly the same as ``yes``.

``--wayland-present=<yes|no>``
    Enable the use of wayland's presentation time protocol for more accurate
    frame presentation if it is supported by the compositor (default: ``yes``).
    This only has an effect if ``--video-sync=display-...`` is being used.

``--wayland-session=<string>``
    Set the wayland session name for window restoration (default: unset).
    Not setting this or setting it to the empty string disables session
    management.

``--spirv-compiler=<compiler>``
    Controls which compiler is used to translate GLSL to SPIR-V. This is
    only relevant for ``--gpu-api=d3d11`` with ``--vo=gpu``.
    The possible choices are currently:

    auto
        Use the first available compiler. (Default)
    shaderc
        Use libshaderc, which is an API wrapper around glslang. This is
        generally the most preferred, if available.

    .. note::

        This option is deprecated, since there is only one usable value.
        It may be removed in the future.

``--glsl-shader=<file>``, ``--glsl-shaders=<file-list>``
    Custom GLSL hooks. These are a flexible way to add custom fragment shaders,
    which can be injected at almost arbitrary points in the rendering pipeline,
    and access all previous intermediate textures.

    Each use of the ``--glsl-shader`` option will add another file to the
    internal list of shaders, while ``--glsl-shaders`` takes a list of files,
    and overwrites the internal list with it. The latter is a path list option
    (see `List Options`_ for details).

    .. warning::

        The syntax is not stable yet and may change any time.

    The general syntax of a user shader looks like this::

        //!METADATA ARGS...
        //!METADATA ARGS...

        vec4 hook() {
           ...
           return something;
        }

        //!METADATA ARGS...
        //!METADATA ARGS...

        ...

    Each section of metadata, along with the non-metadata lines after it,
    defines a single block. There are currently three types of blocks, HOOKs,
    TEXTUREs, and PARAMs.

    A ``TEXTURE`` block can set the following options:

    TEXTURE <name> (required)
        The name of this texture. Hooks can then bind the texture under this
        name using BIND. This must be the first option of the texture block.

    SIZE <width> [<height>] [<depth>] (required)
        The dimensions of the texture. The height and depth are optional. The
        type of texture (1D, 2D or 3D) depends on the number of components
        specified.

    FORMAT <name> (required)
        The texture format for the samples. Supported texture formats are listed
        in debug logging when the ``gpu`` VO is initialized (look for
        ``Texture formats:``). Usually, this follows OpenGL naming conventions.
        For example, ``rgb16`` provides 3 channels with normalized 16 bit
        components. One oddity are float formats: for example, ``rgba16f`` has
        16 bit internal precision, but the texture data is provided as 32 bit
        floats, and the driver converts the data on texture upload.

        Although format names follow a common naming convention, not all of them
        are available on all hardware, drivers, GL versions, and so on.

    FILTER <LINEAR|NEAREST>
        The min/magnification filter used when sampling from this texture.

    BORDER <CLAMP|REPEAT|MIRROR>
        The border wrapping mode used when sampling from this texture.

    Following the metadata is a string of bytes in hexadecimal notation that
    define the raw texture data, corresponding to the format specified by
    `FORMAT`, on a single line with no extra whitespace.

    A ``PARAM`` block can set the following options:

    PARAM <name> (required)
        Starts a parameter block that defines a tunable shader parameter.
        Parameters are global across the entire shader file, all hooks in the
        file can reference them, regardless of declaration order.

    TYPE [ENUM] <DEFINE | <type>> (required)
        The parameter type. Supported types are ``float`` and ``int``.

        The special type ``DEFINE`` emits a preprocessor define which can be
        used inside ``#if`` directives.

        If the ``ENUM`` qualifier is used then the type must be either
        ``DEFINE`` or ``int``. Instead of accepting a default value, ``ENUM``
        qualified parameter body lists all the possible enumeration values
        separated by newlines. These values are assigned integer values starting
        from 0 incremented by 1. Each enumeration will also be emitted as a
        preprocessor define and will be accessible within RPN expressions.
        ``MINIMUM`` and ``MAXIMUM`` are ignored.

    MINIMUM <value>
        Minimum allowed value for this parameter.

    MAXIMUM <value>
        Maximum allowed value for this parameter.

    DESC <text>
        Human-readable description of the parameter.

    The initial/default value of the parameter is the first non-metadata line
    after the parameter headers.

    .. note::
        ``vo=gpu`` supports only a subset of the parameter features available in
        ``vo=gpu-next``. See libplacebo documentation for more detailed
        information about PARAM features supported in ``vo=gpu-next``. Notably
        ``uint``, ``DYNAMIC``, and ``CONSTANT`` types are not available.

    A ``HOOK`` block can set the following options:

    HOOK <name> (required)
        The texture which to hook into. May occur multiple times within a
        metadata block, up to a predetermined limit. See below for a list of
        hookable textures.

    DESC <title>
        User-friendly description of the pass. This is the name used when
        representing this shader in the list of passes for property
        `vo-passes`.

    BIND <name>
        Loads a texture (either coming from mpv or from a ``TEXTURE`` block)
        and makes it available to the pass. When binding textures from mpv,
        this will also set up macros to facilitate accessing it properly. See
        below for a list. By default, no textures are bound. The special name
        HOOKED can be used to refer to the texture that triggered this pass.

    SAVE <name>
        Gives the name of the texture to save the result of this pass into. By
        default, this is set to the special name HOOKED which has the effect of
        overwriting the hooked texture.

    WIDTH <szexpr>, HEIGHT <szexpr>
        Specifies the size of the resulting texture for this pass. ``szexpr``
        refers to an expression in RPN (reverse polish notation), using the
        operators + - * / > < ! = %, floating point literals, and references to
        sizes of existing texture (such as MAIN.width or CHROMA.height),
        OUTPUT, tunable parameters, or NATIVE_CROPPED (size of an input texture
        cropped after pan-and-scan, video-align-x/y, video-pan-x/y, etc. and
        possibly prescaled). By default, these are set to HOOKED.w and HOOKED.h,
        espectively.

    WHEN <szexpr>
        Specifies a condition that needs to be true (non-zero) for the shader
        stage to be evaluated. If it fails, it will silently be omitted. (Note
        that a shader stage like this which has a dependency on an optional
        hook point can still cause that hook point to be saved, which has some
        minor overhead)

    OFFSET <ox oy | ALIGN>
        Indicates a pixel shift (offset) introduced by this pass. These pixel
        offsets will be accumulated and corrected during the next scaling pass
        (``cscale`` or ``scale``). The default values are 0 0 which correspond
        to no shift. Note that offsets are ignored when not overwriting the
        hooked texture.

        A special value of ``ALIGN`` will attempt to fix existing offset of
        HOOKED by align it with reference. It requires HOOKED to be resizable
        (see below). It works transparently with fragment shader. For compute
        shader, the predefined ``texmap`` macro is required to handle coordinate
        mapping.

    COMPONENTS <n>
        Specifies how many components of this pass's output are relevant and
        should be stored in the texture, up to 4 (rgba). By default, this value
        is equal to the number of components in HOOKED.

    COMPUTE <bw> <bh> [<tw> <th>]
        Specifies that this shader should be treated as a compute shader, with
        the block size bw and bh. The compute shader will be dispatched with
        however many blocks are necessary to completely tile over the output.
        Within each block, there will be tw*th threads, forming a single work
        group. In other words: tw and th specify the work group size, which can
        be different from the block size. So for example, a compute shader with
        bw, bh = 32 and tw, th = 8 running on a 500x500 texture would dispatch
        16x16 blocks (rounded up), each with 8x8 threads.

        Compute shaders in mpv are treated a bit different from fragment
        shaders. Instead of defining a ``vec4 hook`` that produces an output
        sample, you directly define ``void hook`` which writes to a fixed
        writeonly image unit named ``out_image`` (this is bound by mpv) using
        `imageStore`. To help translate texture coordinates in the absence of
        vertices, mpv provides a special function ``NAME_map(id)`` to map from
        the texel space of the output image to the texture coordinates for all
        bound textures. In particular, ``NAME_pos`` is equivalent to
        ``NAME_map(gl_GlobalInvocationID)``, although using this only really
        makes sense if (tw,th) == (bw,bh).

    Each bound mpv texture (via ``BIND``) will make available the following
    definitions to that shader pass, where NAME is the name of the bound
    texture:

    vec4 NAME_tex(vec2 pos)
        The sampling function to use to access the texture at a certain spot
        (in texture coordinate space, range [0,1]). This takes care of any
        necessary normalization conversions.
    vec4 NAME_texOff(vec2 offset)
        Sample the texture at a certain offset in pixels. This works like
        NAME_tex but additionally takes care of necessary rotations, so that
        sampling at e.g. vec2(-1,0) is always one pixel to the left.
    vec2 NAME_pos
        The local texture coordinate of that texture, range [0,1].
    vec2 NAME_size
        The (rotated) size in pixels of the texture.
    mat2 NAME_rot
        The rotation matrix associated with this texture. (Rotates pixel space
        to texture coordinates)
    vec2 NAME_pt
        The (unrotated) size of a single pixel, range [0,1].
    float NAME_mul
        The coefficient that needs to be multiplied into the texture contents
        in order to normalize it to the range [0,1].
    sampler NAME_raw
        The raw bound texture itself. The use of this should be avoided unless
        absolutely necessary.

    Normally, users should use either NAME_tex or NAME_texOff to read from the
    texture. For some shaders however , it can be better for performance to do
    custom sampling from NAME_raw, in which case care needs to be taken to
    respect NAME_mul and NAME_rot.

    In addition to these parameters, the following uniforms are also globally
    available:

    float random
        A random number in the range [0-1], different per frame.
    int frame
        A simple count of frames rendered, increases by one per frame and never
        resets (regardless of seeks).
    vec2 input_size
        The size in pixels of the input image (possibly cropped and prescaled).
    vec2 target_size
        The size in pixels of the visible part of the scaled (and possibly
        cropped) image.
    vec2 tex_offset
        Texture offset introduced by user shaders or options like panscan, video-align-x/y, video-pan-x/y.

    Internally, vo_gpu may generate any number of the following textures.
    Whenever a texture is rendered and saved by vo_gpu, all of the passes
    that have hooked into it will run, in the order they were added by the
    user. This is a list of the legal hook points:

    RGB, LUMA, CHROMA, ALPHA, XYZ (resizable)
        Source planes (raw). Which of these fire depends on the image format of
        the source.

    CHROMA_SCALED, ALPHA_SCALED (fixed)
        Source planes (upscaled). These only fire on subsampled content.

    NATIVE (resizable)
        The combined image, in the source colorspace, before conversion to RGB.

    MAINPRESUB (resizable)
        The image, after conversion to RGB, but before
        ``--blend-subtitles=video`` is applied.

        .. note::
            With ``--vo=gpu``, ``MAIN`` and ``MAINPRESUB`` are separate shader
            stages, this allows rendering overlays directly onto the pre-scaled
            video stage. ``--vo=gpu-next`` does not support this feature,
            and as such, the ``MAINPRESUB`` shader stage does not exist.
            It is still valid to refer to this name in shaders, but it is
            handled identically to ``MAIN``.

    MAIN (resizable)
        The main image, after conversion to RGB but before upscaling.

    LINEAR (fixed)
        Linear light image, before scaling. This only fires when
        ``--linear-upscaling``, ``--linear-downscaling`` or
        ``--sigmoid-upscaling`` is in effect.

    SIGMOID (fixed)
        Sigmoidized light, before scaling. This only fires when
        ``--sigmoid-upscaling`` is in effect.

    PREKERNEL (fixed)
        The image immediately before the scaler kernel runs.

    POSTKERNEL (fixed)
        The image immediately after the scaler kernel runs.

    SCALED (fixed)
        The final upscaled image, before color management.

    OUTPUT (fixed)
        The final output image, after color management but before dithering and
        drawing to screen.

    Only the textures labelled with ``resizable`` may be transformed by the
    pass. When overwriting a texture marked ``fixed``, the WIDTH, HEIGHT and
    OFFSET must be left at their default values.

``--glsl-shader=<file>``
    CLI/config file only alias for ``--glsl-shaders-append``.

``--glsl-shader-opts=param1=value1,param2=value2,...``
    Specifies the options to use for tunable shader parameters. You can target
    specific named shaders by prefixing the shader name with a ``/``, e.g.
    ``shader/param=value``. Without a prefix, parameters affect all shaders.
    The shader name is the base part of the shader filename, without the
    extension.

    Some parameters are filled automatically if the shader requests them.
    Currently following parameters are available:

    ``PTS``
        PTS of the current frame in seconds.

    ``chroma_offset_x``
        chroma offset to the reference plane in x direction.

    ``chroma_offset_y``
        chroma offset to the reference plane in y direction.

    ``min_luma``
        Minimum luminance value (in cd/m²).

    ``max_luma``
        Maximum luminance value (in cd/m²).

    ``max_cll``
        Maximum Content Light Level (in cd/m²).

    ``max_fall``
        Maximum Frame Average Light Level (in cd/m²).

    ``scene_max_r``
        Maximum scene light level of the red channel (in cd/m²).

    ``scene_max_g``
        Maximum scene light level of the green channel (in cd/m²).

    ``scene_max_b``
        Maximum scene light level of the blue channel (in cd/m²).

    ``scene_avg``
        Average scene light level (in cd/m²).

    ``max_pq_y``
        Maximum PQ luminance (in PQ, 0-1).

    ``avg_pq_y``
        Average PQ luminance (in PQ, 0-1).

``--deband``
    Enable the debanding algorithm. This greatly reduces the amount of visible
    banding, blocking and other quantization artifacts, at the expense of
    very slightly blurring some of the finest details. In practice, it's
    virtually always an improvement - the only reason to disable it would be
    for performance.

``--deband-iterations=<0..16>``
    The number of debanding steps to perform per sample. Each step reduces a
    bit more banding, but takes time to compute. Note that the strength of each
    step falls off very quickly, so high numbers (>4) are practically useless.
    (Default 1)

``--deband-threshold=<0..4096>``
    The debanding filter's cut-off threshold. Higher numbers increase the
    debanding strength dramatically but progressively diminish image details.
    (Default 48)

``--deband-range=<1..64>``
    The debanding filter's initial radius. The radius increases linearly for
    each iteration. A higher radius will find more gradients, but a lower
    radius will smooth more aggressively. (Default 16)

    If you increase the ``--deband-iterations``, you should probably decrease
    this to compensate.

``--deband-grain=<0..4096>``
    Add some extra noise to the image. This significantly helps cover up
    remaining quantization artifacts. Higher numbers add more noise. (Default
    32)

``--corner-rounding=<0..1>``
    If set to a value above 0.0, the output will be rendered with rounded
    corners, as if an alpha transparency mask had been applied. The value
    indicates the relative fraction of the side length to round - a value of
    1.0 rounds the corners as much as possible. (``--vo=gpu-next`` only)

``--sharpen=<value>``
    If set to a value other than 0, enable an unsharp masking filter. Positive
    values will sharpen the image (but add more ringing and aliasing). Negative
    values will blur the image. If your GPU is powerful enough, consider
    alternatives like the ``ewa_lanczossharp`` scale filter, or the
    ``--scale-blur`` option. (Only for ``--vo=gpu``)

``--opengl-glfinish``
    Call ``glFinish()`` before swapping buffers (default: disabled). Slower,
    but might improve results when doing framedropping. Can completely ruin
    performance. The details depend entirely on the OpenGL driver.

``--opengl-waitvsync``
    Call ``glXWaitVideoSyncSGI`` after each buffer swap (default: disabled).
    This may or may not help with video timing accuracy and frame drop. It's
    possible that this makes video output slower, or has no effect at all.

    X11/GLX only.

``--opengl-dwmflush=<no|windowed|yes|auto>``
    (Windows only)
    Calls ``DwmFlush`` after swapping buffers on Windows (default: auto). It
    also sets ``SwapInterval(0)`` to ignore the OpenGL timing. Values are: no
    (disabled), windowed (only in windowed mode), yes (also in full screen).

    The value ``auto`` will try to determine whether the compositor is active,
    and calls ``DwmFlush`` only if it seems to be.

    This may help to get more consistent frame intervals, especially with
    high-fps clips - which might also reduce dropped frames. Typically, a value
    of ``windowed`` should be enough, since full screen may bypass the DWM.

``--angle-d3d11-feature-level=<11_0|10_1|10_0|9_3>``
    Selects a specific feature level when using the ANGLE backend with D3D11.
    By default, the highest available feature level is used. This option can be
    used to select a lower feature level, which is mainly useful for debugging.
    Note that OpenGL ES 3.0 is only supported at feature level 10_1 or higher.
    Most extended OpenGL features will not work at lower feature levels
    (similar to ``--gpu-dumb-mode``).

    Windows with ANGLE only.

``--angle-d3d11-warp=<yes|no|auto>``
    Use WARP (Windows Advanced Rasterization Platform) when using the ANGLE
    backend with D3D11 (default: auto). This is a high performance software
    renderer. By default, it is used when the Direct3D hardware does not
    support Direct3D 11 feature level 9_3. While the extended OpenGL features
    will work with WARP, they can be very slow.

    Windows with ANGLE only.

``--angle-egl-windowing=<yes|no|auto>``
    Use ANGLE's built in EGL windowing functions to create a swap chain
    (default: auto). If this is set to ``no`` and the D3D11 renderer is in use,
    ANGLE's built in swap chain will not be used and a custom swap chain that
    is optimized for video rendering will be created instead. If set to
    ``auto``, a custom swap chain will be used for D3D11 and the built in swap
    chain will be used for D3D9. This option is mainly for debugging purposes,
    in case the custom swap chain has poor performance or does not work.

    If set to ``yes``, the ``--angle-flip`` option will have no effect.

    Windows with ANGLE only.

``--angle-flip=<yes|no>``
    Enable flip-model presentation, which avoids unnecessarily copying the
    backbuffer by sharing surfaces with the DWM (default: yes). This may cause
    performance issues with older drivers. If flip-model presentation is not
    supported (for example, on Windows 7 without the platform update), mpv will
    automatically fall back to the older bitblt presentation model.

    If set to ``no``, the ``--angle-swapchain-length`` option will have no
    effect.

    Windows with ANGLE only.

``--angle-renderer=<d3d11|auto>``
    Forces a specific renderer when using the ANGLE backend (default: auto).
    This option is mainly for debugging purposes. Normally there is no reason
    to force a specific renderer.

    Windows with ANGLE only.

``--macos-force-dedicated-gpu=<yes|no>``
    Deactivates the automatic graphics switching and forces the dedicated GPU.
    (default: no)

    macOS only.

``--cocoa-cb-sw-renderer=<yes|no|auto>``
    Use the Apple Software Renderer when using cocoa-cb (default: auto). If set
    to ``no`` the software renderer is never used and instead fails when a the
    usual pixel format could not be created, ``yes`` will always only use the
    software renderer, and ``auto`` only falls back to the software renderer
    when the usual pixel format couldn't be created.

    macOS and cocoa-cb only.

``--cocoa-cb-10bit-context=<yes|no>``
    Creates a 10bit capable pixel format for the context creation (default: yes).
    Instead of 8bit integer framebuffer a 16bit half-float framebuffer is
    requested.

    macOS and cocoa-cb only.

``--cocoa-cb-output-csp=<csp>``
    This sets the color space of the layer to activate the macOS color
    transformation. Depending on the color space used the system's EDR (HDR)
    support will be activated. To get correct results, this needs to be set to
    the color primaries/transfer characteristics of the VO target. It is recommended
    to use this switch together with ``--target-trc`` and ``--target-prim``.

    ``<csp>`` can be one of the following:

    :auto:               Sets the color space to the icc profile of the
                         screen (default).
    :display-p3:         DCI P3 primaries, a D65 white point and the sRGB
                         transfer function.
    :display-p3-hlg:     DCI P3 primaries, a D65 white point and the Hybrid
                         Log-Gamma (HLG) transfer function.
    :display-p3-pq:      DCI P3 primaries, a D65 white point and the Perceptual
                         Quantizer (PQ) transfer function.
    :display-p3-linear:  DCI P3 primaries, a D65 white point and linear transfer function.
    :dci-p3:             DCI P3 color space.
    :bt.2020:            ITU BT.2020 color space.
    :bt.2020-linear:     ITU BT.2020 color space and linear transfer function.
    :bt.2100-hlg:        ITU BT.2100 and the Hybrid Log-Gamma (HLG) transfer function.
    :bt.2100-pq:         ITU BT.2100 and the Perceptual Quantizer (PQ) transfer function.
    :bt.709:             ITU BT.709 color space.
    :srgb:               sRGB colorimetry and non-linear transfer function.
    :srgb-linear:        Same as sRGB but linear transfer function.
    :rgb-linear:         RGB and linear transfer function.
    :adobe:              Adobe RGB (1998) color space.

    macOS and cocoa-cb only.

``--cocoa-cb-renderer=<renderer>``
    This sets the renderer used by libmpv when using cocoa-cb.

    ``<renderer>`` can be one of the following:

    :gpu:       The renderer of the gpu video output.
    :gpu-next:  The renderer of the gpu-next video output (default).

    macOS and cocoa-cb only.

``--macos-title-bar-appearance=<appearance>``
    Sets the appearance of the title bar (default: auto). Not all combinations
    of appearances and ``--macos-title-bar-material`` materials make sense or
    are unique. Appearances that are not supported by you current macOS version
    fall back to the default value.
    macOS only

    ``<appearance>`` can be one of the following:

    :auto:                     Detects the system settings and sets the title
                               bar appearance appropriately.
    :aqua:                     The standard macOS Light appearance.
    :darkAqua:                 The standard macOS Dark appearance.
    :vibrantLight:             Light vibrancy appearance.
    :vibrantDark:              Dark vibrancy appearance.
    :aquaHighContrast:         Light Accessibility appearance.
    :darkAquaHighContrast:     Dark Accessibility appearance.
    :vibrantLightHighContrast: Light vibrancy Accessibility appearance.
    :vibrantDarkHighContrast:  Dark vibrancy Accessibility appearance.

``--macos-title-bar-material=<material>``
    Sets the material of the title bar (default: titlebar). All deprecated
    materials should not be used on macOS 10.14+ because their functionality
    is not guaranteed. Not all combinations of materials and
    ``--macos-title-bar-appearance`` appearances make sense or are unique.
    Materials that are not supported by you current macOS version fall back to
    the default value.
    macOS only

    ``<material>`` can be one of the following:

    :titlebar:              The standard macOS title bar material.
    :selection:             The standard macOS selection material.
    :menu:                  The standard macOS menu material.
    :popover:               The standard macOS popover material.
    :sidebar:               The standard macOS sidebar material.
    :headerView:            The standard macOS header view material.
    :sheet:                 The standard macOS sheet material.
    :windowBackground:      The standard macOS window background material.
    :hudWindow:             The standard macOS hudWindow material.
    :fullScreen:            The standard macOS full screen material.
    :toolTip:               The standard macOS tool tip material.
    :contentBackground:     The standard macOS content background material.
    :underWindowBackground: The standard macOS under window background material.
    :underPageBackground:   The standard macOS under page background material.

``--macos-title-bar-color=<color>``
    Sets the color of the title bar (default: completely transparent). Is
    influenced by ``--macos-title-bar-appearance`` and
    ``--macos-title-bar-material``.
    See ``--sub-color`` for color syntax.

``--macos-fs-animation-duration=<default|0-1000>``
    Sets the fullscreen resize animation duration in ms (default: default).
    The default value is slightly less than the system's animation duration
    (500ms) to prevent some problems when the end of an async animation happens
    at the same time as the end of the system wide fullscreen animation. Setting
    anything higher than 500ms will only prematurely cancel the resize animation
    after the system wide animation ended. The upper limit is still set at
    1000ms since it's possible that Apple or the user changes the system
    defaults. Anything higher than 1000ms though seems too long and shouldn't be
    set anyway.
    (macOS)


``--macos-app-activation-policy=<regular|accessory|prohibited>``
    Changes the App activation policy. With accessory the mpv icon in the Dock
    can be hidden. (default: regular)

    macOS only.

``--macos-geometry-calculation=<visible|whole>``
    This changes the rectangle which is used to calculate the screen position
    and size of the window (default: visible). ``visible`` takes the menu
    bar and Dock into account and the window is only positioned/sized within the
    visible screen frame rectangle, ``whole`` takes the whole screen frame
    rectangle and ignores the menu bar and Dock. Other previous restrictions
    still apply, like the window can't be placed on top of the menu bar etc.

    macOS only.

``--macos-render-timer=<timer>``
    Sets the mode (default: callback) for syncing the rendering of frames to the display's
    vertical refresh rate.
    macOS and Vulkan (macvk) only.

    ``<timer>`` can be one of the following:

    :callback: Syncs to the CVDisplayLink callback
    :precise:  Syncs to the time of the next vertical display refresh reported by the
               CVDisplayLink callback provided information
    :system:   No manual syncing, depend on the layer mechanic and the next drawable
    :feedback: Same as precise but uses the presentation feedback core mechanism

``--macos-menu-shortcuts=<yes|no>``
    Enables the default menu bar shortcuts (default: yes). The menu bar shortcuts always take
    precedence over any other shortcuts, they are not propagated to the mpv core and they can't be
    used in config files like ``input.conf`` or script bindings.

``--macos-bundle-path=path1,path2,...``
    App Bundles operate in their own shell environment that is different from the one in the
    terminal. The default PATH variable for all Bundles is ``/usr/bin:/bin:/usr/sbin:/sbin``.
    Because of that mpv can not find binaries installed by package manager that might be used in
    scripts for example. This option prepends all given paths to the default Bundle PATH.

    Default value in following order:

    :/usr/local/bin:     homebrew (Intel) install path
    :/usr/local/sbin:    homebrew (Intel) install path
    :/opt/local/bin:     MacPorts install path
    :/opt/local/sbin:    MacPorts install path
    :/opt/homebrew/bin:  homebrew (ARM) install path
    :/opt/homebrew/sbin: homebrew (ARM) install path

``--android-surface-size=<WxH>``
    Set dimensions of the rendering surface used by the Android gpu context.
    Needs to be set by the embedding application if the dimensions change during
    runtime (i.e. if the device is rotated), via the surfaceChanged callback.

    Android with ``--gpu-context=android`` only.

``--d3d11-composition-size=<WxH>``
    Set size of the output for d3d11 composition mode.
    When use composition mode, there is no window, must set the output size by
    the embedding application.

    Windows with ``--gpu-context=d3d11`` and  ``--d3d11-output-mode=composition`` only.

``--gpu-sw``
    Continue even if a software renderer is detected. This only works with
    OpenGL/Vulkan backends. For d3d11, see ``--d3d11-warp``.

``--gpu-context=<context1,context2,...[,]>``
    Specify a priority list of the GPU contexts to be used.
    The value ``auto`` (the default) selects the GPU context with the default autoprobe
    order. You can also pass ``help`` to get a complete list of compiled in backends
    (sorted by the default autoprobe order).

    Note that the default GPU context is subject to change, and must not be relied upon.
    If a certain GPU context needs to be used, it must be explicitly specified.

    auto
        auto-select (default). Note that this context must be used alone and
        does not participate in the priority list.
    win
        Win32/WGL
    winvk
        VK_KHR_win32_surface
    angle
        Direct3D11 through the OpenGL ES translation layer ANGLE. This supports
        almost everything the ``win`` backend does (if the ANGLE build is new
        enough).
    dxinterop (experimental)
        Win32, using WGL for rendering and Direct3D 9Ex for presentation. Works
        on Nvidia and AMD. Newer Intel chips with the latest drivers may also
        work.
    d3d11
        Win32, with native Direct3D 11 rendering.
    x11
        X11/GLX (deprecated/legacy, EGL is preferred these days)
    x11vk
        VK_KHR_xlib_surface
    wayland
        Wayland/EGL
    waylandvk
        VK_KHR_wayland_surface
    drm
        DRM/EGL
    displayvk
        VK_KHR_display. This backend is roughly the Vulkan equivalent of
        DRM/EGL, allowing for direct rendering via Vulkan without a display
        manager.
    x11egl
        X11/EGL
    android
        Android/EGL. Requires ``--wid`` be set to an ``android.view.Surface``.
    macvk
        Vulkan on macOS with a metal surface through a translation layer (experimental)

    This is an object settings list option. See `List Options`_ for details.

``--gpu-api=<type1,type2,...[,]>``
    Specify a priority list of accepted graphics APIs.

    auto
        Use any available API (default). Note that the default GPU API used for this
        value is subject to change, and must not be relied upon. If a certain GPU API
        needs to be used, it must be explicitly specified.
    opengl
        Allow only OpenGL (requires OpenGL 2.1+ or GLES 2.0+)
    vulkan
        Allow only Vulkan (requires a valid/working ``--spirv-compiler``)
    d3d11
        Allow only ``--gpu-context=d3d11``

    This is an object settings list option. See `List Options`_ for details.

``--opengl-es=<mode>``
    Controls which type of OpenGL context will be accepted:

    auto
        Allow all types of OpenGL (default)
    yes
        Only allow GLES
    no
        Only allow desktop/core GL

``--fbo-format=<fmt>``
    Selects the internal format of textures used for FBOs. The format can
    influence performance and quality of the video output. ``fmt`` can be one
    of: rgb8, rgb10, rgb10_a2, rgb16, rgb16f, rgb32f, rgba12, rgba16, rgba16f,
    rgba16hf, rgba32f.

    Default: ``auto``, which first attempts to utilize 16bit float
    (rgba16f, rgba16hf), and falls back to rgba16 if those are not available.
    Finally, attempts to utilize rgb10_a2 or rgba8 if all of the previous formats
    are not available.

``--gamma-factor=<0.1..2.0>``
    Set an additional raw gamma factor (default: 1.0). If gamma is adjusted in
    other ways (like with the ``--gamma`` option or key bindings and the
    ``gamma`` property), the value is multiplied with the other gamma value.

``--gamma-auto``
    Automatically corrects the gamma value depending on ambient lighting
    conditions (adding a gamma boost for bright rooms).

    This option is deprecated and may be removed in the future.

    NOTE: Only implemented on macOS and ``--vo=gpu``.

``--image-lut=<file>``
    Specifies a custom LUT file (in Adobe .cube format) to apply to the colors
    during image decoding. The exact interpretation of the LUT depends on
    the value of ``--image-lut-type``. (Only for ``--vo=gpu-next``)

``--image-lut-type=<value>``
    Controls the interpretation of color values fed to and from the LUT
    specified as ``--image-lut``. Valid values are:

    auto
        Chooses the interpretation of the LUT automatically from tagged
        metadata, and otherwise falls back to ``native``. (Default)
    native
        Applied to the raw image contents in its native colorspace, before
        decoding to RGB. For example, for a HDR10 image, this would be fed
        PQ-encoded YCbCr values in the range 0.0 - 1.0.
    normalized
        Applied to the normalized RGB image contents, after decoding from
        its native color encoding, but before linearization.
    conversion
        Fully replaces the color decoding. A LUT of this type should ingest the
        image's native colorspace and output normalized non-linear RGB.

``--target-colorspace-hint=<auto|yes|no>``
    When enabled, output colorspace metadata will be set on the swapchain
    depending on the GPU context and platform this may affect compositor/display.
    This can be used for "HDR passthrough" and to set the output colorspace
    for SDR content. In ``auto`` mode, the target colorspace is only set if the
    current display parameters are known. Currently, this is supported on
    Wayland, D3D11 and winvk contexts. The ``yes`` option will always try to set
    the colorspace, you may need to adjust the ``--target-*`` options to match
    your display capabilities.
    Requires a supporting driver and ``--vo=gpu-next``. (Default: ``auto``)

    .. note::
        Auto detected target colorspace metadata is not guaranteed to be always
        best choice. It depends on your compositor, driver, and display
        capabilities. However in most cases ``auto`` mode should work fine.

``--target-colorspace-hint-mode=<target|source|source-dynamic>``
    Select which metadata to use for the ``--target-colorspace-hint``.
    (Only for ``--vo=gpu-next``)

    target
        Uses metadata based on the target display's actual capabilities. This
        mode adapts the source content to the target display before output.
        Note: HDR primaries are not overridden by the ``--target-prim`` option
        this only affects the enclosing container for the colorspace.
        ``--target-gamut`` can be used to limit the output gamut if needed.

    source
        Uses the source content's metadata. This is the traditional
        "HDR passthrough" mode (SDR too), where it is assumed that the compositor
        and display will handle the colorspace directly and perform any necessary
        mappings.

    source-dynamic
        The same as ``source``, but uses dynamic per-scene metadata instead of
        static HDR10. This is experimental and depends on the display's ability
        to react to metadata changes. Note that this does not send full HDR10+
        or Dolby Vision metadata, but uses that information to produce HDR10
        with per-scene luminance values.

    Default is ``target``. If target display parameters are not available, this
    will fall back to ``source``. Note that this is done on individual properties
    basis, i.e. it will merge source params into target for unknown properties,
    though not the other way around.

    ``--target-*`` options override the metadata in both modes.

    .. note::
        The display ICC profile always takes precedence over any metadata.
        An ICC profile embedded in the file takes the place of its color tags
        (see ``--use-embedded-icc-profile``).

    .. note::
        It is highly recommended to use ``--target-colorspace-hint=<auto|yes>``
        to ensure the output colorspace is set correctly. This is crucial for
        all non-sRGB content, even SDR, to allow the compositor, driver, and
        display to properly interpret the signal.

        Unfortunately, it's not as easy as it sounds. While mpv performs
        high-quality color processing, we cannot guarantee what will happen
        after the signal leaves mpv. Therefore, you may need to adjust additional
        settings to ensure proper output. A one-size-fits-all default is not
        feasible.

        Now with the backstory out of the way:

        For HDR output the default of ``target`` should work fine, it will
        automatically infer the best target HDR parameters and surface format.
        For compatibility, displays are assumed to be in HDR mode, unless it's
        reported otherwise. (you can override this with ``--target-trc``).
        This way the HDR metadata is set and hopefully the compositor will
        handle the rest. If the input is SDR, it will be converted to PQ with
        primaries set to source values.

        For SDR output, for targets where mpv cannot determine whether the target
        is HDR or SDR, you can use ``source`` mode. Metadata set will match the
        input colorspace. In case of HDR input, it will be passthrough as-is.
        Alternatively, you can use ``target`` mode and set ``--target-trc`` to
        a SDR transfer function. This way any input will be converted to SDR.

        Use the stats display to verify the input and output colorspace settings.

        TL;DR: Use ``--target-colorspace-hint=auto`` and adjust ``--target-*``
        parameters to match your target display capabilities, until it looks best
        for you. Use `Conditional auto profiles`_ for specific adjustments. Avoid
        using ``--target-colorspace-hint=no`` unless it's sRGB content, but even
        then it's better to set the colorspace metadata.

    .. note::
        Additional chatter about the "HDR passthrough" mode: There is a belief
        that this mode should send the source HDR signal as-is to the display,
        and the display will magically handle it, no matter what. This is not
        always true. In some cases it is better to send the HDR signal
        tone-mapped to the target display's capabilities, and the best way to do
        this is within mpv itself.

        This is generally handled by either the compositor or the GPU driver.
        You can probably find HDR "calibration" options somewhere in your system.

        You can choose which metadata to send to the display and manually tweak
        it using the ``--target-*`` options. You can also try
        ``--inverse-tone-mapping`` if you want to make everything appear more
        HDR-like.

        Your mileage may vary, this highly depends on the target display, there
        is no single answer, but try experimenting, you may be surprised.

``--target-colorspace-hint-strict``
    When enabled (default), the configured swapchain colorspace (with the hint)
    will be respected. In this mode, the ``--target-*`` options act only as a
    hint, while the negotiated swapchain format is used for rendering output.
    This ensures correct results, since downstream processing depends on the
    signaled colorspace. When disabled, the swapchain colorspace will be
    overridden to match the ``--target-*`` options. (Only for ``--vo=gpu-next``)

``--target-prim=<value>``
    Specifies the primaries of the display. Video colors will be adapted to
    this colorspace when ICC color management is not being used. Valid values
    are:

    auto
        Disable any adaptation, except for atypical color spaces. Specifically,
        wide/unusual gamuts get automatically adapted to BT.709, while standard
        gamut (i.e. BT.601 and BT.709) content is not touched. (default)
    bt.470m
        ITU-R BT.470 M
    bt.601-525
        ITU-R BT.601 (525-line SD systems, eg. NTSC), SMPTE 170M/240M
    bt.601-625
        ITU-R BT.601 (625-line SD systems, eg. PAL/SECAM), ITU-R BT.470 B/G
    bt.709
        ITU-R BT.709 (HD), IEC 61966-2-4 (sRGB), SMPTE RP177 Annex B
    bt.2020
        ITU-R BT.2020 (UHD)
    apple
        Apple RGB
    adobe
        Adobe RGB (1998)
    prophoto
        ProPhoto RGB (ROMM)
    cie1931
        CIE 1931 RGB (not to be confused with CIE XYZ)
    dci-p3
        DCI-P3 (Digital Cinema Colorspace), SMPTE RP431-2
    display-p3
        DCI-P3 with a D65 white point
    v-gamut
        Panasonic V-Gamut (VARICAM) primaries
    s-gamut
        Sony S-Gamut (S-Log) primaries

``--target-trc=<value>``
    Specifies the transfer characteristics (gamma) of the display. Video colors
    will be adjusted to this curve when ICC color management is not being used.
    Valid values are:

    auto
        Disable any adaptation, except for atypical transfers. Specifically,
        HDR or linear light source material gets automatically converted to
        gamma 2.2, while SDR content is not touched. (default)
    bt.1886
        ITU-R BT.1886 curve (assuming infinite contrast)
    srgb
        IEC 61966-2-4 (sRGB)
    linear
        Linear light output
    gamma1.8
        Pure power curve (gamma 1.8), also used for Apple RGB
    gamma2.0
        Pure power curve (gamma 2.0)
    gamma2.2
        Pure power curve (gamma 2.2)
    gamma2.4
        Pure power curve (gamma 2.4)
    gamma2.6
        Pure power curve (gamma 2.6)
    gamma2.8
        Pure power curve (gamma 2.8), also used for BT.470-BG
    prophoto
        ProPhoto RGB (ROMM)
    pq
        ITU-R BT.2100 PQ (Perceptual quantizer) curve, aka SMPTE ST2084
    hlg
        ITU-R BT.2100 HLG (Hybrid Log-gamma) curve, aka ARIB STD-B67
    v-log
        Panasonic V-Log (VARICAM) curve
    s-log1
        Sony S-Log1 curve
    s-log2
        Sony S-Log2 curve
    scrgb
        scRGB, extended linear light transfer. Supports both HDR
        and wide color gamut content. The output gamut defaults to BT.709
        unless display primaries are reported by the system. You can also use
        ``--target-gamut`` to manually specify a wider gamut.
        (``--vo=gpu-next`` only)

    .. note::

        When using HDR output formats, mpv will encode to the specified
        curve but it will not set any HDMI flags or other signalling that might
        be required for the target device to correctly display the HDR signal.
        The user should independently guarantee this before using these signal
        formats for display.

``--target-peak=<auto|nits>``
    Specifies the measured peak brightness of the output display, in cd/m^2
    (AKA nits). The interpretation of this brightness depends on the configured
    ``--target-trc``. In all cases, it imposes a limit on the signal values
    that will be sent to the display. If the source exceeds this brightness
    level, a tone mapping filter will be inserted. For HLG, it has the
    additional effect of parametrizing the inverse OOTF, in order to get
    colorimetrically consistent results with the mastering display. For SDR, or
    when using an ICC (profile (``--icc-profile``), setting this to a value
    above 203 essentially causes the display to be treated as if it were an HDR
    display in disguise. (See the note below)

    In ``auto`` mode (the default), the chosen peak is an appropriate value
    based on the TRC in use. For SDR curves, it uses 203. For HDR curves, it
    uses 203 * the transfer function's nominal peak. If available, it will use
    the target display's peak brightness as reported by the display.

    .. note::

        When using an SDR transfer function, this is normally not needed, and
        setting it may lead to very unexpected results. The one time it *is*
        useful is if you want to calibrate a HDR display using traditional
        transfer functions and calibration equipment. In such cases, you can
        set your HDR display to a high brightness such as 800 cd/m^2, and then
        calibrate it to a standard curve like gamma2.8. Setting this value to
        800 would then instruct mpv to essentially treat it as an HDR display
        with the given peak. This may be a good alternative in environments
        where PQ or HLG input to the display is not possible, and makes it
        possible to use HDR displays with mpv regardless of operating system
        support for HDMI HDR metadata.

        In such a configuration, we highly recommend setting ``--tone-mapping``
        to ``mobius`` or even ``clip``.

``--target-contrast=<auto|10-1000000|inf>``
    Specifies the measured contrast of the output display. ``--target-contrast``
    in conjunction with ``--target-peak`` value is used to calculate display
    black point. Used in black point compensation during HDR tone-mapping.
    ``auto`` is the default and assumes 1000:1 contrast as a typical SDR display
    would have or an infinite contrast when HDR ``--target-trc`` is used.
    If supported by the API, display contrast will be used as reported.
    ``inf`` contrast specifies display with perfect black level, in practice OLED.
    (Only for ``--vo=gpu-next``)

``--target-gamut=<value>``
    Constrains the gamut of the display. You can use this option to output e.g.
    DCIP3-in-BT.2020. Set ``--target-prim`` to the primaries of the containing
    colorspace (into which values will be encoded), and ``--target-gamut`` to
    the gamut you want to limit colors to.

    Accepts either a named primary set (same values as ``--target-prim``) or
    8 comma-separated CIE xy chromaticity values specifying custom primaries
    in the format ``Rx,Ry,Gx,Gy,Bx,By,Wx,Wy`` (red, green, blue, white point).
    All values must be in the range 0.0-1.0. Use ``--target-gamut=help`` to
    list all named primaries. (Only for ``--vo=gpu-next``)

    .. note::

        If the selected gamut is wider, it will be limited to ``--target-prim``.
        Additionally, if ``--target-colorspace-hint`` is specified, the signaled
        gamut will be limited to the supported gamut of the swapchain. Which may
        differ from the requested ``--target-prim``.

``--target-lut=<file>``
    Specifies a custom LUT file (in Adobe .cube format) to apply to the colors
    before display on-screen. This LUT is fed values in normalized RGB, after
    encoding into the target colorspace, so after the application of
    ``--target-trc``. (Only for ``--vo=gpu-next``)

``--hdr-reference-white=<auto|10-10000>``
    Specifies the assumed peak brightness of the mastering display for SDR
    content, in cd/m² (nits). This is used as HDR diffuse white level for SDR
    content. Essentially this is the SDR brightness in HDR container.
    (Only for ``--vo=gpu-next``)

    In ``auto`` mode (default), the reference white luminance is queried from
    the system. This is currently only supported on Windows. If the system does
    not provide a value, 203 cd/m² is assumed.

    .. note::

        This option overrides the ``--target-peak`` if is set and the target
        transfer function is SDR. This way you can control SDR output separately
        from HDR output.

``--sdr-adjust-gamma=<auto|yes|no>``
    SDR transfer functions are often ambiguous or mismatched. Even if files are
    tagged with a specific function (e.g. ``bt.709``), the actual content may
    not match. For example, most screen capture software tags its output as
    ``bt.709``, but the content is usually a direct sRGB capture.

    On the target side, "sRGB" is also ambiguous, some displays are factory
    calibrated to a pure power 2.2 gamma, while others may use the sRGB
    piecewise curve. Both of which are typically configured as "sRGB" in the
    swapchain configuration. Similar inconsistencies exist across compositor
    implementations of color management, as different platforms handle this in
    different ways. See also ``--treat-srgb-as-power22``.
    Additionally, ``bt.1886`` requires display contrast ratio to be known for
    correct rendering, which is often unavailable. Use``--target-contrast`` to
    specify it.

    This option controls whether SDR content should have its gamma adjusted.
    It only applies to the "sRGB" swapchain target configuration, since that is
    the most common and ambiguous case. If set to ``no``, content tagged as
    ``sRGB``, ``gamma2.2`` or ``bt.1886`` will be rendered as-is. If set to
    ``yes``, it will be converted based on the available metadata.

    ``auto`` (default) behaves like ``no``, except when ``--target-trc`` is
    explicitly set, in which case it behaves like ``yes``.

    Generally it's recommended to enable this option, if you can ensure that
    both source and target metadata is correct.

    (Only for ``--vo=gpu-next``)

``--treat-srgb-as-power22=<no|input|output|both|auto>``
    When enabled, sRGB is (de)linearized using a pure power 2.2 curve instead of
    the standard sRGB piecewise transfer function.

    ``auto`` behaves like ``both``, with possible platform-specific adjustments
    to ensure a consistent appearance. Depending on the platform, the sRGB EOTF
    used by the system compositor may differ. With a display ICC profile that
    has the piecewise sRGB curve, sRGB input is linearized with that curve too.

    The default is ``auto``. (Only for ``--vo=gpu-next``)

``--tone-mapping=<value>``
    Specifies the algorithm used for tone-mapping images onto the target
    display. This is relevant for both HDR->SDR conversion as well as gamut
    reduction (e.g. playing back BT.2020 content on a standard gamut display).
    Valid values are:

    auto
        Maps to ``bt.2390`` when using ``--vo=gpu``, and to ``spline`` with
        ``--vo=gpu-next``. (Default)
    clip
        Hard-clip any out-of-range values. Use this when you care about
        perfect color accuracy for in-range values at the cost of completely
        distorting out-of-range values. Not generally recommended.
    mobius
        Generalization of Reinhard to a Möbius transform with linear section.
        Smoothly maps out-of-range values while retaining contrast and colors
        for in-range material as much as possible. Use this when you care about
        color accuracy more than detail preservation. This is somewhere in
        between ``clip`` and ``reinhard``, depending on the value of
        ``--tone-mapping-param``.
    reinhard
        Reinhard tone mapping algorithm. Very simple continuous curve.
        Preserves overall image brightness but uses nonlinear contrast, which
        results in flattening of details and degradation in color accuracy.
    hable
        Similar to ``reinhard`` but preserves both dark and bright details
        better (slightly sigmoidal), at the cost of slightly darkening /
        desaturating everything. Developed by John Hable for use in video
        games. Use this when you care about detail preservation more than
        color/brightness accuracy. This is roughly equivalent to
        ``--tone-mapping=reinhard --tone-mapping-param=0.24``. If possible,
        you should also enable ``--hdr-compute-peak`` for the best results.
    bt.2390
        Perceptual tone mapping curve (EETF) specified in ITU-R Report BT.2390.
    gamma
        Fits a logarithmic transfer between the tone curves.
    linear
        Linearly stretches the entire reference gamut to (a linear multiple of)
        the display.
    spline
        Perceptually linear single-pivot polynomial. (``--vo=gpu-next`` only)
    bt.2446a
        HDR<->SDR mapping specified in ITU-R Report BT.2446, method A. This is
        the recommended curve for well-mastered content. (``--vo=gpu-next``
        only)
    st2094-40
        Dynamic HDR10+ tone-mapping method specified in SMPTE ST2094-40 Annex
        B. In the absence of metadata, falls back to a fixed spline matched to
        the input/output average brightness characteristics. (``--vo=gpu-next``
        only)
    st2094-10
        Dynamic tone-mapping method specified in SMPTE ST2094-10 Annex B.2.
        Conceptually simpler than ST2094-40, and generally produces worse
        results.

``--tone-mapping-knee-adaptation=<0.0..1.0>``
    Controls how strongly the knee point adapts to the source scene average
    brightness, relative to the target average in PQ space. A value of 1.0
    fully adapts the source average to the target average, while 0.0 disables
    adaptation. Defaults to 0.4.

    Affects ``st2094-40``, ``st2094-10`` and ``spline``.
    (``--vo=gpu-next`` only)

``--tone-mapping-knee-minimum=<0.0..0.5>``
    Sets the minimum knee point as a fraction of the PQ luminance range.
    Limits how low the automatically determined knee point can be.
    Defaults to 0.1. (``--vo=gpu-next`` only)

``--tone-mapping-knee-maximum=<0.5..1.0>``
    Sets the maximum knee point as a fraction of the PQ luminance range.
    Limits how high the automatically determined knee point can be.
    Defaults to 0.8. (``--vo=gpu-next`` only)

``--tone-mapping-knee-default=<0.0..1.0>``
    Sets the fallback knee point used when source scene average brightness
    metadata is unavailable. Normally, the knee point is determined from
    the source scene average instead. The value should be between
    ``--tone-mapping-knee-minimum`` and ``--tone-mapping-knee-maximum``.
    Defaults to 0.4. (``--vo=gpu-next`` only)

``--tone-mapping-knee-offset=<0.5..2.0>``
    Sets the knee point offset for ``bt.2390``. The ITU-R specification
    defines 0.5 as the default, but libplacebo uses 1.0.
    Defaults to 1.0. (``--vo=gpu-next`` only)

``--tone-mapping-slope-tuning=<0.0..10.0>``
    Controls how the slope of the ``spline`` curve is adjusted based on
    the difference between source and target peaks. The tuning aims to
    preserve a slope closer to 1.0 for small differences and approach
    linear mapping for larger differences. Defaults to 1.5.
    (``--vo=gpu-next`` only)

``--tone-mapping-slope-offset=<0.0..1.0>``
    Controls the slope adjustment of the ``spline`` curve, together with
    ``--tone-mapping-slope-tuning``. Defaults to 0.2.
    (``--vo=gpu-next`` only)

``--tone-mapping-spline-contrast=<0.0..1.5>``
    Controls the contrast of the ``spline`` curve. Higher values produce
    a steeper curve, preserving midtone contrast at the cost of shadow
    and highlight detail. Lower values produce a shallower curve,
    preserving highlights at the cost of midtone contrast. Values above
    1.0 can increase contrast beyond that of the source.
    Defaults to 0.5. (``--vo=gpu-next`` only)

``--tone-mapping-reinhard-contrast=<0.0..1.0>``
    Sets the local contrast coefficient at the display peak for
    ``reinhard``. A value of 0.5 makes reference white approximately
    half as bright as when clipping. Defaults to 0.5.
    (``--vo=gpu-next`` only)

``--tone-mapping-linear-knee=<0.0..1.0>``
    Sets the knee point for the legacy ``mobius`` and ``gamma`` curves,
    which operate on linear light. Defaults to 0.3.
    (``--vo=gpu-next`` only)

``--tone-mapping-exposure=<0.0..10.0>``
    Sets the linear exposure or gain applied by the ``linear`` curve.
    Defaults to 1.0.
    (``--vo=gpu-next`` only)

``--tone-mapping-param=<value>``
    Set tone mapping parameters. By default, this is set to the special string
    ``default``, which maps to an algorithm-specific default value. Ignored if
    the tone mapping algorithm is not tunable. This affects the following tone
    mapping algorithms:

    clip
        Specifies an extra linear coefficient to multiply into the signal
        before clipping. Defaults to 1.0.
    mobius
        Specifies the transition point from linear to mobius transform. Every
        value below this point is guaranteed to be mapped 1:1. The higher the
        value, the more accurate the result will be, at the cost of losing
        bright details. Defaults to 0.3, which due to the steep initial slope
        still preserves in-range colors fairly accurately.
    reinhard
        Specifies the local contrast coefficient at the display peak. Defaults
        to 0.5, which means that in-gamut values will be about half as bright
        as when clipping.
    bt.2390
        Specifies the offset for the knee point. Defaults to 1.0, which is
        higher than the value from the original ITU-R specification (0.5).
        (``--vo=gpu-next`` only)
    gamma
        Specifies the exponent of the function. Defaults to 1.8.
    linear
        Specifies the scale factor to use while stretching. Defaults to 1.0.
    spline
        Specifies the knee point (in PQ space). Defaults to 0.30.
    st2094-10
        Specifies the contrast (slope) at the knee point. Defaults to 1.0.

    This option only affects ``--vo=gpu``. For ``--vo=gpu-next``, use
    ``--tone-mapping-*`` options instead.

``--inverse-tone-mapping``
    If set, allows inverse tone mapping (expanding dynamic range). Can be used
    for upscaling SDR content to HDR, or for making HDR content brighter.
    Not supported by all tone mapping curves. Use with caution.
    (``--vo=gpu-next`` only)

``--tone-mapping-max-boost=<1.0..10.0>``
    Upper limit for how much the tone mapping algorithm is allowed to boost
    the average brightness by over-exposing the image. The default value of 1.0
    allows no additional brightness boost. A value of 2.0 would allow
    over-exposing by a factor of 2, and so on. Raising this setting can help
    reveal details that would otherwise be hidden in dark scenes, but raising
    it too high will make dark scenes appear unnaturally bright. (``--vo=gpu``
    only)

``--tone-mapping-visualize``
    Display a (PQ-PQ) graph of the active tone-mapping LUT. Intended only for
    debugging purposes. The X axis shows PQ input values, the Y axis shows PQ
    output values. The tone-mapping curve is shown in green/yellow. Yellow
    means the brightness has been boosted from the source, dark blue regions
    show where the brightness has been reduced. The extra colored regions and
    lines indicate various monitor limits, as well a reference diagonal
    (neutral tone-mapping) and source scene average brightness information (if
    available). (``--vo=gpu-next`` only)

``--gamut-mapping-mode``
    Specifies the algorithm used for reducing the gamut of images for the
    target display, after any tone mapping is done.

    auto
        Choose the best mode automatically. (Default)
    clip
        Hard-clip to the gamut (per-channel). Very low quality, but free.
    perceptual
        Performs a perceptually balanced gamut mapping using a soft knee
        function to roll-off clipped regions, and a hue shifting function to
        preserve saturation. (``--vo=gpu-next`` only)
    relative
        Performs relative colorimetric clipping, while maintaining an
        exponential relationship between brightness and chromaticity.
        (``--vo=gpu-next`` only)
    saturation
        Performs simple RGB->RGB saturation mapping. The input R/G/B channels
        are mapped directly onto the output R/G/B channels. Will never clip,
        but will distort all hues and/or result in a faded look.
        (``--vo=gpu-next`` only)
    absolute
        Performs absolute colorimetric clipping. Like ``relative``, but does
        not adapt the white point. (``--vo=gpu-next`` only)
    desaturate
        Performs constant-luminance colorimetric clipping, desaturing colors
        towards white until they're in-range.
    darken
        Uniformly darkens the input slightly to prevent clipping on blown-out
        highlights, then clamps colorimetrically to the input gamut boundary,
        biased slightly to preserve chromaticity over luminance.
        (``--vo=gpu-next`` only)
    warn
        Performs no gamut mapping, but simply highlights out-of-gamut pixels.
    linear
        Linearly/uniformly desaturates the image in order to bring the entire
        image into the target gamut. (``--vo=gpu-next`` only)

``--hdr-compute-peak=<auto|yes|no>``
    Compute the HDR peak and frame average brightness per-frame instead of
    relying on tagged metadata. These values are averaged over local regions as
    well as over several frames to prevent the value from jittering around too
    much. This option basically gives you dynamic, per-scene tone mapping.
    Requires compute shaders, which is a fairly recent OpenGL feature, and will
    probably also perform horribly on some drivers, so enable at your own risk.
    The special value ``auto`` (default) will enable HDR peak computation
    automatically if compute shaders and SSBOs are supported.

``--allow-delayed-peak-detect``
    When using ``--hdr-compute-peak``, allow delaying the detected peak by a
    frame when beneficial for performance. In particular, this is required to
    avoid an unnecessary FBO indirection when no advanced rendering is required
    otherwise. Has no effect if there already is an indirect pass, such as when
    advanced scaling is enabled. Defaults to no. (Only affects
    ``--vo=gpu-next``, note that ``--vo=gpu`` always delays the peak.)

``--hdr-peak-percentile=<0.0..100.0>``
    Which percentile of the input image brightness histogram to consider as the
    true peak of the scene. If this is set to 100 (default), the
    brightest pixel is measured. Otherwise, the top of the frequency
    distribution is progressively cut off. Setting this too low will cause
    clipping of very bright details, but can improve the dynamic brightness
    range of scenes with very bright isolated highlights. Values other than 100
    come with a small performance penalty. (Only for ``--vo=gpu-next``)

``--hdr-peak-decay-rate=<0.0..1000.0>``
    The decay rate used for the HDR peak detection algorithm (default: 20.0).
    This is only relevant when ``--hdr-compute-peak`` is enabled. Higher values
    make the peak decay more slowly, leading to more stable values at the cost
    of more "eye adaptation"-like effects (although this is mitigated somewhat
    by ``--hdr-scene-threshold``). A value of 0.0 (the lowest possible) disables
    all averaging, meaning each frame's value is used directly as measured,
    but doing this is not recommended for "noisy" sources since it may lead
    to excessive flicker. (In signal theory terms, this controls the time
    constant "tau" of an IIR low pass filter)

``--hdr-scene-threshold-low=<0.0..100.0>``, ``--hdr-scene-threshold-high=<0.0..100.0>``
    The lower and upper thresholds (in dB) for a brightness difference
    to be considered a scene change (default: 1.0 low, 3.0 high). This is only
    relevant when ``--hdr-compute-peak`` is enabled. Normally, small
    fluctuations in the frame brightness are compensated for by the peak
    averaging mechanism, but for large jumps in the brightness this can result
    in the frame remaining too bright or too dark for up to several seconds,
    depending on the value of ``--hdr-peak-decay-rate``. To counteract this,
    when the brightness between the running average and the current frame
    exceeds the low threshold, mpv will make the averaging filter more
    aggressive, up to the limit of the high threshold (at which point the
    filter becomes instant).

``--hdr-contrast-recovery=<0.0..2.0>``, ``--hdr-contrast-smoothness=<1.0..100.0>``
    Enables the HDR contrast recovery algorithm, which is to designed to
    enhance contrast of HDR video after tone mapping. The strength (default:
    0.0) indicates the degree of contrast recovery, with 0.0 being completely
    disabled and 1.0 being 100% strength. Values higher than 1.0 are allowed,
    but may result in excessive sharpening. The smoothness (default: 3.5)
    indicates the degree to which the HDR source is low-passed in order to
    obtain contrast information - a value of 2.0 corresponds to 2x downscaling.
    Users on low DPI displays (<= 100) may want to lower this value, while
    users on very high DPI displays ("retina") may want to increase it. (Only
    for ``vo=gpu-next``)

``--hdr-mastering-clip=<0.0..1.0>``
    Controls soft clipping of source values above the mastering display's peak
    luminance when the mastering metadata is considered reliable. The effect
    fades out as the measured scene luminance exceeds the mastering peak.
    Defaults to 1.0. (``--vo=gpu-next`` only)

``--hdr-film-strength=<0.0..2.0>``
    Controls the strength of the film-like response during tone mapping. Higher
    values whiten compressed highlights at the cost of saturation, while lower
    values preserve their original chromaticity. Values above 1.0 increase the
    effect further at the risk of clipping highlights. Defaults to 0.3.
    (``--vo=gpu-next`` only)

``--use-embedded-icc-profile``
    Use the ICC profile embedded in media files such as PNG images as their
    colorspace, in place of the color tags (Default: yes). Requires LittleCMS 2
    support.

    With ``--vo=gpu``, this only works when also using a display ICC profile
    (``--icc-profile`` or ``--icc-profile-auto``).

``--icc-profile=<file>``
    Load an ICC profile and use it to transform video RGB to screen output.
    Needs LittleCMS 2 support compiled in. This option overrides the
    ``--target-prim``, ``--target-trc`` and ``--icc-profile-auto`` options.

    .. note::
        With a display ICC profile (this option or ``--icc-profile-auto``) the
        output is in the colorspace of the display. A system that color manages
        the window converts it again, from the colorspace of the window (see
        ``--target-colorspace-hint``). The colors are only right if that is the
        colorspace of the display, which mpv cannot ensure on every platform.
        Don't mix display ICC profiles with system color management, unless you
        know what you are doing and ensure that swapchain colorspace matches the
        display profile.

``--icc-profile-auto``
    Automatically select the ICC display profile currently specified by the
    display settings of the operating system.

    NOTE: On Windows, the default profile must be an ICC profile. WCS profiles
    are not supported.

    Applications using libmpv with the render API need to provide the ICC
    profile via ``MPV_RENDER_PARAM_ICC_PROFILE``.

``--icc-cache``
    Store and load 3DLUTs created from the ICC profile on disk in the
    cache directory (Default: ``yes``). This can be used to speed up loading,
    since LittleCMS 2 can take a while to create a 3D LUT. Note that these
    files contain uncompressed LUTs. Their size depends on the
    ``--icc-3dlut-size``, and can be very big.

    On `--vo=gpu-next`, files that have not been accessed in the last 24 hours
    may be cleared if the cache limit (1.5 GiB) is exceeded.

    On ``--vo=gpu``, this is not cleaned automatically, so old, unused cache
    files may stick around indefinitely.

``--icc-cache-dir``
    The directory where icc cache is stored. Cache is stored in the system's
    cache directory (usually ``~/.cache/mpv``) if this is unset.

``--icc-intent=<value>``
    Specifies the ICC intent used for the color transformation (when using
    ``--icc-profile``).

    0
        perceptual
    1
        relative colorimetric (default)
    2
        saturation
    3
        absolute colorimetric

``--icc-3dlut-size=<auto|RxGxB>``
    Size of the 3D LUT generated from the ICC profile in each dimension. The
    default of ``auto`` means to pick the size automatically based on the
    profile characteristics. Sizes may range from 2 to 512.

    NOTE: Setting this option to anything other than ``auto`` is **strongly**
    discouraged, except for testing.

``--icc-force-contrast=<no|0-1000000|inf>``
    Override the target device's detected contrast ratio by a specific value.
    This is detected automatically from the profile if possible, but for some
    profiles it might be missing, causing the contrast to be assumed as
    infinite. As a result, video may appear darker than intended. If this is
    the case, setting this option might help. This only affects BT.1886
    content. The default of ``no`` means to use the profile values. The special
    value ``inf`` causes the BT.1886 curve to be treated as a pure power gamma
    2.4 function. (Only for ``--vo=gpu``)

``--icc-use-luma``
    Use ICC profile luminance value. (Only for ``--vo=gpu-next``)

``--lut=<file>``
    Specifies a custom LUT (in Adobe .cube format) to apply to the colors
    as part of color conversion. The exact interpretation depends on the value
    of ``--lut-type``. (Only for ``--vo=gpu-next``)

``--lut-type=<value>``
    Controls the interpretation of color values fed to and from the LUT
    specified as ``--lut``. Valid values are:

    auto
        Chooses the interpretation of the LUT automatically from tagged
        metadata, and otherwise falls back to ``native``. (Default)
    native
        Applied to raw image contents in its native RGB colorspace (non-linear
        light), before conversion to the output color space.
    normalized
        Applied to the normalized RGB image contents, in linear light, before
        conversion to the output color space.
    conversion
        Fully replaces the conversion from the image color space to the output
        color space. If such a LUT is present, it has the highest priority, and
        overrides any ICC profiles, as well as options related to tone mapping
        and output colorimetry (``--target-prim``, ``--target-trc`` etc.).

``--blend-subtitles=<yes|video|no>``
    Blend subtitles directly onto upscaled video frames, before interpolation
    and/or color management (default: no). Enabling this causes subtitles to be
    affected by ``--icc-profile``, ``--target-prim``, ``--target-trc``,
    ``--interpolation``, ``--gamma-factor`` and ``--glsl-shaders``. It also
    increases subtitle performance when using ``--interpolation``.

    The downside of enabling this is that it restricts subtitles to the visible
    portion of the video, so you can't have subtitles exist in the black
    margins below a video (for example).

    If ``video`` is selected, the behavior is similar to ``yes``, but subs are
    drawn at the video's native resolution, and scaled along with the video.

    .. note:: ``--vo=gpu-next`` with ``--blend-subtitles=video`` will
              correctly follow ``--video-rotate`` if rotated in 90-degree steps.

    .. warning:: With ``--vo=gpu-next``, the ``--blend-subtitles=video`` mode
                 blends the subtitles after scaling the video, similar to
                 ``--blend-subtitles=yes``. The difference is that the subtitles
                 are rendered at the video's native resolution and then scaled
                 separately to blend with the video. This is useful for
                 performance reasons, as it allows subtitles to be rendered at a
                 lower resolution, but it does not have the same effect as
                 hardsubbing, which would require blending before scaling. This
                 may change in the future.

    .. warning:: This changes the way subtitle colors are handled. Normally,
                 subtitle colors are assumed to be in sRGB and color managed as
                 such. Enabling this makes them treated as being in the video's
                 color space instead. This is good if you want things like
                 softsubbed ASS signs to match the video colors, but may cause
                 SRT subtitles or similar to look slightly off.

``--background=<none|color|tiles>``
    If the frame has an alpha component, decide what kind of background, if any,
    to blend it with. This does nothing if there is no alpha component.

    color
        Blend the frame against the background color (``--background-color``,
        normally black).
    tiles
        Blend the frame against a checkerboard pattern with colors specified
        in the ``--background-tile-color-0`` and ``--background-tile-color-1``
        options and tile size specified in the ``--background-tile-size`` option
        (default).
    none
        Do not blend the frame and leave the alpha as is.

    Background transparency on d3d11 requires ``--d3d11-flip=no``.

    Before mpv 0.38.0, this option used to accept a color value specifying the
    background color. This is now done by the ``--background-color`` option.
    Use that instead.

``--background-color=<color>``
    Color used to draw parts of the mpv window not covered by video in
    ``--background=color`` mode.
    See the ``--sub-color`` option for how colors are defined.

``--background-tile-color-0=<color>``, ``--background-tile-color-1=<color>``
    Colors used to draw parts of the mpv window not covered by video in
    ``--background=tiles`` mode.
    See the ``--sub-color`` option for how colors are defined.

``--background-tile-size=<1-4096>``
    Tile size used to draw parts of the mpv window not covered by video in
    ``--background=tiles`` mode (default: 16).

``--border-background=<none|color|tiles|blur>``
    Same as ``--background`` but only applies to the black bar/border area of
    the window. ``vo=gpu-next`` only. Defaults to ``color``.

``--background-blur-radius=<radius>``
    The blur radius (in pixels) to use for ``--border-background=blur``

``--opengl-rectangle-textures``
    Force use of rectangle textures (default: no). Normally this shouldn't have
    any advantages over normal textures. Note that hardware decoding overrides
    this flag. Could be removed any time.

``--gpu-tex-pad-x``, ``--gpu-tex-pad-y``
    Enlarge the video source textures by this many pixels. For debugging only
    (normally textures are sized exactly, but due to hardware decoding interop
    we may have to deal with additional padding, which can be tested with these
    options). Could be removed any time.

``--opengl-early-flush=<yes|no|auto>``
    Call ``glFlush()`` after rendering a frame and before attempting to display
    it (default: auto). Can fix stuttering in some cases, in other cases
    probably causes it. The ``auto`` mode will call ``glFlush()`` only if
    the renderer is going to wait for a while after rendering, instead of
    flipping GL front and backbuffers immediately (i.e. it doesn't call it
    in display-sync mode).

    On macOS this is always deactivated because it only causes performance
    problems and other regressions.

``--gpu-dumb-mode=<yes|no|auto>``
    This mode is extremely restricted, and will disable most extended
    features. That includes high quality scalers and custom shaders!

    It is intended for hardware that does not support FBOs (including GLES,
    which supports it insufficiently), or to get some more performance out of
    bad or old hardware.

    This mode is forced automatically if needed, and this option is mostly
    useful for debugging. The default of ``auto`` will enable it automatically
    if nothing uses features which require FBOs.

    This option might be silently removed in the future.

``--gpu-shader-cache``
    Store and load compiled GLSL shaders in the cache directory (Default:
    ``yes``). Normally, shader compilation is very fast, so this is not usually
    needed. It mostly matters for anything involving GLSL to SPIR-V conversion,
    that is: D3D11, ANGLE or Vulkan, as well as on some other proprietary
    drivers. Enabling this can improve startup performance on these platforms.

    On `--vo=gpu-next`, files that have not been accessed in the last 24 hours
    may be cleared if the cache limit (128 MiB) is exceeded.

    On ``--vo=gpu``, this is not cleaned automatically, so old, unused cache
    files may stick around indefinitely.

``--gpu-shader-cache-dir``
    The directory where gpu shader cache is stored. Cache is stored in the system's
    cache directory (usually ``~/.cache/mpv``) if this is unset.

``--libplacebo-opts=<key>=<value>[,<key>=<value>[,...]]``
    Passes extra raw option to the libplacebo rendering backend (used by
    ``--vo=gpu-next``). May override the effects of any other options set using
    the normal options system. Requires libplacebo v6.309 or higher. Included
    for debugging purposes only. For more information, see:

    https://libplacebo.org/options/


Video Sync
----------

``--mc=<seconds/frame>``
    Maximum A-V sync correction per frame (in seconds)

``--autosync=<factor>``
    Gradually adjusts the A/V sync based on audio delay measurements.
    Specifying ``--autosync=0``, the default, will cause frame timing to be
    based entirely on audio delay measurements. Specifying ``--autosync=1``
    will do the same, but will subtly change the A/V correction algorithm. An
    uneven video framerate in a video which plays fine with ``--audio=no`` can
    often be helped by setting this to an integer value greater than 1. The
    higher the value, the closer the timing will be to ``--audio=no``. Try
    ``--autosync=30`` to smooth out problems with sound drivers which do not
    implement a perfect audio delay measurement. With this value, if large A/V
    sync offsets occur, they will only take about 1 or 2 seconds to settle
    out. This delay in reaction time to sudden A/V offsets should be the only
    side effect of turning this option on, for all sound drivers.

``--video-timing-offset=<seconds>``
    Control how long before video display target time the frame should be
    rendered (default: 0.050). If a video frame should be displayed at a
    certain time, the VO will start rendering the frame earlier, and then will
    perform a blocking wait until the display time, and only then "swap" the
    frame to display. The rendering cannot start before the previous frame is
    displayed, so this value is implicitly limited by the video framerate. With
    normal video frame rates, the default value will ensure that rendering is
    always immediately started after the previous frame was displayed. On the
    other hand, setting a too high value can reduce responsiveness with low
    FPS value.

    This option is interesting for client API users using the render API
    because you can stop it from limiting your FPS
    (see ``mpv_render_context_render()`` documentation).

    This applies only to audio timing modes (e.g. ``--video-sync=audio``). In
    other modes (``--video-sync=display-...``), video timing relies on vsync
    blocking, and this option is not used.

``--video-sync=<audio|...>``
    How the player synchronizes audio and video.

    If you use this option, you usually want to set it to ``display-resample``
    to enable a timing mode that tries to not skip or repeat frames when for
    example playing 24fps video on a 24Hz screen.

    The modes starting with ``display-`` try to output video frames completely
    synchronously to the display, using the detected display vertical refresh
    rate as a hint how fast frames will be displayed on average. These modes
    change video speed slightly to match the display. See ``--video-sync-...``
    options for fine tuning. The robustness of this mode is further reduced by
    making a some idealized assumptions, which may not always apply in reality.
    Behavior can depend on the VO and the system's video and audio drivers.
    Media files must use constant framerate. Section-wise VFR might work as well
    with some container formats (but not e.g. mkv).

    Under some circumstances, the player automatically reverts to ``audio`` mode
    for some time or permanently. This can happen on very low framerate video,
    or if the framerate cannot be detected.

    Also in display-sync modes it can happen that interruptions to video
    playback (such as toggling fullscreen mode, or simply resizing the window)
    will skip the video frames that should have been displayed, while ``audio``
    mode will display them after the renderer has resumed (typically resulting
    in a short A/V desync and the video "catching up").

    These modes also require a vsync blocked presentation mode. For OpenGL, this
    translates to ``--opengl-swapinterval=1``. For Vulkan, it translates to
    ``--vulkan-swap-mode=fifo`` (or ``fifo-relaxed``).

    The modes with ``desync`` in their names do not attempt to keep audio/video
    in sync. They will slowly (or quickly) desync, until e.g. the next seek
    happens. These modes are meant for testing, not serious use.

    :audio:             Time video frames to audio. This is the most robust
                        mode, because the player doesn't have to assume anything
                        about how the display behaves. The disadvantage is that
                        it can lead to occasional frame drops or repeats. If
                        audio is disabled, this uses the system clock. With
                        presentation feedback, a frame is presented half a
                        vsync before the vsync nearest its time on a display
                        with a fixed refresh rate, and at its exact time on a
                        display that refreshes when a frame is presented (VRR).
                        This is the default mode.
    :display-resample:  Resample audio to match the video. This mode will also
                        try to adjust audio speed to compensate for other drift.
                        (This means it will play the audio at a different speed
                        every once in a while to reduce the A/V difference.)
    :display-resample-vdrop:  Resample audio to match the video. Drop video
                        frames to compensate for drift.
    :display-resample-desync: Like the previous mode, but no A/V compensation.
    :display-tempo:     Same as ``display-resample``, but apply audio speed
                        changes to audio filters instead of resampling to avoid
                        the change in pitch. Beware that some audio filters
                        don't do well with a speed close to 1. It is recommend
                        to use a conditional profile to automatically switch to
                        ``display-resample`` when speed gets too close to 1 for
                        your filter setup. Use (speed * video_speed_correction)
                        to get the actual playback speed in the condition.
                        See `Conditional auto profiles`_ for details.
    :display-vdrop:     Drop or repeat video frames to compensate desyncing
                        video. (Although it should have the same effects as
                        ``audio``, the implementation is very different.)
    :display-adrop:     Drop or repeat audio data to compensate desyncing
                        video. This mode will cause severe audio artifacts if
                        the real monitor refresh rate is too different from
                        the reported or forced rate. This acts on entire audio
                        frames, instead of single samples.
    :display-desync:    Sync video to display, and let audio play on its own.
                        May desync with audio by an arbitrary amount, until it
                        is manually fixed with a seek.
    :desync:            Sync video according to system clock, and let audio play
                        on its own.

``--video-sync-max-factor=<value>``
    Maximum multiple for which to try to fit the video's FPS to the display's
    FPS (default: 5).

    For example, if this is set to 1, the video FPS is forced to an integer
    multiple of the display FPS, as long as the speed change does not exceed
    the value set by ``--video-sync-max-video-change``.

    See ``--interpolation-threshold`` for how this option affects
    interpolation.

``--video-sync-max-video-change=<value>``
    Maximum speed difference in percent that is applied to video with
    ``--video-sync=display-...`` (default: 1). Display sync mode will be
    disabled if the monitor and video refresh rate do not match within the
    given range. It tries multiples as well: playing 30 fps video on a 60 Hz
    screen will duplicate every second frame. Playing 24 fps video on a 60 Hz
    screen will play video in a 2-3-2-3-... pattern.

    The default settings are not loose enough to speed up 23.976 fps video to
    25 fps. We consider the pitch change too extreme to allow this behavior
    by default. Set this option to a value of ``5`` to enable it.

    Note that ``--video-sync=display-tempo`` avoids this pitch change.

    Also note that in the ``--video-sync=display-resample`` or
    ``--video-sync=display-tempo`` mode, audio speed will additionally be
    changed by a small amount if necessary for A/V sync. See
    ``--video-sync-max-audio-change``.

``--video-sync-max-audio-change=<value>``
    Maximum *additional* speed difference in percent that is applied to audio
    with ``--video-sync=display-...`` (default: 0.125). Normally, the player
    plays the audio at the speed of the video. But if the difference between
    audio and video position is too high, e.g. due to drift or other timing
    errors, it will attempt to speed up or slow down audio by this additional
    factor. Too low values could lead to video frame dropping or repeating if
    the A/V desync cannot be compensated, too high values could lead to chaotic
    frame dropping due to the audio "overshooting" and skipping multiple video
    frames before the sync logic can react.

Miscellaneous
-------------

``--display-tags=tag1,tags2,...``
    Set the list of tags that should be displayed on the terminal and stats.
    Tags that are in the list, but are not present in the played file, will not
    be shown. If a value ends with ``*``, all tags are matched by prefix (though
    there is no general globbing). Just passing ``*`` essentially filtering.

    The default includes a common list of tags, call mpv with ``--list-options``
    to see it.

    This is a string list option. See `List Options`_ for details.

``--mf-fps=<value>``
    Framerate used when decoding from multiple PNG or JPEG files with ``mf://``
    (default: 1).

``--mf-type=<value>``
    Input file type for ``mf://`` (available: jpeg, png, tga, sgi). By default,
    this is guessed from the file extension.

``--stream-dump=<destination-filename>``
    Instead of playing a file, read its byte stream and write it to the given
    destination file. The destination is overwritten. Can be useful to test
    network-related behavior.

``--stream-lavf-o=opt1=value1,opt2=value2,...``
    Set AVOptions on streams opened with libavformat. Unknown or misspelled
    options are silently ignored. (They are mentioned in the terminal output
    in verbose mode, i.e. ``--v``. In general we can't print errors, because
    other options such as e.g. user agent are not available with all protocols,
    and printing errors for unknown options would end up being too noisy.)

    This is a key/value list option. See `List Options`_ for details.

``--backdrop-type=<auto|none|mica|acrylic|mica-alt>``
    (Windows only)
    Controls the backdrop/border style.

    :auto: Default Windows behavior
    :none: The backdrop will be black or white depending on the system's theme settings.
    :mica: Enables the Mica style, which is the default on Windows 11.
    :acrylic: Enables the Acrylic style (frosted glass look).
    :mica-alt: Same as Mica, except reversed.

``--window-affinity=<default|excludefromcmcapture|monitor>``
    (Windows only)
    Controls the window affinity behavior of mpv.

    :default: Default Windows behavior
    :excludefromcapture: mpv's window will be completely excluded from capture by external applications or screen recording software.
    :monitor: Blacks out the mpv window

``--vo-mmcss-profile=<name>``
    (Windows only)
    Set the MMCSS profile for the video renderer thread (default: ``Playback``).

``--priority=<prio>``
    (Windows only)
    Set process priority for mpv according to the predefined priorities
    available under Windows.

    Possible values of ``<prio>``:
    idle|belownormal|normal|abovenormal|high|realtime

    .. warning:: Using realtime priority can cause system lockup.

``--media-controls=<yes|no>``
    (Windows only)
    Enable integration of media control interface SystemMediaTransportControls.

    Windows may display "Unknown app" or show a missing mpv icon in the media
    control panel. To fully support it, you need to register mpv using the
    ``--register`` command.

    Default: yes (except for libmpv)

``--force-media-title=<string>``
    Force the contents of the ``media-title`` property to this value. Useful
    for scripts which want to set a title, without overriding the user's
    setting in ``--title``.

``--external-files=<file-list>``
    Load a file and add all of its tracks. This is useful to play different
    files together (for example audio from one file, video from another), or
    for advanced ``--lavfi-complex`` used (like playing two video files at
    the same time).

    Unlike ``--sub-files`` and ``--audio-files``, this includes all tracks, and
    does not cause default stream selection over the "proper" file. This makes
    it slightly less intrusive.

    This is a path list option. See `List Options`_ for details.

``--external-file=<file>``
    CLI/config file only alias for ``--external-files-append``. Each use of this
    option will add a new external file.

``--cover-art-files=<file-list>``
    Use an external file as cover art while playing audio. This makes it appear
    on the track list and subject to automatic track selection. Options like
    ``--audio-display`` control whether such tracks are supposed to be selected.

    (The difference to loading a file with ``--external-files`` is that video
    tracks will be marked as being pictures, which affects the auto-selection
    method. If the passed file is a video, only the first frame will be decoded
    and displayed. Enabling the cover art track during playback may show a
    random frame if the source file is a video. Normally you're not supposed to
    pass videos to this option, so this paragraph describes the behavior
    coincidentally resulting from implementation details.)

    This is a path list option. See `List Options`_ for details.

``--cover-art-file=<file>``
    CLI/config file only alias for ``--cover-art-files-append``. Each use of this
    option will add a new external file.

``--cover-art-auto=<no|exact|fuzzy|all>``
    Whether to load _external_ cover art automatically. Similar to
    ``--sub-auto`` and ``--audio-file-auto``. If a video already has tracks
    (which are not marked as cover art), external cover art will not be loaded.

    :no:    Don't automatically load cover art.
    :exact: Load the media filename with an image file extension (default).
    :fuzzy: Load all cover art containing the media filename.
    :all:   Load all images in the current directory.

    See ``--cover-art-files`` for details about what constitutes cover art.

    See ``--audio-display`` how to control display of cover art (this can be
    used to disable cover art that is part of the file).

``--image-exts=ext1,ext2,...``
    Image file extensions to try to match when using ``--cover-art-auto``,
    ``--autocreate-playlist`` or ``--directory-filter-types``.

    This is a string list option. See `List Options`_ for details.
    Use ``--help=image-exts`` to see default extensions.

``--cover-art-whitelist=filename1,filename2,...``
    Filenames to load as cover art, sorted by descending priority. They are
    combined with the extensions in ``--image-exts``. This has no
    effect if ``cover-art-auto`` is ``no``.

    Default: ``AlbumArt,Album,cover,front,AlbumArtSmall,Folder,.folder,thumb``

    This is a string list option. See `List Options`_ for details.

``--video-exts=ext1,ext2,...``
    Video file extensions to try to match when using ``--autocreate-playlist`` or
    ``--directory-filter-types``.

    This is a string list option. See `List Options`_ for details.
    Use ``--help=video-exts`` to see default extensions.

``--archive-exts=ext1,ext2,...``
    Archive file extensions to try to match when using ``--autocreate-playlist``
    or ``--directory-filter-types``.

    This is a string list option. See `List Options`_ for details. Use
    ``--help=archive-exts`` to see the default extensions.

``--playlist-exts=ext1,ext2,...``
    Playlist file extensions to try to match when using
    ``--autocreate-playlist`` or ``--directory-filter-types``.

    This is a string list option. See `List Options`_ for details. Use
    ``--help=playlist-exts`` to see the default extensions.

``--autoload-files=<yes|no>``
    Automatically load/select external files (default: yes).

    If set to ``no``, then do not automatically load external files as specified
    by ``--sub-auto``, ``--audio-file-auto`` and ``--cover-art-auto``. If
    external files are forcibly added (like with ``--sub-files``), they will
    not be auto-selected.

    This does not affect playlist expansion, redirection, or other loading of
    referenced files like with ordered chapters.

``--stream-record=<file>``
    Write received/read data from the demuxer to the given output file. The
    output file will always be overwritten without asking. The output format
    is determined by the extension of the output file.

    Switching streams or seeking during recording might result in recording
    being stopped and/or broken files. Use with care.

    Seeking outside of the demuxer cache will result in "skips" in the output
    file, but seeking within  the demuxer cache should not affect recording. One
    exception is when you seek back far enough to exceed the forward buffering
    size, in which case the cache stops actively reading. This will return in
    dropped data if it's a live stream.

    If this is set at runtime, the old file is closed, and the new file is
    opened. Note that this will write only data that is appended at the end of
    the cache, and the already cached data cannot be written. You can try the
    ``dump-cache`` command as an alternative.

    External files (``--audio-file`` etc.) are ignored by this, it works on the
    "main" file only. Using this with files using ordered chapters or EDL files
    will also not work correctly in general.

    There are some glitches with this because it uses FFmpeg's libavformat for
    writing the output file. For example, it's typical that it will only work if
    the output format is the same as the input format. This is the case even if
    it works with the ``ffmpeg`` tool. One reason for this is that ``ffmpeg``
    and its libraries contain certain hacks and workarounds for these issues,
    that are unavailable to outside users.

``--lavfi-complex=<string>``
    Set a "complex" libavfilter filter, which means a single filter graph can
    take input from multiple source audio and video tracks. The graph can result
    in a single audio or video output (or both).

    Currently, the filter graph labels are used to select the participating
    input tracks and audio/video output. The following rules apply:

    - A label of the form ``aidN`` selects audio track N as input (e.g.
      ``aid1``).
    - A label of the form ``vidN`` selects video track N as input.
    - A label named ``ao`` will be connected to the audio output.
    - A label named ``vo`` will be connected to the video output.

    Each label can be used only once. If you want to use e.g. an audio stream
    for multiple filters, you need to use the ``asplit`` filter. Multiple
    video or audio outputs are not possible, but you can use filters to merge
    them into one.

    It's not possible to change the tracks connected to the filter at runtime,
    unless you explicitly change the ``lavfi-complex`` property and set new
    track assignments. When the graph is changed, the track selection is changed
    according to the used labels as well.

    Other tracks, as long as they're not connected to the filter, and the
    corresponding output is not connected to the filter, can still be freely
    changed with the normal methods.

    Note that the normal filter chains (``--af``, ``--vf``) are applied between
    the complex graphs (e.g. ``ao`` label) and the actual output.

    .. admonition:: Examples

        - ``--lavfi-complex='[aid1] [aid2] amix [ao]'``
          Play audio track 1 and 2 at the same time.
        - ``--lavfi-complex='[vid1] [vid2] vstack [vo]'``
          Stack video track 1 and 2 and play them at the same time. Note that
          both tracks need to have the same width, or filter initialization
          will fail (you can add ``scale`` filters before the ``vstack`` filter
          to fix the size).
          To load a video track from another file, you can use
          ``--external-file=other.mkv``.
        - ``--lavfi-complex='[vid1] [vid2] [vid3] hstack=inputs=3 [vo]'``
          Use the inputs option to stack more than 2 tracks.
        - ``--lavfi-complex='[aid1] asplit [t1] [ao] ; [t1] showvolume [t2] ; [vid1] [t2] overlay [vo]'``
          Play audio track 1, and overlay the measured volume for each speaker
          over video track 1.

    See the FFmpeg libavfilter documentation for details on the available
    filters.

``--metadata-codepage=<codepage>``
    Codepage for various input metadata (default: ``auto``). This affects how
    file tags, chapter titles, archive entry names, etc. are interpreted. In
    most cases, this merely evaluates to UTF-8 as non-UTF-8 codepages are
    obscure.

    See ``--sub-codepage`` option on how codepages are specified and further
    details regarding autodetection and codepage conversion. (The underlying
    code is the same.) Archive entry names that are valid UTF-8 are never
    recoded, even with a ``+`` prefix.

    Conversion is not applied to metadata that is updated at runtime.

``--clipboard-backends=<backend1,backend2,...[,]>``
    Specify a priority list of the clipboard backends to be used.
    You can also pass ``help`` to get a complete list of compiled in backends.

    If the list is not empty, it enables native clipboard support for the
    specified backends. This allows reading and writing to the ``clipboard``
    property to get and set clipboard contents.

    Native clipboard support is enabled by default. To disable this, remove
    all backends in this list with ``--clipboard-backends-clr``.

    Note that the default clipboard backends are subject to change,
    and must not be relied upon.

    The following clipboard backends are implemented:

    ``win32``
        Windows backend.

    ``mac``
        macOS backend.

    ``x11``
        X11 backend. This backend is only available if the X server
        supports the ``Xfixes`` extension.

    ``wayland``
        Wayland backend. This backend is only available if the compositor
        supports the ``ext-data-control-v1`` protocol.

    ``vo``
        VO backend. Requires an active VO window, and support differs across
        platforms. Currently, this is used as a fallback for Wayland
        compositors without support for the ``ext-data-control-v1``
        protocol, or if the ``wayland`` backend is disabled.

    This is an object settings list option. See `List Options`_ for details.

``--clipboard-monitor=<yes|no>``
    Enable clipboard monitoring so that the ``clipboard`` property can be
    observed for content changes (default: no). This only affects clipboard
    implementations which use polling to monitor clipboard updates.
    Other platforms currently ignore this option and always/never notify
    changes.

    On Wayland, this option only has effect on the ``wayland`` backend, and
    not for the ``vo`` backend. See ``current-clipboard-backend`` property for
    more details.

``--clipboard-xwayland=<yes|no>``
    Enable X11 clipboard backend in suspected Wayland environments
    (default: no).

    Depending on the Wayland compositor, using X11 backend may result in mpv
    unable to acquire clipboard data from native Wayland clients. Disabling the
    X11 backend when Wayland backend is unavailable makes mpv fallback to the
    VO backend which allows clipboard to work properly.

``--register``
    (Windows only) (available also as mpv-register helper)

    Registers mpv as a media player on Windows. This includes adding registry
    entries to associate mpv with media files and protocols, as well as enabling
    autoplay handlers for Blu-ray, DVD, DVD-Audio, and CD-Audio.

    Note that the registration is done in-place, so the current mpv.exe path will
    be used. If you move mpv after registering it, you can re-run this command to
    update the registry entries. You can also ``--unregister`` at any time and
    using any mpv binary that supports this command, it doesn't have to be
    specifically the one that was used to register it.

    When using this option, mpv will exit after completing the process.
    To see a detailed list of operations, run mpv with the ``-v`` option.

    The list of the file extensions to register, can be controlled with the
    ``--video-exts``, ``--audio-exts``, ``--image-exts``, ``--playlist-exts``
    and ``--archive-exts`` options. Disc images (``.iso``) and the ``.ifo``
    and ``.bdmv`` files of DVD and Blu-ray folders are registered as well.

    By default, mpv will be registered for the current user. To register it for
    all users, run mpv as an administrator with this option. However, this is
    not recommended, as registering it per user is generally preferable.

    You can unregister mpv from the Windows Settings or by running mpv with the
    ``--unregister`` option.

``--register-rpath=<string>``
    (Windows only)

    When registering with ``--register``, this option allows you to specify the
    path(s) to prepend so that mpv can find the necessary DLLs. The specified
    string will be prepended to the runtime PATH whenever mpv is executed.

    This is useful for setting up paths to external libraries required by mpv
    without adding them to the global PATH environment variable.

    The format of the string follows the same structure as the PATH environment
    variable, a semicolon-separated list of paths.

    .. note::

        This sets the ``App Paths`` for mpv in the Windows registry, which
        Windows Shell uses to locate the executable and its dependencies. As a
        result, mpv can be launched seamlessly in most cases, but not in every
        scenario. Notably, running mpv from the command line does not use
        `ShellExecute` under the hood, it uses `CreateProcess`, which does not
        handle the ``App Paths`` registry key.

        To work around this, you can create a small wrapper PowerShell script that
        runs ``Start-Process <mpv path>`` and all will work as expected.

``--unregister``
    (Windows only) (available also as mpv-unregister helper)

    Unregisters mpv as a media player on Windows, undoing all changes made by
    the ``--register`` option. This will not remove mpv binary itself.

    You can use any mpv binary that supports this command, to unregister, doesn't
    have to be specifically the one that was used to register it.

    Windows Settings Application entry is tied to the mpv.exe path. If you
    remove the binary, it will not work. However, you can still unregister it
    using this command, register it in a new location, or restore mpv to its
    original location.

    If mpv was previously registered for all users, run this command as an
    administrator to remove it for all users.
