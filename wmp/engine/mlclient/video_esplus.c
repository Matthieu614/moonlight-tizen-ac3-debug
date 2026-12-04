/*
 * video_esplus.c - Moonlight Common C renderer backed by the shared native
 * ESPlus player. Native stream registration and packet submission go through
 * the family-neutral adapter contract.
 */
#include <stdint.h>
#include <limits.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <sched.h>
#include <time.h>

#include "Limelight.h"
#include "VideoPtsOrigin.h"
#include "esplus_stats.h"
#include "esplus_player.h"
#include "mldiag.h"
#include "mltrace.h"
#include "video_pts.h"


#define VLOG(...) do { fprintf(stderr, "[video] " __VA_ARGS__); MLT("video: " __VA_ARGS__); } while (0)

static int s_fps;
static int s_video_format, s_video_width, s_video_height;
static uint64_t s_base_pts_us;
static int s_have_base;
static unsigned s_video_units;
static volatile int s_first_video_submit_accepted;
static volatile int s_rebuilt_waiting_for_idr;
static volatile int s_video_rebuild_reset_pending;
static volatile int s_video_player_rebuilding;
static uint32_t s_last_frame_number;
static int s_have_frame_number;

/* Session-scoped frame-pacing telemetry. Counts are updated by the sole
 * transport consumer and emitted after it has joined. */
typedef struct {
    volatile uint64_t disabled_frames;
    volatile uint64_t not_ready_frames;
    volatile uint64_t eligible_frames;
    volatile uint64_t calls;
    volatile uint64_t completed;
    volatile uint64_t cancelled;
    volatile uint64_t errors;
    volatile uint64_t effective_waits;
    volatile uint64_t total_wait_ns;
    volatile uint64_t max_wait_ns;
} video_pacing_stats_t;

static video_pacing_stats_t s_video_pacing_stats;

static uint64_t video_pacing_now_ns(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0;
    return (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec;
}

static void video_pacing_stats_reset(void)
{
    memset(&s_video_pacing_stats, 0, sizeof(s_video_pacing_stats));
}

static void video_pacing_stats_log(void)
{
    uint64_t calls = __atomic_load_n(&s_video_pacing_stats.calls, __ATOMIC_RELAXED);
    uint64_t total_wait_ns = __atomic_load_n(&s_video_pacing_stats.total_wait_ns, __ATOMIC_RELAXED);
    MLT("frame_pacing_summary disabled_frames=%llu not_ready_frames=%llu eligible_frames=%llu calls=%llu completed=%llu cancelled=%llu errors=%llu effective_waits=%llu total_wait_ms=%llu max_wait_ms=%llu",
        (unsigned long long)__atomic_load_n(&s_video_pacing_stats.disabled_frames, __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&s_video_pacing_stats.not_ready_frames, __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&s_video_pacing_stats.eligible_frames, __ATOMIC_RELAXED),
        (unsigned long long)calls,
        (unsigned long long)__atomic_load_n(&s_video_pacing_stats.completed, __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&s_video_pacing_stats.cancelled, __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&s_video_pacing_stats.errors, __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&s_video_pacing_stats.effective_waits, __ATOMIC_RELAXED),
        (unsigned long long)(total_wait_ns / 1000000ull),
        (unsigned long long)(__atomic_load_n(&s_video_pacing_stats.max_wait_ns, __ATOMIC_RELAXED) / 1000000ull));
}

static int s_hevc_mdcv_available;
static int s_hevc_cll_available;
static int s_hevc_sei_inspection_failed;
static int s_hevc_hdr_status_logged;


/*
 * Stage-1 asynchronous video transport.
 *
 * The SPSC ring owns queue slots; the payload pool owns the actual byte
 * buffers. A consumer releases a ring slot as soon as it has copied the
 * descriptor locally, but returns the payload buffer only after
 * esplus_submit() has returned (including BACKPRESSURE retries).
 */
#define VIDEO_TRANSPORT_CAPACITY 8u
#define VIDEO_TRANSPORT_INITIAL_BUFFER_SIZE (256u * 1024u)
#define VIDEO_TRANSPORT_BACKPRESSURE_TIMEOUT_MS 1000u
#define VIDEO_TRANSPORT_PREROLL_WAIT_TIMEOUT_MS 6000u

typedef struct {
    uint8_t *data;
    size_t capacity;
} video_payload_buffer_t;

typedef struct {
    wmp_esplus_packet_t packet;
    uint32_t buffer_index;
    uint8_t is_idr;
    uint8_t hdr_active;
    uint8_t collect_stats;
    uint8_t measure_submit_time;
    uint64_t generation;
    uint32_t frame_number;
    uint64_t enqueue_mono_ms;
} video_transport_entry_t;

static video_payload_buffer_t s_video_payload_pool[VIDEO_TRANSPORT_CAPACITY];
static uint32_t s_video_free_stack[VIDEO_TRANSPORT_CAPACITY];
static uint32_t s_video_free_count;
static video_transport_entry_t s_video_ring[VIDEO_TRANSPORT_CAPACITY];
static volatile uint32_t s_video_ring_head;
static volatile uint32_t s_video_ring_tail;

static pthread_mutex_t s_video_transport_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_video_transport_cond = PTHREAD_COND_INITIALIZER;
static pthread_t s_video_transport_thread;
static int s_video_transport_running;
static int s_video_transport_joining;
static int s_video_transport_stopping;
static int s_video_transport_paused;
static int s_video_transport_pause_ack;
static uint32_t s_video_transport_producers;
static uint64_t s_video_transport_generation = 1;
static int s_video_transport_transitioning;
static int s_video_transport_submit_inflight;
static uint32_t s_video_preroll_count;
static int s_video_preroll_has_idr, s_video_preroll_notified;
static uint64_t s_video_preroll_generation;
static uint64_t s_video_preroll_first_ms;
static uint64_t s_video_preroll_ready_ms;
typedef enum {
    VIDEO_PREROLL_COLLECTING = 0,
    VIDEO_PREROLL_READY,
    VIDEO_PREROLL_FEED_ENABLED,
    VIDEO_PREROLL_CANCELLED
} video_preroll_state_e;
static video_preroll_state_e s_video_preroll_state = VIDEO_PREROLL_COLLECTING;
#define VIDEO_PREROLL_MIN_ACCESS_UNITS 3u
static volatile int s_video_transport_fatal;

static int ensure_payload_capacity(video_payload_buffer_t *buffer, size_t need)
{
    size_t capacity;
    uint8_t *data;

    if (!buffer) return -1;
    if (need <= buffer->capacity) return 0;
    capacity = buffer->capacity ? buffer->capacity : VIDEO_TRANSPORT_INITIAL_BUFFER_SIZE;
    while (capacity < need) {
        if (capacity > SIZE_MAX / 2) {
            capacity = need;
            break;
        }
        capacity *= 2;
    }
    data = realloc(buffer->data, capacity);
    if (!data) return -1;
    buffer->data = data;
    buffer->capacity = capacity;
    return 0;
}

static uint32_t video_transport_queue_depth(void)
{
    uint32_t head = __atomic_load_n(&s_video_ring_head, __ATOMIC_ACQUIRE);
    uint32_t tail = __atomic_load_n(&s_video_ring_tail, __ATOMIC_ACQUIRE);
    return head - tail;
}

static void video_transport_update_queue_stats(uint32_t depth)
{
    uint32_t current;
    __atomic_store_n(&esplus_stats.transport_queue_depth, depth, __ATOMIC_RELAXED);
    current = __atomic_load_n(&esplus_stats.transport_queue_max, __ATOMIC_RELAXED);
    while (depth > current && !__atomic_compare_exchange_n(
        &esplus_stats.transport_queue_max, &current, depth, 0,
        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
}

static void video_transport_return_buffer_locked(uint32_t index)
{
    if (index >= VIDEO_TRANSPORT_CAPACITY ||
        s_video_free_count >= VIDEO_TRANSPORT_CAPACITY) {
        __atomic_store_n(&s_video_transport_fatal, 1, __ATOMIC_RELEASE);
        __atomic_fetch_add(&esplus_stats.transport_errors, 1, __ATOMIC_RELAXED);
        MLT("video payload pool ownership invariant violated while returning buffer index=%u", index);
        return;
    }
    s_video_free_stack[s_video_free_count++] = index;
    __atomic_fetch_sub(&esplus_stats.transport_buffers_inflight, 1, __ATOMIC_RELAXED);
    pthread_cond_broadcast(&s_video_transport_cond);
}

/*
 * Ownership invariant derived from the ESPlus binary audit documented in
 * wmp/service/src/ESPLUS_BINARY_AUDIT.md:
 *
 * - SET's conventional submit path makes an internal payload copy before
 *   returning, so the Moonlight payload may be recycled only after return.
 * - BACKPRESSURE is a failed downstream GstAppSrc push; retry the same access
 *   unit and retain both its pool buffer and this ring slot during retries.
 * - The ring slot and payload have separate lifetimes. Do not advance tail
 *   merely because the descriptor has been copied to a local variable.
 * - This proof does not cover ADD, encrypted packets, TrustZone handles, or
 *   separately referenced metadata. The adapter gate must remain in force.
 */
/* Peek leaves the SPSC slot owned by the consumer until native submit
 * (including all BACKPRESSURE retries) has returned. */
static int video_transport_peek(video_transport_entry_t *entry)
{
    uint32_t tail = __atomic_load_n(&s_video_ring_tail, __ATOMIC_RELAXED);
    uint32_t head = __atomic_load_n(&s_video_ring_head, __ATOMIC_ACQUIRE);
    if (tail == head) return 0;
    *entry = s_video_ring[tail % VIDEO_TRANSPORT_CAPACITY];
    return 1;
}

/* Release the current slot only after its payload has finished native use. */
static void video_transport_release_slot(void)
{
    uint32_t tail = __atomic_load_n(&s_video_ring_tail, __ATOMIC_RELAXED);
    __atomic_store_n(&s_video_ring_tail, tail + 1, __ATOMIC_RELEASE);
    video_transport_update_queue_stats(video_transport_queue_depth());
}

/* Drain-only dequeue for teardown/pause paths that never submit the entry. */
static int video_transport_pop(video_transport_entry_t *entry)
{
    if (!video_transport_peek(entry)) return 0;
    video_transport_release_slot();
    return 1;
}

static int video_transport_should_abort_submit(int *transition_aborted)
{
    int abort_submit;
    pthread_mutex_lock(&s_video_transport_mutex);
    if (transition_aborted)
        *transition_aborted = s_video_transport_transitioning;
    abort_submit = s_video_transport_transitioning ||
        s_video_transport_stopping || s_video_transport_paused ||
        __atomic_load_n(&s_video_transport_fatal, __ATOMIC_ACQUIRE);
    pthread_mutex_unlock(&s_video_transport_mutex);
    return abort_submit;
}

#define VIDEO_AU_TRACE_CAPACITY 512u
#define VIDEO_AU_TRACE_POST_START_MS 3000u
#define VIDEO_AU_TRACE_PRESTART_LIMIT_MS 6000u

typedef struct {
    uint32_t frame_number;
    uint64_t generation;
    uint64_t pts_ns_raw;
    uint64_t pts_ns_effective;
    uint64_t enqueue_mono_ms;
    uint64_t submit_first_mono_ms;
    uint64_t submit_accepted_mono_ms;
    uint64_t submit_finished_mono_ms;
    uint32_t preroll_state;
    uint32_t attempts;
    uint32_t backpressure_count;
    int32_t status;
    int32_t raw_status;
    uint32_t outcome; /* 1=accepted, 2=generation-cancelled, 3=failed, 5=not-prepared, 6=transport-aborted */
} video_au_trace_record_t;

static video_au_trace_record_t s_video_au_trace[VIDEO_AU_TRACE_CAPACITY];
static uint32_t s_video_au_trace_count;
static uint32_t s_video_au_trace_dropped;
static volatile uint64_t s_video_au_trace_first_ms;

static void video_au_trace_begin(uint64_t now_ms)
{
    uint64_t expected = 0;
    (void)__atomic_compare_exchange_n(&s_video_au_trace_first_ms, &expected,
                                     now_ms, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

static void video_au_trace_append(const video_au_trace_record_t *record)
{
    if (!record) return;
    if (s_video_au_trace_count < VIDEO_AU_TRACE_CAPACITY)
        s_video_au_trace[s_video_au_trace_count++] = *record;
    else
        ++s_video_au_trace_dropped;
}

static int video_au_trace_window_finished(uint64_t now_ms)
{
    uint64_t first_ms = __atomic_load_n(&s_video_au_trace_first_ms, __ATOMIC_ACQUIRE);
    uint64_t started_ms;
    if (!first_ms) return 0;
    started_ms = esplus_video_start_completed_mono_ms();
    if (started_ms)
        return now_ms >= started_ms && now_ms - started_ms >= VIDEO_AU_TRACE_POST_START_MS;
    return now_ms >= first_ms && now_ms - first_ms >= VIDEO_AU_TRACE_PRESTART_LIMIT_MS;
}


static void video_au_trace_record_unsubmitted(
    const video_transport_entry_t *entry,
    uint32_t outcome,
    uint32_t preroll_state)
{
    video_au_trace_record_t trace = {0};
    uint64_t now_ms;
    if (!entry) return;
    now_ms = esplus_mono_ms();
    if (video_au_trace_window_finished(now_ms)) return;
    trace.frame_number = entry->frame_number;
    trace.generation = entry->generation;
    trace.pts_ns_raw = entry->packet.pts_ns;
    trace.pts_ns_effective = entry->packet.pts_ns;
    trace.enqueue_mono_ms = entry->enqueue_mono_ms;
    trace.submit_finished_mono_ms = now_ms;
    trace.preroll_state = preroll_state;
    trace.status = WMP_ESPLUS_SUBMIT_NOT_PREPARED;
    trace.raw_status = INT_MIN;
    trace.outcome = outcome;
    video_au_trace_append(&trace);
}

/* Called only by the transport consumer after releasing transport ownership. */
static void video_au_trace_flush(void)
{
    uint32_t i;
    for (i = 0; i < s_video_au_trace_count; ++i) {
        const video_au_trace_record_t *r = &s_video_au_trace[i];
        VIDEO_PTS_ORIGIN_RECORD origin = {0};
        const int originAvailable = LiTakeVideoPtsOriginRecord(r->frame_number, &origin);
        /* MLT_DIAG expands to ((void)0) when MLT_TRACE is disabled. */
        (void)r;
        (void)originAvailable;
        MLT_DIAG("startup_au frame=%u generation=%llu pts_raw_ns=%llu pts_effective_ns=%llu enqueue_ms=%llu submit_first_ms=%llu submit_accepted_ms=%llu submit_duration_ms=%llu preroll_state=%u attempts=%u backpressure=%u status=%d raw=%d outcome=%u pts_origin_available=%d rtp_ts=%u presentation_us=%llu presentation_us_final=%llu synthetic_pts=%u receive_us=%llu",
                 r->frame_number, (unsigned long long)r->generation,
                 (unsigned long long)r->pts_ns_raw,
                 (unsigned long long)r->pts_ns_effective,
                 (unsigned long long)r->enqueue_mono_ms,
                 (unsigned long long)r->submit_first_mono_ms,
                 (unsigned long long)r->submit_accepted_mono_ms,
                 (unsigned long long)(r->submit_finished_mono_ms >= (r->submit_first_mono_ms ? r->submit_first_mono_ms : r->enqueue_mono_ms) ? r->submit_finished_mono_ms - (r->submit_first_mono_ms ? r->submit_first_mono_ms : r->enqueue_mono_ms) : 0),
                 r->preroll_state, r->attempts, r->backpressure_count, r->status,
                 r->raw_status, r->outcome, originAvailable,
                 originAvailable ? origin.rtp_timestamp : 0,
                 (unsigned long long)(originAvailable ? origin.presentation_us : 0),
                 (unsigned long long)(originAvailable ? origin.presentation_us_final : 0),
                 originAvailable ? origin.synthetic_pts : 0,
                 (unsigned long long)(originAvailable ? origin.receive_us : 0));
    }
    if (s_video_au_trace_dropped)
        MLT_DIAG("startup_au trace buffer full dropped=%u capacity=%u",
                 s_video_au_trace_dropped, VIDEO_AU_TRACE_CAPACITY);
    {
        VIDEO_PTS_ORIGIN_STATS stats;
        LiGetVideoPtsOriginStats(&stats);
        MLT_DIAG("video_pts_origin captured=%llu matched=%llu stale=%llu dropped_full=%llu dropped_contention=%llu",
                 (unsigned long long)stats.captured,
                 (unsigned long long)stats.matched,
                 (unsigned long long)stats.stale,
                 (unsigned long long)stats.dropped_full,
                 (unsigned long long)stats.dropped_contention);
    }
    s_video_au_trace_count = 0;
    s_video_au_trace_dropped = 0;
}


static void *video_transport_consumer(void *unused)
{
    struct sched_param scheduling;
    MLT_DIAG("video transport consumer thread ENTER");
    int priority = sched_get_priority_min(SCHED_RR);
    (void)unused;
    if (priority >= 0) {
        scheduling.sched_priority = priority;
        if (pthread_setschedparam(pthread_self(), SCHED_RR, &scheduling) == 0)
            MLT("video transport thread running with SCHED_RR priority=%d", priority);
        else
            MLT("video transport thread retains platform scheduling priority");
    }

    for (;;) {
        video_transport_entry_t entry;
        wmp_esplus_submit_result_t result;
        uint64_t submit_start_us = 0;
        uint64_t backpressure_start_ms = 0;
        int backpressure_timeout = 0;
        int transition_aborted = 0;
        int transport_aborted = 0;
        int fatal = 0;
        uint64_t pacing_generation = 0;
        int pacing_active = 0;
        esplus_video_submit_diagnostic_t submit_diagnostic = {0};
        video_au_trace_record_t trace = {0};

        pthread_mutex_lock(&s_video_transport_mutex);
        while (!s_video_transport_stopping &&
               (s_video_transport_transitioning || s_video_transport_paused ||
                __atomic_load_n(&s_video_transport_fatal, __ATOMIC_ACQUIRE) ||
                video_transport_queue_depth() == 0 ||
                s_video_preroll_state != VIDEO_PREROLL_FEED_ENABLED ||
                !esplus_video_feed_enabled())) {
            if (s_video_transport_transitioning && !s_video_transport_paused &&
                !s_video_transport_stopping &&
                !__atomic_load_n(&s_video_transport_fatal, __ATOMIC_ACQUIRE)) {
                pthread_cond_wait(&s_video_transport_cond, &s_video_transport_mutex);
                continue;
            }
            if (!s_video_transport_paused &&
                !__atomic_load_n(&s_video_transport_fatal, __ATOMIC_ACQUIRE) &&
                (video_transport_queue_depth() == 0 ||
                 s_video_preroll_state != VIDEO_PREROLL_FEED_ENABLED ||
                 !esplus_video_feed_enabled())) {
                pthread_cond_wait(&s_video_transport_cond, &s_video_transport_mutex);
                continue;
            }
            break;
        }

        if (s_video_transport_stopping) {
            while (s_video_transport_producers != 0)
                pthread_cond_wait(&s_video_transport_cond, &s_video_transport_mutex);
            while (video_transport_pop(&entry)) {
                video_au_trace_record_unsubmitted(&entry, 6,
                    (uint32_t)s_video_preroll_state);
                video_transport_return_buffer_locked(entry.buffer_index);
            }
            pthread_mutex_unlock(&s_video_transport_mutex);
            video_au_trace_flush();
            return NULL;
        }

        if (s_video_transport_paused ||
            __atomic_load_n(&s_video_transport_fatal, __ATOMIC_ACQUIRE)) {
            while (s_video_transport_producers != 0 && !s_video_transport_stopping)
                pthread_cond_wait(&s_video_transport_cond, &s_video_transport_mutex);
            while (video_transport_pop(&entry)) {
                video_au_trace_record_unsubmitted(&entry, 6,
                    (uint32_t)s_video_preroll_state);
                video_transport_return_buffer_locked(entry.buffer_index);
            }
            s_video_transport_pause_ack = 1;
            pthread_cond_broadcast(&s_video_transport_cond);
            while ((s_video_transport_paused ||
                    __atomic_load_n(&s_video_transport_fatal, __ATOMIC_ACQUIRE)) &&
                   !s_video_transport_stopping)
                pthread_cond_wait(&s_video_transport_cond, &s_video_transport_mutex);
            s_video_transport_pause_ack = 0;
            pthread_mutex_unlock(&s_video_transport_mutex);
            continue;
        }

        if (s_video_transport_transitioning || !video_transport_peek(&entry)) {
            pthread_mutex_unlock(&s_video_transport_mutex);
            continue;
        }
        if (entry.generation != s_video_transport_generation) {
            video_transport_release_slot();
            video_transport_return_buffer_locked(entry.buffer_index);
            pthread_cond_broadcast(&s_video_transport_cond);
            {
                uint32_t preroll_state = (uint32_t)s_video_preroll_state;
                pthread_mutex_unlock(&s_video_transport_mutex);
                video_au_trace_record_unsubmitted(&entry, 2, preroll_state);
            }
            continue;
        }
        /* Snapshot the pacer cancellation epoch before publishing the
         * in-flight reservation. BeginSeek drops the transport mutex before
         * incrementing that epoch, so cancellation cannot be lost in the
         * gap between reservation and entering esplus_frame_pace(). */
        /* Do not pace startup/preroll traffic. The first native playback-clock
         * advance is the readiness boundary; the pacer anchors on the first AU
         * after that point, so startup PTS gaps cannot stall the payload pool. */
        if (!esplus_frame_pacing_enabled()) {
            __atomic_fetch_add(&s_video_pacing_stats.disabled_frames, 1, __ATOMIC_RELAXED);
        } else if (!esplus_video_ready()) {
            __atomic_fetch_add(&s_video_pacing_stats.not_ready_frames, 1, __ATOMIC_RELAXED);
        } else {
            __atomic_fetch_add(&s_video_pacing_stats.eligible_frames, 1, __ATOMIC_RELAXED);
            if (esplus_frame_pacing_get_generation(&pacing_generation) != 0) {
                /*
                 * Pacing is optional: if its synchronization cannot initialize,
                 * disable it and keep the native video transport alive.
                 */
                MLT("frame pacing initialization failed; disabling pacing and continuing video without it");
                esplus_set_frame_pacing_enabled(0);
            } else {
                pacing_active = 1;
            }
        }
        s_video_transport_submit_inflight = 1;
        trace.preroll_state = (uint32_t)s_video_preroll_state;
        pthread_mutex_unlock(&s_video_transport_mutex);
        trace.frame_number = entry.frame_number;
        trace.generation = entry.generation;
        trace.pts_ns_raw = entry.packet.pts_ns;
        trace.pts_ns_effective = entry.packet.pts_ns;
        trace.enqueue_mono_ms = entry.enqueue_mono_ms;
        trace.status = WMP_ESPLUS_SUBMIT_NOT_PREPARED;
        trace.raw_status = INT_MIN;

        /* Pacing is outside the BACKPRESSURE retry loop and before the first
         * native submit. The pacer anchors itself on the first valid packet
         * after an invalidation; disabled pacing remains a no-op. */
        if (pacing_active) {
            uint64_t pace_start_ns = video_pacing_now_ns();
            uint64_t pace_elapsed_ns;
            esplus_frame_pace_result_t pace_result =
                esplus_frame_pace(entry.packet.pts_ns, pacing_generation);
            uint64_t pace_end_ns = video_pacing_now_ns();
            pace_elapsed_ns = pace_end_ns >= pace_start_ns
                ? pace_end_ns - pace_start_ns : 0;
            __atomic_fetch_add(&s_video_pacing_stats.calls, 1, __ATOMIC_RELAXED);
            if (pace_elapsed_ns >= 1000000ull) {
                __atomic_fetch_add(&s_video_pacing_stats.effective_waits, 1, __ATOMIC_RELAXED);
                __atomic_fetch_add(&s_video_pacing_stats.total_wait_ns, pace_elapsed_ns, __ATOMIC_RELAXED);
                {
                    uint64_t previous = __atomic_load_n(&s_video_pacing_stats.max_wait_ns, __ATOMIC_RELAXED);
                    while (pace_elapsed_ns > previous &&
                           !__atomic_compare_exchange_n(&s_video_pacing_stats.max_wait_ns,
                               &previous, pace_elapsed_ns, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
                }
            }
            if (pace_result == ESPLUS_FRAME_PACE_COMPLETED) {
                __atomic_fetch_add(&s_video_pacing_stats.completed, 1, __ATOMIC_RELAXED);
            } else if (pace_result == ESPLUS_FRAME_PACE_CANCELLED) {
                __atomic_fetch_add(&s_video_pacing_stats.cancelled, 1, __ATOMIC_RELAXED);
                transition_aborted = 1;
            } else if (pace_result == ESPLUS_FRAME_PACE_ERROR) {
                __atomic_fetch_add(&s_video_pacing_stats.errors, 1, __ATOMIC_RELAXED);
                /*
                 * A scheduler failure must not discard this access unit or
                 * poison the transport. Submit it now and leave pacing off.
                 */
                MLT("frame pacing failed; disabling pacing and submitting current video packet without pacing");
                esplus_set_frame_pacing_enabled(0);
            }
        }

        if (entry.measure_submit_time)
            submit_start_us = LiGetMicroseconds();

        result.status = WMP_ESPLUS_SUBMIT_NOT_PREPARED;
        result.raw_status = INT_MIN;
        for (; !transition_aborted;) {
            /* Check under the transport mutex before every native attempt.
             * A transition may start immediately after this check; in that
             * case the current call is allowed to return, but a BACKPRESSURE
             * result is not retried once the transition is observed. */
            if (video_transport_should_abort_submit(&transition_aborted)) {
                if (!transition_aborted)
                    transport_aborted = 1;
                break;
            }

            {
                uint64_t attempt_ms = esplus_mono_ms();
                if (!trace.submit_first_mono_ms)
                    trace.submit_first_mono_ms = attempt_ms;
                ++trace.attempts;
            }
            result = esplus_submit_video(&entry.packet, &submit_diagnostic);
            trace.pts_ns_effective = submit_diagnostic.pts_ns_effective;
            trace.status = (int32_t)submit_diagnostic.submit_result.status;
            trace.raw_status = submit_diagnostic.submit_result.raw_status;
            if (result.status == WMP_ESPLUS_SUBMIT_SUCCESS)
                trace.submit_accepted_mono_ms = submit_diagnostic.mono_submit_completed_ms;
            if (result.status != WMP_ESPLUS_SUBMIT_BACKPRESSURE)
                break;

            ++trace.backpressure_count;
            __atomic_fetch_add(&esplus_stats.transport_backpressure_count, 1, __ATOMIC_RELAXED);
            /* Keep ownership until this retry boundary. If seek/rebuild/stop
             * has begun, discard this AU through the common cleanup path;
             * it did not receive native SUCCESS and cannot clear an IDR gate. */
            {
                uint64_t now_ms = esplus_mono_ms();
                struct timespec delay = { 0, 2000000L };
                if (!backpressure_start_ms)
                    backpressure_start_ms = now_ms;
                if (now_ms >= backpressure_start_ms &&
                    now_ms - backpressure_start_ms >= VIDEO_TRANSPORT_BACKPRESSURE_TIMEOUT_MS) {
                    backpressure_timeout = 1;
                    break;
                }
                /* Do not sleep for another retry interval after a transition
                 * is already visible. The next loop check covers transitions
                 * racing with this check, with at most the 2 ms sleep window. */
                if (video_transport_should_abort_submit(&transition_aborted)) {
                    if (!transition_aborted)
                        transport_aborted = 1;
                    break;
                }
                (void)nanosleep(&delay, NULL);
            }
        }
        if (trace.submit_accepted_mono_ms)
            trace.submit_finished_mono_ms = trace.submit_accepted_mono_ms;
        else if (!transition_aborted && !transport_aborted && !backpressure_timeout &&
                 result.status != WMP_ESPLUS_SUBMIT_BACKPRESSURE &&
                 submit_diagnostic.mono_submit_completed_ms)
            trace.submit_finished_mono_ms = submit_diagnostic.mono_submit_completed_ms;
        else
            trace.submit_finished_mono_ms = esplus_mono_ms();

        if (transport_aborted)
            trace.outcome = 6;
        else if (result.status == WMP_ESPLUS_SUBMIT_NOT_PREPARED && !transition_aborted)
            trace.outcome = 5;
        if (transition_aborted) {
            trace.outcome = 2;
            MLT_DIAG("discarding video AU interrupted by transport transition generation=%llu status=%d",
                     (unsigned long long)entry.generation, (int)result.status);
        }

        if (backpressure_timeout) {
            trace.outcome = 3;
            fatal = 1;
            __atomic_store_n(&s_video_transport_fatal, 1, __ATOMIC_RELEASE);
            __atomic_fetch_add(&esplus_stats.transport_errors, 1, __ATOMIC_RELAXED);
            VLOG("persistent ESPlus BACKPRESSURE for at least %u ms; terminating stream without dropping the access unit\n",
                 VIDEO_TRANSPORT_BACKPRESSURE_TIMEOUT_MS);
            MLT("video transport persistent backpressure timeout=%u ms raw=%d",
                VIDEO_TRANSPORT_BACKPRESSURE_TIMEOUT_MS, result.raw_status);
        }
        else if (result.status == WMP_ESPLUS_SUBMIT_SUCCESS) {
            trace.outcome = 1;
            uint64_t submit_end_us = entry.measure_submit_time ? LiGetMicroseconds() : 0;

            if (entry.is_idr) {
                int current_generation;
                uint64_t observed_generation;
                int observed_transitioning, observed_paused, observed_stopping;
                /* SUCCESS is necessary but not sufficient: an IDR submitted
                 * by an older epoch must not clear recovery gates after a
                 * seek, rebuild, or stop has begun. Serialize this decision
                 * with the transition/generation state. */
                pthread_mutex_lock(&s_video_transport_mutex);
                observed_generation = s_video_transport_generation;
                observed_transitioning = s_video_transport_transitioning;
                observed_paused = s_video_transport_paused;
                observed_stopping = s_video_transport_stopping;
                current_generation =
                    entry.generation == observed_generation &&
                    !observed_transitioning && !observed_paused && !observed_stopping;
                if (current_generation) {
                    __atomic_store_n(&s_rebuilt_waiting_for_idr, 0, __ATOMIC_RELEASE);
                    /* A seek recovery keyframe clears its gate only after
                     * native SUCCESS in the still-current transport epoch. */
                    (void)esplus_take_need_idr();
                }
                pthread_mutex_unlock(&s_video_transport_mutex);
                if (!current_generation) {
                    MLT_DIAG("IDR submit SUCCESS did not clear recovery gates: slot_generation=%llu current_generation=%llu transitioning=%d paused=%d stopping=%d",
                             (unsigned long long)entry.generation,
                             (unsigned long long)observed_generation,
                             observed_transitioning, observed_paused, observed_stopping);
                }
            }
            if (entry.hdr_active &&
                (__atomic_load_n(&esplus_stats.video_format, __ATOMIC_RELAXED) & VIDEO_FORMAT_H265_MAIN10))
                __atomic_store_n(&esplus_stats.video_hdr_active, 1, __ATOMIC_RELAXED);
            if (entry.collect_stats) {
                __atomic_fetch_add(&esplus_stats.video_frames_rendered, 1, __ATOMIC_RELAXED);
                if (entry.measure_submit_time && submit_end_us >= submit_start_us)
                    __atomic_fetch_add(&esplus_stats.total_render_us,
                        submit_end_us - submit_start_us, __ATOMIC_RELAXED);
            }
            if (!__atomic_exchange_n(&s_first_video_submit_accepted, 1, __ATOMIC_ACQ_REL)) {
                uint64_t accepted_ms = esplus_mono_ms();
                uint64_t first_ms = __atomic_load_n(&s_video_preroll_first_ms, __ATOMIC_RELAXED);
                uint64_t ready_ms = __atomic_load_n(&s_video_preroll_ready_ms, __ATOMIC_RELAXED);
                /* MLT_DIAG compiles out entirely in non-trace builds. */
                (void)accepted_ms;
                (void)first_ms;
                (void)ready_ms;
                MLT_DIAG("first_video_submit_accepted generation=%llu size=%u pts_ns=%llu first_au_to_submit_ms=%llu preroll_ready_to_submit_ms=%llu mono_ms=%llu",
                         (unsigned long long)entry.generation, entry.packet.size,
                         (unsigned long long)entry.packet.pts_ns,
                         (unsigned long long)(accepted_ms >= first_ms ? accepted_ms - first_ms : 0),
                         (unsigned long long)(accepted_ms >= ready_ms ? accepted_ms - ready_ms : 0),
                         (unsigned long long)accepted_ms);
                esplus_reveal_window();
            }
        }
        else if (result.status != WMP_ESPLUS_SUBMIT_BACKPRESSURE &&
                 result.status != WMP_ESPLUS_SUBMIT_NOT_PREPARED) {
            trace.outcome = 3;
            fatal = 1;
            __atomic_store_n(&s_video_transport_fatal, 1, __ATOMIC_RELEASE);
            __atomic_fetch_add(&esplus_stats.transport_errors, 1, __ATOMIC_RELAXED);
            VLOG("asynchronous ESPlus submit failed status=%d raw=%d\n",
                 (int)result.status, result.raw_status);
            MLT("fatal asynchronous video submit rejection status=%d raw=%d",
                (int)result.status, result.raw_status);
        }

        pthread_mutex_lock(&s_video_transport_mutex);
        /* The native call and every retry have ended: now both ownership
         * domains may be released, slot first and payload second. */
        video_transport_release_slot();
        video_transport_return_buffer_locked(entry.buffer_index);
        s_video_transport_submit_inflight = 0;
        pthread_cond_broadcast(&s_video_transport_cond);
        pthread_mutex_unlock(&s_video_transport_mutex);

        if (!video_au_trace_window_finished(esplus_mono_ms()))
            video_au_trace_append(&trace);

        if (fatal)
            LiReportVideoRendererError();
    }
}


static int video_transport_start(void)
{
    uint32_t i;
    int rc;

    pthread_mutex_lock(&s_video_transport_mutex);
    if (s_video_transport_running || s_video_transport_joining) {
        pthread_mutex_unlock(&s_video_transport_mutex);
        return -1;
    }
    memset(s_video_ring, 0, sizeof(s_video_ring));
    __atomic_store_n(&s_video_ring_head, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_video_ring_tail, 0, __ATOMIC_RELAXED);
    s_video_free_count = 0;
    for (i = 0; i < VIDEO_TRANSPORT_CAPACITY; ++i) {
        if (!s_video_payload_pool[i].data) {
            s_video_payload_pool[i].data = malloc(VIDEO_TRANSPORT_INITIAL_BUFFER_SIZE);
            if (!s_video_payload_pool[i].data) {
                uint32_t j;
                for (j = 0; j < i; ++j) {
                    free(s_video_payload_pool[j].data);
                    s_video_payload_pool[j].data = NULL;
                    s_video_payload_pool[j].capacity = 0;
                }
                pthread_mutex_unlock(&s_video_transport_mutex);
                return -1;
            }
            s_video_payload_pool[i].capacity = VIDEO_TRANSPORT_INITIAL_BUFFER_SIZE;
        }
        s_video_free_stack[s_video_free_count++] = i;
    }
    s_video_transport_stopping = 0;
    video_pacing_stats_reset();
    s_video_au_trace_count = 0;
    s_video_au_trace_dropped = 0;
    __atomic_store_n(&s_video_au_trace_first_ms, 0, __ATOMIC_RELEASE);
    s_video_transport_transitioning = 0;
    s_video_transport_submit_inflight = 0;
    ++s_video_transport_generation;
    s_video_preroll_generation = s_video_transport_generation;
    s_video_preroll_count = 0;
    s_video_preroll_has_idr = 0;
    s_video_preroll_notified = 0;
    __atomic_store_n(&s_video_preroll_first_ms, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_video_preroll_ready_ms, 0, __ATOMIC_RELAXED);
    s_video_preroll_state = esplus_video_feed_enabled()
        ? VIDEO_PREROLL_FEED_ENABLED : VIDEO_PREROLL_COLLECTING;
    s_video_transport_paused = 0;
    s_video_transport_pause_ack = 0;
    s_video_transport_producers = 0;
    __atomic_store_n(&s_video_transport_fatal, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&esplus_stats.transport_queue_depth, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.transport_queue_max, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.transport_backpressure_count, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.transport_pool_wait_count, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.transport_buffers_inflight, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.transport_errors, 0, __ATOMIC_RELAXED);
    s_video_transport_running = 1;
    MLT_DIAG("video transport creating consumer pthread");
    rc = pthread_create(&s_video_transport_thread, NULL, video_transport_consumer, NULL);
    MLT_DIAG("video transport pthread_create RETURN rc=%d", rc);
    if (rc != 0) {
        s_video_transport_running = 0;
        for (i = 0; i < VIDEO_TRANSPORT_CAPACITY; ++i) {
            free(s_video_payload_pool[i].data);
            s_video_payload_pool[i].data = NULL;
            s_video_payload_pool[i].capacity = 0;
        }
        s_video_free_count = 0;
        pthread_mutex_unlock(&s_video_transport_mutex);
        VLOG("cannot create asynchronous video transport thread: %d\n", rc);
        return -1;
    }
    pthread_mutex_unlock(&s_video_transport_mutex);
    MLT("video transport started capacity=%u initial_buffer=%u",
        VIDEO_TRANSPORT_CAPACITY, VIDEO_TRANSPORT_INITIAL_BUFFER_SIZE);
    return 0;
}

/* Acquiring a payload also registers an active producer so pause/stop can
 * wait until no callback can publish another queue entry. */
static int video_transport_acquire(uint32_t *index, video_payload_buffer_t **buffer,
                                   uint64_t *generation)
{
    int wait_started = 0;
    uint32_t wait_timeout_ms = esplus_video_feed_enabled()
        ? VIDEO_TRANSPORT_BACKPRESSURE_TIMEOUT_MS : VIDEO_TRANSPORT_PREROLL_WAIT_TIMEOUT_MS;
    struct timespec deadline;

    pthread_mutex_lock(&s_video_transport_mutex);
    if (!s_video_transport_running || s_video_transport_stopping ||
        s_video_transport_paused || s_video_transport_transitioning ||
        __atomic_load_n(&s_video_transport_fatal, __ATOMIC_ACQUIRE)) {
        pthread_mutex_unlock(&s_video_transport_mutex);
        return -1;
    }
    ++s_video_transport_producers;
    while (s_video_free_count == 0 && !s_video_transport_stopping &&
           !s_video_transport_paused && !s_video_transport_transitioning &&
           !__atomic_load_n(&s_video_transport_fatal, __ATOMIC_ACQUIRE)) {
        int wait_rc;
        if (!wait_started) {
            if (clock_gettime(CLOCK_REALTIME, &deadline) != 0) {
                __atomic_store_n(&s_video_transport_fatal, 1, __ATOMIC_RELEASE);
                __atomic_fetch_add(&esplus_stats.transport_errors, 1, __ATOMIC_RELAXED);
                --s_video_transport_producers;
                pthread_cond_broadcast(&s_video_transport_cond);
                pthread_mutex_unlock(&s_video_transport_mutex);
                return -1;
            }
            deadline.tv_sec += wait_timeout_ms / 1000u;
            deadline.tv_nsec += (long)(wait_timeout_ms % 1000u) * 1000000L;
            if (deadline.tv_nsec >= 1000000000L) {
                ++deadline.tv_sec;
                deadline.tv_nsec -= 1000000000L;
            }
            wait_started = 1;
            __atomic_fetch_add(&esplus_stats.transport_pool_wait_count, 1, __ATOMIC_RELAXED);
        }
        wait_rc = pthread_cond_timedwait(&s_video_transport_cond,
                                         &s_video_transport_mutex, &deadline);
        if (wait_rc == ETIMEDOUT && s_video_free_count == 0 &&
            !s_video_transport_stopping && !s_video_transport_paused &&
            !s_video_transport_transitioning &&
            !__atomic_load_n(&s_video_transport_fatal, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&s_video_transport_fatal, 1, __ATOMIC_RELEASE);
            __atomic_fetch_add(&esplus_stats.transport_errors, 1, __ATOMIC_RELAXED);
            --s_video_transport_producers;
            pthread_cond_broadcast(&s_video_transport_cond);
            pthread_mutex_unlock(&s_video_transport_mutex);
            MLT("video payload pool exhausted for %u ms; terminating without dropping a queued access unit",
                wait_timeout_ms);
            return -1;
        }
        if (wait_rc != 0 && wait_rc != ETIMEDOUT) {
            __atomic_store_n(&s_video_transport_fatal, 1, __ATOMIC_RELEASE);
            __atomic_fetch_add(&esplus_stats.transport_errors, 1, __ATOMIC_RELAXED);
            --s_video_transport_producers;
            pthread_cond_broadcast(&s_video_transport_cond);
            pthread_mutex_unlock(&s_video_transport_mutex);
            return -1;
        }
    }

    if (s_video_transport_stopping || s_video_transport_paused ||
        s_video_transport_transitioning ||
        __atomic_load_n(&s_video_transport_fatal, __ATOMIC_ACQUIRE)) {
        --s_video_transport_producers;
        pthread_cond_broadcast(&s_video_transport_cond);
        pthread_mutex_unlock(&s_video_transport_mutex);
        return -1;
    }

    *index = s_video_free_stack[--s_video_free_count];
    *buffer = &s_video_payload_pool[*index];
    if (generation) *generation = s_video_transport_generation;
    __atomic_fetch_add(&esplus_stats.transport_buffers_inflight, 1, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&s_video_transport_mutex);
    return 0;
}

static void video_transport_abort_producer(uint32_t index)
{
    pthread_mutex_lock(&s_video_transport_mutex);
    video_transport_return_buffer_locked(index);
    if (s_video_transport_producers)
        --s_video_transport_producers;
    pthread_cond_broadcast(&s_video_transport_cond);
    pthread_mutex_unlock(&s_video_transport_mutex);
}

/* Returns 1 when queued, 0 when a concurrent pause/stop cancels the entry.
 * In either case producer ownership is released before returning. */
/* SPSC enqueue: producer writes the slot then release-publishes head.
 * The active-producer count lets pause/stop wait for in-progress publication. */
static int video_transport_enqueue(uint32_t index, const video_transport_entry_t *entry)
{
    uint32_t head, tail;

    pthread_mutex_lock(&s_video_transport_mutex);
    /* A producer admitted before a transition may finish copying, but its
     * slot is published only if its captured epoch is still current. */
    if (s_video_transport_stopping ||
        entry->generation != s_video_transport_generation ||
        __atomic_load_n(&s_video_transport_fatal, __ATOMIC_ACQUIRE)) {
        video_transport_return_buffer_locked(index);
        if (s_video_transport_producers) --s_video_transport_producers;
        pthread_cond_broadcast(&s_video_transport_cond);
        pthread_mutex_unlock(&s_video_transport_mutex);
        return 0;
    }

    head = __atomic_load_n(&s_video_ring_head, __ATOMIC_RELAXED);
    tail = __atomic_load_n(&s_video_ring_tail, __ATOMIC_ACQUIRE);
    if (head - tail >= VIDEO_TRANSPORT_CAPACITY) {
        __atomic_store_n(&s_video_transport_fatal, 1, __ATOMIC_RELEASE);
        video_transport_return_buffer_locked(index);
        if (s_video_transport_producers) --s_video_transport_producers;
        pthread_cond_broadcast(&s_video_transport_cond);
        pthread_mutex_unlock(&s_video_transport_mutex);
        __atomic_fetch_add(&esplus_stats.transport_errors, 1, __ATOMIC_RELAXED);
        MLT("video SPSC invariant failure: ring full while a pool buffer was leased");
        return -1;
    }

    int preroll_ready = 0;
    int first_access_unit = 0;
    uint64_t first_access_unit_ms = 0;
    uint32_t preroll_count = 0;
    s_video_ring[head % VIDEO_TRANSPORT_CAPACITY] = *entry;
    if (entry->generation != s_video_preroll_generation) {
        s_video_preroll_generation = entry->generation;
        s_video_preroll_count = 0;
        s_video_preroll_has_idr = 0;
        s_video_preroll_notified = 0;
        __atomic_store_n(&s_video_preroll_first_ms, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&s_video_preroll_ready_ms, 0, __ATOMIC_RELAXED);
        if (s_video_preroll_state != VIDEO_PREROLL_FEED_ENABLED)
            s_video_preroll_state = VIDEO_PREROLL_COLLECTING;
    }
    {
        uint64_t now_ms = esplus_mono_ms();
        if (s_video_preroll_count == 0) {
            __atomic_store_n(&s_video_preroll_first_ms, now_ms, __ATOMIC_RELAXED);
            first_access_unit = 1;
            first_access_unit_ms = now_ms;
        }
        if (s_video_preroll_count < UINT32_MAX) ++s_video_preroll_count;
        if (entry->is_idr) s_video_preroll_has_idr = 1;
        preroll_count = s_video_preroll_count;
    }
    if (!s_video_preroll_notified && preroll_count >= VIDEO_PREROLL_MIN_ACCESS_UNITS && s_video_preroll_has_idr) {
        s_video_preroll_notified = 1;
        if (s_video_preroll_state != VIDEO_PREROLL_FEED_ENABLED)
            s_video_preroll_state = VIDEO_PREROLL_READY;
        __atomic_store_n(&s_video_preroll_ready_ms, esplus_mono_ms(), __ATOMIC_RELAXED);
        preroll_ready = 1;
    }
    __atomic_store_n(&s_video_ring_head, head + 1, __ATOMIC_RELEASE);
    video_transport_update_queue_stats(video_transport_queue_depth());
    if (s_video_transport_producers) --s_video_transport_producers;
    pthread_cond_broadcast(&s_video_transport_cond);
    pthread_mutex_unlock(&s_video_transport_mutex);
    if (first_access_unit) {
        /* MLT_DIAG compiles out entirely in non-trace builds. */
        (void)first_access_unit_ms;
        MLT_DIAG("video preroll first_access_unit generation=%llu size=%u idr=%d pts_ns=%llu mono_ms=%llu",
                 (unsigned long long)entry->generation, entry->packet.size,
                 entry->is_idr, (unsigned long long)entry->packet.pts_ns,
                 (unsigned long long)first_access_unit_ms);
    }
    if (preroll_ready) {
        uint64_t first_ms = __atomic_load_n(&s_video_preroll_first_ms, __ATOMIC_RELAXED);
        uint64_t ready_ms = __atomic_load_n(&s_video_preroll_ready_ms, __ATOMIC_RELAXED);
        /* MLT_DIAG compiles out entirely in non-trace builds. */
        (void)first_ms;
        (void)ready_ms;
        MLT_DIAG("video preroll threshold_met generation=%llu access_units=%u idr=1 first_to_threshold_ms=%llu mono_ms=%llu",
                 (unsigned long long)entry->generation, preroll_count,
                 (unsigned long long)(ready_ms >= first_ms ? ready_ms - first_ms : 0),
                 (unsigned long long)ready_ms);
        MLT("video preroll threshold met generation=%llu access_units=%u idr=1",
            (unsigned long long)entry->generation, preroll_count);
        esplus_video_preroll_ready();
    }
    return 1;
}

static void video_transport_pause(void)
{
    pthread_mutex_lock(&s_video_transport_mutex);
    if (!s_video_transport_running) {
        pthread_mutex_unlock(&s_video_transport_mutex);
        return;
    }
    s_video_transport_transitioning = 1;
    ++s_video_transport_generation;
    s_video_preroll_state = VIDEO_PREROLL_CANCELLED;
    s_video_transport_paused = 1;
    pthread_cond_broadcast(&s_video_transport_cond);
    pthread_mutex_unlock(&s_video_transport_mutex);

    /* The consumer may be asleep in frame pacing while pause waits for its
     * acknowledgement. Cancel first, without holding the transport mutex. */
    esplus_frame_pacing_cancel_waiters();

    pthread_mutex_lock(&s_video_transport_mutex);
    while (s_video_transport_producers != 0 ||
           (!s_video_transport_pause_ack && s_video_transport_running &&
            !s_video_transport_stopping))
        pthread_cond_wait(&s_video_transport_cond, &s_video_transport_mutex);
    pthread_mutex_unlock(&s_video_transport_mutex);

    /* Rebuild starts a new native playback epoch: clear the old baseline. */
    esplus_frame_pacing_invalidate();
    MLT("video transport paused and drained for ESPlus rebuild");
}

static void video_transport_resume(void)
{
    pthread_mutex_lock(&s_video_transport_mutex);
    if (s_video_transport_running && !s_video_transport_stopping) {
        s_video_preroll_generation = s_video_transport_generation;
        s_video_preroll_count = 0;
        s_video_preroll_has_idr = 0;
        s_video_preroll_notified = 0;
        s_video_preroll_state = esplus_video_feed_enabled()
            ? VIDEO_PREROLL_FEED_ENABLED : VIDEO_PREROLL_COLLECTING;
        s_video_transport_paused = 0;
        s_video_transport_transitioning = 0;
        s_video_transport_pause_ack = 0;
        pthread_cond_broadcast(&s_video_transport_cond);
    }
    pthread_mutex_unlock(&s_video_transport_mutex);
    MLT("video transport resumed after ESPlus rebuild");
}

static void video_transport_stop(void)
{
    MLT("video transport stop phase=begin reason=renderer_cleanup");
    pthread_t thread;
    int join = 0;
    uint32_t i;

    pthread_mutex_lock(&s_video_transport_mutex);
    if (s_video_transport_joining) {
        while (s_video_transport_running || s_video_transport_joining)
            pthread_cond_wait(&s_video_transport_cond, &s_video_transport_mutex);
        pthread_mutex_unlock(&s_video_transport_mutex);
        MLT("video transport stop phase=already_joining_wait_complete");
        return;
    }
    if (s_video_transport_running) {
        s_video_transport_joining = 1;
        ++s_video_transport_generation;
        s_video_transport_transitioning = 1;
        s_video_transport_stopping = 1;
        s_video_preroll_state = VIDEO_PREROLL_CANCELLED;
        s_video_transport_paused = 0;
        pthread_cond_broadcast(&s_video_transport_cond);
        while (s_video_transport_producers != 0)
            pthread_cond_wait(&s_video_transport_cond, &s_video_transport_mutex);
        thread = s_video_transport_thread;
        join = 1;
    }
    pthread_mutex_unlock(&s_video_transport_mutex);

    if (join) {
        MLT("video transport stop phase=frame_pacing_invalidate_begin");
        esplus_frame_pacing_invalidate();
        MLT("video transport stop phase=consumer_join_begin");
        pthread_join(thread, NULL);
        MLT("video transport stop phase=consumer_join_complete");
    }

    pthread_mutex_lock(&s_video_transport_mutex);
    if (join) {
        s_video_transport_running = 0;
        s_video_transport_joining = 0;
        s_video_free_count = 0;
        for (i = 0; i < VIDEO_TRANSPORT_CAPACITY; ++i) {
            free(s_video_payload_pool[i].data);
            s_video_payload_pool[i].data = NULL;
            s_video_payload_pool[i].capacity = 0;
        }
        __atomic_store_n(&esplus_stats.transport_queue_depth, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.transport_buffers_inflight, 0, __ATOMIC_RELAXED);
        pthread_cond_broadcast(&s_video_transport_cond);
    }
    pthread_mutex_unlock(&s_video_transport_mutex);
    MLT("video transport stop phase=complete joined=%d", join);
    if (join) {
        video_pacing_stats_log();
        MLT("video transport stopped; consumer joined before ESPlus close");
    }
}

void VidEsplus_NotifyVideoReady(void)
{
    uint64_t generation;
    uint32_t queued;
    pthread_mutex_lock(&s_video_transport_mutex);
    if (esplus_video_feed_enabled())
        s_video_preroll_state = VIDEO_PREROLL_FEED_ENABLED;
    generation = s_video_transport_generation;
    queued = video_transport_queue_depth();
    pthread_cond_broadcast(&s_video_transport_cond);
    pthread_mutex_unlock(&s_video_transport_mutex);
    /* Both values are emitted only by MLT_DIAG in trace builds. */
    (void)generation;
    (void)queued;
    {
        uint64_t now_ms = esplus_mono_ms();
        uint64_t first_ms = __atomic_load_n(&s_video_preroll_first_ms, __ATOMIC_RELAXED);
        /* MLT_DIAG compiles out entirely in non-trace builds. */
        (void)now_ms;
        (void)first_ms;
        MLT_DIAG("video preroll feed_enabled generation=%llu queued_access_units=%u first_au_seen=%d first_to_feed_ms=%llu mono_ms=%llu",
                 (unsigned long long)generation, queued, first_ms != 0,
                 (unsigned long long)(first_ms && now_ms >= first_ms ? now_ms - first_ms : 0),
                 (unsigned long long)now_ms);
    }
}
uint64_t VidEsplus_GetTransportGeneration(void)
{
    uint64_t generation;
    pthread_mutex_lock(&s_video_transport_mutex);
    generation = s_video_transport_generation;
    pthread_mutex_unlock(&s_video_transport_mutex);
    return generation;
}
void VidEsplus_BeginSeek(void)
{
    uint64_t generation;
    pthread_mutex_lock(&s_video_transport_mutex);
    if (!s_video_transport_running || s_video_transport_stopping) {
        pthread_mutex_unlock(&s_video_transport_mutex);
        return;
    }
    s_video_transport_transitioning = 1;
    s_video_preroll_state = VIDEO_PREROLL_CANCELLED;
    pthread_cond_broadcast(&s_video_transport_cond);
    /* Do not hold the transport mutex while entering the independent pacing
     * synchronization domain. Wake a paced submit before waiting for it to
     * clear submit_inflight, avoiding a seek/pacing circular wait. */
    pthread_mutex_unlock(&s_video_transport_mutex);

    esplus_frame_pacing_cancel_waiters();

    pthread_mutex_lock(&s_video_transport_mutex);
    while (s_video_transport_producers != 0 || s_video_transport_submit_inflight)
        pthread_cond_wait(&s_video_transport_cond, &s_video_transport_mutex);
    generation = s_video_transport_generation;
    pthread_mutex_unlock(&s_video_transport_mutex);
    MLT_DIAG("video transport seek transition quiesced generation=%llu",
             (unsigned long long)generation);
    (void)generation; /* MLT_DIAG compiles away when native tracing is disabled. */
}

void VidEsplus_EndSeek(int accepted)
{
    uint64_t generation;
    int invalidate_baseline = 0;

    pthread_mutex_lock(&s_video_transport_mutex);
    if (s_video_transport_running && !s_video_transport_stopping) {
        if (accepted) {
            ++s_video_transport_generation;
            invalidate_baseline = 1;
            /* Keep the consumer behind the transition barrier until the
             * previous pacing baseline has been invalidated. */
        } else {
            s_video_transport_transitioning = 0;
            s_video_preroll_state = esplus_video_feed_enabled()
                ? VIDEO_PREROLL_FEED_ENABLED
                : (s_video_preroll_notified ? VIDEO_PREROLL_READY : VIDEO_PREROLL_COLLECTING);
            pthread_cond_broadcast(&s_video_transport_cond);
        }
    }
    generation = s_video_transport_generation;
    pthread_mutex_unlock(&s_video_transport_mutex);

    /* A rejected seek keeps the prior baseline; only a committed seek starts
     * a new pacing epoch. Do this outside the transport lock, while the
     * transition barrier still prevents a new-generation submit. */
    if (invalidate_baseline) {
        esplus_frame_pacing_invalidate();

        pthread_mutex_lock(&s_video_transport_mutex);
        if (s_video_transport_running && !s_video_transport_stopping) {
            s_video_preroll_state = esplus_video_feed_enabled()
                ? VIDEO_PREROLL_FEED_ENABLED
                : (s_video_preroll_notified ? VIDEO_PREROLL_READY : VIDEO_PREROLL_COLLECTING);
            s_video_transport_transitioning = 0;
            pthread_cond_broadcast(&s_video_transport_cond);
        }
        generation = s_video_transport_generation;
        pthread_mutex_unlock(&s_video_transport_mutex);
    }

    MLT_DIAG("video transport seek transition %s generation=%llu",
             accepted ? "committed" : "aborted",
             (unsigned long long)generation);
    (void)generation; /* MLT_DIAG compiles away when native tracing is disabled. */
}

void VidEsplus_CancelPlayerRebuild(void)
{
    __atomic_store_n(&s_video_player_rebuilding, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_video_rebuild_reset_pending, 0, __ATOMIC_RELEASE);
}

void VidEsplus_BeginPlayerRebuild(void)
{
    __atomic_store_n(&s_video_player_rebuilding, 1, __ATOMIC_RELEASE);
    video_transport_pause();
}

void VidEsplus_CompletePlayerRebuild(void)
{
    __atomic_store_n(&s_video_player_rebuilding, 0, __ATOMIC_RELEASE);
    video_transport_resume();
    MLT_DIAG("video transport resumed after replacement ESPlus prepare request");
}

/* A rebuilt ESPlus player owns a new transparent overlay window. */
void VidEsplus_ResetAfterPlayerRebuild(void)
{
    __atomic_store_n(&s_first_video_submit_accepted, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&esplus_stats.video_format, (uint32_t)s_video_format, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.video_width, (uint32_t)s_video_width, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.video_height, (uint32_t)s_video_height, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.video_fps, (uint32_t)s_fps, __ATOMIC_RELAXED);
    __atomic_store_n(&s_video_rebuild_reset_pending, 1, __ATOMIC_RELEASE);
    /* Keep the feeder paused until the replacement player has its streams registered and prepare requested. */
    MLT_DIAG("video overlay and stream metadata restored after ESPlus player rebuild");
}

static void record_host_latency(uint32_t latency)
{
    uint32_t count = __atomic_load_n(&esplus_stats.host_latency_count, __ATOMIC_RELAXED);
    uint32_t current;
    if (count == 0) {
        __atomic_store_n(&esplus_stats.host_latency_min, latency, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.host_latency_max, latency, __ATOMIC_RELAXED);
    } else {
        current = __atomic_load_n(&esplus_stats.host_latency_min, __ATOMIC_RELAXED);
        while (latency < current && !__atomic_compare_exchange_n(
            &esplus_stats.host_latency_min, &current, latency, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
        current = __atomic_load_n(&esplus_stats.host_latency_max, __ATOMIC_RELAXED);
        while (latency > current && !__atomic_compare_exchange_n(
            &esplus_stats.host_latency_max, &current, latency, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    }
    __atomic_fetch_add(&esplus_stats.host_latency_total, (uint64_t)latency, __ATOMIC_RELAXED);
    __atomic_fetch_add(&esplus_stats.host_latency_count, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&esplus_stats.host_latency_window_total, (uint64_t)latency, __ATOMIC_RELAXED);
    __atomic_fetch_add(&esplus_stats.host_latency_window_count, 1, __ATOMIC_RELAXED);
    current = __atomic_load_n(&esplus_stats.host_latency_window_min, __ATOMIC_RELAXED);
    while (latency < current && !__atomic_compare_exchange_n(
        &esplus_stats.host_latency_window_min, &current, latency, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    current = __atomic_load_n(&esplus_stats.host_latency_window_max, __ATOMIC_RELAXED);
    while (latency > current && !__atomic_compare_exchange_n(
        &esplus_stats.host_latency_window_max, &current, latency, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
}

static void capture_h264_level(const uint8_t *data, size_t length)
{
    size_t i;
    if (!data || length < 7) return;
    for (i = 0; i + 6 < length; ++i) {
        size_t nal;
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1)
            nal = i + 3;
        else if (i + 7 < length && data[i] == 0 && data[i + 1] == 0 &&
                 data[i + 2] == 0 && data[i + 3] == 1)
            nal = i + 4;
        else
            continue;
        if ((data[nal] & 0x1f) == 7 && nal + 3 < length) {
            __atomic_store_n(&esplus_stats.h264_level_idc, data[nal + 3], __ATOMIC_RELAXED);
            return;
        }
    }
}

/* Payload buffers grow only while exclusively leased by the producer. */


/*
 * Sunshine carries mastering-display and content-light metadata separately
 * from the HEVC access units. Add the corresponding prefix SEI only when the
 * bitstream does not already contain it. This is shared by ESPlus SET and ADD.
 */

static int find_annexb_start_code(const uint8_t *data, size_t length,
                                  size_t from, size_t *offset, size_t *code_len)
{
    size_t i;
    if (!data || !offset || !code_len || from >= length) return 0;
    for (i = from; i + 3 <= length; ++i) {
        if (data[i] != 0 || data[i + 1] != 0) continue;
        if (data[i + 2] == 1) {
            *offset = i; *code_len = 3; return 1;
        }
        if (i + 4 <= length && data[i + 2] == 0 && data[i + 3] == 1) {
            *offset = i; *code_len = 4; return 1;
        }
    }
    return 0;
}

static int parse_hevc_sei_nal(const uint8_t *nal, size_t length,
                              int *has_mdcv, int *has_cll)
{
    uint8_t *rbsp;
    size_t rbsp_len = 0, i, pos, payload_end;
    unsigned zero_count = 0;
    int valid = 0;
    if (!nal || length < 3) return 0;
    {
        unsigned type = (nal[0] >> 1) & 0x3f;
        if (type != 39 && type != 40) return 0;
    }
    rbsp = malloc(length);
    if (!rbsp) return 0;
    for (i = 2; i < length; ++i) {
        uint8_t value = nal[i];
        if (zero_count >= 2 && value == 3 && i + 1 < length && nal[i + 1] <= 3) {
            zero_count = 0;
            continue;
        }
        rbsp[rbsp_len++] = value;
        zero_count = value == 0 ? zero_count + 1 : 0;
    }
    /* Annex-B trailing_zero_8bits may follow rbsp_trailing_bits. */
    while (rbsp_len && rbsp[rbsp_len - 1] == 0) --rbsp_len;
    if (!rbsp_len || rbsp[rbsp_len - 1] != 0x80) goto done;
    payload_end = rbsp_len - 1;
    pos = 0;
    while (pos < payload_end) {
        size_t payload_type = 0, payload_size = 0;
        unsigned value;
        do {
            if (pos >= payload_end) goto done;
            value = rbsp[pos++];
            if (payload_type > SIZE_MAX - value) goto done;
            payload_type += value;
        } while (value == 0xff);
        do {
            if (pos >= payload_end) goto done;
            value = rbsp[pos++];
            if (payload_size > SIZE_MAX - value) goto done;
            payload_size += value;
        } while (value == 0xff);
        if (payload_size > payload_end - pos) goto done;
        if (payload_type == 137 && payload_size >= 24) *has_mdcv = 1;
        if (payload_type == 144 && payload_size >= 4) *has_cll = 1;
        pos += payload_size;
    }
    valid = pos == payload_end;
done:
    free(rbsp);
    return valid;
}

static void sei_append_value(uint8_t *out, size_t *length, size_t value)
{
    while (value >= 255) { out[(*length)++] = 0xff; value -= 255; }
    out[(*length)++] = (uint8_t)value;
}

static void sei_append_be16(uint8_t *out, size_t *length, uint16_t value)
{
    out[(*length)++] = (uint8_t)(value >> 8);
    out[(*length)++] = (uint8_t)value;
}

static void sei_append_be32(uint8_t *out, size_t *length, uint32_t value)
{
    out[(*length)++] = (uint8_t)(value >> 24);
    out[(*length)++] = (uint8_t)(value >> 16);
    out[(*length)++] = (uint8_t)(value >> 8);
    out[(*length)++] = (uint8_t)value;
}

static size_t build_hevc_hdr_sei(const SS_HDR_METADATA *metadata,
                                 int add_mdcv, int add_cll, uint8_t *nal)
{
    uint8_t rbsp[64];
    size_t rbsp_len = 0, nal_len = 0, i;
    unsigned zero_count = 0;
    static const unsigned primary_order[3] = { 1, 2, 0 };
    if (add_mdcv) {
        sei_append_value(rbsp, &rbsp_len, 137);
        sei_append_value(rbsp, &rbsp_len, 24);
        for (i = 0; i < 3; ++i) {
            unsigned index = primary_order[i];
            sei_append_be16(rbsp, &rbsp_len, metadata->displayPrimaries[index].x);
            sei_append_be16(rbsp, &rbsp_len, metadata->displayPrimaries[index].y);
        }
        sei_append_be16(rbsp, &rbsp_len, metadata->whitePoint.x);
        sei_append_be16(rbsp, &rbsp_len, metadata->whitePoint.y);
        sei_append_be32(rbsp, &rbsp_len, metadata->maxDisplayLuminance);
        sei_append_be32(rbsp, &rbsp_len, metadata->minDisplayLuminance);
    }
    if (add_cll) {
        sei_append_value(rbsp, &rbsp_len, 144);
        sei_append_value(rbsp, &rbsp_len, 4);
        sei_append_be16(rbsp, &rbsp_len, metadata->maxContentLightLevel);
        sei_append_be16(rbsp, &rbsp_len, metadata->maxFrameAverageLightLevel);
    }
    rbsp[rbsp_len++] = 0x80;
    nal[nal_len++] = 0; nal[nal_len++] = 0; nal[nal_len++] = 0; nal[nal_len++] = 1;
    nal[nal_len++] = 0x4e; nal[nal_len++] = 0x01; /* HEVC prefix SEI, temporal_id_plus1=1 */
    for (i = 0; i < rbsp_len; ++i) {
        uint8_t value = rbsp[i];
        if (zero_count >= 2 && value <= 3) {
            nal[nal_len++] = 3;
            zero_count = 0;
        }
        nal[nal_len++] = value;
        zero_count = value == 0 ? zero_count + 1 : 0;
    }
    return nal_len;
}

static int supplement_hevc_hdr_metadata(uint8_t **data, size_t *length,
                                        size_t *capacity,
                                        const SS_HDR_METADATA *metadata,
                                        int is_idr)
{
    size_t first_offset, first_len, search, first_vcl = SIZE_MAX;
    int found_mdcv = 0, found_cll = 0, add_mdcv, add_cll;
    uint8_t sei[80];
    size_t sei_len;
    if (is_idr) {
        s_hevc_mdcv_available = 0;
        s_hevc_cll_available = 0;
        s_hevc_sei_inspection_failed = 0;
    }
    if (s_hevc_sei_inspection_failed) return 0;
    if (!*length || !find_annexb_start_code(*data, *length, 0, &first_offset, &first_len)) {
        s_hevc_sei_inspection_failed = 1;
        return 0;
    }
    (void)first_len;
    search = first_offset;
    while (search < *length) {
        size_t start, code_len, nal_offset, next_start, next_len, nal_end;
        int has_next;
        unsigned type;
        if (!find_annexb_start_code(*data, *length, search, &start, &code_len)) break;
        nal_offset = start + code_len;
        if (nal_offset + 2 > *length) { s_hevc_sei_inspection_failed = 1; return 0; }
        has_next = find_annexb_start_code(*data, *length, nal_offset + 2, &next_start, &next_len);
        nal_end = has_next ? next_start : *length;
        if (nal_end < nal_offset + 2) { s_hevc_sei_inspection_failed = 1; return 0; }
        type = ((*data)[nal_offset] >> 1) & 0x3f;
        if (type == 39 || type == 40) {
            if (!parse_hevc_sei_nal(*data + nal_offset, nal_end - nal_offset,
                                    &found_mdcv, &found_cll)) {
                s_hevc_sei_inspection_failed = 1;
                return 0;
            }
        } else if (type <= 31 && first_vcl == SIZE_MAX) {
            first_vcl = start;
        }
        if (!has_next) break;
        search = next_start;
    }
    s_hevc_mdcv_available |= found_mdcv;
    s_hevc_cll_available |= found_cll;
    add_mdcv = !s_hevc_mdcv_available &&
               metadata->displayPrimaries[0].x != 0 &&
               metadata->maxDisplayLuminance != 0;
    add_cll = !s_hevc_cll_available &&
              (metadata->maxContentLightLevel != 0 ||
               metadata->maxFrameAverageLightLevel != 0);
    if ((!add_mdcv && !add_cll) || first_vcl == SIZE_MAX) return 0;
    sei_len = build_hevc_hdr_sei(metadata, add_mdcv, add_cll, sei);
    if (*length > SIZE_MAX - sei_len) return -1;
    if (*length + sei_len > *capacity) {
        size_t new_capacity = *capacity ? *capacity : VIDEO_TRANSPORT_INITIAL_BUFFER_SIZE;
        uint8_t *new_data;
        while (new_capacity < *length + sei_len) {
            if (new_capacity > SIZE_MAX / 2) { new_capacity = *length + sei_len; break; }
            new_capacity *= 2;
        }
        new_data = realloc(*data, new_capacity);
        if (!new_data) return -1;
        *data = new_data;
        *capacity = new_capacity;
    }
    memmove(*data + first_vcl + sei_len, *data + first_vcl, *length - first_vcl);
    memcpy(*data + first_vcl, sei, sei_len);
    *length += sei_len;
    if (add_mdcv) s_hevc_mdcv_available = 1;
    if (add_cll) s_hevc_cll_available = 1;
    return (add_mdcv ? 1 : 0) | (add_cll ? 2 : 0);
}


static int VidDecSetup_(int videoFormat, int width, int height,
                        int redrawRate, void *context, int drFlags)
{
    wmp_esplus_video_mime_e mime;
    wmp_esplus_video_info_t info;
    int result;

    (void)context;
    (void)drFlags;
    VLOG("setup begin fmt=0x%x %dx%d@%d\n", videoFormat, width, height, redrawRate);
    MLT("video setup fmt=0x%x %dx%d@%d", videoFormat, width, height, redrawRate);
    s_fps = redrawRate > 0 ? redrawRate : 60;
    s_video_format = videoFormat;
    s_video_width = width;
    s_video_height = height;
    s_hevc_mdcv_available = 0;
    s_hevc_cll_available = 0;
    s_hevc_sei_inspection_failed = 0;
    s_hevc_hdr_status_logged = 0;
    __atomic_store_n(&esplus_stats.video_format, (uint32_t)videoFormat, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.video_hdr_active, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.video_width, (uint32_t)width, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.video_height, (uint32_t)height, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.video_fps, (uint32_t)s_fps, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.h264_level_idc, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.video_bytes_received, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.audio_codec, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.audio_channels, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.audio_sample_rate, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.audio_bytes_received, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.video_frames_received, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.video_frames_decoded, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.video_frames_rendered, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.video_total_frames, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.video_network_dropped_frames, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.total_reassembly_us, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.total_decode_us, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.total_render_us, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.host_latency_total, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.host_latency_count, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.host_latency_min, UINT32_MAX, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.host_latency_max, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.host_latency_window_total, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.host_latency_window_count, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.host_latency_window_min, UINT32_MAX, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.host_latency_window_max, 0, __ATOMIC_RELAXED);

    if (videoFormat & VIDEO_FORMAT_MASK_H264)
        mime = WMP_ESPLUS_VIDEO_MIME_H264;
    else if (videoFormat & VIDEO_FORMAT_MASK_H265)
        mime = WMP_ESPLUS_VIDEO_MIME_HEVC;
    else if (videoFormat & VIDEO_FORMAT_MASK_AV1)
        mime = WMP_ESPLUS_VIDEO_MIME_AV1;
    else {
        VLOG("unsupported videoFormat 0x%x\n", videoFormat);
        MLT("video setup -> -1 (format)");
        return -1;
    }

    VLOG("selected ESPlus video mime=%d; opening native player\n", (int)mime);
    if (!esplus_create_open()) {
        VLOG("setup failed: esplus_create_open returned false\n");
        MLT("video setup -> -1 (player)");
        return -1;
    }
    VLOG("creating video window for stream %dx%d\n", width, height);
    result = esplus_set_window(width, height);
    VLOG("video window result=%d\n", result);
    mldiag_player("win", result);
    if (result != 0) {
        MLT("video setup -> -1 (window)");
        return -1;
    }

    memset(&info, 0, sizeof(info));
    info.mime_type = mime;
    info.width = (uint32_t)width;
    info.height = (uint32_t)height;
    /* ADD fields */
    info.max_width = (uint32_t)width;
    info.max_height = (uint32_t)height;
    info.frame_rate_num = (uint32_t)s_fps;
    info.frame_rate_den = 1;
    /* SET fields */
    info.stride = (uint32_t)width;
    info.slice_height = (uint32_t)height;
    info.frame_rate = (uint32_t)s_fps;
    info.interlaced = 0;

    VLOG("registering video stream mime=%d size=%ux%u fps=%u\n",
         (int)mime, info.width, info.height, info.frame_rate);
    MLT_DIAG("VidDecSetup calling esplus_set_video_info");
    result = esplus_set_video_info(&info);
    MLT_DIAG("VidDecSetup esplus_set_video_info RETURN result=%d", result);
    VLOG("video stream registration result=%d\n", result);
    MLT("video stream registration mime=%d -> %d", (int)mime, result);
    if (result != 0) {
        VLOG("video stream registration failed: %d\n", result);
        return -1;
    }

    if (!esplus_video_payload_copy_verified()) {
        VLOG("setup failed: selected ESPlus ABI has no verified synchronous payload copy; asynchronous pool reuse is unsafe\n");
        MLT("video transport refused: selected ESPlus ABI is not the audited SET family");
        return -1;
    }

    if (video_transport_start() != 0) {
        VLOG("setup failed: asynchronous video transport initialization\n");
        return -1;
    }

    VLOG("setup %dx%d@%d fmt=0x%x\n", width, height, s_fps, videoFormat);
    return 0;
}

static void VidDecStart(void)
{
    MLT_DIAG("VidDecStart ENTER");
    VLOG("decoder start: requesting ESPlus prepare\n");
    MLT("video start");
    s_base_pts_us = 0;
    s_have_base = 0;
    s_video_units = 0;
    __atomic_store_n(&s_first_video_submit_accepted, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_rebuilt_waiting_for_idr, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_video_rebuild_reset_pending, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_video_player_rebuilding, 0, __ATOMIC_RELEASE);
    s_last_frame_number = 0;
    s_have_frame_number = 0;
    /* Reset first, then establish the common PTS origin before either stream
     * starts feeding. Audio preroll must not wait for accepted video. */
    esplus_stream_clock_reset();
    esplus_stream_clock_start();
    switch (esplus_lat_mode()) {
    case ESPLUS_LAT_NUDGE:
        MLT("Stage-1 video transport: effective latency mode=NUDGE (bounded PTS correction enabled); arrival-time substitution disabled");
        break;
    case ESPLUS_LAT_ARRIVAL:
        MLT("Stage-1 video transport: effective latency mode=ARRIVAL (arrival-time PTS substitution enabled); NUDGE disabled");
        break;
    default:
        MLT("Stage-1 video transport: effective latency mode=OFF (source-relative PTS preserved); NUDGE and arrival-time substitution disabled");
        break;
    }
    if (esplus_cfg.drop_after_ms == 0)
        MLT("Stage-1 frame shedding disabled (drop_after_ms=0)");
    else
        MLT("Stage-1 frame shedding threshold configured drop_after_ms=%d", esplus_cfg.drop_after_ms);
    {
        int prepare_rc = esplus_prepare();
        MLT_DIAG("VidDecStart esplus_prepare RETURN rc=%d", prepare_rc);
        VLOG("ESPlus prepare request returned %d\n", prepare_rc);
    }
}

static void VidDecStop(void)
{
    __atomic_store_n(&esplus_stats.video_hdr_active, 0, __ATOMIC_RELAXED);
}

static void VidDecCleanup(void)
{
    VLOG("video renderer cleanup\n");
    MLT("video cleanup");
    video_transport_stop();
    esplus_close();
    __atomic_store_n(&s_rebuilt_waiting_for_idr, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&esplus_stats.video_hdr_active, 0, __ATOMIC_RELAXED);
}

static int VidDecSetup(int videoFormat, int width, int height,
                       int redrawRate, void *context, int drFlags)
{
    MLT_DIAG("VidDecSetup callback ENTER fmt=0x%x %dx%d@%d", videoFormat, width, height, redrawRate);
    int rc = VidDecSetup_(videoFormat, width, height, redrawRate, context, drFlags);
    MLT_DIAG("VidDecSetup_ RETURN rc=%d", rc);
    if (rc != 0) esplus_close();   /* Common C skips cleanup when setup fails. */
    VLOG("setup complete rc=%d\n", rc);
    mldiag_video_setup(videoFormat, width, height, redrawRate, rc);
    MLT_DIAG("VidDecSetup callback EXIT rc=%d", rc);
    return rc;
}

static int capture_timing_latency_us(uint64_t host_timestamp_us,
                                     uint64_t client_timestamp_us,
                                     int64_t host_minus_client_offset_us,
                                     uint64_t *latency_us)
{
    uint64_t host_timestamp_on_client_clock_us;
    if (!latency_us || host_timestamp_us == 0) return 0;
    if (host_minus_client_offset_us >= 0) {
        uint64_t offset_us = (uint64_t)host_minus_client_offset_us;
        if (host_timestamp_us < offset_us) return 0;
        host_timestamp_on_client_clock_us = host_timestamp_us - offset_us;
    } else {
        uint64_t offset_magnitude_us = (uint64_t)(-(host_minus_client_offset_us + 1)) + 1;
        if (host_timestamp_us > UINT64_MAX - offset_magnitude_us) return 0;
        host_timestamp_on_client_clock_us = host_timestamp_us + offset_magnitude_us;
    }
    if (client_timestamp_us < host_timestamp_on_client_clock_us) return 0;
    *latency_us = client_timestamp_us - host_timestamp_on_client_clock_us;
    return 1;
}

static void atomic_add_u64_saturating(volatile uint64_t *target, uint64_t value)
{
    uint64_t current = __atomic_load_n(target, __ATOMIC_RELAXED);
    for (;;) {
        uint64_t next = UINT64_MAX - current < value ? UINT64_MAX : current + value;
        if (__atomic_compare_exchange_n(target, &current, next, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            return;
    }
}

static void record_capture_timing_latency(uint64_t latency_us)
{
    uint64_t current;
    atomic_add_u64_saturating(&esplus_stats.capture_timing_window_total_us, latency_us);
    current = __atomic_load_n(&esplus_stats.capture_timing_window_min_us, __ATOMIC_RELAXED);
    while (latency_us < current && !__atomic_compare_exchange_n(
        &esplus_stats.capture_timing_window_min_us, &current, latency_us, 0,
        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    current = __atomic_load_n(&esplus_stats.capture_timing_window_max_us, __ATOMIC_RELAXED);
    while (latency_us > current && !__atomic_compare_exchange_n(
        &esplus_stats.capture_timing_window_max_us, &current, latency_us, 0,
        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    __atomic_fetch_add(&esplus_stats.capture_timing_window_count, 1, __ATOMIC_RELAXED);
}

static int VidDecSubmit(PDECODE_UNIT du)
{
    video_payload_buffer_t *payload = NULL;
    video_transport_entry_t entry;
    uint32_t payload_index = 0;
    uint64_t transport_generation = 0;
    size_t offset = 0;
    uint64_t pts_ns;
    const int collect_stats = __atomic_load_n(&esplus_performance_stats_enabled, __ATOMIC_ACQUIRE);

    if (__atomic_exchange_n(&s_video_rebuild_reset_pending, 0, __ATOMIC_ACQ_REL)) {
        __atomic_store_n(&s_rebuilt_waiting_for_idr, 1, __ATOMIC_RELEASE);
        s_video_units = 0;
        s_last_frame_number = 0;
        s_have_frame_number = 0;
        s_hevc_mdcv_available = 0;
        s_hevc_cll_available = 0;
        s_hevc_sei_inspection_failed = 0;
        s_hevc_hdr_status_logged = 0;
    }
    if (__atomic_load_n(&s_video_player_rebuilding, __ATOMIC_ACQUIRE))
        return DR_OK;
    if (__atomic_load_n(&s_video_transport_fatal, __ATOMIC_ACQUIRE))
        return DR_FATAL;

    ++s_video_units;
    if (s_video_units == 1)
        MLT_DIAG("VidDecSubmit FIRST decode unit ENTER type=%d bytes=%d frame=%u",
                 du->frameType, du->fullLength, du->frameNumber);

    /* Measure host timestamp to entry of the renderer callback. This is not
     * ESPlus decode-completion or physical display latency. */
    if (collect_stats && __atomic_load_n(&esplus_performance_stats_enabled, __ATOMIC_ACQUIRE) &&
        du->hostCaptureTimeUs != 0) {
        CAPTURE_TIMING_INFO timing_info = {0};
        uint64_t latency_us;
        if (LiGetCaptureTimingInfo(&timing_info) && timing_info.supported &&
            timing_info.synchronized &&
            capture_timing_latency_us(du->hostCaptureTimeUs, LiGetMicroseconds(),
                                      timing_info.clockOffsetUs, &latency_us))
            record_capture_timing_latency(latency_us);
    }
    if (collect_stats && __atomic_load_n(&esplus_performance_stats_enabled, __ATOMIC_ACQUIRE)) {
        __atomic_fetch_add(&esplus_stats.video_frames_received, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&esplus_stats.video_total_frames, 1, __ATOMIC_RELAXED);
    }
    if (collect_stats && __atomic_load_n(&esplus_performance_stats_enabled, __ATOMIC_ACQUIRE)) {
        if (!s_have_frame_number) {
            s_last_frame_number = du->frameNumber;
            s_have_frame_number = 1;
        } else if ((uint32_t)du->frameNumber > s_last_frame_number) {
            uint32_t missing = du->frameNumber - s_last_frame_number - 1;
            if (missing) {
                __atomic_fetch_add(&esplus_stats.video_network_dropped_frames, missing, __ATOMIC_RELAXED);
                __atomic_fetch_add(&esplus_stats.video_total_frames, missing, __ATOMIC_RELAXED);
            }
            s_last_frame_number = du->frameNumber;
        } else {
            s_last_frame_number = du->frameNumber;
        }
    } else {
        s_have_frame_number = 0;
    }
    mldiag_video_du(du->frameType == FRAME_TYPE_IDR);

    if (__atomic_load_n(&s_rebuilt_waiting_for_idr, __ATOMIC_ACQUIRE) &&
        du->frameType != FRAME_TYPE_IDR)
        return DR_NEED_IDR;

    if (esplus_need_idr() && du->frameType != FRAME_TYPE_IDR)
        return DR_NEED_IDR;

    if (du->fullLength <= 0)
        return DR_FATAL;

    if (video_transport_acquire(&payload_index, &payload, &transport_generation) != 0) {
        if (__atomic_load_n(&s_video_transport_fatal, __ATOMIC_ACQUIRE))
            return DR_FATAL;
        return DR_OK; /* concurrent rebuild/teardown; no packet is published */
    }

    if (ensure_payload_capacity(payload, (size_t)du->fullLength) != 0) {
        __atomic_store_n(&s_video_transport_fatal, 1, __ATOMIC_RELEASE);
        video_transport_abort_producer(payload_index);
        return DR_FATAL;
    }

    for (PLENTRY part = du->bufferList; part; part = part->next) {
        if (part->length < 0 || (part->length > 0 && !part->data) ||
            (size_t)part->length > (size_t)du->fullLength - offset) {
            video_transport_abort_producer(payload_index);
            __atomic_store_n(&s_video_transport_fatal, 1, __ATOMIC_RELEASE);
            return DR_FATAL;
        }
        memcpy(payload->data + offset, part->data, (size_t)part->length);
        offset += (size_t)part->length;
    }
    if (offset != (size_t)du->fullLength) {
        video_transport_abort_producer(payload_index);
        __atomic_store_n(&s_video_transport_fatal, 1, __ATOMIC_RELEASE);
        return DR_FATAL;
    }

    /*
     * Sunshine carries mastering-display and content-light metadata separately
     * from the HEVC access units. Supplement only missing SEI messages.
     */
    if (du->hdrActive &&
        (__atomic_load_n(&esplus_stats.video_format, __ATOMIC_RELAXED) & VIDEO_FORMAT_H265_MAIN10)) {
        SS_HDR_METADATA hdr_metadata;
        if (LiGetHdrMetadata(&hdr_metadata)) {
            int hdr_result = supplement_hevc_hdr_metadata(
                &payload->data, &offset, &payload->capacity, &hdr_metadata,
                du->frameType == FRAME_TYPE_IDR);
            if (hdr_result < 0) {
                VLOG("HDR metadata fallback: unable to grow HEVC access unit; terminating stream\n");
                video_transport_abort_producer(payload_index);
                __atomic_store_n(&s_video_transport_fatal, 1, __ATOMIC_RELEASE);
                return DR_FATAL;
            }
            if (!s_hevc_hdr_status_logged) {
                VLOG("HDR metadata fallback: MDCV=%s, CLL=%s, inserted=%s%s\n",
                     s_hevc_mdcv_available ? "available" : "missing",
                     s_hevc_cll_available ? "available" : "missing",
                     (hdr_result & 1) ? "MDCV" : "",
                     (hdr_result & 2) ? (hdr_result & 1 ? "+CLL" : "CLL") : "");
                s_hevc_hdr_status_logged = 1;
            }
        }
    }

    if (collect_stats && __atomic_load_n(&esplus_performance_stats_enabled, __ATOMIC_ACQUIRE))
        __atomic_fetch_add(&esplus_stats.video_bytes_received, (uint64_t)offset, __ATOMIC_RELAXED);
    if (collect_stats && __atomic_load_n(&esplus_performance_stats_enabled, __ATOMIC_ACQUIRE) &&
        (__atomic_load_n(&esplus_stats.video_format, __ATOMIC_RELAXED) & VIDEO_FORMAT_MASK_H264))
        capture_h264_level(payload->data, offset);
    if (collect_stats && __atomic_load_n(&esplus_performance_stats_enabled, __ATOMIC_ACQUIRE)) {
        uint64_t decode_end_us = LiGetMicroseconds();
        if (du->enqueueTimeUs >= du->receiveTimeUs)
            __atomic_fetch_add(&esplus_stats.total_reassembly_us,
                du->enqueueTimeUs - du->receiveTimeUs, __ATOMIC_RELAXED);
        if (decode_end_us >= du->enqueueTimeUs)
            __atomic_fetch_add(&esplus_stats.total_decode_us,
                decode_end_us - du->enqueueTimeUs, __ATOMIC_RELAXED);
        __atomic_fetch_add(&esplus_stats.video_frames_decoded, 1, __ATOMIC_RELAXED);
        if (du->frameHostProcessingLatency > 0)
            record_host_latency((uint32_t)du->frameHostProcessingLatency);
    }

    if (!s_have_base) {
        s_base_pts_us = du->presentationTimeUs;
        s_have_base = 1;
    }
    /* Stage 1 transports the source presentation timeline unchanged:
     * no arrival-clock substitution and no latency/nudge PTS correction. */
    pts_ns = wmp_video_pts_from_source_us(
        du->presentationTimeUs, s_base_pts_us, 0);

    memset(&entry, 0, sizeof(entry));
    entry.buffer_index = payload_index;
    entry.generation = transport_generation;
    entry.frame_number = du->frameNumber;
    entry.enqueue_mono_ms = esplus_mono_ms();
    video_au_trace_begin(entry.enqueue_mono_ms);
    entry.packet.type = WMP_ESPLUS_STREAM_VIDEO;
    entry.packet.data = payload->data;
    entry.packet.size = (uint32_t)offset;
    entry.packet.pts_ns = pts_ns;
    entry.packet.duration_ns = 1000000000ull / (uint64_t)s_fps;
    entry.is_idr = du->frameType == FRAME_TYPE_IDR;
    entry.hdr_active = du->hdrActive != 0;
    entry.collect_stats = collect_stats &&
        __atomic_load_n(&esplus_performance_stats_enabled, __ATOMIC_ACQUIRE);
    entry.measure_submit_time = entry.collect_stats;

    {
        int enqueue_rc = video_transport_enqueue(payload_index, &entry);
        if (enqueue_rc < 0) return DR_FATAL;
        if (enqueue_rc == 0) return DR_OK;
    }

    if (s_video_units == 1)
        MLT_DIAG("VidDecSubmit FIRST decode unit queued size=%u pts_ns=%llu",
                 entry.packet.size, (unsigned long long)entry.packet.pts_ns);
    return DR_OK;
}

void VidEsplus_FillCallbacks(PDECODER_RENDERER_CALLBACKS cb)
{
    LiInitializeVideoCallbacks(cb);
    cb->setup = VidDecSetup;
    cb->start = VidDecStart;
    cb->stop = VidDecStop;
    cb->cleanup = VidDecCleanup;
    cb->submitDecodeUnit = VidDecSubmit;
    cb->capabilities = CAPABILITY_DIRECT_SUBMIT;
}
