// Exercise the real ALSA writer and sample conversion without a sound device.
#include <alsa/asoundlib.h>
#include "audio/out/internal.h"
#include "osdep/timer.h"

static uint8_t output[2][24];
static int accepted, attempts, prepares, reloads, wait_error, write_error, status_error;
static int64_t clock_ns;
static bool slow_partial;
static snd_pcm_state_t pcm_state = SND_PCM_STATE_PREPARED;

static int wait_pcm(int ms)
{
    mp_require(ms > 0 && ms <= 100);
    if (slow_partial) {
        clock_ns += MP_TIME_MS_TO_NS(ms);
        return 0;
    }
    if (wait_error == -EPIPE)
        pcm_state = SND_PCM_STATE_XRUN;
    return wait_error ? wait_error : 1;
}

static int prepare_pcm(void)
{
    prepares++;
    pcm_state = SND_PCM_STATE_PREPARED;
    return 0;
}

static int write_frames(void **planes, int count, int num_planes, int stride)
{
    mp_require(++attempts <= 20); // Catch an unbounded loop even with fake time.
    if (slow_partial) {
        if (accepted)
            return -EAGAIN;
        clock_ns += MP_TIME_MS_TO_NS(150);
    }
    if (write_error) {
        clock_ns += MP_TIME_MS_TO_NS(25);
        if (write_error == -EPIPE)
            pcm_state = SND_PCM_STATE_XRUN;
        return write_error;
    }
    int frames = accepted ? count : 2;
    mp_require(accepted + frames <= 4);
    for (int n = 0; n < num_planes; n++)
        memcpy(output[n] + accepted * stride, planes[n], frames * stride);
    accepted += frames;
    return frames;
}

#define audio_out_alsa test_audio_out_alsa
#define mp_time_ns() clock_ns
#define mp_sleep_ns(ns) (clock_ns += (ns))
#define snd_pcm_status(pcm, st) status_error
#define snd_pcm_status_get_state(st) pcm_state
#define snd_pcm_prepare(pcm) prepare_pcm()
#define snd_pcm_resume(pcm) (-EAGAIN)
#define snd_pcm_wait(pcm, ms) wait_pcm(ms)
#define ao_request_reload(ao) ((void)reloads++)
#define snd_pcm_writei(pcm, data, count) write_frames(&(data), count, 1, 6)
#define snd_pcm_writen(pcm, data, count) write_frames(data, count, 2, 2)
#define ao_wakeup(ao) ((void)0)
#include "audio/out/ao_alsa.c"

int main(void)
{
    struct priv p = {.convert = {.src_fmt = AF_FORMAT_S32, .channels = 2,
                                 .dst_bits = 24}};
    struct ao ao = {.priv = &p, .log = mp_null_log, .format = AF_FORMAT_S32,
                    .num_planes = 1, .sstride = 8};
    ao.channels.num = 2;
    uint32_t pcm[8], expected[8];
    for (int i = 0; i < 8; i++)
        pcm[i] = expected[i] = (i + 1) << 8;
    void *data[] = {pcm}, *reference[] = {expected};
    ao_convert_inplace(&p.convert, reference, 4);
    mp_require(audio_write(&ao, data, 4));
    mp_require(!memcmp(output[0], expected, 24));

    accepted = 0;
    ao.format = p.convert.src_fmt = AF_FORMAT_S16P;
    ao.num_planes = 2;
    ao.sstride = 2;
    p.convert.dst_bits = 16;
    int16_t left[] = {1, 2, 3, 4}, right[] = {5, 6, 7, 8};
    void *planes[] = {left, right};
    mp_require(audio_write(&ao, planes, 4));
    mp_require(!memcmp(output[0], left, sizeof(left)));
    mp_require(!memcmp(output[1], right, sizeof(right)));

    // Only actual progress renews the budget, even after a slow first write.
    accepted = 0;
    slow_partial = true;
    mp_require(!audio_write(&ao, planes, 4));
    mp_require(accepted == 2 && clock_ns == MP_TIME_MS_TO_NS(350));
    slow_partial = false;

    for (int i = 0; i < 3; i++) {
        attempts = prepares = clock_ns = 0;
        write_error = i == 1 ? -EPIPE : -EAGAIN;
        wait_error = i == 2 ? -EPIPE : 0;
        mp_require(!audio_write(&ao, planes, 4));
        mp_require(clock_ns == MP_TIME_MS_TO_NS(200));
        mp_require((prepares > 0) == (i != 0));
    }

    pcm_state = SND_PCM_STATE_SUSPENDED;
    clock_ns = 0;
    mp_require(!audio_write(&ao, planes, 4));
    mp_require(clock_ns == MP_TIME_MS_TO_NS(200));
    mp_require(!reloads);

    pcm_state = SND_PCM_STATE_PREPARED;
    for (int i = 0; i < 3; i++) {
        p.device_lost = false;
        write_error = i == 0 ? -ENODEV : -EAGAIN;
        wait_error = i == 1 ? -ENODEV : 0;
        status_error = i == 2 ? -ENODEV : 0;
        mp_require(!audio_write(&ao, planes, 4));
        mp_require(!audio_write(&ao, planes, 4));
        mp_require(reloads == i + 1);
    }
}
