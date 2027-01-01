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
    inline static bool require_keyframe, preroll;
    inline static std::function<void(int64_t)> frame_ready;
    bool shown = false;
    inline static std::atomic<int> first_resumed{-1}, resume_target{-1};
    inline static std::atomic<int> first_audio{-1};
    int first_available = 0;
    bool waiting_for_keyframe = false;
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
        frame_ready = [=](int64_t ns) { callback(PF_EVENT_TYPE_FRAMEREADY, ns, "", data); };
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
    bool flush() {
        if (finite) {
            feeds = deadline_frame = 0;
            // Flush discards packets. Only Pause stops a playing pipeline.
            low = false;
        }
        speed = 1000;
        ++flushes;
        return true;
    }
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
        if (finite && std::strstr(payload, "\"esData\":2")) {
            if (pauses && first_audio < 0)
                first_audio = std::stoll(std::strstr(payload, "\"pts\":") + 6) / 40000000;
            return "Ok";
        }
        // A new decoder segment can accept dependent pictures without
        // presenting any until the next random access point. No drop event.
        if (waiting_for_keyframe) {
            int64_t ns = std::stoll(std::strstr(payload, "\"pts\":") + 6);
            if (ns % 8000000000LL)
                return "Ok";
            waiting_for_keyframe = false;
            pts = std::max(pts, ns);
            feeds = ns / 40000000;
            first_available = feeds;
        }
        if (finite && feeds < deadline_frame)
            event(PF_EVENT_TYPE_DROPPED_FRAME);
        ++feeds;
        // pauseAtDecodeTime displays the trim target without running the clock.
        if (preroll && !shown && !running && feeds > pts / 40000000) {
            shown = true;
            displayed = pts / 40000000;
            frame_ready(pts);
        }
        return "Ok";
    }
    bool setTimeToDecode(const char *value) {
        if (finite) {
            pts = std::stoll(std::strchr(value, ':') + 1);
            if (pauses) {
                resume_target = pts / 40000000;
                // A new segment trims the decoded sequence to its target,
                // even if another frame reached the panel before Pause.
                displayed = resume_target.load();
            }
            shown = false;
            anchored = true;
            waiting_for_keyframe = require_keyframe;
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
            int next = std::min(deadline_frame.load(), feeds.load() - 1);
            // A clock query can span several display periods. Record the
            // actual sequence independently of when the test polls it.
            if (!waiting_for_keyframe && next > displayed) {
                if (pauses && first_resumed < 0)
                    first_resumed = std::max(displayed + 1, first_available);
                displayed = next;
            }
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
