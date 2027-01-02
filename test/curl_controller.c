#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "stream/curl_controller.h"

#define SECOND INT64_C(1000000000)
#define MIB UINT64_C(1048576)

static struct mp_curl_observation observation(int requests)
{
    return (struct mp_curl_observation) {
        .now_ns = SECOND,
        .wall_ms = 100000,
        .epoch = 1,
        .profile_generation = 1,
        .requests = requests,
        .max_requests = 4,
        .capacity = 8000000,
        .ordered_ratio = .8,
        .demand_bps = 80000000,
        .buffer_seconds = 2.5,
        .buffer_valid = true,
        .network_wait_available = true,
        .network_wait_ratio = .8,
        .resources_valid = true,
        .free_raw_bytes = 64 * MIB,
        .free_descriptors = 32,
        .range_limit = 16 * MIB,
        .batch_cap = 32 * MIB,
        .next_offset = MIB,
        .rtt_ms = 100,
        .ttfb_ms = 120,
        .consumer_wanted = true,
        .consumer_progress = true,
        .profile = { .requests = requests, .connections = requests, .http_version = 11, .range_bytes = 512 * 1024 },
    };
}

static void start_recovery(struct mp_curl_controller *c, struct mp_curl_observation *o)
{
    mp_curl_controller_decide(c, o);
    o->now_ns += SECOND;
    mp_curl_controller_decide(c, o);
    assert(c->experiment && c->state == MP_CURL_BASELINE_BEFORE);
    assert(c->phase_end - c->phase_start == c->batch_bytes);
    assert(c->required_raw_bytes <= o->free_raw_bytes);
    assert(c->required_descriptors <= o->free_descriptors);
}

// Complete the exact adjacent interval the public policy asked the worker to
// download. Rates are independent link inputs, never expected values copied
// out of the controller under test.
static int complete(struct mp_curl_controller *c, struct mp_curl_observation *o, double rate)
{
    o->requests = c->target_requests;
    o->profile.requests = o->requests;
    o->profile.connections = o->requests;
    o->profile.range_bytes = c->trial_range_bytes;
    o->phase_start = c->phase_start;
    o->phase_bytes = c->batch_bytes;
    o->phase_seconds = o->phase_bytes / rate;
    o->capacity = rate;
    o->ordered_ratio = o->demand_bps > 0 ? rate / (o->demand_bps / 8) : 1;
    o->buffer_seconds += o->phase_seconds * (o->ordered_ratio - 1);
    o->now_ns += (int64_t)(o->phase_seconds * SECOND);
    o->wall_ms += (int64_t)(o->phase_seconds * 1000);
    o->ordered_bytes += o->phase_bytes;
    o->next_offset = c->phase_end;
    return mp_curl_controller_decide(c, o);
}

static void trial_size_lasts_only_if_the_candidate_wins(void)
{
    enum { FOREIGN, SEEK, REJECT, ACCEPT };
    for (int result = FOREIGN; result <= ACCEPT; result++) {
        struct mp_curl_controller c = {0};
        struct mp_curl_observation o = observation(2);
        o.profile.range_bytes = 2 * MIB;
        start_recovery(&c, &o);
        uint64_t trial = c.trial_range_bytes;
        assert(trial < 2 * MIB);
        assert(complete(&c, &o, 8000000) == 4);
        if (result == FOREIGN || result == SEEK) {
            o.foreign = result == FOREIGN;
            o.seeking = result == SEEK;
            complete(&c, &o, 8000000);
        } else {
            assert(complete(&c, &o, result == REJECT ? 8000000 : 20000000) == 2);
            complete(&c, &o, 8000000);
            assert(c.reason == (result == REJECT ? MP_CURL_REASON_REJECTED : MP_CURL_REASON_ACCEPTED));
        }
        assert(!c.experiment);
        assert(c.active_profile.range_bytes == (result == ACCEPT ? trial : 2 * MIB));
        if (result == REJECT)
            assert(!c.preferred);
    }
}

static void acceptance_and_noise(void)
{
    // Split HTTP/2 has one connection per lane. The worker bumps its
    // generation on every phase change, including both sides of the trial.
    struct mp_curl_controller split = { 0 };
    struct mp_curl_observation h2 = observation(2);
    h2.profile.http_version = 20;
    h2.profile.http_mode = 1;
    h2.buffer_seconds = 2.25; // enough runway for all three batches
    h2.ordered_ratio = .4;
    h2.capacity = 6000000;
    h2.demand_bps = 120000000;
    mp_curl_controller_decide(&split, &h2);
    assert(split.experiment && split.candidate == 4);
    h2.profile_generation++;
    assert(complete(&split, &h2, 6000000) == 4);
    h2.profile_generation++;
    assert(complete(&split, &h2, 20000000) == 2);
    assert(split.experiment && split.state == MP_CURL_BASELINE_AFTER);
    h2.profile_generation++;
    assert(complete(&split, &h2, 6100000) == 4);
    assert(split.reason == MP_CURL_REASON_ACCEPTED);

    struct mp_curl_controller c = { 0 };
    struct mp_curl_observation o = observation(1);
    start_recovery(&c, &o);
    uint64_t end = c.phase_end;
    assert(complete(&c, &o, 8000000) == 2);
    assert(c.state == MP_CURL_CANDIDATE && c.phase_start == end);
    uint64_t next = c.phase_end;
    assert(mp_curl_controller_decide(&c, &o) == 2);
    assert(c.state == MP_CURL_CANDIDATE && c.phase_end == next && c.experiment);
    end = c.phase_end;
    assert(complete(&c, &o, 20000000) == 1);
    assert(c.state == MP_CURL_BASELINE_AFTER && c.phase_start == end);
    assert(!c.last_trial.ended_ns);
    assert(complete(&c, &o, 8100000) == 2);
    assert(c.reason == MP_CURL_REASON_ACCEPTED && !c.experiment);
    assert(c.last_trial.ended_ns == o.now_ns && c.last_trial.connections == 1);
    assert(c.last_trial.trial_connections == 2 && c.last_trial.before == 8000000);
    assert(c.last_trial.during == 20000000 && c.last_trial.after == 8100000);
    assert(c.counts[1].playback_samples == 1 && c.counts[1].profile.http_version == 11);
    assert(c.counts[1].profile.connections == 2);
    assert(c.counts[1].profile.range_bytes == o.profile.range_bytes && c.counts[1].updated_ms == o.wall_ms);
    assert(mp_curl_controller_best(&c, 4) == 2);
    o.seeking = true;
    o.now_ns++;
    o.requests = 1;
    assert(mp_curl_controller_decide(&c, &o) == 2);
    assert(c.urgency == 1 && c.counts[1].playback_samples == 1);

    memset(&c, 0, sizeof(c));
    o = observation(1);
    start_recovery(&c, &o);
    complete(&c, &o, 8000000);
    complete(&c, &o, 20000000);
    complete(&c, &o, 11000000);
    assert(c.reason == MP_CURL_REASON_INCONCLUSIVE);
    assert(c.target_requests == 1 && c.counts[1].playback_samples == 0);
    assert(c.counts[1].rejected_ns == 0);
}

static void constraints_and_invalidations(void)
{
    struct mp_curl_controller c = { 0 };
    struct mp_curl_observation o = observation(1);
    o.network_wait_available = false;
    mp_curl_controller_decide(&c, &o);
    o.now_ns += SECOND;
    assert(mp_curl_controller_decide(&c, &o) == 1 && !c.experiment);
    o.now_ns++;
    o.network_wait_available = true;
    o.free_raw_bytes = 256 * 1024;
    mp_curl_controller_decide(&c, &o);
    assert(c.action == MP_CURL_DEFER && c.reason == MP_CURL_REASON_RAW_MEMORY);
    assert(c.counts[1].rejected_ns == 0);
    o.now_ns++;
    o.free_raw_bytes = 64 * MIB;
    o.free_descriptors = 1;
    mp_curl_controller_decide(&c, &o);
    assert(c.action == MP_CURL_DEFER && c.reason == MP_CURL_REASON_DESCRIPTORS);
    o.now_ns++;
    o.free_descriptors = 32;
    mp_curl_controller_decide(&c, &o);
    assert(c.experiment);
    o.paused = true;
    mp_curl_controller_tick(&c, &o);
    assert(!c.experiment && c.state == MP_CURL_PAUSED && !c.counts[1].playback_samples);
    unsigned samples = c.counts[0].playback_samples;
    o.epoch = 0;
    mp_curl_controller_decide(&c, &o);
    assert(c.reason == MP_CURL_REASON_EPOCH && c.counts[0].playback_samples == samples);

    memset(&c, 0, sizeof(c));
    o = observation(15);
    o.max_requests = 16;
    o.free_descriptors = 17;
    o.buffer_seconds = 1;
    o.capacity = 50000000;
    o.demand_bps = 1000000000;
    o.ordered_ratio = .4;
    mp_curl_controller_decide(&c, &o);
    assert(c.experiment && c.candidate == 16 && c.required_descriptors == 17);

    memset(&c, 0, sizeof(c));
    o = observation(1);
    start_recovery(&c, &o);
    o.phase_short = true;
    o.now_ns++;
    mp_curl_controller_decide(&c, &o);
    assert(!c.experiment && c.reason == MP_CURL_REASON_INCONCLUSIVE);
    assert(c.counts[1].playback_samples == 0 && c.counts[1].rejected_ns == 0);

    memset(&c, 0, sizeof(c));
    o = observation(1);
    start_recovery(&c, &o);
    o.now_ns = c.completion_deadline_ns + 1;
    mp_curl_controller_tick(&c, &o);
    assert(c.action == MP_CURL_RESTORE && c.reason == MP_CURL_REASON_DEADLINE);
    assert(!c.experiment && c.counts[1].rejected_ns == 0);
}

static void fixed_and_stall(void)
{
    struct mp_curl_controller c = { 0 };
    struct mp_curl_observation o = observation(1);
    o.fixed_requests = 3;
    assert(mp_curl_controller_decide(&c, &o) == 3);
    assert(!c.experiment && c.reason == MP_CURL_REASON_FIXED);
    assert(c.counts[0].playback_samples == 1);
    o.fixed_requests = 0;
    o.prefix_incomplete = true;
    o.now_ns += 2 * SECOND;
    mp_curl_controller_tick(&c, &o);
    const double recovery_urgency = 0.7;
    assert(c.action == MP_CURL_CANCEL_SUFFIX && c.urgency >= recovery_urgency);
    o.ordered_bytes += 1;
    o.now_ns += SECOND / 4;
    mp_curl_controller_tick(&c, &o);
    // A progressed prefix allows the caller to acknowledge its rescue by
    // consuming the next valid baseline observation.
    assert(c.prefix_progress_ns == o.now_ns && c.action == MP_CURL_HOLD);
}

static void recovery_waits_for_playback(void)
{
    struct mp_curl_controller c = { 0 };
    struct mp_curl_observation o = observation(4);
    o.buffer_seconds = 0;
    o.waiting_for_cache = true;
    mp_curl_controller_decide(&c, &o);
    assert(!c.experiment);
    o.waiting_for_cache = false;
    o.now_ns += SECOND;
    mp_curl_controller_decide(&c, &o);
    assert(c.experiment && c.candidate == 2);
    o.waiting_for_cache = true;
    o.now_ns += SECOND / 4;
    mp_curl_controller_tick(&c, &o);
    assert(!c.experiment && c.target_requests == 4);
}

static void playback_cost(void)
{
    // A serial server delivers the same ordered prefix with or without
    // concurrent requests. Sub-millisecond scatter in an uncovered phase
    // must not veto the lower count for the next ten minutes.
    struct mp_curl_controller serial = { 0 };
    struct mp_curl_observation slow = observation(4);
    slow.capacity = 793681;
    slow.buffer_seconds = 0;
    slow.ordered_ratio = slow.capacity / 10000000;
    mp_curl_controller_decide(&serial, &slow);
    assert(serial.experiment && serial.candidate == 2);
    complete(&serial, &slow, 793681);
    complete(&serial, &slow, 793413);
    assert(complete(&serial, &slow, 793535) == 2);

    // The last bytes arrive faster, but the first needed bytes would
    // already have stopped playback. Both phases clear sustained demand.
    struct mp_curl_controller late = { 0 };
    struct mp_curl_observation short_buffer = observation(1);
    short_buffer.buffer_seconds = .02;
    mp_curl_controller_decide(&late, &short_buffer);
    assert(late.experiment && late.candidate == 2);
    complete(&late, &short_buffer, 12000000);
    short_buffer.prefix_lag_seconds = .08;
    complete(&late, &short_buffer, 20000000);
    short_buffer.prefix_lag_seconds = 0;
    assert(complete(&late, &short_buffer, 12000000) == 1);

    // Both can feed the viewer. Do not buy a higher peak at the cost of
    // another connection, or keep that connection just for the peak.
    for (int n = 1; n <= 2; n++) {
        struct mp_curl_controller c = { 0 };
        struct mp_curl_observation o = observation(n);
        o.buffer_seconds = 20;
        o.capacity = n == 1 ? 14000000 : 24000000;
        o.ordered_ratio = o.capacity / 10000000;
        o.cache_target_reached = true;
        o.explore = true;
        mp_curl_controller_decide(&c, &o);
        o.now_ns += 9 * SECOND;
        mp_curl_controller_decide(&c, &o);
        assert(c.experiment && c.candidate == 3 - n);
        double baseline = o.capacity;
        complete(&c, &o, baseline);
        complete(&c, &o, n == 1 ? 24000000 : 14000000);
        assert(complete(&c, &o, baseline) == 1);
        assert(mp_curl_controller_best(&c, 2) == 1);
    }
}

static void hysteresis(void)
{
    struct mp_curl_controller c = { 0 };
    struct mp_curl_observation o = observation(2);
    o.buffer_seconds = 20;
    o.ordered_ratio = 2;
    o.capacity = 20000000;
    o.cache_target_reached = true;
    o.explore = true;
    c.counts[0] = (struct mp_curl_count_evidence) {
        .samples = 1,
        .playback_samples = 1,
        .capacity = 5000000,
        .profile = { .http_version = 11, .range_bytes = 2 * MIB },
    };
    mp_curl_controller_decide(&c, &o);
    o.now_ns += 9 * SECOND;
    mp_curl_controller_decide(&c, &o);
    assert(c.experiment && c.candidate == 1);
    complete(&c, &o, 20000000);
    complete(&c, &o, 8000000);
    complete(&c, &o, 20000000);
    assert(c.reason == MP_CURL_REASON_REJECTED && c.target_requests == 2);
    int64_t rejected = c.counts[0].rejected_ns;
    o.requests = 2;
    o.capacity = 20000000;
    o.ordered_ratio = 2;
    o.now_ns += 31 * SECOND;
    mp_curl_controller_decide(&c, &o); // retire back to the baseline
    o.now_ns++;
    mp_curl_controller_decide(&c, &o);
    assert(c.counts[0].rejected_ns == rejected);
    assert(!c.experiment || c.candidate != 1);
    // Even after the cooldown, identical link conditions cannot repeatedly
    // re-run a rejected downshift. A material path change permits it again.
    c.experiment = false;
    c.state = MP_CURL_OBSERVE;
    c.action = MP_CURL_HOLD;
    c.last_trial_ns = 0;
    // A single poor trial must not veto a count for an entire film. The
    // aggregate delivery rate can be unchanged when a server limit lifts.
    struct mp_curl_controller later = c;
    struct mp_curl_observation steady = o;
    steady.now_ns += 600 * SECOND;
    mp_curl_controller_decide(&later, &steady);
    assert(later.experiment && later.candidate == 1);
    o.capacity = 32000000;
    o.ordered_ratio = 3.2;
    o.now_ns += 31 * SECOND;
    mp_curl_controller_decide(&c, &o);
    assert(c.experiment && c.candidate == 1);
}

// A machine or link that hiccups during a comparison says nothing about the
// smaller count. With a full buffer it is compared again soon after.
static void disturbed_exploration_runs_again(void)
{
    struct mp_curl_controller c = { 0 };
    struct mp_curl_observation o = observation(4);
    o.demand_bps = 1536000;
    o.capacity = 1000000;
    o.buffer_seconds = 20;
    o.profile.range_bytes = 64 * 1024;
    o.cache_target_reached = true;
    o.explore = true;
    mp_curl_controller_decide(&c, &o);
    o.now_ns += 9 * SECOND;
    mp_curl_controller_decide(&c, &o);
    assert(c.experiment && c.candidate == 3);
    complete(&c, &o, 1000000);
    complete(&c, &o, 750000);
    assert(complete(&c, &o, 800000) == 4);
    assert(c.reason == MP_CURL_REASON_INCONCLUSIVE && !c.experiment);
    o.capacity = 1000000;
    o.buffer_seconds = 20;
    o.now_ns += SECOND;
    mp_curl_controller_decide(&c, &o); // retire back to the baseline
    for (int n = 0; n < 9 && !c.experiment; n++) {
        o.now_ns += SECOND;
        mp_curl_controller_decide(&c, &o);
    }
    assert(c.experiment && c.candidate == 3);
    complete(&c, &o, 1000000);
    complete(&c, &o, 750000);
    assert(complete(&c, &o, 1000000) == 3);
    assert(c.reason == MP_CURL_REASON_ACCEPTED);
}

// The smaller ranges of a trial hold less. That ends it only once the
// consumer could feel it.
static void ample_buffer_may_shrink_during_a_trial(void)
{
    for (int low = 0; low < 2; low++) {
        struct mp_curl_controller c = { 0 };
        struct mp_curl_observation o = observation(4);
        o.demand_bps = 1536000;
        o.capacity = 1000000;
        o.buffer_seconds = low ? 9 : 19;
        o.profile.range_bytes = 64 * 1024;
        o.cache_target_reached = true;
        o.explore = true;
        mp_curl_controller_decide(&c, &o);
        o.now_ns += 9 * SECOND;
        mp_curl_controller_decide(&c, &o);
        assert(c.experiment && c.candidate == 3);
        o.buffer_seconds -= 3;
        o.now_ns += SECOND;
        mp_curl_controller_tick(&c, &o);
        assert(c.experiment == !low);
        assert(!low || c.reason == MP_CURL_REASON_DEADLINE);
    }
}

static void interrupted_trial_must_serve_the_reader(void)
{
    struct mp_curl_controller c = {0};
    struct mp_curl_observation o = observation(1);
    start_recovery(&c, &o);
    // An admission change removed the last transfer. The waiting
    // reader must not have to wait for the trial deadline too.
    o.max_requests = 1;
    o.reader_starved = true;
    o.consumer_progress = false;
    o.now_ns++;
    mp_curl_controller_tick(&c, &o);
    assert(!c.experiment && c.action == MP_CURL_RESTORE);
    assert(!c.last_trial.ended_ns && !c.counts[1].rejected_ns);
}

static void seek_leaves_the_old_trial_behind(void)
{
    struct mp_curl_controller c = {0};
    struct mp_curl_observation o = observation(1);
    start_recovery(&c, &o);
    // A seek can reach the worker before the player reports seeking.
    // The first tick must free the waiting reader even on the same path.
    o.profile_generation++;
    o.profile.range_bytes = c.trial_range_bytes;
    o.next_offset = c.phase_end + MIB;
    o.consumer_progress = false;
    o.now_ns++;
    mp_curl_controller_tick(&c, &o);
    assert(!c.experiment && c.action == MP_CURL_RESTORE);
    assert(!c.last_trial.ended_ns && !c.counts[1].rejected_ns);
}

static void jump_keeps_the_open_lanes(void)
{
    // A fast sample at 27 preceded the jump. The first batch has
    // already opened 28, with no useful reserve at the new position.
    struct mp_curl_observation o = observation(28);
    o.max_requests = 28;
    o.seeking = true;
    o.protect_playback = true;
    o.rtt_ms = 400;
    o.buffer_seconds = 0;
    struct mp_curl_controller c = {0};
    c.counts[26] = (struct mp_curl_count_evidence){
        .samples = 1, .playback_samples = 1, .capacity = 20000000, .profile = o.profile,
    };
    assert(mp_curl_controller_decide(&c, &o) == 28);
    assert(c.reason == MP_CURL_REASON_STARTUP && !c.experiment);
    o.now_ns += SECOND;
    o.fixed_requests = 27;
    assert(mp_curl_controller_decide(&c, &o) == 27);
}

static void playback_needs_time_for_all_three_batches(void)
{
    struct mp_curl_observation o = observation(4);
    o.protect_playback = true;
    o.rtt_ms = 400;
    o.buffer_seconds = 1;
    struct mp_curl_controller c = {0};
    assert(mp_curl_controller_decide(&c, &o) == 4);
    assert(!c.experiment && c.reason == MP_CURL_REASON_HEADROOM && !c.last_trial_ns);
    o.now_ns += SECOND;
    o.buffer_seconds = 20;
    o.underrun = true;
    mp_curl_controller_decide(&c, &o);
    assert(c.experiment);
}

static void seeks_bound_speculative_bytes(void)
{
    // A 27 ms path delivering 20 MB/s carries 540000 bytes per RTT.
    // Once the first 256 KiB are spoken for, only the balance can
    // start in parallel, no matter how large the player's ring is.
    assert(mp_curl_seek_range(2 * MIB, 256 * 1024, 20000000, 27) == 540000 - 256 * 1024);
    assert(mp_curl_seek_range(2 * MIB, 540000, 20000000, 27) == 0);
    assert(mp_curl_seek_range(2 * MIB, 539999, 20000000, 27) == 0);
    assert(mp_curl_seek_range(2 * MIB, 0, 20000000, 27) == 2 * MIB);
    assert(mp_curl_seek_range(MIB, 1, 20000000, 100) == MIB);
    assert(mp_curl_seek_range(MIB, 1, 0, 27) == 0);
    assert(mp_curl_seek_range(MIB, 1, 20000000, -1) == 0);
}

static void a_refill_divides_the_same_bytes_across_more_lanes(void)
{
    assert(mp_curl_range_share(MIB, 8, 16) == MIB / 2);
    assert(mp_curl_range_share(MIB / 2, 16, 8) == MIB);
    assert(mp_curl_range_share(MIB, 8, 13) == 10 * 65536);
    assert(mp_curl_range_share(65536, 2, 8) == 65536);
}

static void distant_playback_needs_more_than_the_opening_batch(void)
{
    // One batch at 60 Mbit/s, 300 ms. Even a very large receive
    // window must not leave more batches behind a single lost piece.
    const double demand = 60e6 / 8;
    uint64_t piece = 2 * MIB;
    for (int n = 8; n <= 16; n += 4) {
        struct mp_curl_range_plan plan = mp_curl_playback_range(
            demand, .3, n, 4 * MIB, 64 * MIB);
        assert(plan.batch == n * piece && plan.piece == piece);
    }
    assert(mp_curl_playback_range(demand, .3, 8, MIB, 64 * MIB).batch == 8 * MIB);
    for (int room = 4; room <= 32; room *= 2) {
        struct mp_curl_range_plan plan = mp_curl_playback_range(
            demand, .3, 8, 4 * MIB, room * MIB);
        assert(plan.batch == 16 * MIB);
        assert(plan.piece == (room < 16 ? room * MIB / 8 : piece));
    }
    // Waiting for a nearby origin is not distance.
    assert(!mp_curl_playback_range(23e6 / 8, .027, 8, 4 * MIB, 64 * MIB).batch);
    assert(!mp_curl_playback_range(23e6 / 8, .1, 8, 4 * MIB, 64 * MIB).batch);
    assert(!mp_curl_playback_range(200e6 / 8, .002, 8, 4 * MIB, 64 * MIB).batch);
}

static void sixteen_cold_sockets_can_cover_a_distant_remux(void)
{
    struct mp_curl_startup_input in = {
        .max_requests = 16, .independent = true,
        .demand_bps = 150e6, .rtt_ms = 400, .receive_window_bytes = 3 * MIB,
    };
    // 7.5 MB per round trip. IW10 after five doublings on sixteen
    // sockets is 7.48 MB. One shared socket cannot do this.
    assert(mp_curl_controller_startup_requests(NULL, &in) == 16);
    in.independent = false;
    assert(mp_curl_controller_startup_requests(NULL, &in) == 8);
    in.independent = true;
    in.max_requests = 7;
    assert(mp_curl_controller_startup_requests(NULL, &in) == 7);
    in.max_requests = 16;
    in.demand_bps = 60e6;
    in.rtt_ms = 300;
    assert(mp_curl_controller_startup_requests(NULL, &in) == 16);
    const int rooms[] = {36, 72, 128};
    for (int i = 0; i < 3; i++) {
        int room = rooms[i];
        struct mp_curl_range_plan plan = mp_curl_playback_range(
            150e6 / 8, .4, 16, 4 * MIB, room * MIB);
        assert(plan.batch == 32 * MIB && plan.piece == 2 * MIB);
    }
}

static void a_faster_idle_connection_alone_does_not_justify_a_race(void)
{
    // Another request has finished, but this reply is still progressing.
    assert(!mp_curl_near_race(.010, .100, 0));
    // A delay already covered by playable data costs the viewer nothing.
    assert(!mp_curl_near_race(.150, .100, 2));
    assert(mp_curl_near_race(.150, .100, 0));
    assert(mp_curl_near_race(.150, .100, .100));
}

static void a_full_line_is_not_silence(void)
{
    const int64_t rtt = 2 * SECOND / 5;
    assert(!mp_curl_reply_silent(rtt, rtt, rtt));
    assert(mp_curl_reply_silent(rtt * 3 / 2, rtt, rtt));
    // With a queue on the line the next flight takes that much longer.
    assert(!mp_curl_reply_silent(rtt * 7 / 4, rtt, rtt * 3 / 2));
    assert(mp_curl_reply_silent(rtt * 9 / 4, rtt, rtt * 3 / 2));
    // A server that needed seconds to begin does not get them again.
    assert(mp_curl_reply_silent(3 * rtt, rtt, 10 * rtt));
}

static void a_race_goes_to_a_connection_that_has_shown_more(void)
{
    const int64_t rtt = 2 * SECOND / 5;
    struct mp_curl_flight grows = {0}, stays = {0}, wide = {0}, thin = {0};
    for (int n = 0; n < 4; n++) {
        mp_curl_flight_add(&grows, SECOND + n * rtt, rtt, 14600 << n);
        mp_curl_flight_add(&stays, SECOND + n * rtt, rtt, 60000);
        mp_curl_flight_add(&wide, SECOND + n * rtt, rtt, MIB);
        mp_curl_flight_add(&thin, SECOND + n * rtt, rtt, 30000);
    }
    int64_t now = SECOND + 3 * rtt + rtt / 2;
    // None is free, or only one as small as this. Wait for the next.
    assert(!mp_curl_second_way(&stays, now, rtt, 60000, NULL));
    assert(!mp_curl_second_way(&stays, now, rtt, 3 * 60000, &stays));
    // Half as wide and no longer growing: it would take twice as long.
    assert(!mp_curl_second_way(&stays, now, rtt, 3 * MIB, &thin));
    // It has lost a packet. A wide one brings the rest in two round trips.
    assert(mp_curl_second_way(&stays, now, rtt, 2 * MIB, &wide));
    assert(!mp_curl_second_way(&stays, now, rtt, 60000, &wide));
    // This one still doubles and is as soon as another.
    assert(!mp_curl_second_way(&grows, now, rtt, 256 * 1024, &wide));
    // Nothing for two round trips is no growth.
    assert(mp_curl_second_way(&grows, now + 2 * rtt, rtt, MIB, &wide));
    // A loser that grows is worth its rest. One that stands still is not.
    assert(mp_curl_drain_loser(&grows, now, rtt, 2 * MIB));
    assert(mp_curl_drain_loser(&stays, now, rtt, 4 * 60000));
    assert(!mp_curl_drain_loser(&stays, now, rtt, 2 * MIB));
    assert(!mp_curl_drain_loser(NULL, now, rtt, 1024));
}

static void a_lost_packet_makes_the_next_pieces_smaller(void)
{
    const int64_t rtt = 2 * SECOND / 5;
    struct mp_curl_flight flight = {0}, moved = {0};
    for (int n = 0; n < 4; n++) {
        mp_curl_flight_add(&flight, SECOND + n * rtt, rtt, MIB);
        mp_curl_flight_add(&moved, SECOND + n * rtt, rtt, MIB);
    }
    int64_t now = SECOND + 3 * rtt + rtt / 2;
    assert(mp_curl_flight_best(&flight, now, rtt) == MIB);
    // Once for all the packets missing in one round trip.
    mp_curl_flight_lost(&flight, now, rtt);
    mp_curl_flight_lost(&flight, now + rtt / 4, rtt);
    assert(mp_curl_flight_best(&flight, now + rtt / 4, rtt) == MIB * 7 / 10);
    // What was sent before the sender knew does not bring the old window back.
    mp_curl_flight_add(&flight, SECOND + 4 * rtt, rtt, MIB);
    mp_curl_flight_add(&flight, SECOND + 5 * rtt, rtt, MIB * 7 / 10);
    assert(mp_curl_flight_best(&flight, SECOND + 5 * rtt + rtt / 2, rtt) == MIB * 7 / 10);
    // And it can grow again.
    mp_curl_flight_add(&flight, SECOND + 6 * rtt, rtt, MIB * 9 / 10);
    assert(mp_curl_flight_best(&flight, SECOND + 6 * rtt + rtt / 2, rtt) == MIB * 9 / 10);
    // Packets that only change places look the same. Each round counts once.
    for (int n = 4; n < 40; n++) {
        mp_curl_flight_add(&moved, SECOND + n * rtt, rtt, MIB);
        mp_curl_flight_lost(&moved, SECOND + n * rtt + rtt / 2, rtt);
    }
    assert(mp_curl_flight_best(&moved, SECOND + 39 * rtt + rtt / 2, rtt) >= MIB * 7 / 10);
}

static void a_piece_fits_the_window_of_its_connection(void)
{
    assert(mp_curl_window_piece(2 * MIB, 0, 9) == MIB / 4);
    assert(mp_curl_window_piece(2 * MIB, 14600, 9) == MIB / 4);
    // Four windows at most: a jump has to wait for what is left of it.
    assert(mp_curl_window_piece(2 * MIB, 128 * 1024, 9) == 512 * 1024);
    assert(mp_curl_window_piece(2 * MIB, 512 * 1024, 9) == 2 * MIB);
    assert(mp_curl_window_piece(2 * MIB, 2 * MIB, 9) == 4 * MIB);
    assert(mp_curl_window_piece(64 * 1024, 14600, 9) == 64 * 1024);
    // Close to the front a narrow one must not hold the picture up.
    assert(mp_curl_window_piece(2 * MIB, 192 * 1024, 0) == 384 * 1024);
    assert(mp_curl_window_piece(2 * MIB, 192 * 1024, 3) == 576 * 1024);
    // Spread a full cache's next round of useful data across the lanes.
    assert(mp_curl_refill_piece(17500000, .4, 28, 2 * MIB) == 250000);
    assert(mp_curl_refill_piece(17500000, .4, 4, MIB) == MIB);
    assert(mp_curl_refill_piece(1000000, .4, 28, MIB) == 65536);
    assert(!mp_curl_refill_piece(17500000, 0, 28, MIB));
    assert(!mp_curl_refill_piece(0, .4, 28, MIB));
    assert(!mp_curl_refill_piece(17500000, .4, 0, MIB));
}

static void refill_counts_the_space_already_promised_to_ranges(void)
{
    // A 400 MiB cache with 310 MiB ready and 50 MiB of ranges already
    // reserved has just the intended 10% free. Start pacing now.
    // A tenth of the cache is no exact number, and compilers round it differently.
    assert(fabs(mp_curl_refill_rate(10 * MIB, 310 * MIB, 400 * MIB, 40 * MIB, false) - 10 * MIB) < 1);
    assert(!mp_curl_refill_rate(10 * MIB, 310 * MIB, 400 * MIB, 90 * MIB, false));
    assert(mp_curl_refill_rate(10 * MIB, 310 * MIB, 400 * MIB, 30 * MIB, false) == 5 * MIB);
    assert(mp_curl_refill_rate(10 * MIB, 310 * MIB, 400 * MIB, 90 * MIB, true) == 15 * MIB);
    // A hole can leave a small playable reserve behind a full range queue.
    assert(!mp_curl_refill_rate(10 * MIB, 8 * MIB, 128 * MIB, 0, true));
    assert(!mp_curl_refill_rate(10 * MIB, 0, 0, 0, false));
}

static void the_count_covers_the_densest_scenes(void)
{
    struct mp_curl_startup_input in = {.max_requests = 32, .independent = true, .rtt_ms = 400};
    const double rates[] = {60e6, 90e6, 150e6};
    for (int i = 0; i < 3; i++) {
        in.demand_bps = rates[i];
        assert(mp_curl_controller_startup_requests(NULL, &in) == 28);
        assert(mp_curl_playback_limit(32, 28, rates[i], 400, true) == 32);
    }
    in.demand_bps = 23e6;
    assert(mp_curl_controller_startup_requests(NULL, &in) <= 16);
}

static void widen_only_for_independent_sockets_on_a_distant_path(void)
{
    struct mp_curl_startup_input in = {
        .max_requests = 32, .independent = true,
        .demand_bps = 150e6, .rtt_ms = 400, .receive_window_bytes = 256 * 1024,
    };
    assert(mp_curl_controller_startup_requests(NULL, &in) == 28);
    assert(mp_curl_playback_limit(32, 8, 150e6, 400, true) == 16);
    assert(mp_curl_playback_limit(32, 16, 150e6, 400, false) == 16);
    assert(mp_curl_playback_limit(32, 16, 150e6, 100, true) == 16);
    assert(mp_curl_playback_limit(32, 16, 23e6, 400, true) == 16);
    assert(mp_curl_playback_limit(17, 16, 150e6, 400, true) == 17);
    assert(mp_curl_playback_limit(12, 12, 150e6, 400, true) == 12);
    for (int sockets = 16; sockets <= 32; sockets += 4) {
        struct mp_curl_controller c = {0};
        struct mp_curl_observation o = observation(sockets);
        o.demand_bps = 150e6;
        o.rtt_ms = 400;
        o.capacity = o.received_per_second = 10e6;
        o.buffer_seconds = 1;
        o.max_requests = mp_curl_playback_limit(32, sockets, o.demand_bps, o.rtt_ms, true);
        assert(o.max_requests == (sockets < 32 ? sockets + 4 : 32));
        mp_curl_controller_tick(&c, &o);
        if (sockets < 32)
            assert(c.action == MP_CURL_RESTORE && c.target_requests == sockets + 4);
        else
            assert(c.action == MP_CURL_HOLD);
        struct mp_curl_range_plan plan = mp_curl_playback_range(
            150e6 / 8, .4, sockets, 4 * MIB, 128 * MIB);
        assert(plan.piece == 2 * MIB && plan.batch == sockets * plan.piece);
    }
}

static void second_tries_do_not_hide_a_slow_line(void)
{
    // With loss one piece or the other is always asked for twice.
    for (int raced = 0; raced < 2; raced++) {
        struct mp_curl_controller c = {0};
        struct mp_curl_observation o = observation(28);
        o.profile.connections = 28;
        o.max_requests = 32;
        o.demand_bps = 150e6;
        o.rtt_ms = 400;
        o.buffer_seconds = 1;
        o.capacity = o.received_per_second = 28 * 3e6 / 8;
        o.blocked = true;
        o.raced = raced;
        mp_curl_controller_tick(&c, &o);
        assert(c.action == (raced ? MP_CURL_RESTORE : MP_CURL_HOLD));
        assert(!raced || c.target_requests == 32);
    }
}

static void a_raised_count_leaves_room_behind_a_gap(void)
{
    for (uint64_t ring = 4 * MIB; ring <= 8 * MIB; ring *= 2) {
        for (int lanes = 8; lanes <= 16; lanes *= 2) {
            for (int first = 1; first <= 8; first *= 2) {
                // The start finds one count after another. The piece grew
                // on a long path as far as the first of them allowed.
                uint64_t size = mp_curl_range_for_count(MIB, 0, first, ring, MIB);
                size = mp_curl_range_for_count(size, 0, lanes, ring, MIB);
                assert((lanes + 1) * size <= ring);
                // The start is over. The size now counts as that of all.
                size = mp_curl_range_for_count(size, lanes, lanes, ring, MIB);
                assert((lanes + 1) * size <= ring);
            }
        }
        // No batch has covered a near path yet. Its piece is not divided.
        assert(mp_curl_range_for_count(128 << 10, 0, 8, ring, MIB) == 128 << 10);
        assert(mp_curl_range_for_count(128 << 10, 2, 8, ring, MIB) == 64 << 10);
    }
}

static void restart_covers_decoder_and_cache(void)
{
    // At 25 fps the decoder has taken three packets when the cache
    // starts filling. Reaching 0.5 seconds takes thirteen more.
    uint64_t target = mp_curl_restart_bytes(12000000, .5, 25, 0, 16 * MIB);
    assert(target >= 16 * 480000 && target >= 9000000);
    assert(target % (64 * 1024) == 0);
    uint64_t measured = mp_curl_restart_bytes(12000000, .5, 25, 3 * 480000, 16 * MIB);
    assert(measured >= 16 * 480000 && measured < target);
    assert(mp_curl_restart_bytes(12000000, .5, 25, 0, 4 * MIB) == 4 * MIB);
    // Disabling the initial cache pause does not remove the frames
    // needed by the decoder. The measured reserve still fits in 8 MiB.
    assert(mp_curl_restart_bytes(12000000, 0, 25, 0, 8 * MIB) >= 16 * 480000);
    assert(mp_curl_restart_bytes(12000000, 0, 25, 3 * 480000, 8 * MIB) == measured);
    assert(mp_curl_restart_bytes(12000000, 0, 25, 0, 4 * MIB) == 4 * MIB);
    assert(mp_curl_restart_bytes(192000, 0, 0, 0, MIB) > 0);
    assert(!mp_curl_restart_bytes(0, .5, 25, 0, 16 * MIB));
}

static void only_recent_delivery_earns_a_larger_piece(void)
{
    struct mp_curl_flight flight = {0};
    int64_t rtt = SECOND / 10;
    mp_curl_flight_add(&flight, SECOND, rtt, 160 * 1024);
    mp_curl_flight_add(&flight, SECOND + rtt / 2, rtt, 96 * 1024);
    mp_curl_flight_add(&flight, SECOND + rtt, rtt, 16384);
    uint64_t busy = mp_curl_flight_bytes(&flight, SECOND + rtt, rtt);
    uint64_t idle = mp_curl_flight_bytes(NULL, SECOND, rtt);
    assert(busy == 256 * 1024 && idle == 14600);
    assert(mp_curl_drain_tail(&flight, SECOND + 2 * rtt, rtt, busy * 4, SECOND));
    assert(!mp_curl_drain_tail(&flight, SECOND + 2 * rtt, rtt, busy * 4 + 1, SECOND));
    assert(!mp_curl_drain_tail(&flight, SECOND + 4 * rtt, rtt, 1024, SECOND));
    // It has rested, and a round trip ago it was asked again.
    assert(mp_curl_drain_tail(&flight, SECOND + 4 * rtt, rtt, 1024, SECOND + 3 * rtt));
    // The server may think for more than a round trip before it answers.
    assert(mp_curl_drain_tail(&flight, SECOND + 4 * rtt, rtt, 1024, SECOND + 3 * rtt / 2));
    assert(mp_curl_restart_piece(2 * MIB, MIB, busy, busy + 15 * idle, 16) == 64 * 1024);
    assert(mp_curl_flight_bytes(&flight, SECOND + 2 * rtt, rtt) == busy);
    assert(mp_curl_flight_bytes(&flight, SECOND + 4 * rtt, rtt) == busy / 2);
    assert(mp_curl_flight_bytes(&flight, SECOND + 5 * rtt, rtt) == busy / 4);
    assert(mp_curl_flight_bytes(&flight, SECOND + 11 * rtt, rtt) == idle);
    assert(mp_curl_flight_bytes(&flight, SECOND + 11 * rtt, 3 * rtt) == busy / 2);
    // Seven cold lanes have to cover the whole decoder and cache reserve.
    uint64_t share = mp_curl_restart_piece(4 * MIB, 9 * MIB, idle, 7 * idle, 7);
    assert(share * 7 >= 9 * MIB && share * 6 < 9 * MIB);
    uint64_t fast = mp_curl_restart_piece(2 * MIB, 8 * MIB, busy, busy + idle, 2);
    uint64_t slow = mp_curl_restart_piece(2 * MIB, 8 * MIB, idle, busy + idle, 2);
    assert(fast > slow && fast <= 2 * MIB && slow <= 512 * 1024);
    // Where the picture depends on part of one more range, fetch a
    // whole small piece. It must not wait behind another large transfer.
    assert(mp_curl_restart_piece(2 * MIB, 230000, busy, busy, 1) == 256 * 1024);
    assert(mp_curl_restart_piece(64 * 1024, 230000, busy, busy, 1) == 64 * 1024);
    mp_curl_flight_add(&flight, SECOND + 5 * rtt, rtt, 1000);
    assert(mp_curl_flight_bytes(&flight, SECOND + 5 * rtt, rtt) == idle);
}

static void seek_starts_all_lanes_at_the_probe(void)
{
    // Validated 96 Mbit/s film on a 100 ms path. With no rate estimate,
    // the first scheduling pass must still fill all seven free lanes.
    uint64_t scheduled = 0;
    for (int lane = 1; lane < 8; lane++) {
        uint64_t bytes = mp_curl_seek_batch(2 * MIB, scheduled, 8, 7 * MIB);
        assert(bytes == MIB);
        scheduled += bytes;
    }
    assert(!mp_curl_seek_batch(2 * MIB, scheduled, 8, 7 * MIB));
    assert(!mp_curl_seek_batch(2 * MIB, scheduled, 8, 7 * MIB + 1));
    assert(mp_curl_seek_batch(2 * MIB, scheduled, 8, 8 * MIB) == MIB);
    assert(!mp_curl_seek_batch(2 * MIB, 0, 1, 7 * MIB));
    assert(!mp_curl_seek_batch(2 * MIB, 0, 8, 0));
    // A short path still needs the player's cache reserve, even when
    // a single round trip would carry only 565 kB.
    assert(mp_curl_seek_batch(MIB / 4, 3 * MIB, 4, 6 * MIB) == MIB / 4);
    assert(mp_curl_seek_batch(2 * MIB, 3 * MIB, 4, 6 * MIB) == 2 * MIB);
    assert(mp_curl_seek_batch(2 * MIB, 5 * MIB, 4, 6 * MIB) == MIB);
}

static void a_distant_gap_gets_a_bounded_restart_reserve(void)
{
    assert(mp_curl_restart_guard_ms(27000, 0, 3) == 0);
    assert(mp_curl_restart_guard_ms(100000, 0, 0) == 0);
    assert(mp_curl_restart_guard_ms(100000, 4, 4) == 0);
    assert(mp_curl_restart_guard_ms(100000, 4, -1) == 0);
    assert(mp_curl_restart_guard_ms(-1, 0, 3) == 0);
    assert(mp_curl_restart_guard_ms(100000, 4, 5) == 200);
    assert(mp_curl_restart_guard_ms(1000000, 0, 1) == 300);
}

static void an_empty_cache_keeps_the_serving_connections(void)
{
    struct mp_curl_controller c = {0};
    struct mp_curl_startup_input in = {
        .max_requests = 16, .demand_bps = 23000000, .rtt_ms = 27,
        .independent = true,
    };
    assert(mp_curl_controller_startup_requests(&c, &in) == 8);
    in.rtt_ms = 100;
    assert(mp_curl_controller_startup_requests(&c, &in) == 8);
    in.previous_requests = 12;
    in.seeking = true;
    assert(mp_curl_controller_startup_requests(&c, &in) == 12);
    in.max_requests = 3;
    assert(mp_curl_controller_startup_requests(&c, &in) == 3);
    in.fixed_requests = 2;
    assert(mp_curl_controller_startup_requests(&c, &in) == 2);
    in.max_requests = 16;
    in.fixed_requests = in.previous_requests = 0;
    in.independent = false;
    in.rtt_ms = 27;
    assert(mp_curl_controller_startup_requests(&c, &in) < 8);

    struct mp_curl_observation o = observation(8);
    o.max_requests = 8;
    o.building_reserve = true;
    o.capacity = 20000000;
    o.buffer_seconds = 6;
    o.reorder_growing = true;
    o.hol_ratio = .3;
    assert(mp_curl_controller_decide(&c, &o) == 8 && !c.experiment);
    o.building_reserve = false;
    o.buffer_seconds = 11;
    o.now_ns += SECOND;
    mp_curl_controller_decide(&c, &o);
    assert(c.experiment && c.candidate < 8);
}

static void startup_uses_the_recurring_wait_and_window(void)
{
    struct mp_curl_startup_input in = {
        .max_requests = 16, .demand_bps = 96000000, .rtt_ms = 100,
        .ttfb_ms = 200, .response_ms = 200, .receive_window_bytes = 256 * 1024,
    };
    // At 21 MB/s, 200 ms of work needs 4.2 MB in flight. Repeated
    // response latency includes one RTT, it must not be counted twice.
    assert(mp_curl_controller_startup_requests(NULL, &in) == 16);
    in.response_ms = in.ttfb_ms = 100;
    assert(mp_curl_controller_startup_requests(NULL, &in) == 9);
    in.receive_window_bytes = 0;
    assert(mp_curl_controller_startup_requests(NULL, &in) <= 8);
    in.rtt_ms = 1;
    assert(mp_curl_controller_startup_requests(NULL, &in) == 1);
    assert(mp_curl_connection_count(16, 96000000, 300, 0, 3 * MIB, 0) == 3);
    assert(mp_curl_connection_count(16, 96000000, 300, 0, 3 * MIB, 1800000) == 12);
    assert(mp_curl_connection_count(8, 96000000, 300, 0, 3 * MIB, 1800000) == 8);
    assert(mp_curl_connection_count(8, 96000000, 1, 27, 3 * MIB, 0) == 1);
    assert(mp_curl_connection_count(8, 96000000, 100, 0, 0, 0) == 1);
    assert(mp_curl_connection_count(8, 0, 300, 0, 256 * 1024, 0) == 1);
}

static void startup_physics_and_doubling(void)
{
    struct mp_curl_controller c = { 0 };
    // Fast LAN prior satisfying 1.75x demand keeps 1 lane without speculation.
    c.last_now_ns = 10 * SECOND;
    c.active_profile = (struct mp_curl_profile) { .http_version = 11, .connections = 1, .range_bytes = 512 * 1024 };
    c.counts[0] = (struct mp_curl_count_evidence) {
        .samples = 4,
        .playback_samples = 4,
        .sampled_ns = 9 * SECOND,
        .capacity = 40000000,
        .profile = c.active_profile,
    };
    struct mp_curl_startup_input lan = {
        .max_requests = 8,
        .demand_bps = 80000000,
        .rtt_ms = 5,
        .startup_age_ns = 0,
    };
    assert(mp_curl_controller_startup_requests(&c, &lan) == 1);

    // High-RTT WAN with 256 KiB receive window and 48 Mbps demand:
    // 1.75 * 48 Mbps / 8 = 10.5 MB/s; single 256 KiB socket at 150ms = 1.75 MB/s
    // -> needs >= 6 sockets immediately on RTT 0 to beat window ceiling + IW10!
    struct mp_curl_controller cold = { 0 };
    struct mp_curl_startup_input wan = {
        .max_requests = 8,
        .demand_bps = 48000000,
        .rtt_ms = 150,
        .receive_window_bytes = 262144,
        .startup_age_ns = 0,
    };
    int wan_lanes = mp_curl_controller_startup_requests(&cold, &wan);
    assert(wan_lanes >= 6 && wan_lanes <= 8);

    // Fixed requests always override startup heuristics.
    wan.fixed_requests = 2;
    assert(mp_curl_controller_startup_requests(&cold, &wan) == 2);

    // Severe deficit at 2 lanes (< 1x demand) doubles straight to 4 lanes in
    // one A/B/A trial instead of crawling +1 per trial.
    struct mp_curl_observation starving = observation(2);
    starving.max_requests = 8;
    starving.demand_bps = 120000000; // 15 MB/s
    starving.capacity = 6000000;     // 6 MB/s (< 1x demand)
    starving.ordered_ratio = 0.4;
    starving.buffer_seconds = 1.0;
    mp_curl_controller_decide(&cold, &starving);
    assert(cold.experiment && cold.candidate == 4);
}

static void simulated_link(const double rates[4], double demand, int expected)
{
    struct mp_curl_controller c = { 0 };
    struct mp_curl_observation o = observation(1);
    o.demand_bps = demand;
    o.explore = true;
    int selected = 1;
    int last_changes = 0;
    for (int step = 0; step < 240; step++) {
        int previous = selected;
        if (c.experiment) {
            // A little independent deterministic Wi-Fi noise must not cause
            // perpetual count oscillation or promote a near-tie higher count.
            double noise = 1 + .02 * sin(step * 1.7);
            selected = complete(&c, &o, rates[c.target_requests - 1] * noise);
        } else {
            o.requests = selected;
            o.profile.requests = selected;
            o.profile.connections = selected;
            o.capacity = rates[selected - 1];
            o.ordered_ratio = o.capacity / (demand / 8);
            o.buffer_seconds = fmax(0, fmin(24, o.buffer_seconds + 1.5 * (o.ordered_ratio - 1)));
            o.cache_target_reached = o.buffer_seconds >= 20;
            o.now_ns += 3 * SECOND / 2;
            o.ordered_bytes += (uint64_t)(o.capacity * 1.5);
            o.phase_bytes = 0;
            o.phase_seconds = 0;
            selected = mp_curl_controller_decide(&c, &o);
        }
        assert(selected >= 1 && selected <= 4);
        if (step > 200 && selected != previous)
            last_changes++;
    }
    assert(selected == expected);
    assert(last_changes <= 2);
}

static void overlap_short_requests_after_a_fast_multiplexed_prefix(void)
{
    struct mp_curl_controller c = {0};
    struct mp_curl_startup_input in = {
        .max_requests = 8, .demand_bps = 96000000, .rtt_ms = 1, .ttfb_ms = 7,
        .startup_age_ns = SECOND / 50,
    };
    assert(mp_curl_controller_startup_requests(&c, &in) == 1);
    in.multiplex_range_bytes = 256 << 10;
    assert(mp_curl_controller_startup_requests(&c, &in) == 4);
    in.max_requests = 2;
    assert(mp_curl_controller_startup_requests(&c, &in) == 2);
    in.fixed_requests = 1;
    assert(mp_curl_controller_startup_requests(&c, &in) == 1);
    in.fixed_requests = 0;
    in.max_requests = 8;
    in.demand_bps = 2000000;
    assert(mp_curl_controller_startup_requests(&c, &in) == 1);
    in.demand_bps = 12000000;
    assert(mp_curl_controller_startup_requests(&c, &in) == 2);
    in.rtt_ms = 35;
    assert(mp_curl_controller_startup_requests(&c, &in) == 1);
}

static void startup_prefers_a_healthy_single_request(void)
{
    struct mp_curl_controller c = { 0 };
    c.counts[0] = (struct mp_curl_count_evidence) {
        .source = 1,
        .samples = 1,
        .capacity = 23000000,
        .sampled_ns = SECOND,
    };
    struct mp_curl_startup_input base = {
        .max_requests = 4,
        .demand_bps = 80000000,
        .ttfb_ms = 74,
        .now_ns = SECOND,
        .startup_age_ns = SECOND / 2,
        .prefix_wait_ns = 0,
    };
    assert(mp_curl_controller_startup_requests(&c, &base) == 1);

    struct mp_curl_startup_input stalled = base;
    stalled.prefix_wait_ns = SECOND / 2;
    assert(mp_curl_controller_startup_requests(&c, &stalled) == 4);

    struct mp_curl_startup_input heavy = base;
    heavy.demand_bps = 150000000;
    assert(mp_curl_controller_startup_requests(&c, &heavy) == 4);

    struct mp_curl_startup_input stale = base;
    stale.max_requests = 2;
    stale.now_ns = 3601 * SECOND;
    assert(mp_curl_controller_startup_requests(&c, &stale) == 2);

    c.active_profile.http_version = 30;
    assert(mp_curl_controller_startup_requests(&c, &base) == 4);
}

static void saved_winner_is_only_a_first_guess(void)
{
    struct mp_curl_observation o = observation(2);
    struct mp_curl_controller c = {
        .preferred = 2,
        .preferred_demand = o.demand_bps,
        .active_profile = o.profile,
    };
    c.counts[1] = (struct mp_curl_count_evidence){
        .samples = 1, .profile = o.profile, .capacity = 12000000,
        .demand_bps = o.demand_bps, .source = 2,
    };
    struct mp_curl_startup_input in = {
        .max_requests = 4, .demand_bps = o.demand_bps, .startup_age_ns = SECOND,
    };
    assert(mp_curl_controller_startup_requests(&c, &in) == 2);
    struct mp_curl_controller missed = c;
    o.underrun = true;
    mp_curl_controller_tick(&missed, &o);
    assert(!missed.preferred && mp_curl_controller_best(&missed, 4) == 1);
    o.underrun = false;
    o.foreign = true;
    mp_curl_controller_decide(&c, &o);
    assert(c.preferred == 2);
    o.foreign = false;
    o.now_ns += SECOND;
    mp_curl_controller_decide(&c, &o);
    assert(!c.preferred && c.counts[1].capacity == o.capacity);
    assert(mp_curl_controller_startup_requests(&c, &in) == 4);
}

static void trial_range_amortizes_high_rtt_demand(void)
{
    struct mp_curl_controller c = { 0 };
    struct mp_curl_observation o = observation(4);
    o.demand_bps = 150000000;
    o.max_requests = 4;
    o.rtt_ms = 150;
    o.ttfb_ms = 150;
    o.hol_ratio = 0.85;
    o.capacity = 600000;
    o.ordered_ratio = o.capacity / (o.demand_bps / 8);
    o.buffer_seconds = 1.5;
    o.cache_target_reached = false;
    o.profile.range_bytes = 16 * MIB;
    o.range_limit = 16 * MIB;
    o.free_raw_bytes = 64 * MIB;
    o.batch_cap = 32 * MIB;
    o.free_descriptors = 16;
    mp_curl_controller_decide(&c, &o);
    assert(c.experiment && c.state == MP_CURL_BASELINE_BEFORE);
    assert(c.trial_range_bytes >= 1024 * 1024);
}

static void slow_origin_on_near_path(void)
{
    assert(mp_curl_path_rtt_ms(1, 1.5, 226) == 1);
    assert(mp_curl_path_rtt_ms(0, 1.5, 226) == 1.5);
    assert(mp_curl_path_rtt_ms(-1, 0, 226) == 226);
    assert(mp_curl_path_rtt_ms(-1, 0, 600) == 500);

    struct mp_curl_controller c = {0};
    struct mp_curl_startup_input startup = {
        .max_requests = 4,
        .demand_bps = 65000000,
        .rtt_ms = 1,
        .ttfb_ms = 226,
        .receive_window_bytes = 256 * 1024,
        .startup_age_ns = SECOND / 5,
    };
    assert(mp_curl_controller_startup_requests(&c, &startup) == 1);
    startup.rtt_ms = 300;
    startup.ttfb_ms = 300;
    assert(mp_curl_controller_startup_requests(&c, &startup) == 4);

    struct mp_curl_observation o = observation(4);
    o.demand_bps = 65000000;
    o.rtt_ms = 1;
    o.ttfb_ms = 226;
    o.slow_origin = true;
    o.capacity = 4000000;
    o.ordered_ratio = o.capacity * 8 / o.demand_bps;
    o.buffer_seconds = 1;
    o.profile.range_bytes = MIB;
    assert(mp_curl_controller_decide(&c, &o) == 4);
    assert(c.experiment && c.candidate == 2 && c.trial_range_bytes == MIB);
    c = (struct mp_curl_controller){0};
    o.free_raw_bytes = 4 * MIB;
    assert(mp_curl_controller_decide(&c, &o) == 4);
    assert(!c.experiment && c.reason == MP_CURL_REASON_BATCH);
}

static void refill_uses_the_sustained_lane_rate(void)
{
    struct mp_curl_controller c = {0};
    struct mp_curl_observation o = observation(4);
    o.max_requests = 16;
    o.demand_bps = 60000000;
    o.capacity = 10000000; // The phase still includes a fast start.
    o.received_per_second = 4 * 750000;
    o.prefix_incomplete = o.reorder_growing = true;
    o.buffer_seconds = 1;
    for (int n = 0; n < 6; n++) {
        o.now_ns += SECOND / 4;
        o.ordered_bytes += o.capacity / 4;
        mp_curl_controller_tick(&c, &o);
        if (c.target_requests > 4)
            break;
    }
    // ceil(60 * 1.25 / 6), without a trial at each count.
    assert(c.target_requests == 13 && c.action == MP_CURL_RESTORE);
}

// Play on a line for some seconds. Each connection carries at most
// per_lane bytes/s, all together at most `line`.
static int play_on_line(struct mp_curl_controller *c, struct mp_curl_observation *o,
                        double line, double per_lane, int seconds, int *steps)
{
    for (int n = 0; n < 4 * seconds; n++) {
        o->now_ns += SECOND / 4;
        o->received_per_second = o->capacity = fmin(line, per_lane * o->requests);
        o->ordered_bytes += o->capacity / 4;
        o->buffer_seconds += (o->capacity / (o->demand_bps / 8) - 1) / 4;
        o->buffer_seconds = fmin(fmax(o->buffer_seconds, 0), 20);
        mp_curl_controller_tick(c, o);
        if (c->refill_ns == o->now_ns && c->target_requests != o->requests) {
            o->requests = o->profile.requests = o->profile.connections = c->target_requests;
            ++*steps;
        }
    }
    return o->requests;
}

static void a_pause_does_not_hold_back_a_refill(void)
{
    struct mp_curl_controller c = {0};
    struct mp_curl_observation o = observation(2);
    o.max_requests = 16;
    o.demand_bps = 20000000;
    o.buffer_seconds = 9;
    int steps = 0;
    assert(play_on_line(&c, &o, 1e9, 2000000, 8, &steps) == 2);
    mp_curl_controller_decide(&c, &o);
    o.paused = true;
    for (int n = 0; n < 40; n++) {
        o.now_ns += SECOND / 4;
        mp_curl_controller_tick(&c, &o);
    }
    // The evening came meanwhile: a quarter of the rate on each connection.
    o.paused = false;
    o.buffer_seconds = 6;
    play_on_line(&c, &o, 1e9, 500000, 3, &steps);
    assert(steps && o.requests > 2);
}

static void a_jump_after_a_pause_keeps_its_own_count(void)
{
    struct mp_curl_controller c = {0};
    struct mp_curl_observation o = observation(2);
    o.max_requests = 16;
    o.demand_bps = 20000000;
    o.buffer_seconds = 9;
    o.capacity = 6000000;
    assert(mp_curl_controller_decide(&c, &o) == 2);
    o.paused = true;
    o.now_ns += SECOND;
    mp_curl_controller_tick(&c, &o);
    // The viewer jumps, and the start finds that eight are needed.
    o.paused = false;
    o.requests = o.profile.requests = o.profile.connections = 8;
    o.now_ns += 2 * SECOND;
    o.capacity = 3000000;
    assert(mp_curl_controller_decide(&c, &o) >= 8);
}

static void a_floor_from_a_dip_can_fall_with_a_full_cache(void)
{
    struct mp_curl_controller c = {0};
    struct mp_curl_observation o = observation(4);
    o.max_requests = 16;
    o.demand_bps = 20000000;
    o.buffer_seconds = 6;
    int steps = 0;
    play_on_line(&c, &o, 1e9, 200000, 6, &steps);
    int dip = c.refill_floor;
    assert(steps && dip >= 12);
    // The cache filled, and the line is fast again. From now on all
    // connections together bring no more than the film uses.
    o.buffer_seconds = 30;
    o.cache_target_reached = true;
    for (int fast = 0; fast <= 1; fast++) {
        for (int n = 0; n < 4 * 60; n++) {
            o.now_ns += SECOND / 4;
            o.received_per_second = o.demand_bps / 8;
            o.capacity = fast ? 12000000 : 200000 * o.requests;
            o.ordered_bytes += o.demand_bps / 32;
            mp_curl_controller_tick(&c, &o);
            if (n % 16 == 0)
                mp_curl_controller_decide(&c, &o);
        }
        assert(fast ? c.refill_floor <= 5 : c.refill_floor == dip);
    }
}

static void a_fixed_count_can_still_leave_a_slow_shared_connection(void)
{
    for (int forced = 0; forced < 2; forced++) {
        struct mp_curl_controller c = {0};
        struct mp_curl_observation o = observation(4);
        o.max_requests = o.fixed_requests = 4;
        o.profile.http_version = 20;
        o.profile.http_mode = forced;
        o.profile.connections = 1;
        o.capacity = 1 << 20;
        o.demand_bps = 20000000;
        o.buffer_seconds = 1;
        o.prefix_incomplete = true;
        for (int n = 0; n < 6; n++) {
            o.now_ns += SECOND / 4;
            o.ordered_bytes += o.capacity / 4;
            assert(mp_curl_controller_decide(&c, &o) == 4);
            if (c.refill_ns)
                break;
        }
        assert((c.reason == MP_CURL_REASON_PROTOCOL) == !forced);
        assert(!c.experiment);
    }
}

static void a_shared_http2_refill_needs_another_connection(void)
{
    // A whole second of network wait. Adding more requests to the
    // same socket used to restart the measurement at every step.
    for (int slow = 0; slow < 2; slow++) {
        struct mp_curl_controller c = {0};
        struct mp_curl_observation o = observation(4);
        o.max_requests = 16;
        o.profile.http_version = 20;
        o.profile.connections = 1;
        o.capacity = slow ? 2000000 : 24000000;
        o.demand_bps = 96000000;
        o.buffer_seconds = 1;
        o.prefix_incomplete = true;
        for (int n = 0; n < 6; n++) {
            o.now_ns += SECOND / 4;
            o.ordered_bytes += o.capacity / 4;
            mp_curl_controller_tick(&c, &o);
            if (c.refill_ns)
                break;
        }
        assert(c.target_requests <= 4);
        assert((c.reason == MP_CURL_REASON_PROTOCOL) == slow);
        assert(!!c.refill_ns == slow);
        assert(!c.preferred && !c.counts[3].playback_samples);
        if (slow) {
            // The same 16 Mbit/s bottleneck after switching pools.
            // The extra sockets cannot help, so return them.
            c = (struct mp_curl_controller){0};
            o.profile.http_version = 11;
            o.profile.connections = 4;
            int steps = 0;
            assert(play_on_line(&c, &o, 2000000, 2000000, 30, &steps) == 4);
            assert(steps == 2);
        }
    }
}

static void a_broken_refill_does_not_keep_an_unproven_floor(void)
{
    for (int kind = 0; kind < 3; kind++) {
        struct mp_curl_observation o = observation(8);
        struct mp_curl_controller c = {.refill_floor = 6};
        o.max_requests = 16;
        o.buffer_seconds = 1;
        o.capacity = o.received_per_second = 4000000;
        mp_curl_controller_tick(&c, &o);
        assert(c.target_requests == 16 && c.refill_floor == 16);
        o.requests = o.profile.requests = o.profile.connections = 16;
        o.paused = kind == 0;
        o.seeking = kind == 1;
        o.now_ns += 31 * SECOND;
        o.ordered_bytes += MIB;
        mp_curl_controller_tick(&c, &o);
        if (kind == 2) {
            assert(c.target_requests == 8 && c.refill_floor == 6);
        } else {
            o.seeking = o.paused = false;
            o.now_ns += SECOND;
            mp_curl_controller_decide(&c, &o);
            int steps = 0;
            assert(play_on_line(&c, &o, 4000000, 1e9, 12, &steps) == 8);
            assert(c.refill_floor == 6);
        }
    }
}

static void a_single_lane_can_report_a_changed_line(void)
{
    struct mp_curl_observation o = observation(1);
    o.buffer_seconds = 1;
    o.max_requests = 4;
    o.prefix_incomplete = true;
    struct mp_curl_controller c = {0};
    int steps = 0;
    assert(play_on_line(&c, &o, 4000000, 1e9, 20, &steps) == 1);
    assert(c.line_rate == 4000000);
    steps = 0;
    assert(play_on_line(&c, &o, 1e9, 1200000, 8, &steps) > 1);
    assert(!c.line_rate && steps);
}

static void a_small_device_reuses_one_trial_batch(void)
{
    // At equal rates one fewer socket costs less. At 22 MB/s
    // instead of 24, even the socket time for this batch increases.
    for (int slow = 0; slow <= 1; slow++) {
        struct mp_curl_controller c = {0};
        struct mp_curl_observation o = observation(16);
        o.max_requests = 16;
        o.constrained = true;
        o.free_raw_bytes = 4 * MIB - 256 * 1024;
        o.profile.range_bytes = 64 * 1024;
        o.capacity = 24000000;
        o.ordered_ratio = 2.4;
        o.buffer_seconds = 20;
        o.cache_target_reached = o.explore = true;
        mp_curl_controller_decide(&c, &o);
        o.now_ns += 9 * SECOND;
        mp_curl_controller_decide(&c, &o);
        assert(c.experiment && c.candidate == 15);
        assert(c.required_raw_bytes == c.batch_bytes && c.batch_bytes == 2 * MIB);
        complete(&c, &o, 24000000);
        complete(&c, &o, slow ? 22000000 : 24000000);
        assert(complete(&c, &o, 24000000) == (slow ? 16 : 15));
        assert(c.reason == (slow ? MP_CURL_REASON_REJECTED : MP_CURL_REASON_ACCEPTED));
    }
}

static void a_tie_against_one_baseline_goes_to_fewer(void)
{
    // Eight equal ranges take three rounds over three lanes, two over four.
    // A fifth slower than that is a real loss.
    for (int slow = 0; slow <= 1; slow++) {
        struct mp_curl_controller c = {0};
        struct mp_curl_observation o = observation(4);
        o.max_requests = 4;
        o.free_raw_bytes = 4 * MIB;
        o.demand_bps = 1536000;
        o.capacity = 960000;
        o.ordered_ratio = 5;
        o.buffer_seconds = 30;
        o.cache_target_reached = o.explore = true;
        mp_curl_controller_decide(&c, &o);
        o.now_ns += 9 * SECOND;
        mp_curl_controller_decide(&c, &o);
        assert(c.experiment && c.candidate == 3 && c.trial_range_bytes < 512 * 1024);
        complete(&c, &o, 960000);
        complete(&c, &o, slow ? 512000 : 640000);
        assert(complete(&c, &o, 960000) == (slow ? 4 : 3));
        assert(c.reason == (slow ? MP_CURL_REASON_REJECTED : MP_CURL_REASON_ACCEPTED));
    }
}

static void a_secondary_stream_does_not_inherit_the_film_demand(void)
{
    struct mp_curl_startup_input in = {
        .max_requests = 16, .demand_bps = 96000000, .independent = true,
        .rtt_ms = 100, .receive_window_bytes = 128 * 1024, .secondary = true,
    };
    struct mp_curl_controller c = {0};
    assert(mp_curl_controller_startup_requests(&c, &in) ==
           mp_curl_controller_startup_requests(&c, &(struct mp_curl_startup_input){
               .max_requests = 16, .rtt_ms = 100,
           }));
    in.secondary = false;
    assert(mp_curl_controller_startup_requests(&c, &in) == 16);
}

static void a_safe_reserve_allows_a_cheaper_count_before_the_cache_is_full(void)
{
    for (int safe = 0; safe < 2; safe++) {
        struct mp_curl_controller c = {0};
        struct mp_curl_observation o = observation(8);
        o.max_requests = 16;
        o.buffer_seconds = safe ? 12 : 4;
        o.explore = true;
        o.capacity = o.received_per_second = 24000000;
        o.ordered_ratio = 2.4;
        mp_curl_controller_decide(&c, &o);
        assert(c.experiment == safe);
        if (safe)
            assert(c.candidate == 7 && c.reason == MP_CURL_REASON_EXPLORE);
    }
}

static void a_full_line_gets_its_connections_back(void)
{
    for (int from = 2; from <= 4; from += 2) {
        struct mp_curl_observation o = observation(from);
        o.max_requests = 16;
        o.demand_bps = 20000000;
        struct mp_curl_controller c = {0};
        int steps = 0;
        assert(play_on_line(&c, &o, 1250000, 1250000, 30, &steps) == from);
        assert(steps >= 2 && !c.refill_floor);
        // Asking again would bring nothing either.
        steps = 0;
        assert(play_on_line(&c, &o, 1250000, 1250000, 300, &steps) == from && !steps);
        assert(play_on_line(&c, &o, 1400000, 1250000, 60, &steps) == from && !steps);
        // Now each connection is slow and the line is not.
        assert(play_on_line(&c, &o, 1e9, 1250000 / 2. / from, 30, &steps) > from);
    }
}

static void a_line_that_suffers_from_more_connections_is_left_alone(void)
{
    struct mp_curl_observation o = observation(2);
    o.max_requests = 4;
    o.demand_bps = 48000000;
    struct mp_curl_controller c = {0};
    int steps = 0;
    for (int n = 0; n < 120; n++)
        play_on_line(&c, &o, o.requests > 2 ? 257000 : 485000, 1e9, 1, &steps);
    assert(o.requests == 2 && steps == 2);
}

static void a_failed_refill_can_try_fewer_with_an_empty_cache(void)
{
    struct mp_curl_controller c = {0};
    struct mp_curl_observation o = observation(2);
    o.demand_bps = 48000000;
    o.buffer_seconds = 0;
    o.building_reserve = true;
    int steps = 0;
    assert(play_on_line(&c, &o, 485000, 1e9, 1, &steps) == 4);
    for (int n = 0; n < 9 && o.requests > 2; n++)
        play_on_line(&c, &o, 257000, 1e9, 1, &steps);
    assert(o.requests == 2);
    o.now_ns += 2 * SECOND;
    o.ordered_bytes += 970000;
    o.capacity = o.received_per_second = 485000;
    mp_curl_controller_decide(&c, &o);
    assert(c.experiment && c.candidate == 1 && !c.refill_floor);
}

static void an_unproven_ceiling_can_be_the_problem(void)
{
    struct mp_curl_controller c = {0};
    struct mp_curl_observation o = observation(2);
    o.max_requests = 2;
    o.demand_bps = 48000000;
    o.building_reserve = true;
    o.buffer_seconds = 0;
    o.capacity = o.received_per_second = 900000;
    o.ordered_bytes = 2 * MIB;
    mp_curl_controller_decide(&c, &o);
    assert(c.experiment && c.candidate == 1);
}

static void a_downshift_can_continue_after_rejecting_the_larger_counts(void)
{
    struct mp_curl_controller c = {0};
    struct mp_curl_observation o = observation(2);
    o.demand_bps = 48000000;
    o.building_reserve = true;
    o.buffer_seconds = 0;
    o.capacity = o.received_per_second = 485000;
    o.ordered_bytes = 2 * MIB;
    c.counts[2].rejected_ns = c.counts[3].rejected_ns = o.now_ns;
    mp_curl_controller_decide(&c, &o);
    assert(c.experiment && c.candidate == 1);
}

// The server gets slower with every connection. The first interval still
// holds bytes that were ordered before it, so its rate comes out too high.
static void a_clearly_faster_smaller_count_wins_an_uneven_comparison(void)
{
    for (int first = 250; first <= 400; first += 50) {
        struct mp_curl_controller c = {0};
        struct mp_curl_observation o = observation(4);
        o.demand_bps = 48000000;
        o.buffer_seconds = 0;
        o.underrun = true;
        o.capacity = o.received_per_second = 250 * 1024;
        o.profile.range_bytes = 64 * 1024; // as large as those of the trial
        for (int n = 0; n < 8 && !c.experiment; n++) {
            o.now_ns += 2 * SECOND;
            mp_curl_controller_decide(&c, &o);
        }
        assert(c.experiment);
        assert(c.trial_range_bytes == o.profile.range_bytes && c.candidate == 2);
        const int rates[] = {first, 480, 250};
        for (int n = 0; n < 3; n++) {
            complete(&c, &o, rates[n] * 1024);
            o.buffer_seconds = 0;
        }
        assert(!c.experiment && c.target_requests == 2);
    }
}

static void a_refill_that_helps_is_kept(void)
{
    // Sixteen are not enough either, yet they deliver four times as much.
    struct mp_curl_observation o = observation(4);
    o.max_requests = 16;
    o.demand_bps = 60000000;
    struct mp_curl_controller c = {0};
    int steps = 0;
    assert(play_on_line(&c, &o, 1e9, 400000, 60, &steps) == 16);
}

static void a_refill_does_not_need_another_copy_of_the_old_batch(void)
{
    struct mp_curl_observation o = observation(8);
    o.max_requests = 16;
    o.demand_bps = 60000000;
    o.received_per_second = 50000000 / 8;
    o.buffer_seconds = 1;
    o.profile.range_bytes = MIB;
    // Eight half-sized pieces fit, eight old pieces would not.
    o.free_raw_bytes = 4 * MIB;
    struct mp_curl_controller c = {0};
    mp_curl_controller_tick(&c, &o);
    assert(c.target_requests == 16 && c.refill_floor == 16);
}

static void a_restored_count_can_refill_before_the_next_trial(void)
{
    struct mp_curl_observation o = observation(8);
    o.max_requests = 16;
    o.demand_bps = 60000000;
    o.received_per_second = 35000000 / 8;
    o.buffer_seconds = 1;
    o.prefix_incomplete = o.reorder_growing = true;
    struct mp_curl_controller c = {.state = MP_CURL_RETIRING, .target_requests = 8};
    // An unfinished change of generation still owns its requests.
    o.resources_valid = false;
    mp_curl_controller_tick(&c, &o);
    assert(c.target_requests == 8);
    o.resources_valid = true;
    o.now_ns += SECOND / 4;
    mp_curl_controller_tick(&c, &o);
    assert(c.target_requests == 16 && c.state == MP_CURL_OBSERVE);
    assert(c.refill_ns == o.now_ns && !c.experiment);
}

static void a_short_reserve_needs_at_least_one_full_step(void)
{
    struct mp_curl_observation o = observation(8);
    o.max_requests = 16;
    o.demand_bps = 60000000;
    o.received_per_second = 50000000 / 8;
    o.buffer_seconds = 1;
    struct mp_curl_controller c = {0};
    // One second at 50 Mbit/s would predict only twelve lanes.
    mp_curl_controller_tick(&c, &o);
    assert(c.target_requests == 16 && c.refill_floor == 16);
}

static void a_cache_stop_hides_the_deficit_in_the_buffer_slope(void)
{
    // Eight sockets at 6 Mbit/s on a 60 Mbit/s film. The cache is
    // growing only because the picture is stopped. Later pieces have
    // overtaken the front, but even all arrivals are short of demand.
    struct mp_curl_controller c = {0};
    struct mp_curl_observation o = observation(8);
    o.max_requests = 16;
    o.demand_bps = 60e6;
    o.capacity = 5e6;
    o.buffer_seconds = .25;
    o.waiting_for_cache = o.prefix_incomplete = o.reorder_growing = true;
    mp_curl_controller_tick(&c, &o);
    o.now_ns += SECOND;
    o.ordered_bytes += 5000000;
    o.buffer_seconds += 5.0 / 7.5;
    o.received_per_second = 8 * 750000;
    mp_curl_controller_tick(&c, &o);
    assert(c.buffer_slope > 0);
    assert(c.target_requests == 16 && c.action == MP_CURL_RESTORE && !c.experiment);
}

static void a_thin_cache_needs_more_than_playback_rate(void)
{
    enum { THIN, WAITING, NO_GAIN, FAST, ENOUGH };
    for (int kind = THIN; kind <= ENOUGH; kind++) {
        struct mp_curl_controller c = {0};
        struct mp_curl_observation o = observation(8);
        o.max_requests = 16;
        o.demand_bps = 96000000;
        o.buffer_seconds = kind == WAITING || kind == ENOUGH ? 3 : 1;
        o.waiting_for_cache = kind == WAITING;
        o.reorder_growing = o.prefix_incomplete = true;
        int steps = 0;
        double line = kind == NO_GAIN ? 13200000 : 1e9;
        double lane = kind == FAST ? 2000000 : 1650000;
        int count = play_on_line(&c, &o, line, lane, 16, &steps);
        if (kind == FAST || kind == ENOUGH) {
            assert(count == 8 && !steps);
        } else if (kind == NO_GAIN) {
            assert(count == 8 && steps == 2 && c.line_rate > 0);
        } else {
            assert(count == 16 && steps == 1);
        }
    }
}

static void a_rising_reserve_is_not_yet_full(void)
{
    struct mp_curl_observation o = observation(16);
    o.max_requests = 16;
    o.demand_bps = 60000000;
    o.received_per_second = 20000000;
    struct mp_curl_controller c = {.refill_floor = 16};
    for (int n = 0; n < 7; n++) {
        o.buffer_seconds = 3 + n * .5;
        o.ordered_bytes += o.received_per_second;
        o.now_ns += SECOND;
        mp_curl_controller_tick(&c, &o);
        assert(mp_curl_controller_best(&c, 16) == 16);
    }
    o.buffer_seconds = 8;
    o.now_ns += SECOND;
    mp_curl_controller_tick(&c, &o);
    assert(mp_curl_controller_best(&c, 16) < 16);
}

static void recovery_cannot_restore_a_smaller_burst_count(void)
{
    // Eight delivered 57 Mbit/s earlier. At 13 only eleven lanes
    // are busy, so there is no fresh rate for all thirteen.
    struct mp_curl_observation o = observation(13);
    o.max_requests = 16;
    o.capacity = 47000000 / 8;
    o.demand_bps = 60000000;
    o.buffer_seconds = .6;
    struct mp_curl_controller c = {.refill_ns = o.now_ns - SECOND / 2};
    c.counts[7] = (struct mp_curl_count_evidence){
        .samples = 1, .playback_samples = 1, .capacity = 57000000 / 8, .profile = o.profile,
    };
    assert(mp_curl_controller_decide(&c, &o) == 13);
    assert(!c.experiment);
}

static void independent_lanes_need_a_reserve_before_a_trial(void)
{
    struct mp_curl_controller c = {0};
    struct mp_curl_observation o = observation(8);
    o.max_requests = 16;
    o.demand_bps = 60000000;
    o.buffer_seconds = 2.12;
    o.received_per_second = 10000000;
    o.capacity = 15000000;
    o.ordered_ratio = 2;
    o.hol_ratio = .4;
    o.reorder_growing = true;
    mp_curl_controller_decide(&c, &o);
    assert(!c.experiment && c.target_requests == 8);
}

static void early_burst_cannot_undo_a_measured_refill(void)
{
    struct mp_curl_controller c = {0};
    struct mp_curl_observation o = observation(8);
    o.max_requests = 16;
    o.demand_bps = 60000000;
    o.buffer_seconds = 1;
    o.received_per_second = 4750000;
    o.prefix_incomplete = o.reorder_growing = true;
    c.counts[7] = (struct mp_curl_count_evidence){
        .samples = 1, .playback_samples = 1, .capacity = 12500000, .profile = o.profile,
    };
    assert(mp_curl_controller_decide(&c, &o) == 16);
    // The first phase on sixteen reports less than the earlier burst
    // on eight. The reader still has only a second of film.
    o.requests = o.profile.requests = o.profile.connections = 16;
    o.now_ns += 3 * SECOND;
    o.capacity = o.received_per_second = 8000000;
    o.ordered_bytes += 24 * MIB;
    assert(mp_curl_controller_decide(&c, &o) == 16);
    assert(!c.experiment);
    assert(mp_curl_controller_best(&c, 16) == 16);
    // A real refusal can still lower the limit immediately.
    assert(mp_curl_controller_best(&c, 6) <= 6);
    o.buffer_seconds = 12;
    o.cache_target_reached = true;
    for (int second = 0; second < 10; second++) {
        o.now_ns += SECOND;
        o.received_per_second = second % 2 ? 32000000 : 8000000;
        o.ordered_bytes += o.received_per_second;
        mp_curl_controller_tick(&c, &o);
    }
    // A high mean conceals the slow seconds. A genuine improvement
    // must still let the smaller count serve this film again.
    assert(mp_curl_controller_best(&c, 16) == 16);
    for (int second = 0; second < 10; second++) {
        o.now_ns += SECOND;
        o.received_per_second = 32000000;
        o.ordered_bytes += o.received_per_second;
        mp_curl_controller_tick(&c, &o);
    }
    assert(mp_curl_controller_best(&c, 16) == 8);
}

static void widen_when_even_all_arrivals_cannot_feed_playback(void)
{
    // On a lossy line later ranges routinely overtake the head. A gap
    // alone is not a reason to widen. Even counting all eight sockets,
    // 38 Mbit/s cannot serve a 96 Mbit/s film.
    for (int slow = 0; slow <= 1; slow++) {
        struct mp_curl_controller c = {0};
        struct mp_curl_observation o = observation(8);
        o.max_requests = 16;
        o.demand_bps = 96000000;
        o.capacity = 4000000;
        o.received_per_second = slow ? 4750000 : 16000000;
        o.prefix_incomplete = o.reorder_growing = true;
        o.buffer_seconds = 1;
        for (int n = 0; n < 6; n++) {
            o.now_ns += SECOND / 4;
            o.ordered_bytes += o.capacity / 4;
            mp_curl_controller_tick(&c, &o);
            if (c.target_requests > 8)
                break;
        }
        if (slow) {
            assert(c.target_requests == 16);
            assert(c.action == MP_CURL_RESTORE && !c.experiment);
        } else {
            assert(c.target_requests <= 8);
        }
    }
}

static void refill_does_not_wait_for_another_batch(void)
{
    enum { DRAIN, REFUSED, FIXED, FULL, FOREIGN, BLOCKED, SLOW_CPU, GAP, PRELOAD, NO_SPACE };
    for (int kind = DRAIN; kind <= NO_SPACE; kind++) {
        struct mp_curl_controller c = {0};
        struct mp_curl_observation o = observation(2);
        o.max_requests = kind == REFUSED ? 2 : 8;
        o.fixed_requests = kind == FIXED ? 2 : 0;
        o.cache_target_reached = kind == FULL;
        o.foreign = kind == FOREIGN;
        o.blocked = kind == BLOCKED;
        o.worker_cpu_available = kind == SLOW_CPU;
        o.worker_cpu = .95;
        o.reorder_growing = kind == GAP;
        o.free_raw_bytes = kind == NO_SPACE ? 0 : 64 * MIB;
        o.prefix_incomplete = true;
        o.demand_bps = 96000000;
        o.capacity = kind == PRELOAD ? 12100000 : 6000000;
        o.ordered_ratio = 8 * o.capacity / o.demand_bps;
        o.buffer_seconds = kind == PRELOAD ? 1 : 6;
        for (int n = 0; n < 7; n++) {
            o.now_ns += SECOND / 4;
            o.buffer_seconds += (o.ordered_ratio - 1) / 4;
            o.ordered_bytes += o.capacity / 4;
            mp_curl_controller_tick(&c, &o);
            if (c.target_requests > 2)
                break;
        }
        if (kind == DRAIN || kind == PRELOAD) {
            assert(c.target_requests >= 4 && c.target_requests <= 8);
            assert(c.action == MP_CURL_RESTORE && !c.experiment);
            int selected = c.target_requests;
            o.requests = selected;
            o.now_ns += SECOND / 4;
            mp_curl_controller_tick(&c, &o);
            assert(c.target_requests == selected);
        } else {
            assert(c.target_requests <= 2);
        }
    }
}


int main(void)
{
    refill_does_not_wait_for_another_batch();
    widen_when_even_all_arrivals_cannot_feed_playback();
    a_fixed_count_can_still_leave_a_slow_shared_connection();
    a_shared_http2_refill_needs_another_connection();
    refill_uses_the_sustained_lane_rate();
    early_burst_cannot_undo_a_measured_refill();
    independent_lanes_need_a_reserve_before_a_trial();
    a_downshift_can_continue_after_rejecting_the_larger_counts();
    an_unproven_ceiling_can_be_the_problem();
    a_failed_refill_can_try_fewer_with_an_empty_cache();
    a_broken_refill_does_not_keep_an_unproven_floor();
    a_single_lane_can_report_a_changed_line();
    a_small_device_reuses_one_trial_batch();
    a_tie_against_one_baseline_goes_to_fewer();
    a_pause_does_not_hold_back_a_refill();
    a_jump_after_a_pause_keeps_its_own_count();
    a_floor_from_a_dip_can_fall_with_a_full_cache();
    a_secondary_stream_does_not_inherit_the_film_demand();
    a_safe_reserve_allows_a_cheaper_count_before_the_cache_is_full();
    a_full_line_gets_its_connections_back();
    a_line_that_suffers_from_more_connections_is_left_alone();
    a_clearly_faster_smaller_count_wins_an_uneven_comparison();
    a_refill_that_helps_is_kept();
    a_refill_does_not_need_another_copy_of_the_old_batch();
    a_restored_count_can_refill_before_the_next_trial();
    a_short_reserve_needs_at_least_one_full_step();
    a_thin_cache_needs_more_than_playback_rate();
    a_rising_reserve_is_not_yet_full();
    recovery_cannot_restore_a_smaller_burst_count();
    interrupted_trial_must_serve_the_reader();
    seek_leaves_the_old_trial_behind();
    jump_keeps_the_open_lanes();
    playback_needs_time_for_all_three_batches();
    seeks_bound_speculative_bytes();
    a_refill_divides_the_same_bytes_across_more_lanes();
    a_cache_stop_hides_the_deficit_in_the_buffer_slope();
    widen_only_for_independent_sockets_on_a_distant_path();
    a_faster_idle_connection_alone_does_not_justify_a_race();
    a_full_line_is_not_silence();
    a_race_goes_to_a_connection_that_has_shown_more();
    a_lost_packet_makes_the_next_pieces_smaller();
    a_piece_fits_the_window_of_its_connection();
    refill_counts_the_space_already_promised_to_ranges();
    the_count_covers_the_densest_scenes();
    sixteen_cold_sockets_can_cover_a_distant_remux();
    distant_playback_needs_more_than_the_opening_batch();
    second_tries_do_not_hide_a_slow_line();
    a_raised_count_leaves_room_behind_a_gap();
    restart_covers_decoder_and_cache();
    only_recent_delivery_earns_a_larger_piece();
    seek_starts_all_lanes_at_the_probe();
    a_distant_gap_gets_a_bounded_restart_reserve();
    an_empty_cache_keeps_the_serving_connections();
    startup_uses_the_recurring_wait_and_window();
    startup_prefers_a_healthy_single_request();
    overlap_short_requests_after_a_fast_multiplexed_prefix();
    saved_winner_is_only_a_first_guess();
    acceptance_and_noise();
    trial_size_lasts_only_if_the_candidate_wins();
    constraints_and_invalidations();
    fixed_and_stall();
    recovery_waits_for_playback();
    playback_cost();
    hysteresis();
    disturbed_exploration_runs_again();
    ample_buffer_may_shrink_during_a_trial();
    startup_physics_and_doubling();
    trial_range_amortizes_high_rtt_demand();
    slow_origin_on_near_path();
    const double lan[4] = { 30000000, 15000000, 12000000, 9000000 };
    const double capped[4] = { 8000000, 20000000, 20500000, 16000000 };
    const double remote[4] = { 8000000, 16000000, 24000000, 30000000 };
    simulated_link(lan, 80000000, 1);
    simulated_link(capped, 80000000, 2);
    // Three lanes deliver 192 Mbit/s. A fourth buys only peak speed at
    // 160 Mbit/s, but is needed for a 208 Mbit/s film on the same server.
    simulated_link(remote, 160000000, 3);
    simulated_link(remote, 208000000, 4);
    puts("curl controller policy and A/B/A simulator passed");
    return 0;
}
