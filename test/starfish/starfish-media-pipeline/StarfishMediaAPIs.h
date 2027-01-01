#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <string>
#include <player-factory/customplayer.hpp>

enum {
    PF_EVENT_TYPE_FRAMEREADY,
    PF_EVENT_TYPE_STR_STATE_UPDATE__PRELOADCOMPLETED,
    PF_EVENT_TYPE_STR_STATE_UPDATE__LOADCOMPLETED,
    PF_EVENT_TYPE_STR_STATE_UPDATE__UNLOADCOMPLETED,
    PF_EVENT_TYPE_STR_STATE_UPDATE__PLAYING,
    PF_EVENT_TYPE_STR_STATE_UPDATE__PAUSED,
    PF_EVENT_TYPE_STR_STATE_UPDATE__SEEKDONE,
    PF_EVENT_TYPE_STR_STATE_UPDATE__ENDOFSTREAM,
    PF_EVENT_TYPE_INT_BUFFERLOW, PF_EVENT_TYPE_STR_BUFFERLOW,
    PF_EVENT_TYPE_STR_BUFFERFULL, PF_EVENT_TYPE_STR_VIDEO_INFO,
    PF_EVENT_TYPE_STR_AUDIO_INFO, PF_EVENT_TYPE_DROPPED_FRAME,
    PF_EVENT_TYPE_STR_ERROR, PF_EVENT_TYPE_INT_ERROR,
};

// Only the worker calls the commands. A test can save a copy of a Load
// callback and deliver an event from another thread at a chosen point.
struct StarfishMediaAPIs {
    using Callback = void (*)(int32_t, int64_t, const char *, void *);
    std::shared_ptr<mediapipeline::CustomPlayer> player;
    inline static std::function<void(int)> event;
    inline static std::atomic<int> loads, feeds, plays, flushes, ends, unloads;
    inline static bool delay_load, fail_load, fail_play, fail_eos, error_on_feed;
    inline static bool delay_unload, fail_pause;

    inline static std::atomic<int> rates, pauses, before_play, speed{1000};
    inline static std::atomic<int> refuse, ignore, fail_at, error_at;
    inline static bool clock_enabled, restore_on_play;
    // With a finite input, presentation stops at the last submitted frame.
    // A running deadline keeps advancing through starvation until Pause.
    inline static bool finite, carry_debt;
    bool anchored = false;
    inline static std::atomic<int> displayed, deadline_frame;
    bool running = false;
    bool low = false;
    using Clock = std::chrono::steady_clock;
    Clock::time_point anchor;
    int64_t pts = 0;

    inline static bool need_audio;
    inline static int first_stream;
    bool Load(const char *payload, Callback callback, void *data) {
        need_audio = std::strstr(payload, "\"needAudio\":true");
        event = [=](int type) { callback(type, 0, "", data); };
        ++loads;
        if (!delay_load && !fail_load)
            event(PF_EVENT_TYPE_STR_STATE_UPDATE__LOADCOMPLETED);
        return !fail_load;
    }
    bool Unload() {
        ++unloads;
        if (event && !(delay_unload && unloads == 1))
            event(PF_EVENT_TYPE_STR_STATE_UPDATE__UNLOADCOMPLETED);
        return true;
    }
    bool Play() {
        before_play = rates.load();
        if (carry_debt && pauses && !anchored)
            pts += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - anchor).count();
        anchored = false;
        if (restore_on_play)
            speed = 1000;
        anchor = Clock::now();
        running = true;
        ++plays;
        return !fail_play;
    }
    bool Pause() {
        if (finite && running)
            getCurrentPlaytime();
        running = false;
        ++pauses;
        return !fail_pause;
    }
    bool flush() { speed = 1000; ++flushes; return true; }
    bool pushEOS() {
        ++ends;
        if (!fail_eos)
            event(PF_EVENT_TYPE_STR_STATE_UPDATE__ENDOFSTREAM);
        return !fail_eos;
    }
    std::string Feed(const char *payload) {
        if (!feeds)
            first_stream = std::strstr(payload, "\"esData\":1") ? 1 : 2;
        if (error_on_feed)
            event(PF_EVENT_TYPE_INT_ERROR);
        if (finite && feeds < deadline_frame)
            event(PF_EVENT_TYPE_DROPPED_FRAME);
        ++feeds;
        return "Ok";
    }
    bool setTimeToDecode(const char *value) {
        if (finite && pauses) {
            pts = std::stoll(std::strchr(value, ':') + 1);
            anchored = true;
        }
        return true;
    }
    bool SetPlayRate(const char *payload) {
        const char *value = std::strchr(std::strstr(payload, "playRate"), ':') + 1;
        int rate = std::stod(value) * 1000;
        if (clock_enabled && plays)
            getCurrentPlaytime();
        int attempt = ++rates;
        if (attempt == error_at)
            event(PF_EVENT_TYPE_INT_ERROR);
        if (attempt <= refuse || attempt == fail_at)
            return false;
        if (attempt > ignore)
            speed = rate;
        return true;
    }
    bool notifyForeground() { return true; }
    bool setHdrInfo(const char *) { return true; }
    std::string getMediaID() { return "test"; }
    int64_t getCurrentPlaytime() {
        if (!clock_enabled)
            return -1;
        if (finite && !running)
            return displayed * 40000000LL;
        auto now = Clock::now();
        pts += std::chrono::duration_cast<std::chrono::nanoseconds>(now - anchor).count()
               * speed / 1000;
        anchor = now;
        if (finite) {
            deadline_frame = pts / 40000000;
            displayed = std::min(deadline_frame.load(), feeds.load() - 1);
            bool now_low = feeds - displayed <= (low ? 12 : 6);
            if (now_low != low) {
                low = now_low;
                event(low ? PF_EVENT_TYPE_STR_BUFFERLOW : PF_EVENT_TYPE_STR_BUFFERFULL);
            }
            return displayed * 40000000LL;
        }
        return pts / 40000000 * 40000000;
    }
};
