// Exercise the real ALSA writer and sample conversion without a sound device.
#include <alsa/asoundlib.h>
#include "audio/out/internal.h"
#include "osdep/timer.h"

static uint8_t output[2][24];
static int accepted;

static int write_frames(void **planes, int count, int num_planes, int stride)
{
    int frames = accepted ? count : 2;
    mp_require(accepted + frames <= 4);
    for (int n = 0; n < num_planes; n++)
        memcpy(output[n] + accepted * stride, planes[n], frames * stride);
    accepted += frames;
    return frames;
}

#define audio_out_alsa test_audio_out_alsa
#define snd_pcm_status(pcm, st) 0
#define snd_pcm_status_get_state(st) SND_PCM_STATE_PREPARED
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
}
