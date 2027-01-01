#include <starfish-media-pipeline/StarfishMediaAPIs.h>
#include <chrono>
#include <thread>
#include "player/starfish_cache.h"

extern "C" {
#ifndef __clang__
#define _Atomic
#endif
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

static void still_picture(starfish_ctx *ctx) {
    SDK::clock_enabled = SDK::finite = SDK::require_keyframe = SDK::preroll = true;
    for (int pass = 0; pass < 2; ++pass) {
        starfish_ctx_set_preroll(ctx, true);
        int target = pass ? 240 : 0;
        if (pass) {
            mp_require(starfish_ctx_flush(ctx, target / 25.0));
            mp_require(wait_for([] { return SDK::flushes == 1; }));
        }
        for (int i = pass * 200; i <= target; ++i)
            feed(ctx, i / 25.0);
        starfish_video_frame frame;
        mp_require(wait_for([&] { return SDK::feeds == target + 1; }));
        mp_require(SDK::pauses == pass);
        mp_require(!starfish_ctx_pop_video_frame(ctx, &frame));
        starfish_ctx_show_preroll(ctx);
        mp_require(wait_for([&] { return starfish_ctx_pop_video_frame(ctx, &frame); }));
        mp_require(frame.pts == target / 25.0 && SDK::displayed == target);
        for (int i = 1; i <= 25; ++i)
            feed(ctx, (target + i) / 25.0);
        mp_require(wait_for([&] { return SDK::feeds == target + 26; }));
        double pts;
        int64_t host;
        bool provisional, low, advanced;
        mp_require(starfish_ctx_get_preroll(ctx, &pts) && pts == frame.pts);
        mp_require(!starfish_ctx_get_video_clock(ctx, &pts, &host, &provisional, &low, &advanced));
        mp_require(!starfish_ctx_pop_video_frame(ctx, &frame));
        mp_require(SDK::plays == pass && SDK::displayed == target);
        starfish_ctx_set_preroll(ctx, false);
        mp_require(wait_for([&] { return SDK::plays == pass + 1 && SDK::displayed > target; }));
        if (pass)
            mp_require(SDK::first_resumed == target + 1);
        mp_require(starfish_ctx_take_dropped_frames(ctx) == 0);
    }
}

static void dry_film(starfish_ctx *ctx, const std::string &test) {
    SDK::clock_enabled = SDK::finite = true;
    bool sdk_audio = test == "dry-sdk";
    SDK::carry_debt = test == "dry-debt" || sdk_audio;
    if (sdk_audio) {
        starfish_ctx_set_audio_expected(ctx, true);
        mp_require(starfish_ctx_configure_audio_pcm(ctx, 2, 48000, 16, nullptr, nullptr));
    }
    SDK::require_keyframe = true;
    int keyframe = test == "dry-seek" ? 200 : 0;
    int first = keyframe ? 240 : 0;
    if (first)
        mp_require(starfish_ctx_set_seek_target(ctx, first / 25.0));
    auto picture = [&](int i, int audio_start = 0) {
        mp_require(starfish_ctx_feed_video(ctx, "v", 1, i / 25.0, i % 200 == 0)
                   == STARFISH_FEED_OK);
        if (sdk_audio && i >= audio_start)
            mp_require(starfish_ctx_feed_audio(ctx, "a", 1, i * 40000000LL)
                       == STARFISH_FEED_OK);
    };
    bool early = test == "dry-start" || test == "dry-seek";
    for (int i = keyframe; i < first + (early ? 3 : 24); ++i)
        picture(i);

    double pts;
    int64_t host;
    bool provisional, low, advanced;
    auto sample = [&] {
        return starfish_ctx_get_video_clock(ctx, &pts, &host, &provisional, &low, &advanced)
               && !provisional;
    };
    // Mirror VDCTRL_SET_START_PTS and the reader rewind. Set the target
    // before either output resumes, then feed in decode order from the IDR.
    auto replay = [&](double target, int last) {
        int held = int(target * 25 + 0.5);
        int flushes = SDK::flushes;
        mp_require(starfish_ctx_flush(ctx, target));
        mp_require(wait_for([&] { return SDK::flushes > flushes; }));
        mp_require(starfish_ctx_resume(ctx));
        for (int i = keyframe; i < last; ++i)
            picture(i, held);
        mp_require(wait_for([] { return SDK::plays == 2; }));
        mp_require(SDK::resume_target == held);
        if (sdk_audio) {
            starfish_audio_status status;
            mp_require(starfish_ctx_get_audio_status(ctx, &status));
            mp_require(status.fed && status.playing);
        }
        mp_require(wait_for([] { return SDK::first_resumed >= 0; }));
        mp_require(SDK::first_resumed == held + 1);
        if (sdk_audio)
            mp_require(SDK::need_audio && SDK::first_audio == held);
        mp_require(wait_for([&] { return sample() && !low; }));
        mp_require(starfish_ctx_take_dropped_frames(ctx) == 0);
    };
    if (early) {
        // Real frames can run out before a stable clock window ever exists.
        mp_require(wait_for([&] {
            return starfish_ctx_get_video_clock(ctx, &pts, &host, &provisional, &low, &advanced)
                   && advanced && pts > first / 25.0 && low && provisional;
        }));
        mp_require(!sample() && low && provisional);
        mp_require(starfish_ctx_arm_cache_hold(ctx, false, &pts));
        mp_require(starfish_ctx_pause(ctx));
        mp_require(wait_for([] { return SDK::pauses == 1; }));
        replay(pts, first + 40);
        return;
    }
    mp_require(wait_for([&] { return sample() && !low; }));
    auto hold = [&](bool holding, double reserve) {
        auto action = starfish_cache_action(holding, true, false, false, false, reserve, 1, 1);
        return action == SF_REFILL ||
               (action == SF_CHECK_OUTPUT && starfish_ctx_arm_cache_hold(ctx, false, &pts));
    };
    mp_require(!hold(false, 0));
    if (test == "dry-audio-empty") {
        mp_require(starfish_ctx_arm_cache_hold(ctx, true, &pts));
        return;
    }
    if (test == "dry-control") {
        // Let the SDK run out. The frame stops but the presentation deadline
        // runs on. A late packet must produce a real drop callback.
        mp_require(wait_for([] { return SDK::deadline_frame >= 30; }));
        mp_require(SDK::displayed == 23);
        picture(24);
        mp_require(wait_for([&] { return starfish_ctx_take_dropped_frames(ctx) == 1; }));
        return;
    }
    if (test == "dry-stale") {
        starfish_video_frame frame;
        mp_require(starfish_ctx_pop_video_frame(ctx, &frame));
        mp_require(wait_for([] { return SDK::deadline_frame >= 33; }));
        mp_require(!sample());
        mp_require(starfish_ctx_pop_video_frame(ctx, &frame) && frame.pts > 0.92);
        mp_require(hold(false, 0) && pts == 0.92);
        mp_require(starfish_ctx_pause(ctx));
        mp_require(wait_for([] { return SDK::pauses == 1; }));
        mp_require(starfish_ctx_get_osd_pts(ctx, &pts) && pts == 0.92);
        return;
    }
    mp_require(wait_for([&] { return sample() && low; }));
    starfish_video_frame frame;
    mp_require(starfish_ctx_pop_video_frame(ctx, &frame));
    picture(24);
    mp_require(wait_for([] { return SDK::feeds == 25; }));
    mp_require(sample() && low);
    mp_require(hold(false, 0.040));
    if (sdk_audio)
        mp_require(starfish_ctx_pause(ctx)); // AO pauses first
    mp_require(starfish_ctx_pause(ctx));
    mp_require(wait_for([] { return SDK::pauses == 1; }));
    double target = pts;
    int held = SDK::displayed;
    mp_require(starfish_ctx_get_osd_pts(ctx, &pts) && pts == target);
    mp_require(!starfish_ctx_arm_cache_hold(ctx, false, &pts));
    mp_require(!starfish_ctx_pop_video_frame(ctx, &frame));
    std::this_thread::sleep_for(400ms);
    mp_require(SDK::displayed == held);
    for (int i = 25; i < 50; ++i)
        picture(i);
    mp_require(SDK::plays == 1);
    mp_require(hold(true, 0.04) && hold(true, 0.96) && !hold(true, 1));
    replay(target, 50);
}

int main(int argc, char **argv) {
    mp_time_init();
    mp_require(argc == 2);
    std::string test = argv[1];
    auto *ctx = starfish_ctx_create(nullptr);
    mp_require(starfish_ctx_set_window_id(ctx, "window"));
    configure(ctx, 25);
    if (test == "still") {
        still_picture(ctx);
    } else if (test == "skip-still") {
        SDK::clock_enabled = SDK::finite = SDK::preroll = true;
        starfish_ctx_set_preroll(ctx, true);
        feed(ctx, 0);
        mp_require(wait_for([] { return SDK::feeds == 1; }));
        starfish_ctx_set_preroll(ctx, false);
        mp_require(wait_for([] { return SDK::plays == 1; }));
        SDK::frame_ready(0);
        starfish_video_frame frame;
        mp_require(!starfish_ctx_pop_video_frame(ctx, &frame));
        for (int i = 1; i <= 25; ++i)
            feed(ctx, i / 25.0);
        mp_require(wait_for([&] { return starfish_ctx_pop_video_frame(ctx, &frame); }));
        mp_require(frame.pts > 0 && SDK::plays == 1);
    } else if (test == "dry" || test == "dry-control" || test == "dry-stale" || test == "dry-audio-empty" ||
        test == "dry-start" || test == "dry-debt" || test == "dry-sdk" || test == "dry-seek") {
        dry_film(ctx, test);
    } else if (test == "rate" || test == "refused" || test == "ignored" ||
        test == "ignored-always" || test == "superseded") {
        SDK::clock_enabled = true;
        feed(ctx, 0);
        feed(ctx, 1);
        mp_require(wait_for([&] {
            double pts;
            int64_t host;
            bool provisional, buffering, advanced;
            return starfish_ctx_get_video_clock(ctx, &pts, &host, &provisional, &buffering, &advanced)
                   && !provisional;
        }));
        mp_require(SDK::rates == 2);
        SDK::refuse = test == "refused" ? 4 : test == "superseded" ? 3 : 0;
        SDK::ignore = test == "ignored" ? 3 : test == "ignored-always" ? 99 : 0;
        mp_require(starfish_ctx_set_playback_speed(ctx, 1.5));
        mp_require(wait_for([] { return SDK::rates >= 3; }));
        if (test == "superseded")
            mp_require(starfish_ctx_set_playback_speed(ctx, 1.25));
        std::this_thread::sleep_for(850ms);
        int expected = test == "rate" ? 3 : test == "refused" || test == "ignored-always" ? 5 : 4;
        mp_require(SDK::rates == expected);
        mp_require(SDK::speed == (test == "ignored-always" ? 1000 :
                                  test == "superseded" ? 1250 : 1500));
    } else if (test == "rate-play" || test == "rate-seek") {
        SDK::restore_on_play = true;
        feed(ctx, 0);
        mp_require(wait_for([] { return SDK::rates == 2; }));
        if (test == "rate-play") {
            mp_require(starfish_ctx_pause(ctx));
            mp_require(wait_for([] { return SDK::pauses == 1; }));
            SDK::fail_at = 4;
            mp_require(starfish_ctx_set_playback_speed(ctx, 2));
            mp_require(starfish_ctx_resume(ctx));
        } else {
            mp_require(starfish_ctx_set_playback_speed(ctx, 2));
            mp_require(wait_for([] { return SDK::speed == 2000; }));
            mp_require(starfish_ctx_flush(ctx, 20));
            mp_require(wait_for([] { return SDK::flushes == 1; }));
            feed(ctx, 20);
        }
        mp_require(wait_for([] { return SDK::plays == 2 && SDK::speed == 2000; }));
        mp_require(SDK::before_play == (test == "rate-play" ? 3 : 4));
        mp_require(SDK::rates == 5);
    } else if (test == "rate-error") {
        feed(ctx, 0);
        mp_require(wait_for([] { return SDK::rates == 2; }));
        mp_require(starfish_ctx_pause(ctx));
        mp_require(wait_for([] { return SDK::pauses == 1; }));
        // The error arrives during the call that precedes Play.
        SDK::error_at = 3;
        mp_require(starfish_ctx_set_playback_speed(ctx, 2));
        mp_require(starfish_ctx_resume(ctx));
        mp_require(wait_for([] { return SDK::rates >= 3; }));
        std::this_thread::sleep_for(100ms);
        mp_require(starfish_ctx_is_failed(ctx));
        mp_require(SDK::plays == 1);
    } else if (test == "smoke") {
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
    } else if (test == "no-audio" || test == "audio-open-failed") {
        // A selected track can disappear either before the first video
        // packet or after video has queued while the AO tries to open.
        starfish_ctx_set_audio_expected(ctx, true);
        if (test == "audio-open-failed")
            feed(ctx, 0);
        starfish_ctx_set_audio_expected(ctx, false);
        if (test == "no-audio")
            feed(ctx, 0);
        mp_require(wait_for([] { return SDK::plays == 1; }));
        mp_require(!SDK::need_audio && SDK::first_stream == 1);
    } else if (test == "short") {
        starfish_ctx_set_audio_expected(ctx, true);
        feed(ctx, 0);
        mp_require(starfish_ctx_configure_audio_pcm(ctx, 2, 48000, 16, nullptr, nullptr));
        mp_require(starfish_ctx_push_eos(ctx));
        mp_require(SDK::loads == 0);
        mp_require(starfish_ctx_feed_audio(ctx, "a", 1, 50000000) == STARFISH_FEED_OK);
        mp_require(wait_for([&] { return starfish_ctx_has_ended(ctx); }));
        mp_require(SDK::need_audio && SDK::first_stream == 1 && SDK::feeds == 2);
    } else if (test == "pause-error") {
        SDK::fail_pause = true;
        feed(ctx, 0);
        mp_require(wait_for([] { return SDK::plays == 1; }));
        mp_require(starfish_ctx_pause(ctx));
        mp_require(wait_for([&] { return starfish_ctx_is_failed(ctx); }));
    } else if (test == "seek-pause-error") {
        SDK::fail_pause = true;
        feed(ctx, 0);
        mp_require(wait_for([] { return SDK::plays == 1; }));
        starfish_ctx_set_preroll(ctx, true);
        mp_require(starfish_ctx_flush(ctx, 20));
        // A refused Pause must rebuild at the seek target. Never feed
        // the old, still-running pipeline or lose the preroll hold.
        mp_require(wait_for([] { return SDK::unloads == 1; }));
        mp_require(wait_for([&] {
            return starfish_ctx_feed_video(ctx, "v", 1, 20, true) == STARFISH_FEED_OK;
        }));
        double target;
        mp_require(wait_for([&] { return starfish_ctx_get_preroll(ctx, &target); }));
        mp_require(target == 20 && SDK::loads == 2 && SDK::plays == 1);
        starfish_ctx_set_preroll(ctx, false);
        mp_require(wait_for([] { return SDK::plays == 2; }));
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
