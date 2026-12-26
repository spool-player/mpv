#include <starfish-media-pipeline/StarfishMediaAPIs.h>
#include <chrono>
#include <thread>

extern "C" {
#define _Atomic
#include <libavcodec/avcodec.h>
#include "demux/stheader.h"
#include "osdep/timer.h"
#undef _Atomic
#include "video/out/starfish/starfish_ctx.h"

int mp_codec_to_av_codec_id(const char *) { return AV_CODEC_ID_H264; }
}

using namespace std::chrono_literals;
using SDK = StarfishMediaAPIs;

template<class F> static bool wait_for(F ready) {
    auto deadline = std::chrono::steady_clock::now() + 3s;
    while (!ready()) {
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        std::this_thread::sleep_for(1ms);
    }
    return true;
}

static void configure(starfish_ctx *ctx, double fps) {
    mp_codec_params codec = {};
    codec.codec = "h264";
    codec.fps = fps;
    mp_require(starfish_ctx_configure_video(ctx, &codec));
    mp_require(starfish_ctx_set_video_geometry(ctx, 640, 360, 0));
}

static void feed(starfish_ctx *ctx, double pts) {
    mp_require(starfish_ctx_feed_video(ctx, "v", 1, pts, true) == STARFISH_FEED_OK);
}

int main(int argc, char **argv) {
    mp_time_init();
    mp_require(argc == 2);
    std::string test = argv[1];
    auto *ctx = starfish_ctx_create(nullptr);
    mp_require(starfish_ctx_set_window_id(ctx, "window"));
    configure(ctx, 25);
    if (test == "smoke") {
        feed(ctx, 0);
        mp_require(wait_for([] { return SDK::plays == 1; }));
        mp_require(starfish_ctx_push_eos(ctx));
        mp_require(wait_for([&] { return starfish_ctx_has_ended(ctx); }));
    } else if (test == "late") {
        SDK::delay_load = true;
        feed(ctx, 0);
        mp_require(wait_for([] { return SDK::loads == 1; }));
        auto old = SDK::event;
        old(PF_EVENT_TYPE_STR_STATE_UPDATE__LOADCOMPLETED);
        mp_require(wait_for([] { return SDK::plays == 1; }));
        configure(ctx, 24);
        feed(ctx, 1);
        mp_require(wait_for([] { return SDK::loads == 2; }));
        old(PF_EVENT_TYPE_INT_ERROR);
        mp_require(!starfish_ctx_is_failed(ctx));
        SDK::event(PF_EVENT_TYPE_STR_STATE_UPDATE__LOADCOMPLETED);
        mp_require(wait_for([] { return SDK::plays == 2; }));
        starfish_ctx_unref(ctx);
        old(PF_EVENT_TYPE_DROPPED_FRAME);
        return 0;
    } else if (test == "feed-error") {
        SDK::error_on_feed = true;
        feed(ctx, 0);
        mp_require(wait_for([&] { return starfish_ctx_is_failed(ctx); }));
    } else if (test == "load-error") {
        SDK::fail_load = true;
        starfish_ctx_set_wakeup_cb(ctx, STARFISH_STREAM_VIDEO, [](void *p) {
            starfish_ctx_is_failed(static_cast<starfish_ctx *>(p));
        }, ctx);
        feed(ctx, 0);
        mp_require(wait_for([&] { return starfish_ctx_is_failed(ctx); }));
        starfish_ctx_set_wakeup_cb(ctx, STARFISH_STREAM_VIDEO, nullptr, nullptr);
    } else if (test == "play-error") {
        SDK::fail_play = true;
        feed(ctx, 0);
        mp_require(wait_for([&] { return starfish_ctx_is_failed(ctx); }));
        mp_require(SDK::plays == 1);
    } else if (test == "eos-error") {
        SDK::fail_eos = true;
        feed(ctx, 0);
        mp_require(wait_for([] { return SDK::plays == 1; }));
        mp_require(starfish_ctx_push_eos(ctx));
        mp_require(wait_for([&] { return starfish_ctx_is_failed(ctx); }));
    } else if (test == "seek-gap") {
        feed(ctx, 0);
        mp_require(wait_for([] { return SDK::plays == 1; }));
        mp_require(starfish_ctx_flush(ctx, 20));
        mp_require(wait_for([] { return SDK::flushes == 1; }));
        feed(ctx, 23);
        mp_require(wait_for([] { return SDK::plays == 2; }));
    } else if (test == "backward") {
        feed(ctx, 120);
        mp_require(wait_for([] { return SDK::plays == 1; }));
        mp_require(starfish_ctx_flush(ctx, 20));
        mp_require(wait_for([] { return SDK::flushes == 1; }));
        feed(ctx, 15);
        mp_require(wait_for([] { return SDK::feeds == 2; }));
        mp_require(starfish_ctx_push_eos(ctx));
        mp_require(wait_for([&] { return starfish_ctx_has_ended(ctx); }));
        mp_require(SDK::plays == 1);
    } else if (test == "second") {
        mp_require(starfish_ctx_set_seek_target(ctx, 120));
        feed(ctx, 120);
        mp_require(wait_for([] { return SDK::plays == 1; }));
        configure(ctx, 0);
        int64_t target;
        mp_require(!starfish_ctx_get_seek_target_ns(ctx, &target));
        mp_require(starfish_ctx_get_video_fps(ctx) == 0);
    } else if (test == "empty") {
        mp_require(starfish_ctx_push_eos(ctx));
        mp_require(wait_for([&] { return starfish_ctx_has_ended(ctx); }));
    } else if (test == "short") {
        mp_require(starfish_ctx_configure_audio_pcm(ctx, 2, 48000, 16, nullptr, nullptr));
        feed(ctx, 0);
        mp_require(starfish_ctx_push_eos(ctx));
        mp_require(starfish_ctx_feed_audio(ctx, "a", 1, 50000000) == STARFISH_FEED_OK);
        mp_require(wait_for([&] { return starfish_ctx_has_ended(ctx); }));
    } else if (test == "pause-error") {
        SDK::fail_pause = true;
        feed(ctx, 0);
        mp_require(wait_for([] { return SDK::plays == 1; }));
        mp_require(starfish_ctx_pause(ctx));
        mp_require(wait_for([&] { return starfish_ctx_is_failed(ctx); }));
    } else if (test == "late-eos") {
        feed(ctx, 0);
        mp_require(wait_for([] { return SDK::plays == 1; }));
        mp_require(starfish_ctx_flush(ctx, 20));
        mp_require(wait_for([] { return SDK::flushes == 1; }));
        SDK::event(PF_EVENT_TYPE_STR_STATE_UPDATE__ENDOFSTREAM);
        mp_require(!starfish_ctx_has_ended(ctx));
    } else if (test == "unload-delay") {
        SDK::delay_unload = true;
        feed(ctx, 0);
        mp_require(wait_for([] { return SDK::plays == 1; }));
        SDK::event(PF_EVENT_TYPE_INT_ERROR);
        mp_require(starfish_ctx_flush(ctx, 20));
        mp_require(wait_for([] { return SDK::unloads == 1; }));
        mp_require(wait_for([&] {
            return starfish_ctx_feed_video(ctx, "v", 1, 20, true) == STARFISH_FEED_OK;
        }));
        mp_require(wait_for([] { return SDK::loads == 2; }));
    } else if (test == "acb") {
        mp_require(starfish_ctx_set_window_id(ctx, nullptr));
        feed(ctx, 0);
        mp_require(wait_for([&] { return starfish_ctx_is_failed(ctx); }));
    } else {
        abort();
    }
    starfish_ctx_unref(ctx);
}
