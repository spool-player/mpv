#include <float.h>
#include <math.h>
#include <string.h>

#include "curl_controller.h"

#define SECOND INT64_C(1000000000)
#define MIB UINT64_C(1048576)

static const double demand_headroom = 1.75;
static const double recovery_urgency = 0.7;
// Above this much buffered playback no consumer is waiting.
static const double ample_buffer_seconds = 8;

static int bounded_count(int count, int maximum)
{
    maximum = maximum < 1 ? 1 : maximum > MP_CURL_MAX_LANES ? MP_CURL_MAX_LANES : maximum;
    return count < 1 ? 1 : count > maximum ? maximum : count;
}

static double clamp(double value, double minimum, double maximum)
{
    return fmax(minimum, fmin(value, maximum));
}

static bool same_shape(const struct mp_curl_profile *a, const struct mp_curl_profile *b)
{
    return a->http_version == b->http_version && a->http_mode == b->http_mode
        && (a->http_version == 11 || a->connections == b->connections
            || (a->http_version == 20 && a->connections == a->requests && b->connections == b->requests))
        && a->range_bytes == b->range_bytes && a->udp_receive_bytes == b->udp_receive_bytes;
}

static bool compatible_evidence(const struct mp_curl_count_evidence *e, const struct mp_curl_profile *p)
{
    // Only explicit Qt probe priors have unknown protocol/range. They may
    // bootstrap an untouched TCP baseline, never stand in for a known native
    // profile or a QUIC measurement.
    if (e->source == 1 && !e->profile.http_version && !e->profile.range_bytes)
        return !p->udp_receive_bytes && p->http_version != 30;
    return same_shape(&e->profile, p);
}

static double confidence(const struct mp_curl_count_evidence *e, int64_t now)
{
    if (!e->samples || !isfinite(e->capacity) || e->capacity <= 0)
        return 0;
    double age = now > e->sampled_ns ? (now - e->sampled_ns) / (double)SECOND : 0;
    if (age > 30.0 * 24 * 60 * 60)
        return 0;
    return fmin(e->samples, 64) * exp2(-age / 600) * (e->playback_samples ? 4 : 1);
}

static int best_observed(const struct mp_curl_controller *c, int maximum)
{
    maximum = bounded_count(maximum, MP_CURL_MAX_LANES);
    if (c->preferred > 0 && c->preferred <= maximum) {
        const struct mp_curl_count_evidence *e = &c->counts[c->preferred - 1];
        if (confidence(e, c->last_now_ns) >= .125 && compatible_evidence(e, &c->active_profile))
            return c->preferred;
    }
    double best = 0;
    bool actual = false;
    for (int n = 0; n < maximum; n++) {
        const struct mp_curl_count_evidence *e = &c->counts[n];
        if (confidence(e, c->last_now_ns) < .125 || !compatible_evidence(e, &c->active_profile))
            continue;
        if (e->playback_samples && !actual) {
            actual = true;
            best = 0;
        }
        if (!actual || e->playback_samples)
            best = fmax(best, e->capacity);
    }
    for (int n = 0; n < maximum; n++) {
        const struct mp_curl_count_evidence *e = &c->counts[n];
        if (confidence(e, c->last_now_ns) >= .125 && compatible_evidence(e, &c->active_profile)
            && (!actual || e->playback_samples) && e->capacity >= best * .9)
            return n + 1;
    }
    return 1;
}

int mp_curl_controller_best(const struct mp_curl_controller *c, int maximum)
{
    int best = best_observed(c, maximum);
    return bounded_count(best < c->refill_floor ? c->refill_floor : best, maximum);
}

double mp_curl_path_rtt_ms(double tcp_rtt_ms, double connect_rtt_ms, double ttfb_ms)
{
    if (isfinite(tcp_rtt_ms) && tcp_rtt_ms > 0)
        return tcp_rtt_ms;
    if (isfinite(connect_rtt_ms) && connect_rtt_ms > 0)
        return connect_rtt_ms;
    return isfinite(ttfb_ms) && ttfb_ms > 0 ? fmin(ttfb_ms, 500) : 0;
}

// The rate of a film is its mean. Scenes of a film from a disc go up to what
// the disc allows, and a distant connection cannot be had within a scene.
static double densest_bps(double demand_bps)
{
    return fmax(demand_bps, fmin(2.5 * demand_bps, 150e6));
}

int mp_curl_playback_limit(int maximum, int serving, double demand_bps, double rtt_ms,
                           bool independent)
{
    // Sixteen sockets starting at IW10 can cover about 4 MiB after
    // four doublings. Beyond that, add at most four per observation.
    // A change of rate never invalidates the count still in service.
    int limit = serving < 16 ? 16 : serving;
    if (serving >= 16 && independent && rtt_ms >= 250 &&
        densest_bps(demand_bps) / 8 * rtt_ms / 1000 >= 4 * MIB)
        limit += 4;
    return bounded_count(limit, maximum);
}

uint64_t mp_curl_range_share(uint64_t size, int before, int after)
{
    // Range sizes are bounded by the stream allocation, counts by MP_CURL_MAX_LANES.
    uint64_t unit = 64 * 1024;
    uint64_t batch = size * before;
    return (batch + unit * after - 1) / (unit * after) * unit;
}

uint64_t mp_curl_range_for_count(uint64_t size, int before, int lanes,
                                 uint64_t room, uint64_t maximum)
{
    // While the first count is still being found no batch has covered
    // anything, and a near path would keep the small ranges for good.
    if (before && before != lanes)
        size = mp_curl_range_share(size, before, lanes);
    // Whatever count the size grew at, a piece for each request may fill
    // half the room. The other half takes what arrives behind a gap.
    uint64_t limit = room / (2 * lanes);
    if (limit < 64 * 1024)
        limit = 64 * 1024;
    if (limit > maximum)
        limit = maximum;
    return size < limit ? size : limit;
}

// An open but idle connection can save a handshake without retaining
// its sending window. Only recent body data earns more than IW10.
static bool cold(const struct mp_curl_flight *f, int64_t now, int64_t rtt)
{
    return !f->last_ns || (now - f->last_ns > SECOND / 5 && now - f->last_ns > 2 * rtt);
}

// What the round under way says about the next ones.
static uint64_t current_round(const struct mp_curl_flight *f, int64_t rtt)
{
    return f->lost_ns && f->start_ns < f->lost_ns + rtt ? f->current * 7 / 10 : f->current;
}

void mp_curl_flight_lost(struct mp_curl_flight *f, int64_t now, int64_t rtt)
{
    if (!f->last_ns || (f->lost_ns && now - f->lost_ns < rtt))
        return;
    f->lost_ns = now;
    for (int n = 0; n < 10; n++)
        f->rounds[n] = f->rounds[n] * 7 / 10;
}

void mp_curl_flight_add(struct mp_curl_flight *f, int64_t now, int64_t rtt, uint64_t bytes)
{
    if (cold(f, now, rtt)) {
        *f = (struct mp_curl_flight){.start_ns = now};
    } else if (now - f->start_ns >= rtt) {
        bool next = now - f->start_ns < 2 * rtt;
        f->rounds[f->round++ % 10] = current_round(f, rtt);
        f->older = next ? f->previous : 0;
        f->previous = next ? f->current : 0;
        f->current = 0;
        f->start_ns = now;
    }
    f->current += bytes;
    f->last_ns = now;
}

static uint64_t after_idle(const struct mp_curl_flight *f, uint64_t bytes, int64_t now, int64_t rtt)
{
    // The sender's congestion window is unknown. Estimate a halving
    // for each idle retransmission timeout, down to the initial flight.
    int64_t timeout = rtt > SECOND / 10 ? 2 * rtt : SECOND / 5;
    int64_t periods = (now - f->last_ns) / timeout;
    while (periods-- > 0 && bytes > 14600)
        bytes /= 2;
    return bytes > 14600 ? bytes : 14600;
}

uint64_t mp_curl_flight_bytes(const struct mp_curl_flight *f, int64_t now, int64_t rtt)
{
    if (!f || !f->last_ns)
        return 14600;
    return after_idle(f, f->current > f->previous ? f->current : f->previous, now, rtt);
}

uint64_t mp_curl_flight_best(const struct mp_curl_flight *f, int64_t now, int64_t rtt)
{
    if (!f || !f->last_ns)
        return 14600;
    uint64_t bytes = current_round(f, rtt);
    for (int n = 0; n < 10; n++)
        bytes = f->rounds[n] > bytes ? f->rounds[n] : bytes;
    return after_idle(f, bytes, now, rtt);
}

int mp_curl_restart_guard_ms(int64_t rtt_us, int64_t before, int64_t after)
{
    // An increasing out-of-order counter is a signal of a hole, not
    // a count of lost packets. Cover a round trip and a retransmission.
    if (rtt_us < 50000 || after <= 0 || after <= before)
        return 0;
    return rtt_us >= 150000 ? 300 : (int)(rtt_us / 500);
}

uint64_t mp_curl_restart_bytes(double rate, double wait, double fps,
                               uint64_t decoder, uint64_t room)
{
    if (!(rate > 0))
        return 0;
    // Only complete packets count towards the cache wait. Estimate
    // preroll from the last restart on this file, initially 250 ms.
    wait = fmax(0, wait);
    double pictures = decoder ? decoder : rate / 4;
    double need = pictures + rate * wait;
    if (fps > 0 && isfinite(fps)) {
        // The decoder and its queues still need a prefix when the
        // player starts immediately. This plans work, never a pause.
        need = fmax(16 * rate / fps, pictures + ceil(wait * fps) * rate / fps);
    }
    return (uint64_t)fmin(room, ceil(need / 65536) * 65536);
}

// Round trips until the rest of a reply has arrived. A sender doubles its
// flight in each of them until it loses a packet. Then it stays small for
// longer than a piece takes.
static double rounds_left(const struct mp_curl_flight *flight, int64_t now, int64_t rtt,
                          uint64_t remaining)
{
    double flights = (double)remaining / mp_curl_flight_bytes(flight, now, rtt);
    bool grows = !flight || !flight->older ||
        (flight->previous > flight->older * 5 / 4 && now - flight->last_ns < rtt * 3 / 2);
    return grows ? log2(1 + flights) : flights;
}

bool mp_curl_reply_silent(int64_t quiet, int64_t rtt, int64_t first_byte)
{
    // A slow server answers late as well. Do not wait for ever on that account.
    int64_t trip = first_byte > 2 * rtt ? 2 * rtt : first_byte > rtt ? first_byte : rtt;
    return quiet >= trip * 3 / 2;
}

// A just-started request can look slower than any idle connection.
// Wait for an actual gap in delivery that the reserve cannot cover.
bool mp_curl_near_race(double quiet, double wait, double buffer)
{
    return quiet >= wait && quiet >= buffer;
}

// Whether a part still missing comes earlier over an idle connection. That
// one has to answer a request first, and may be the narrower of the two.
bool mp_curl_second_way(const struct mp_curl_flight *flight, int64_t now, int64_t rtt,
                        uint64_t remaining, const struct mp_curl_flight *idle)
{
    return idle && rounds_left(flight, now, rtt, remaining) >
        1.5 + rounds_left(idle, now, rtt, remaining);
}

// Another connection has brought the piece. A new one in place of this one
// needs three round trips before its first byte, and then starts small.
bool mp_curl_drain_loser(const struct mp_curl_flight *flight, int64_t now, int64_t rtt,
                         uint64_t remaining)
{
    return flight && flight->last_ns && rtt > 0 && rounds_left(flight, now, rtt, remaining) <= 5;
}

// As much as a connection brings before the film is there, in so many round
// trips. One that still grows brings seven flights in three of them, one that
// has stopped needs all four. A new one always gets a little.
uint64_t mp_curl_window_piece(uint64_t limit, uint64_t flight, double rounds)
{
    uint64_t bytes = fmin(fmax(rounds, 2), 4) * flight;
    bytes = (bytes + 65535) / 65536 * 65536;
    if (bytes < 256 << 10)
        bytes = 256 << 10;
    uint64_t most = flight > limit / 2 ? 2 * limit : limit;
    return bytes < most ? bytes : most;
}

double mp_curl_refill_rate(double rate, int64_t forward, int64_t limit, uint64_t room, bool full)
{
    // A queue behind a missing piece still needs bulk recovery. Only
    // playable bytes count towards the existing low watermark.
    if (!(rate > 0) || limit <= 0 || forward < .70 * limit)
        return 0;
    // Leave 10% free after the current ranges arrive. Correct over two
    // seconds, using the same space still available to the scheduler.
    double spare = room - .10 * limit;
    if (!full && spare > 0)
        return 0;
    return clamp(rate + spare / 2, rate * .5, rate * 1.5);
}

// While the reserve is full, one round of requests should replace roughly
// what the viewer consumes in one round trip. Bound HTTP overhead too.
uint64_t mp_curl_refill_piece(double rate, double rtt, int lanes, uint64_t limit)
{
    if (!(rate > 0 && rtt > 0) || lanes < 1)
        return 0;
    double piece = fmax(65536, ceil(rate * rtt / lanes));
    return piece < limit ? (uint64_t)piece : limit;
}

bool mp_curl_drain_tail(const struct mp_curl_flight *flight, int64_t now, int64_t rtt,
                        uint64_t remaining, int64_t asked_ns)
{
    // An idle sender may already be back in slow start. Save a busy
    // connection if its old answer can finish in four of its flights.
    // A new one needs as many round trips for its first, smallest one.
    // One that has rested owes nothing before the answer to its last request.
    // That may take a slow server one round trip, and a new connection three.
    return flight && rtt > 0 && flight->last_ns &&
           (!cold(flight, now, rtt) || now - asked_ns <= 3 * rtt) &&
           remaining <= mp_curl_flight_best(flight, now, rtt) * 4;
}

uint64_t mp_curl_restart_piece(uint64_t limit, uint64_t left, uint64_t flight, uint64_t sum, int lanes)
{
    // A single busy socket must leave a small piece of this picture
    // for every other available lane before any of them look ahead.
    if (lanes > 1) {
        uint64_t rest = (uint64_t)(lanes - 1) * 65536;
        uint64_t share = left > rest ? left - rest : 65536;
        if (share < limit)
            limit = share;
    }
    // Over the same number of slow-start rounds the growth factor
    // cancels. Share the entire remaining prefix in proportion to the
    // last flights. On a cold start this gives equal pieces.
    double bytes = sum ? (double)left * flight / sum : left;
    return (uint64_t)fmin(limit, ceil(bytes / 65536) * 65536);
}

uint64_t mp_curl_seek_batch(uint64_t size, uint64_t scheduled, int lanes, uint64_t target)
{
    if (lanes < 2 || scheduled >= target || target - scheduled < 64 * 1024 ||
        target / lanes < 64 * 1024)
        return 0;
    // The probe occupies one lane. Give the others a short first range
    // each before returning to the normal size behind that prefix.
    uint64_t front = target / (lanes - 1);
    if (front > MIB)
        front = MIB;
    if (front < size && scheduled < front * (lanes - 1))
        size = front;
    return size < target - scheduled ? size : target - scheduled;
}

uint64_t mp_curl_seek_range(uint64_t size, uint64_t outstanding, double rate, double rtt_ms)
{
    if (!outstanding)
        return size;
    if (!(rate > 0) || !(rtt_ms > 0))
        return 0;
    double room = rate * rtt_ms / 1000 - outstanding;
    // Do not turn every body callback into another tiny GET.
    if (room < 64 * 1024)
        return 0;
    return room < size ? (uint64_t)room : size;
}

int mp_curl_connection_count(int maximum, double demand_bps, double rtt_ms,
                             double response_ms, uint64_t window, double bytes_per_second)
{
    if (!(demand_bps > 0) || !(rtt_ms > 0))
        return 1;
    // A warm response already includes the round trip. A sustained sample
    // includes congestion and loss that an advertised window cannot reveal.
    double wait = fmax(rtt_ms, response_ms) / 1000;
    double rate = window ? window / wait : INFINITY;
    if (bytes_per_second > 0)
        rate = fmin(rate, bytes_per_second);
    if (!(rate > 0))
        return 1;
    double sockets = ceil(demand_headroom * demand_bps / 8 / rate);
    return bounded_count((int)clamp(sockets, 1, MP_CURL_MAX_LANES), maximum);
}

int mp_curl_controller_startup_requests(const struct mp_curl_controller *c,
                                        const struct mp_curl_startup_input *in)
{
    int maximum = bounded_count(in ? in->max_requests : 1, MP_CURL_MAX_LANES);
    if (!in)
        return c ? mp_curl_controller_best(c, maximum) : 1;
    if (in->fixed_requests > 0)
        return bounded_count(in->fixed_requests, maximum);

    // A long, high-rate path can exhaust sixteen windows before the
    // first picture. Cover one RTT with 50% reserve in groups of four.
    double flight = densest_bps(in->demand_bps) / 8 * in->rtt_ms / 1000;
    int opening = 16;
    if (in->independent && !in->secondary && in->rtt_ms >= 250 && flight >= 4 * MIB)
        opening = (int)clamp(4 * ceil(1.5 * flight / (4 * 14600 * 32)), 16, MP_CURL_MAX_LANES);
    maximum = bounded_count(in->previous_requests > opening ? in->previous_requests : opening, maximum);
    if (c && c->line_rate > 0 && in->now_ns - c->refill_ns < 600 * SECOND)
        maximum = bounded_count(c->line_requests, maximum);
    double demand_bps = !in->secondary && isfinite(in->demand_bps) && in->demand_bps > 0
        ? in->demand_bps : 0;
    double rtt_ms = mp_curl_path_rtt_ms(in->rtt_ms, 0, in->ttfb_ms);
    double pace_ms = fmax(50.0, rtt_ms);

    // Give a proven healthy single request time to open the file when it
    // already clears demand headroom. A stalled prefix still needs the ramp.
    if (c && !c->refill_floor && demand_bps > 0) {
        const struct mp_curl_count_evidence *single = &c->counts[0];
        int64_t sample_now = in->now_ns > 0 ? in->now_ns : c->last_now_ns;
        double grace_ns = clamp(fmax(4 * pace_ms, in->ttfb_ms + 2 * pace_ms),
                                250, 1000) * (SECOND / 1000);
        if (c->preferred > 0 && c->preferred <= maximum && in->prefix_wait_ns < grace_ns &&
            demand_bps >= c->preferred_demand * .67 && demand_bps <= c->preferred_demand * 1.5)
        {
            const struct mp_curl_count_evidence *winner = &c->counts[c->preferred - 1];
            if (confidence(winner, sample_now) >= .125 && compatible_evidence(winner, &c->active_profile))
                return c->preferred;
        }
        if (!in->independent && in->prefix_wait_ns < grace_ns
            && confidence(single, sample_now) >= .125
            && compatible_evidence(single, &c->active_profile)
            && single->capacity >= demand_headroom * demand_bps / 8.0)
            return 1;
    }

    int best = c ? mp_curl_controller_best(c, maximum) : 1;
    int physics = 1;
    if (rtt_ms >= 35 && demand_bps > 0) {
        double rtt_s = rtt_ms / 1000.0;
        int window_lanes = mp_curl_connection_count(maximum, demand_bps, rtt_ms,
                                                    in->response_ms, in->receive_window_bytes, 0);

        // Estimate the sockets needed for the first half second of media
        // while a fresh connection is still growing from an assumed IW10.
        int warmup_lanes = 1;
        if (rtt_ms >= 50) {
            double startup_bytes = clamp(.5 * demand_bps / 8.0, 256.0 * 1024.0, 6.0 * MIB);
            int target_rtts = (int)clamp(floor(0.6 / rtt_s), 2.0, 5.0);
            double iw_budget = 14600.0 * (double)((1 << target_rtts) - 1);
            if (iw_budget > 0)
                warmup_lanes = (int)ceil(startup_bytes / iw_budget);
            if (warmup_lanes > 8)
                warmup_lanes = 8;
        }
        // A socket can advertise megabytes before the sender has worked
        // up to them. Start enough independent sockets to carry a round
        // trip of the film after five doublings of IW10. More would cost
        // another handshake for little gain on the opening prefix.
        if (in->independent && in->rtt_ms >= 100) {
            double lanes = ceil(demand_bps / 8 * rtt_s / (14600 * 32));
            // A TV can spend its entire opening batch in one RTT.
            if (in->rtt_ms >= 250 && demand_bps / 8 * rtt_s >= 2 * MIB)
                lanes = opening;
            if (lanes > warmup_lanes)
                warmup_lanes = (int)fmin(maximum, lanes);
        }
        physics = window_lanes > warmup_lanes ? window_lanes : warmup_lanes;
    }

    // Progressive time-based ladder handles unknown-bitrate streams and
    // conservative ramp on shorter paths.
    int64_t age = in->startup_age_ns > 0 ? in->startup_age_ns : 0;
    double step_ms = rtt_ms < 35 && in->ttfb_ms >= 100 ? in->ttfb_ms : pace_ms;
    int64_t one_rtt_ns = (int64_t)(clamp(step_ms, 50, 1000) * 1000000.0);
    int ladder = 1;
    if (rtt_ms >= 50) {
        ladder = age >= 2 * one_rtt_ns ? 6 : age >= one_rtt_ns ? 4 : 2;
    } else {
        ladder = age >= 2 * one_rtt_ns ? 4 : age >= one_rtt_ns ? 2 : 1;
    }

    // An empty cache needs both the next pictures and a reserve.
    // Start independent lanes up to the old eight-request ceiling.
    // Keep a larger working set across seeks. A measured winner above
    // can do better with fewer, and the server limit always applies.
    int desired = best;
    if (in->independent && demand_bps > 0 && desired < 8)
        desired = 8;
    if (desired < in->previous_requests)
        desired = in->previous_requests;
    // A fast multiplexed prefix has already paid for the connection. Cover
    // the rest of the half-second startup target without waiting for timers.
    if (rtt_ms > 0 && rtt_ms < 35 && in->multiplex_range_bytes) {
        double suffixes = ceil(demand_bps / 16 / in->multiplex_range_bytes) - 1;
        if (desired < 4 && suffixes > desired)
            desired = (int)fmin(4, suffixes);
    }
    if (physics > desired)
        desired = physics;
    if (ladder > desired)
        desired = ladder;
    return bounded_count(desired, maximum);
}

// A downward trial that could not finish is not retried on the same path when
// playback had little buffered: each attempt starves an already waiting
// consumer. With a full buffer it costs nothing and may run again.
static bool starves_consumer(const struct mp_curl_controller *c)
{
    return c->candidate && c->candidate < c->baseline
        && c->trial_buffer_seconds < ample_buffer_seconds;
}

static void retire(struct mp_curl_controller *c, int reason)
{
    // Only a completed comparison earns the full pause before the next one;
    // a disturbed trial may be retried after eight seconds.
    if (c->experiment && (reason == MP_CURL_REASON_INCONCLUSIVE || reason == MP_CURL_REASON_DEADLINE)) {
        c->last_trial_ns = c->last_now_ns - 22 * SECOND;
        if (starves_consumer(c)) {
            c->counts[c->candidate - 1].rejected_ns = c->last_now_ns;
            c->counts[c->candidate - 1].rejected_capacity = c->previous_capacity;
        }
    }
    if (c->experiment) {
        c->target_requests = c->baseline;
        c->state = MP_CURL_RETIRING;
        c->action = MP_CURL_RESTORE;
    }
    c->experiment = false;
    c->candidate = 0;
    c->reason = reason;
}

static bool current_epoch(struct mp_curl_controller *c, const struct mp_curl_observation *o)
{
    if (c->epoch && o->epoch < c->epoch) {
        c->reason = MP_CURL_REASON_EPOCH;
        return false;
    }
    if (c->epoch && o->epoch > c->epoch) {
        memset(c, 0, sizeof(*c));
    }
    c->epoch = o->epoch;
    if (c->profile_generation && o->profile_generation != c->profile_generation) {
        struct mp_curl_profile expected = c->active_profile;
        expected.range_bytes = c->trial_range_bytes;
        // A seek drops the old byte interval even when the new requests
        // have exactly the same shape. Keep the evidence across both.
        bool moved = c->experiment && c->phase_start != o->phase_start;
        if (moved || !c->experiment || !same_shape(&expected, &o->profile)) {
            retire(c, moved ? MP_CURL_REASON_STARTUP : MP_CURL_REASON_INCONCLUSIVE);
            c->stable_since_ns = 0;
        }
    }
    c->profile_generation = o->profile_generation;
    return true;
}

static bool rejected(const struct mp_curl_count_evidence *e, const struct mp_curl_observation *o);

static bool reserve_full(const struct mp_curl_observation *o)
{
    return o->cache_target_reached || o->buffer_seconds >= ample_buffer_seconds;
}

// Whether received_per_second says nothing. On a lossy path second tries are
// so frequent that it has to count with them.
static bool arrivals_blocked(const struct mp_curl_observation *o)
{
    return o->blocked && !o->raced;
}

// Do not undo a refill on the strength of an old burst. Count only
// fully busy seconds, once each. The lower quartile must cover demand
// even at the smaller count, and the reserve must have recovered.
static void review_refill(struct mp_curl_controller *c, const struct mp_curl_observation *o)
{
    if (!c->refill_floor)
        return;
    bool usable = o->buffer_valid && !o->paused && !o->seeking && !o->retrying &&
        !o->foreign && !arrivals_blocked(o) && !o->overlap && !o->memory_pressure;
    int64_t second = o->now_ns / SECOND;
    if (second == c->lane_second)
        return;
    if (second - c->lane_second >= 10) {
        memset(c->lane_rate, 0, sizeof(c->lane_rate));
    } else {
        for (int64_t n = c->lane_second + 1; n <= second; n++)
            c->lane_rate[n % 10] = 0;
    }
    c->lane_second = second;
    if (!usable || !(o->demand_bps > 0) || o->profile.connections < 1)
        return;
    c->lane_rate[second % 10] = o->received_per_second / o->profile.connections;
    if (c->buffer_slope < 0 || !reserve_full(o))
        return;

    double rates[10];
    int count = 0;
    for (int i = 0; i < 10; i++) {
        double rate = c->lane_rate[i];
        if (!(rate > 0))
            continue;
        int n = count++;
        while (n && rates[n - 1] > rate) {
            rates[n] = rates[n - 1];
            n--;
        }
        rates[n] = rate;
    }
    double lane = count >= 4 ? rates[(count - 1) / 4] : 0;
    // Behind a full cache all lanes together bring no more than the film
    // uses. Only the time they were busy, averaged over several complete
    // phases, shows what one of them can carry.
    const struct mp_curl_count_evidence *e = &c->counts[bounded_count(o->requests, MP_CURL_MAX_LANES) - 1];
    if (o->cache_target_reached && e->playback_samples >= 4 && o->now_ns - e->sampled_ns < 60 * SECOND)
        lane = fmax(lane, e->capacity / o->profile.connections);
    if (!(lane > 0))
        return;
    double need = ceil(1.25 * o->demand_bps / 8 / lane);
    if (need < c->refill_floor)
        c->refill_floor = need > 1 ? (int)need : 0;
}

// When the line itself is full, more connections only take a larger share
// from others. Take such a refill back. Four seconds let the new ones leave
// slow start, then four separate seconds must show a tenth more in total.
static bool undo_refill(struct mp_curl_controller *c, const struct mp_curl_observation *o)
{
    if (!c->step_from)
        return false;
    // A pause or jump interrupts the sample. Start measuring the
    // added connections again when the reader resumes.
    if (o->seeking || o->paused) {
        c->step_ns = o->now_ns;
        c->step_sum = c->step_samples = 0;
        return false;
    }
    if (o->requests <= c->step_from || o->now_ns - c->step_ns > 30 * SECOND) {
        int before = c->step_from;
        c->step_from = 0;
        c->refill_floor = c->step_floor;
        if (o->requests <= before)
            return false;
        c->refill_ns = o->now_ns;
        c->action = MP_CURL_RESTORE;
        c->reason = MP_CURL_REASON_INCONCLUSIVE;
        c->target_requests = before;
        return true;
    }
    if (o->now_ns - c->step_ns < 4 * SECOND || o->now_ns / SECOND == c->step_second ||
        !(o->received_per_second > 0) || o->retrying || o->foreign || arrivals_blocked(o) ||
        !o->resources_valid || c->state != MP_CURL_OBSERVE)
        return false;
    c->step_second = o->now_ns / SECOND;
    c->step_sum += o->received_per_second;
    if (++c->step_samples < 4)
        return false;
    double rate = c->step_sum / c->step_samples;
    int before = c->step_from;
    c->step_from = 0;
    // Covering playback is a gain only if the old count did not.
    double demand = o->demand_bps / 8;
    if ((c->step_rate < demand && rate >= demand) || rate >= 1.1 * c->step_rate)
        return false;
    c->line_rate = fmax(rate, c->step_rate); // more connections can carry less
    c->line_requests = before;
    c->refill_floor = c->step_floor;
    c->refill_since_ns = 0;
    c->refill_ns = o->now_ns;
    c->action = MP_CURL_RESTORE;
    c->reason = MP_CURL_REASON_REJECTED;
    c->target_requests = before;
    return true;
}

// A full comparison can take longer than the remaining cache. Add work
// while it can help the reader, without recording a win for the new count.
static void refill(struct mp_curl_controller *c, const struct mp_curl_observation *o)
{
    // The restored count may have just one lane. A full second on
    // that lane can disprove an old limit even above playback demand.
    double received = o->received_per_second;
    bool changed = received > 0 && !arrivals_blocked(o) && !o->paused && !o->seeking &&
        !o->retrying && !o->overlap && !o->foreign && o->resources_valid &&
        o->now_ns - c->refill_ns >= 2 * SECOND &&
        (received <= .67 * c->line_rate || received >= 1.5 * c->line_rate);
    if (c->line_rate && (changed || o->now_ns - c->refill_ns >= 600 * SECOND))
        c->line_rate = 0;
    // Count arrivals across a gap. Just covering playback can leave
    // the reader a second from a stop for many seconds.
    double demand = o->demand_bps / 8;
    bool thin = o->buffer_seconds < 2 || o->waiting_for_cache;
    bool measured = received > 0 && o->profile.connections > 1 &&
        ((received < demand && c->buffer_slope <= 0) || (thin && received < 1.25 * demand));
    // A fixed request count can still use independent connections
    // when the protocol is automatic. No extra slots are needed.
    bool shared = o->requests > 1 && !o->profile.http_mode && o->profile.http_version == 20 &&
        o->profile.connections == 1;
    // The worker has already restored the original lanes. Do not
    // wait for another complete phase to acknowledge the retirement.
    bool restored = measured && c->state == MP_CURL_RETIRING && c->target_requests == o->requests;
    bool hungry = !reserve_full(o) &&
        (measured || o->capacity < o->demand_bps / 8 ||
         (o->buffer_seconds < 2 && o->capacity < 1.25 * o->demand_bps / 8));
    if (c->line_rate || !hungry || (!measured && !(o->capacity > 0)) ||
        !o->consumer_wanted || !o->buffer_valid || o->eof ||
        (!shared && o->fixed_requests) || o->paused || o->seeking || o->retrying || o->overlap ||
        (measured ? arrivals_blocked(o) : o->blocked) || o->memory_pressure || o->foreign || !o->resources_valid ||
        !o->network_wait_available || o->network_wait_ratio < .5 || o->storage_ratio >= .05 ||
        (o->worker_cpu_available && o->worker_cpu >= .7) ||
        o->requests < 1 || (!shared && o->requests >= o->max_requests) || o->max_requests > MP_CURL_MAX_LANES ||
        !o->profile.range_bytes || !o->free_raw_bytes ||
        (c->state != MP_CURL_OBSERVE && !restored) || c->experiment ||
        c->action == MP_CURL_CANCEL_SUFFIX)
    {
        c->refill_since_ns = 0;
        return;
    }
    double rate = measured ? o->received_per_second : o->capacity;
    if (!c->refill_since_ns)
        c->refill_since_ns = o->now_ns;
    if (!measured && (o->now_ns - c->refill_since_ns < SECOND || !o->prefix_incomplete))
        return;
    if (o->reorder_growing && !measured)
        return;
    // More streams on this same TCP connection would restart the
    // measurement without adding another way to serve the reader.
    if (shared) {
        c->refill_since_ns = 0;
        c->refill_ns = o->now_ns;
        c->action = MP_CURL_HOLD;
        c->reason = MP_CURL_REASON_PROTOCOL;
        c->target_requests = o->requests;
        return;
    }
    int maximum = bounded_count(o->max_requests, MP_CURL_MAX_LANES);
    int connections = bounded_count(o->profile.connections, o->requests);
    int target;
    if (measured) {
        // The current lanes are all serving. Skip the intermediate
        // counts when their sustained rate cannot cover playback.
        double per_connection = o->received_per_second / connections;
        double need = ceil(1.25 * o->demand_bps / 8 / per_connection);
        target = (int)fmin(maximum, fmax(need, 2 * o->requests));
    } else {
        int need = mp_curl_connection_count(maximum, o->demand_bps, o->rtt_ms,
                                            o->ttfb_ms, 0, o->capacity / connections);
        target = bounded_count(need, o->requests * 2);
    }
    if (target <= o->requests)
        target = o->requests + 1;
    // The range queue charges each
    // actual allocation as space returns. Only trials need a reservation.
    while (target > o->requests &&
           (target - o->requests > o->free_descriptors ||
            rejected(&c->counts[target - 1], o)))
        target--;
    if (target <= o->requests)
        return;
    if (!c->step_from) {
        c->step_from = o->requests;
        c->step_floor = c->refill_floor;
        c->step_rate = rate;
    }
    c->step_ns = o->now_ns;
    c->step_sum = c->step_samples = 0;
    c->refill_since_ns = 0;
    c->refill_ns = o->now_ns;
    if (measured) {
        c->state = MP_CURL_OBSERVE;
        c->refill_floor = target;
    }
    c->action = MP_CURL_RESTORE;
    c->reason = MP_CURL_REASON_DEMAND;
    c->target_requests = target;
}

void mp_curl_controller_tick(struct mp_curl_controller *c, const struct mp_curl_observation *o)
{
    if (!current_epoch(c, o) || o->now_ns < c->last_now_ns)
        return;
    if (!c->started_ns)
        c->started_ns = o->now_ns;
    if (o->ordered_bytes != c->last_ordered_bytes) {
        if (c->action == MP_CURL_CANCEL_SUFFIX) {
            c->action = c->state == MP_CURL_RETIRING ? MP_CURL_RESTORE : MP_CURL_HOLD;
            if (c->state != MP_CURL_RETIRING)
                c->state = MP_CURL_OBSERVE;
        }
        c->prefix_progress_ns = o->now_ns;
        c->last_ordered_bytes = o->ordered_bytes;
    } else if (!c->prefix_progress_ns) {
        c->prefix_progress_ns = o->now_ns;
    }
    c->last_now_ns = o->now_ns;
    // Play again with the count in use now. A jump may have changed it, and
    // a line that became slower meanwhile cannot wait for a whole phase.
    if (c->state == MP_CURL_PAUSED && !o->paused) {
        c->state = MP_CURL_OBSERVE;
        c->action = MP_CURL_HOLD;
        c->target_requests = o->requests;
    }
    if (c->preferred && (o->underrun || o->demand_bps < c->preferred_demand * .67 ||
                         o->demand_bps > c->preferred_demand * 1.5)) {
        struct mp_curl_count_evidence *e = &c->counts[c->preferred - 1];
        if (!e->playback_samples)
            *e = (struct mp_curl_count_evidence){0};
        c->preferred = 0;
    }
    c->runway_seconds = INFINITY;
    c->urgency = 0;
    bool buffer = o->buffer_valid && isfinite(o->buffer_seconds) && o->buffer_seconds >= 0;
    if (buffer && !o->seeking && !o->paused) {
        if (c->buffer_seen && o->now_ns > c->last_buffer_ns) {
            double seconds = (o->now_ns - c->last_buffer_ns) / (double)SECOND;
            double slope = (o->buffer_seconds - c->last_buffer_seconds) / seconds;
            double alpha = 1 - exp(-seconds / 5);
            c->buffer_slope += alpha * (slope - c->buffer_slope);
        }
        c->buffer_seen = true;
        c->last_buffer_ns = o->now_ns;
        c->last_buffer_seconds = o->buffer_seconds;
        if (c->buffer_slope < -.01)
            c->runway_seconds = o->buffer_seconds / -c->buffer_slope;
        if (isfinite(o->ordered_ratio) && o->ordered_ratio >= 0 && o->ordered_ratio < 1)
            c->runway_seconds = fmin(c->runway_seconds, o->buffer_seconds / (1 - o->ordered_ratio));
        c->urgency = fmax(clamp((8 - o->buffer_seconds) / 8, 0, 1), clamp((20 - c->runway_seconds) / 20, 0, 1));
    }
    if (o->underrun || o->seeking)
        c->urgency = 1;
    if (!buffer && !o->playable_progress && !o->paused
        && (o->now_ns - c->started_ns >= SECOND || o->ordered_bytes >= 512 * 1024))
        c->urgency = fmax(c->urgency, recovery_urgency);
    // The head range is stalled once it has taken longer than fetching it
    // afresh would: a new request's round trips plus one range at the
    // current per-lane rate, with half again for jitter. A flat timeout
    // would keep cancelling healthy ranges on every slow path.
    // A new phase has no capacity of its own yet; the count's evidence does.
    int lanes = o->requests < 1 ? 1 : o->requests > MP_CURL_MAX_LANES ? MP_CURL_MAX_LANES : o->requests;
    double rate = c->counts[lanes - 1].capacity > 0 ? c->counts[lanes - 1].capacity : o->capacity;
    double lane_rate = isfinite(rate) && rate > 0 ? rate / lanes : 0;
    double range_seconds = lane_rate > 0 ? o->profile.range_bytes / lane_rate : 0;
    double prefix_seconds = fmax(1, 2 * fmax(0, o->rtt_ms) / 1000 + fmax(0, o->ttfb_ms) / 1000
                                        + 1.5 * range_seconds);
    bool stalled = o->prefix_incomplete && !o->blocked && !o->paused
        && o->now_ns - c->prefix_progress_ns >= prefix_seconds * SECOND;
    if (stalled)
        c->urgency = fmax(c->urgency, recovery_urgency);
    if (c->buffer_slope < -.01 && !o->paused && !o->seeking) {
        if (!c->negative_since_ns)
            c->negative_since_ns = o->now_ns;
    } else
        c->negative_since_ns = 0;
    bool deficit = o->demand_bps > 0 && isfinite(o->capacity) && o->capacity < o->demand_bps / 8;
    if (deficit) {
        if (!c->deficit_since_ns)
            c->deficit_since_ns = o->now_ns;
    } else
        c->deficit_since_ns = 0;
    bool stable = c->urgency <= .2 && buffer && o->buffer_seconds >= 8 && o->cache_target_reached && !o->paused
        && !o->seeking && !o->eof && !o->foreign && !o->blocked && !o->memory_pressure;
    if (stable) {
        if (!c->stable_since_ns)
            c->stable_since_ns = o->now_ns;
    } else
        c->stable_since_ns = 0;
    if (c->experiment && (o->reader_starved || o->waiting_for_cache)) {
        // Keep a comparison's small ranges out of a cache stop, even
        // while the prefix is still making some progress.
        retire(c, MP_CURL_REASON_DEMAND);
    } else if (o->paused || o->seeking || o->retrying || o->overlap || o->memory_pressure || o->foreign || o->blocked) {
        retire(c,
            o->memory_pressure ? MP_CURL_REASON_MEMORY
                : o->foreign   ? MP_CURL_REASON_FOREIGN
                               : MP_CURL_REASON_INCONCLUSIVE);
        c->buffer_seen = false;
        c->buffer_slope = 0;
        if (o->paused) {
            c->state = MP_CURL_PAUSED;
            c->urgency = 0;
        }
    } else if (c->experiment && !c->trial_clock && isfinite(o->phase_seconds) && o->phase_seconds > 0) {
        // The trial's ranges queue behind those already in flight. Its time
        // runs from its first measured byte, not from the decision.
        c->trial_clock = true;
        c->completion_deadline_ns = o->now_ns - (int64_t)(o->phase_seconds * SECOND) + c->trial_duration_ns;
    } else if (c->experiment
        && ((c->completion_deadline_ns && o->now_ns > c->completion_deadline_ns)
            || (c->safety_deadline_ns && o->now_ns > c->safety_deadline_ns)
            // The smaller ranges of a trial hold less than the ranges they
            // replace, so a large buffer shrinks with nothing wrong.
            || (buffer && o->buffer_seconds < ample_buffer_seconds
                && c->trial_buffer_seconds - o->buffer_seconds > 2 - c->urgency)
            // An underrun ends a trial that had buffer to lose. A consumer that
            // was already starving underruns throughout the very trial that
            // may get it out.
            || (o->underrun && c->trial_buffer_seconds >= 1))) {
        retire(c, MP_CURL_REASON_DEADLINE);
    }
    if (stalled) {
        bool trial = c->experiment;
        retire(c, MP_CURL_REASON_HOL);
        c->action = MP_CURL_CANCEL_SUFFIX;
        if (!trial)
            c->target_requests = bounded_count(o->requests, o->max_requests);
        // A rescue receives its own prefix-progress deadline; repeated ticks
        // must not continuously cancel a freshly reissued suffix.
        c->prefix_progress_ns = o->now_ns;
    }
    review_refill(c, o);
    if (!undo_refill(c, o))
        refill(c, o);
}

static bool rejected(const struct mp_curl_count_evidence *e, const struct mp_curl_observation *o)
{
    return e->rejected_ns && o->now_ns - e->rejected_ns < 600 * SECOND
        && (o->now_ns - e->rejected_ns < 30 * SECOND
            || (o->capacity > e->rejected_capacity * .67 && o->capacity < e->rejected_capacity * 1.5));
}

static void record(struct mp_curl_controller *c, const struct mp_curl_observation *o)
{
    struct mp_curl_count_evidence *e = &c->counts[o->requests - 1];
    if (c->preferred == o->requests &&
        (!same_shape(&e->profile, &o->profile) || o->capacity < o->demand_bps / 8))
        c->preferred = 0;
    if (!same_shape(&e->profile, &o->profile))
        memset(e, 0, sizeof(*e));
    e->capacity = e->playback_samples ? e->capacity * .75 + o->capacity * .25 : o->capacity;
    e->sampled_ns = o->now_ns;
    e->demand_bps = o->demand_bps;
    e->updated_ms = o->wall_ms;
    e->source = 2;
    e->profile = o->profile;
    e->profile.requests = o->requests;
    if (e->samples < UINT32_MAX)
        e->samples++;
    if (e->playback_samples < UINT32_MAX)
        e->playback_samples++;
}

static uint64_t power_floor(uint64_t value)
{
    uint64_t result = value ? 1 : 0;
    while (result && result <= value / 2)
        result *= 2;
    return result;
}

static uint64_t minimum(uint64_t a, uint64_t b)
{
    return a < b ? a : b;
}

struct mp_curl_range_plan mp_curl_playback_range(double demand, double rtt, int lanes,
                                                uint64_t maximum, uint64_t room)
{
    // On a long path even 23 Mbit/s can occupy most of a TV's opening
    // batch. A slow reply alone says nothing about distance.
    if (!(rtt >= .1 && demand * rtt >= .75 * MIB) || lanes < 1 || lanes > MP_CURL_MAX_LANES)
        return (struct mp_curl_range_plan){0};

    // Eight sockets should cover four round trips. More sockets each
    // get the same piece. A single large window or stalled body must
    // never inflate the whole batch. Cap the cost of one slow lane.
    uint64_t target = minimum(maximum, (uint64_t)clamp(ceil(demand * rtt / (2 * MIB)), 1, 2) * MIB);
    uint64_t piece = minimum(target, room / lanes);
    return (struct mp_curl_range_plan){target * lanes, piece};
}

static bool shape(struct mp_curl_controller *c, const struct mp_curl_observation *o, int candidate, bool consuming,
                  bool recycled)
{
    if (!o->resources_valid) {
        c->reason = MP_CURL_REASON_HEADROOM;
        return false;
    }
    int k = candidate > o->requests ? candidate : o->requests;
    // Consuming phases recycle descriptors as the ordered prefix drains;
    // reserve one lane set plus a leading safety descriptor, not every range
    // in all three batches. Full-cache comparisons retain all six lane sets.
    int descriptors = consuming ? k + 1 : 6 * k;
    // An exploration while playback drains a full queue reuses descriptors
    // as they free, so none need be free when it is decided.
    if (!recycled && o->free_descriptors < descriptors) {
        c->reason = MP_CURL_REASON_DESCRIPTORS;
        return false;
    }
    uint64_t cap = o->batch_cap ? o->batch_cap : (o->constrained ? 8 : 32) * MIB;
    uint64_t limit = minimum(
        o->range_limit ? o->range_limit : 16 * MIB, o->profile.range_bytes ? o->profile.range_bytes : 512 * 1024);
    uint64_t smallest = power_floor(minimum(consuming ? 64 * 1024 : 256 * 1024, limit));
    // On a small ring the reader can drain one batch as the next
    // arrives. Two batches of sixteen 64 KiB pairs would fill 4 MiB
    // before leaving even the primary read buffer.
    int batches = !consuming ? 3 : o->constrained && o->consumer_progress ? 1 : 2;
    uint64_t available = o->free_raw_bytes;
    if (batches == 1)
        available += o->queued_raw_bytes;
    uint64_t budget = minimum(cap, available / batches);
    uint64_t range = power_floor(minimum(limit, budget / (2 * k)));
    // Smaller trial ranges penalize the candidate for server waits that
    // would not occur at the steady-state count.
    bool keep_range = candidate < o->requests && o->slow_origin;
    if (keep_range && range < o->profile.range_bytes) {
        c->reason = MP_CURL_REASON_BATCH;
        return false;
    }
    // A trial while playback is waiting must finish within its deadline, so
    // its batches shrink with the path: about a second each at the measured
    // capacity, never below the smallest useful range.
    if (consuming && !keep_range && isfinite(o->capacity) && o->capacity > 0) {
        uint64_t units = 1;
        while (units < (uint64_t)(2 * k))
            units *= 2;
        double pace_rate = o->capacity;
        // Never shrink trial ranges below what amortizes path RTT at playback
        // demand; a temporarily HOL-depressed capacity reading would otherwise
        // collapse range size to 64 KiB on a high-RTT WAN link and choke the
        // trial itself to RTT-bound throughput.
        if (o->hol_ratio >= 0.5 && isfinite(o->rtt_ms) && o->rtt_ms >= 100
            && isfinite(o->demand_bps) && o->demand_bps > 0) {
            double bdp_rate = (o->demand_bps / 8.0) * fmax(1.0, o->rtt_ms / 50.0);
            if (bdp_rate > pace_rate)
                pace_rate = bdp_rate;
        }
        uint64_t paced = power_floor((uint64_t)(pace_rate / units));
        if (paced < range)
            range = paced < smallest ? smallest : paced;
    }
    if (!range || range < smallest) {
        c->reason = MP_CURL_REASON_RAW_MEMORY;
        return false;
    }
    uint64_t units = 1;
    while (units < (uint64_t)(2 * k))
        units *= 2;
    uint64_t minimum_batch = units * range;
    if (minimum_batch > budget) {
        c->reason = MP_CURL_REASON_BATCH;
        return false;
    }
    uint64_t aim = (uint64_t)clamp(o->capacity * .5, minimum_batch, budget);
    uint64_t batch = power_floor(aim / range) * range;
    if (batch < minimum_batch)
        batch = minimum_batch;
    if (o->next_offset > UINT64_MAX - 3 * batch) {
        c->reason = MP_CURL_REASON_BATCH;
        return false;
    }
    c->trial_range_bytes = range;
    c->batch_bytes = batch;
    c->required_raw_bytes = batch * batches;
    c->required_descriptors = descriptors;
    c->consuming = consuming;
    return true;
}

static void phase(struct mp_curl_controller *c, int state, int requests)
{
    c->state = state;
    c->action = MP_CURL_START_PHASE;
    c->target_requests = requests;
    c->phase_end = c->phase_start + c->batch_bytes;
}

// Replay each equal-byte phase against the same starting reserve. The
// largest hole in the ordered prefix and an observed buffer drain describe
// the same shortfall. Count it once, including any sustained deficit over
// the next eight seconds of playback. Charge only work visible to this worker.
static double playback_cost(const struct mp_curl_controller *c, const struct mp_curl_observation *o)
{
    double media = c->trial_demand > 0 ? o->phase_bytes / c->trial_demand : 0;
    double lag = o->prefix_lag_seconds;
    if (o->buffer_valid && o->consumer_wanted)
        lag = fmax(lag, c->phase_buffer_seconds - o->buffer_seconds);
    if (media > 0)
        lag = fmax(lag, ample_buffer_seconds * (1 - media / o->phase_seconds));
    double wait = fmax(0, lag - c->trial_buffer_seconds);
    double cpu = o->worker_cpu_available ? clamp(o->worker_cpu, 0, 1) : 0;
    double memory = o->requests * (double)o->profile.range_bytes / MIB;
    double sockets = fmax(0, o->profile.connections - 1);
    double gets = (double)o->phase_bytes / c->trial_range_bytes;
    return (wait > 0 ? 3 + 2 * wait : 0) + .0002 * gets
        + o->phase_seconds * (.02 * cpu + .0001 * memory + .001 * sockets);
}

int mp_curl_controller_decide(struct mp_curl_controller *c, const struct mp_curl_observation *o)
{
    int selected = bounded_count(o->requests, o->max_requests);
    if (c->epoch == o->epoch && c->last_decision_ns && o->now_ns <= c->last_decision_ns)
        return c->target_requests ? bounded_count(c->target_requests, o->max_requests) : selected;
    if (o->requests != selected || o->max_requests < 1 || o->max_requests > MP_CURL_MAX_LANES || !current_epoch(c, o)) {
        c->reason = c->reason == MP_CURL_REASON_EPOCH ? c->reason : MP_CURL_REASON_INVALID;
        return selected;
    }
    c->last_decision_ns = o->now_ns;
    mp_curl_controller_tick(c, o);
    if (c->refill_ns && c->refill_ns == o->now_ns)
        return c->target_requests;
    if (c->action == MP_CURL_CANCEL_SUFFIX)
        return selected;
    if (o->seeking) {
        if (c->state != MP_CURL_RETIRING)
            c->active_profile = o->profile;
        int best = mp_curl_controller_best(c, o->max_requests);
        // The previous steady-state rate cannot predict the time to
        // recover a missing prefix. Keep the lanes the jump already has.
        int seek_target = selected > best ? selected : best;
        c->target_requests = o->fixed_requests ? bounded_count(o->fixed_requests, o->max_requests) : seek_target;
        c->action = MP_CURL_RESTORE;
        c->recovery_adoption = true;
        c->reason = MP_CURL_REASON_STARTUP;
        c->state = MP_CURL_OBSERVE;
        return c->target_requests;
    }
    if (c->state == MP_CURL_RETIRING || c->state == MP_CURL_PAUSED) {
        int target = c->target_requests ? bounded_count(c->target_requests, o->max_requests) : selected;
        c->state = o->paused ? MP_CURL_PAUSED : MP_CURL_OBSERVE;
        c->action = c->state == MP_CURL_PAUSED ? MP_CURL_HOLD : MP_CURL_RESTORE;
        return o->fixed_requests ? bounded_count(o->fixed_requests, o->max_requests) : target;
    }
    if (o->paused || o->seeking || o->blocked || o->foreign || o->retrying || o->overlap || o->memory_pressure
        || o->reader_starved || o->phase_short || !isfinite(o->capacity) || o->capacity <= 0) {
        retire(c, o->foreign ? MP_CURL_REASON_FOREIGN : MP_CURL_REASON_INCONCLUSIVE);
        return selected;
    }
    if (c->experiment) {
        if (o->phase_start != c->phase_start || o->phase_bytes != c->batch_bytes
            || o->profile.range_bytes != c->trial_range_bytes || !isfinite(o->phase_seconds) || o->phase_seconds <= 0
            || selected != c->target_requests || (c->consuming && o->consumer_wanted && !o->consumer_progress)) {
            retire(c, MP_CURL_REASON_INCONCLUSIVE);
            return c->target_requests;
        }
        double capacity = o->phase_bytes / o->phase_seconds;
        double cost = playback_cost(c, o);
        c->phase_buffer_seconds = o->buffer_seconds;
        if (c->state == MP_CURL_BASELINE_BEFORE) {
            c->baseline_capacity = capacity;
            c->baseline_cost = cost;
            c->phase_start = c->phase_end;
            phase(c, MP_CURL_CANDIDATE, c->candidate);
            return c->candidate;
        }
        if (c->state == MP_CURL_CANDIDATE) {
            c->candidate_capacity = capacity;
            c->candidate_profile = o->profile;
            c->candidate_cost = cost;
            c->phase_start = c->phase_end;
            phase(c, MP_CURL_BASELINE_AFTER, c->baseline);
            return c->baseline;
        }
        c->last_trial = (struct mp_curl_trial) {
            .ended_ns = o->now_ns,
            .connections = o->profile.connections,
            .trial_connections = c->candidate_profile.connections,
            .before = c->baseline_capacity,
            .during = c->candidate_capacity,
            .after = capacity,
        };
        // The first baseline drains whatever the stream had in flight. When
        // that was cut to another range size, only the second one compares.
        double reference = c->baseline_comparable ? (c->baseline_capacity + capacity) / 2 : capacity;
        double spread = reference > 0 ? fabs(c->baseline_capacity - capacity) / reference : INFINITY;
        if (!c->baseline_comparable)
            spread = reference > 0 ? 0 : INFINITY;
        bool fewer = c->candidate < c->baseline;
        double baseline_cost = c->baseline_comparable ? (c->baseline_cost + cost) / 2 : cost;
        // With a single baseline its spread is unknown, not zero. Eight ranges
        // over three lanes cost the same as over four.
        double noise = c->baseline_comparable ? fabs(c->baseline_cost - cost) : .05 * cost;
        // When neither keeps up, the buffer is sampled only every 250 ms.
        // Do not multiply scheduling jitter into a decisive stop difference.
        if (baseline_cost >= 3 && c->candidate_cost >= 3)
            noise = fmax(noise, .25);
        bool sustainable = c->candidate_capacity >= c->trial_demand;
        bool rescue = reference < c->trial_demand && sustainable && c->candidate_cost < 3;
        // Never trade sustained playback for a cheaper phase. Within
        // measurement noise prefer the smaller request count.
        bool accepted = rescue || ((sustainable || reference < c->trial_demand) &&
            (c->candidate_cost < baseline_cost - noise || (fewer && c->candidate_cost <= baseline_cost + noise)));
        int candidate = c->candidate;
        // Two baselines far apart do not matter to a smaller count that
        // delivered clearly more than either of them.
        bool clear = fewer && c->candidate_capacity > 1.15 * fmax(c->baseline_capacity, capacity);
        accepted |= clear;
        if (!clear && (spread > .15 || (c->baseline_comparable && (c->baseline_cost >= 3) != (cost >= 3)))) {
            bool starves = starves_consumer(c);
            retire(c, MP_CURL_REASON_INCONCLUSIVE);
            if (starves) {
                c->counts[candidate - 1].rejected_ns = o->now_ns;
                c->counts[candidate - 1].rejected_capacity = reference;
            }
        } else {
            retire(c, accepted ? MP_CURL_REASON_ACCEPTED : MP_CURL_REASON_REJECTED);
            c->target_requests = accepted ? candidate : c->baseline;
            if (accepted)
                c->active_profile = c->candidate_profile;
            // Only complete, stable A/B/A observations enter reusable evidence.
            struct mp_curl_observation baseline = *o;
            baseline.capacity = reference;
            record(c, &baseline);
            struct mp_curl_observation trial = *o;
            trial.requests = candidate;
            trial.profile = c->candidate_profile;
            trial.capacity = c->candidate_capacity;
            record(c, &trial);
            // A smaller test batch cannot certify the restored range size.
            c->preferred = accepted || c->baseline_comparable ? c->target_requests : 0;
            c->preferred_demand = c->trial_demand * 8;
            // Back off the losing count until the path changes or the
            // evidence ages out, including a count we just moved away from.
            // A downshift also rules out the counts it skipped.
            int first = accepted ? (fewer ? candidate + 1 : 0) : candidate;
            int last = accepted ? (fewer ? c->baseline : 0) : candidate;
            for (int n = first; n && n <= last; n++) {
                struct mp_curl_count_evidence *e = &c->counts[n - 1];
                e->rejected_ns = o->now_ns;
                e->rejected_capacity = accepted ? c->candidate_capacity : reference;
            }
            c->last_trial_ns = o->now_ns;
        }
        return c->target_requests;
    }
    // Trial batches can be much smaller than the ordinary ranges. Keep
    // the pre-trial shape until a completed comparison chooses another.
    c->active_profile = o->profile;
    c->action = MP_CURL_HOLD;
    c->target_requests = selected;
    double previous = c->previous_capacity;
    record(c, o);
    c->previous_capacity = o->capacity;
    if (o->fixed_requests) {
        c->reason = MP_CURL_REASON_FIXED;
        return c->target_requests = bounded_count(o->fixed_requests, o->max_requests);
    }
    if (c->step_from)
        return selected;
    // An unsuccessful refill or a starting ceiling has no evidence
    // in favour of the extra connections. If even the arrivals fall
    // short, a smaller count may be the only way to recover.
    bool saturated = !c->refill_floor &&
        (c->line_rate > 0 || selected == o->max_requests || rejected(&c->counts[selected], o)) &&
        fmax(o->capacity, o->received_per_second) < o->demand_bps / 8;
    bool independent = c->refill_ns || o->received_per_second > 0;
    if (independent && !saturated && !o->cache_target_reached &&
        (!o->buffer_valid || o->buffer_seconds < ample_buffer_seconds / 3))
        return selected;
    bool recovery = c->urgency >= recovery_urgency || (c->negative_since_ns && o->now_ns - c->negative_since_ns >= SECOND)
        || (c->deficit_since_ns && o->now_ns - c->deficit_since_ns >= SECOND);
    int best = mp_curl_controller_best(c, o->max_requests);
    if (recovery && best > selected &&
        c->counts[best - 1].playback_samples
        && c->counts[best - 1].capacity > o->capacity / .9) {
        c->target_requests = best;
        c->action = MP_CURL_RESTORE;
        c->recovery_adoption = true;
        c->reason = MP_CURL_REASON_ACCEPTED;
        return best;
    }
    int candidate = selected;
    int reason = MP_CURL_REASON_NONE;
    bool short_of_demand = recovery && o->demand_bps > 0 && o->capacity < 1.75 * o->demand_bps / 8;
    // Head-of-line waits grow with range size on long paths. Short of demand
    // they are the price of throughput, not a reason to shed requests.
    bool hol_pressure = o->hol_ratio > .2 && o->reorder_growing && !short_of_demand;
    bool pressure = hol_pressure
        || (o->worker_cpu_available && o->worker_cpu >= .85 && previous > 0 && o->capacity < previous * .95);
    int step_up = selected + 1;
    // Symmetric with downward halving: when actively starving below 1x media
    // bitrate, double the lane count rather than crawling +1 per A/B/A trial.
    if (selected >= 2 && o->demand_bps > 0 && o->capacity < o->demand_bps / 8) {
        int doubled = bounded_count(selected * 2, o->max_requests);
        if (doubled > selected && !rejected(&c->counts[doubled - 1], o))
            step_up = doubled;
    }
    bool more = !c->line_rate && short_of_demand && o->network_wait_available
        && o->network_wait_ratio >= .5 && o->storage_ratio < .05 && o->hol_ratio < (short_of_demand ? .5 : .1)
        && (!o->worker_cpu_available || o->worker_cpu < .7) && selected < o->max_requests
        && !rejected(&c->counts[step_up - 1], o);
    // Short of demand with no useful step up, a learned count must still be
    // able to decay: on a contended or serialising origin fewer requests do
    // as well or better. Two seconds between trials let a descent finish
    // within a short playback; rejected counts stay rejected.
    bool genuinely_short = o->demand_bps > 0
        && (o->capacity < 1.15 * o->demand_bps / 8
            || (c->buffer_seen && c->buffer_slope < -.01)
            || o->hol_ratio > .15);
    bool fewer = short_of_demand && genuinely_short && selected > 1
        && (saturated || selected == o->max_requests || rejected(&c->counts[step_up - 1], o))
        && !rejected(&c->counts[selected / 2 - 1], o)
        && (!c->last_trial_ns || o->now_ns - c->last_trial_ns >= 2 * SECOND);
    // A large packet cache can take minutes to fill. Once a reserve
    // is safe, test a cheaper count if its share of the measured rate
    // would still cover playback with room for a slower interval.
    double rate = o->received_per_second > 0 ? fmin(o->capacity, o->received_per_second) : o->capacity;
    bool cheaper = selected > 1 && !o->building_reserve && o->buffer_valid &&
        o->buffer_seconds >= 10 && c->buffer_slope >= 0 && o->consumer_progress &&
        !o->eof && !o->underrun && !o->cache_target_reached && o->demand_bps > 0 &&
        rate * (selected - 1) / selected >= 1.25 * o->demand_bps / 8;
    bool settled = c->stable_since_ns && o->now_ns - c->stable_since_ns >= 8 * SECOND;
    if (pressure && selected > 1) {
        candidate--;
        reason = hol_pressure ? MP_CURL_REASON_HOL : MP_CURL_REASON_CPU;
        recovery = true;
    } else if (more) {
        candidate = step_up;
        reason = MP_CURL_REASON_DEMAND;
    } else if (fewer) {
        // Halve rather than step: a starving consumer cannot wait out one
        // trial per request. A rejected half is then retried no sooner than
        // any other rejected count.
        candidate = selected / 2;
        reason = MP_CURL_REASON_DEMAND;
    } else if (o->explore && (settled || cheaper)
        && (!c->last_trial_ns || o->now_ns - c->last_trial_ns >= 30 * SECOND)) {
        if (selected > 1 && !rejected(&c->counts[selected - 2], o))
            candidate--;
        else if (settled && selected < o->max_requests && !rejected(&c->counts[selected], o))
            candidate++;
        reason = MP_CURL_REASON_EXPLORE;
    }
    if (!saturated && candidate < selected && (o->building_reserve ||
        (independent && (!reserve_full(o) || c->buffer_slope < 0))))
        return selected;
    if (o->waiting_for_cache || candidate < c->refill_floor || candidate == selected ||
        rejected(&c->counts[candidate - 1], o))
        return selected;
    // A trial while playback runs drains with the consumer, which is what a
    // full ring of buffered ranges needs: its descriptors free as it plays.
    bool playing = !o->paused && !o->eof && o->buffer_valid;
    if (!shape(c, o, candidate, recovery || playing, playing && !recovery)) {
        c->action = MP_CURL_DEFER;
        return selected;
    }
    // The ranges already in flight ahead of the trial count as well: its
    // first phase cannot complete before they do.
    double queued = (double)o->requests * o->profile.range_bytes;
    // With a full buffer the phases advance only as playback consumes them.
    double pace = fmax(o->capacity, 1);
    if (!recovery && o->demand_bps > 0)
        pace = fmin(pace, o->demand_bps / 8);
    // Each phase also waits for its new requests' first bytes, which on a
    // far or slow-to-answer server is seconds the byte count cannot show.
    double setup = fmax(0, o->ttfb_ms) / 1000 + 2 * fmax(0, o->rtt_ms) / 1000;
    double cost = (3 * c->batch_bytes + queued) / pace + 3 * setup;
    // A comparison drains the preceding generation. Do not spend the
    // pictures a playing reader needs while all three batches run.
    if (o->protect_playback && (!o->buffer_valid || o->buffer_seconds < cost)) {
        c->action = MP_CURL_DEFER;
        c->reason = MP_CURL_REASON_HEADROOM;
        return selected;
    }
    c->baseline = selected;
    c->candidate = candidate;
    c->baseline_comparable = o->profile.range_bytes == c->trial_range_bytes;
    c->experiment = true;
    c->recovery_adoption = false;
    c->reason = reason;
    c->phase_start = o->next_offset;
    c->trial_buffer_seconds = o->buffer_seconds;
    c->phase_buffer_seconds = o->buffer_seconds;
    c->trial_demand = isfinite(o->demand_bps) ? fmax(0, o->demand_bps / 8) : 0;
    double deadline = clamp(2 * cost, 2, recovery ? 16 : 30);
    // Until its first phase starts, the trial may wait out one more deadline
    // for the requests already in flight to drain.
    c->trial_duration_ns = (int64_t)(deadline * SECOND);
    c->trial_clock = false;
    c->completion_deadline_ns = o->now_ns + 2 * c->trial_duration_ns;
    // The safety deadline protects buffered playback. With nothing buffered
    // there is no runway left to spend, and a trial is the way out.
    double safety = isfinite(c->runway_seconds) && o->buffer_seconds >= 1
        ? fmax(.25, fmin(deadline, c->runway_seconds / 2)) : deadline;
    c->safety_deadline_ns = o->now_ns + (int64_t)(safety * SECOND);
    c->last_trial_ns = o->now_ns;
    phase(c, MP_CURL_BASELINE_BEFORE, selected);
    return selected;
}
