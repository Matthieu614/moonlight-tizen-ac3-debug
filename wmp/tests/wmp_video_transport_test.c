#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../engine/mlclient/video_esplus.c"

int video_mock_init(void);
void video_mock_destroy(void);
void video_mock_release(void);
int video_mock_wait_bp(const struct timespec *deadline);
int video_mock_calls(void);
int video_mock_errors(void);


#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); goto fail; } } while (0)
#define TEST_TIMEOUT_MS 3000

typedef struct {
    uint32_t queue_depth;
    uint32_t buffers_inflight;
    uint32_t free_buffers;
    uint64_t generation;
    int transitioning;
    int stopping;
    int submit_inflight;
    int rebuilt_gate;
    int need_idr_gate;
} test_state_t;

static void get_state(test_state_t *state)
{
    pthread_mutex_lock(&s_video_transport_mutex);
    state->queue_depth = video_transport_queue_depth();
    state->buffers_inflight = __atomic_load_n(&esplus_stats.transport_buffers_inflight, __ATOMIC_ACQUIRE);
    state->free_buffers = s_video_free_count;
    state->generation = s_video_transport_generation;
    state->transitioning = s_video_transport_transitioning;
    state->stopping = s_video_transport_stopping;
    state->submit_inflight = s_video_transport_submit_inflight;
    state->rebuilt_gate = __atomic_load_n(&s_rebuilt_waiting_for_idr, __ATOMIC_ACQUIRE);
    state->need_idr_gate = esplus_need_idr();
    pthread_mutex_unlock(&s_video_transport_mutex);
}

static struct timespec deadline_after_ms(long ms)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ++ts.tv_sec;
        ts.tv_nsec -= 1000000000L;
    }
    return ts;
}

static int wait_state(int want_transition, int want_stopping, int want_idle)
{
    struct timespec deadline = deadline_after_ms(TEST_TIMEOUT_MS);
    struct timespec pause = {0, 1000000L};
    for (;;) {
        test_state_t s;
        get_state(&s);
        if ((!want_transition || s.transitioning) &&
            (!want_stopping || s.stopping) &&
            (!want_idle || (!s.submit_inflight && s.queue_depth == 0 &&
                            s.buffers_inflight == 0)))
            return 0;
        {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            if (now.tv_sec > deadline.tv_sec ||
                (now.tv_sec == deadline.tv_sec && now.tv_nsec >= deadline.tv_nsec))
                return -1;
        }
        nanosleep(&pause, NULL);
    }
}

typedef struct {
    uint64_t pts_ns;
    uint64_t generation;
    esplus_frame_pace_result_t result;
} pacing_thread_args_t;

static void *pacing_wait_thread(void *arg)
{
    pacing_thread_args_t *args = arg;
    args->result = esplus_frame_pace(args->pts_ns, args->generation);
    return NULL;
}

static int pace_anchor(uint64_t pts_ns)
{
    uint64_t generation;
    if (esplus_frame_pacing_get_generation(&generation) != 0) return -1;
    return esplus_frame_pace(pts_ns, generation) == ESPLUS_FRAME_PACE_COMPLETED ? 0 : -1;
}

static int wait_for_pacing_waiter(void)
{
    struct timespec deadline = deadline_after_ms(TEST_TIMEOUT_MS);
    struct timespec pause = {0, 1000000L};
    for (;;) {
        unsigned waiters = 0;
        struct timespec now;
        if (esplus_frame_pacing_test_snapshot(NULL, NULL, NULL, NULL, NULL, NULL, &waiters, NULL) != 0)
            return -1;
        if (waiters != 0) return 0;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec > deadline.tv_sec ||
            (now.tv_sec == deadline.tv_sec && now.tv_nsec >= deadline.tv_nsec))
            return -1;
        nanosleep(&pause, NULL);
    }
}

static int enqueue_idr_pts(uint64_t pts_ns);
static int enqueue_idr(void);

static int wait_for_queue_depth(uint32_t wanted)
{
    struct timespec deadline = deadline_after_ms(TEST_TIMEOUT_MS), pause = {0, 1000000L};
    for (;;) {
        test_state_t state;
        struct timespec now;
        get_state(&state);
        if (state.queue_depth >= wanted) return 0;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec > deadline.tv_sec || (now.tv_sec == deadline.tv_sec && now.tv_nsec >= deadline.tv_nsec)) return -1;
        nanosleep(&pause, NULL);
    }
}
static int run_preroll_gate(void)
{
    CHECK(video_transport_start() == 0);
    esplus_video_feed_test_set(0);
    pthread_mutex_lock(&s_video_transport_mutex);
    s_video_preroll_state = VIDEO_PREROLL_COLLECTING;
    pthread_mutex_unlock(&s_video_transport_mutex);
    CHECK(enqueue_idr() == 0 && enqueue_idr() == 0 && enqueue_idr() == 0);
    CHECK(wait_for_queue_depth(3) == 0);
    {
        int preroll_state;
        pthread_mutex_lock(&s_video_transport_mutex);
        preroll_state = s_video_preroll_state;
        pthread_mutex_unlock(&s_video_transport_mutex);
        CHECK(preroll_state == VIDEO_PREROLL_READY);
    }
    CHECK(video_mock_calls() == 0);
    esplus_video_feed_test_set(1);
    VidEsplus_NotifyVideoReady();
    {
        int preroll_state;
        pthread_mutex_lock(&s_video_transport_mutex);
        preroll_state = s_video_preroll_state;
        pthread_mutex_unlock(&s_video_transport_mutex);
        CHECK(preroll_state == VIDEO_PREROLL_FEED_ENABLED);
    }
    {
        struct timespec deadline = deadline_after_ms(TEST_TIMEOUT_MS);
        CHECK(video_mock_wait_bp(&deadline) == 0);
    }
    video_mock_release();
    CHECK(wait_state(0, 0, 1) == 0);
    CHECK(video_mock_calls() == 4);
    video_transport_stop();
    return 0;
fail:
    video_mock_release();
    video_transport_stop();
    return -1;
}


typedef struct { int stage, mask, stale_player, stale_transport, result; volatile int done; } watchdog_test_args_t;
static void *watchdog_test_thread(void *arg)
{
    watchdog_test_args_t *a = arg;
    a->result = esplus_prepare_watchdog_test_fire(a->stage, (unsigned)a->mask,
                                                   a->stale_player, a->stale_transport);
    __atomic_store_n(&a->done, 1, __ATOMIC_RELEASE);
    return NULL;
}
static int run_watchdog_case(const char *name, int stage, unsigned mask,
                             int stale_player, int stale_transport, int expected_terminal,
                             int expected_armed)
{
    int terminal;
    CHECK(video_transport_start() == 0);
    terminal = esplus_prepare_watchdog_test_fire(stage, mask, stale_player, stale_transport);
    CHECK(terminal == expected_terminal);
    CHECK(esplus_prepare_watchdog_test_is_armed() == expected_armed);
    CHECK(video_mock_errors() == (expected_terminal ? 1 : 0));
    if (expected_terminal) CHECK(wait_state(1, 0, 0) == 0);
    video_transport_stop();
    esplus_close();
    return 0;
fail:
    video_transport_stop();
    esplus_close();
    fprintf(stderr, "watchdog case failed: %s\n", name);
    return -1;
}
static int run_watchdog_prepare_inflight(void)
{
    pthread_t thread;
    watchdog_test_args_t args = {
        ESPLUS_TEST_WATCHDOG_PREPARE, 0, 0, 0, -1, 0
    };
    struct timespec deadline = deadline_after_ms(TEST_TIMEOUT_MS);
    struct timespec pause = {0, 1000000L};
    int thread_started = 0;
    CHECK(video_transport_start() == 0);
    esplus_prepare_watchdog_test_set_call_inflight(1);
    CHECK(pthread_create(&thread, NULL, watchdog_test_thread, &args) == 0);
    thread_started = 1;
    CHECK(wait_state(1, 0, 0) == 0);
    for (;;) {
        struct timespec now;
        if (esplus_prepare_watchdog_test_is_waiting_for_call()) break;
        clock_gettime(CLOCK_MONOTONIC, &now);
        CHECK(now.tv_sec < deadline.tv_sec ||
              (now.tv_sec == deadline.tv_sec && now.tv_nsec < deadline.tv_nsec));
        nanosleep(&pause, NULL);
    }
    CHECK(!__atomic_load_n(&args.done, __ATOMIC_ACQUIRE));
    esplus_prepare_watchdog_test_set_call_inflight(0);
    CHECK(pthread_join(thread, NULL) == 0);
    thread_started = 0;
    CHECK(args.result == 1);
    CHECK(__atomic_load_n(&args.done, __ATOMIC_ACQUIRE));
    CHECK(video_mock_errors() == 1);
    video_transport_stop();
    esplus_close();
    return 0;
fail:
    esplus_prepare_watchdog_test_set_call_inflight(0);
    if (thread_started) pthread_join(thread, NULL);
    video_transport_stop();
    esplus_close();
    return -1;
}

static int run_watchdog_close_submit_race(void)
{
    pthread_t thread;
    watchdog_test_args_t args = {
        ESPLUS_TEST_WATCHDOG_PREPARE, 0, 0, 0, -1, 0
    };
    test_state_t state;
    int thread_started = 0;
    CHECK(video_transport_start() == 0);
    CHECK(enqueue_idr() == 0);
    {
        struct timespec deadline = deadline_after_ms(TEST_TIMEOUT_MS);
        CHECK(video_mock_wait_bp(&deadline) == 0);
    }
    CHECK(pthread_create(&thread, NULL, watchdog_test_thread, &args) == 0);
    thread_started = 1;
    CHECK(wait_state(1, 0, 0) == 0);
    video_mock_release();
    CHECK(pthread_join(thread, NULL) == 0);
    thread_started = 0;
    CHECK(args.result == 1);
    get_state(&state);
    CHECK(state.submit_inflight == 0 && state.queue_depth == 0);
    CHECK(state.buffers_inflight == 0);
    CHECK(video_mock_calls() == 1);
    CHECK(video_mock_errors() == 1);
    video_transport_stop();
    esplus_close();
    return 0;
fail:
    video_mock_release();
    if (thread_started) pthread_join(thread, NULL);
    video_transport_stop();
    esplus_close();
    return -1;
}

static int run_pacing_cancel(void)
{
    pthread_t thread;
    pacing_thread_args_t args;
    uint64_t before_generation, after_generation, before_pts, after_pts;
    uint64_t before_clock, after_clock;
    int before_set, after_set;

    esplus_set_frame_pacing_enabled(1);
    esplus_frame_pacing_invalidate();
    CHECK(pace_anchor(1000000000ull) == 0);
    CHECK(esplus_frame_pacing_test_snapshot(&before_generation, &before_set,
          &before_pts, &before_clock, NULL, NULL, NULL, NULL) == 0);
    CHECK(before_set == 1 && before_pts == 1000000000ull);
    CHECK(esplus_frame_pacing_get_generation(&args.generation) == 0);
    args.pts_ns = 1015000000ull;
    args.result = ESPLUS_FRAME_PACE_ERROR;
    CHECK(pthread_create(&thread, NULL, pacing_wait_thread, &args) == 0);
    CHECK(wait_for_pacing_waiter() == 0);
    esplus_frame_pacing_cancel_waiters();
    CHECK(pthread_join(thread, NULL) == 0);
    CHECK(args.result == ESPLUS_FRAME_PACE_CANCELLED);
    CHECK(esplus_frame_pacing_test_snapshot(&after_generation, &after_set,
          &after_pts, &after_clock, NULL, NULL, NULL, NULL) == 0);
    CHECK(after_generation == before_generation + 1);
    CHECK(after_set == before_set && after_pts == before_pts &&
          after_clock == before_clock);
    esplus_set_frame_pacing_enabled(0);
    esplus_frame_pacing_invalidate();
    return 0;
fail:
    esplus_frame_pacing_cancel_waiters();
    esplus_set_frame_pacing_enabled(0);
    return -1;
}

static int run_seek_baseline(void)
{
    uint64_t generation, pts, clock_origin;
    uint64_t after_generation, after_pts, after_clock;
    int origin_set, after_set;

    esplus_set_frame_pacing_enabled(1);
    esplus_frame_pacing_invalidate();
    CHECK(video_transport_start() == 0);
    CHECK(pace_anchor(2000000000ull) == 0);
    CHECK(esplus_frame_pacing_test_snapshot(&generation, &origin_set,
          &pts, &clock_origin, NULL, NULL, NULL, NULL) == 0 && origin_set);

    /* Hold the consumer in a real monotonic pacing wait. BeginSeek must
     * cancel that wait before it waits for submit_inflight to drain. */
    CHECK(enqueue_idr_pts(2015000000ull) == 0);
    CHECK(wait_for_pacing_waiter() == 0);
    VidEsplus_BeginSeek();
    VidEsplus_EndSeek(0);
    CHECK(video_mock_calls() == 0);
    CHECK(esplus_frame_pacing_test_snapshot(&after_generation, &after_set,
          &after_pts, &after_clock, NULL, NULL, NULL, NULL) == 0);
    CHECK(after_set == 1 && after_generation == generation + 1);
    CHECK(after_pts == pts && after_clock == clock_origin);

    VidEsplus_BeginSeek();
    VidEsplus_EndSeek(1);
    CHECK(esplus_frame_pacing_test_snapshot(&after_generation, &after_set,
          &after_pts, &after_clock, NULL, NULL, NULL, NULL) == 0);
    CHECK(after_set == 0 && after_generation == generation + 3);
    video_transport_stop();
    esplus_set_frame_pacing_enabled(0);
    return 0;
fail:
    video_transport_stop();
    esplus_set_frame_pacing_enabled(0);
    return -1;
}

static int run_pacing_init_fallback(void)
{
    test_state_t state;

    esplus_frame_pacing_test_force_init_failure(1);
    esplus_set_frame_pacing_enabled(1);
    CHECK(video_transport_start() == 0);
    CHECK(enqueue_idr() == 0);
    {
        struct timespec deadline = deadline_after_ms(TEST_TIMEOUT_MS);
        CHECK(video_mock_wait_bp(&deadline) == 0);
    }
    CHECK(!esplus_frame_pacing_enabled());
    get_state(&state);
    CHECK(!state.stopping && !state.transitioning);
    CHECK(__atomic_load_n(&s_video_transport_fatal, __ATOMIC_ACQUIRE) == 0);
    CHECK(__atomic_load_n(&esplus_stats.transport_errors, __ATOMIC_ACQUIRE) == 0);
    CHECK(video_mock_calls() == 1);
    video_mock_release();
    CHECK(wait_state(0, 0, 1) == 0);
    CHECK(video_mock_calls() == 2);
    CHECK(video_mock_errors() == 0);
    video_transport_stop();
    esplus_set_frame_pacing_enabled(0);
    return 0;
fail:
    video_mock_release();
    video_transport_stop();
    esplus_set_frame_pacing_enabled(0);
    return -1;
}

static int run_pacing_runtime_fallback(void)
{
    test_state_t state;

    esplus_set_frame_pacing_enabled(1);
    esplus_frame_pacing_test_force_pace_error(1);
    CHECK(video_transport_start() == 0);
    CHECK(enqueue_idr() == 0);
    {
        struct timespec deadline = deadline_after_ms(TEST_TIMEOUT_MS);
        CHECK(video_mock_wait_bp(&deadline) == 0);
    }
    CHECK(!esplus_frame_pacing_enabled());
    get_state(&state);
    CHECK(!state.stopping && !state.transitioning);
    CHECK(__atomic_load_n(&s_video_transport_fatal, __ATOMIC_ACQUIRE) == 0);
    CHECK(__atomic_load_n(&esplus_stats.transport_errors, __ATOMIC_ACQUIRE) == 0);
    CHECK(video_mock_calls() == 1);
    video_mock_release();
    CHECK(wait_state(0, 0, 1) == 0);
    CHECK(video_mock_calls() == 2);
    CHECK(video_mock_errors() == 0);
    video_transport_stop();
    esplus_set_frame_pacing_enabled(0);
    return 0;
fail:
    video_mock_release();
    video_transport_stop();
    esplus_set_frame_pacing_enabled(0);
    return -1;
}

static int run_pacing_waits_for_playback_ready(void)
{
    uint64_t calls_before, calls_after;
    int origin_set;

    esplus_video_ready_test_set(0);
    esplus_set_frame_pacing_enabled(1);
    esplus_frame_pacing_invalidate();
    CHECK(video_transport_start() == 0);

    /* Startup traffic must reach ESPlus without entering the frame pacer. */
    CHECK(enqueue_idr_pts(10000000000ull) == 0);
    {
        struct timespec deadline = deadline_after_ms(TEST_TIMEOUT_MS);
        CHECK(video_mock_wait_bp(&deadline) == 0);
    }
    CHECK(esplus_frame_pacing_test_snapshot(NULL, NULL, NULL, NULL,
          NULL, NULL, NULL, &calls_before) == 0);
    CHECK(calls_before == 0);
    video_mock_release();
    CHECK(wait_state(0, 0, 1) == 0);
    CHECK(video_mock_calls() == 2);

    /* Once the native playback clock is ready, pacing starts and anchors
     * against the first post-startup access unit instead of the startup PTS. */
    esplus_video_ready_test_set(1);
    CHECK(enqueue_idr_pts(20000000000ull) == 0);
    CHECK(wait_state(0, 0, 1) == 0);
    CHECK(video_mock_calls() == 3);
    CHECK(esplus_frame_pacing_test_snapshot(NULL, &origin_set, NULL, NULL,
          NULL, NULL, NULL, &calls_after) == 0);
    CHECK(origin_set == 1 && calls_after == 1);

    CHECK(enqueue_idr_pts(20015000000ull) == 0);
    CHECK(wait_for_pacing_waiter() == 0);
    CHECK(wait_state(0, 0, 1) == 0);
    CHECK(video_mock_calls() == 4);
    CHECK(esplus_frame_pacing_test_snapshot(NULL, NULL, NULL, NULL,
          NULL, NULL, NULL, &calls_after) == 0);
    CHECK(calls_after == 2);
    CHECK(video_mock_errors() == 0);

    video_transport_stop();
    esplus_set_frame_pacing_enabled(0);
    esplus_video_ready_test_set(-1);
    return 0;
fail:
    video_mock_release();
    video_transport_stop();
    esplus_set_frame_pacing_enabled(0);
    esplus_video_ready_test_set(-1);
    return -1;
}

static int run_pacing_retry_once(void)
{
    uint64_t calls_before, calls_after;
    int origin_set;

    esplus_set_frame_pacing_enabled(1);
    esplus_frame_pacing_invalidate();
    CHECK(video_transport_start() == 0);
    CHECK(esplus_frame_pacing_test_snapshot(NULL, NULL, NULL, NULL, NULL, NULL,
          NULL, &calls_before) == 0);
    CHECK(enqueue_idr() == 0);
    {
        struct timespec deadline = deadline_after_ms(TEST_TIMEOUT_MS);
        CHECK(video_mock_wait_bp(&deadline) == 0);
    }
    CHECK(esplus_frame_pacing_test_snapshot(NULL, NULL, NULL, NULL, NULL, NULL,
          NULL, &calls_after) == 0);
    CHECK(calls_after == calls_before + 1);
    video_mock_release();
    CHECK(wait_state(0, 0, 1) == 0);
    CHECK(video_mock_calls() == 2);
    CHECK(esplus_frame_pacing_test_snapshot(NULL, &origin_set, NULL, NULL,
          NULL, NULL, NULL, &calls_after) == 0);
    CHECK(origin_set == 1 && calls_after == calls_before + 1);
    video_transport_stop();
    esplus_set_frame_pacing_enabled(0);
    return 0;
fail:
    video_mock_release();
    video_transport_stop();
    esplus_set_frame_pacing_enabled(0);
    return -1;
}

static int run_rebuild_stop_baseline(void)
{
    int origin_set;
    uint64_t generation, pts, clock_origin;

    esplus_set_frame_pacing_enabled(1);
    esplus_frame_pacing_invalidate();
    CHECK(video_transport_start() == 0);
    CHECK(pace_anchor(3000000000ull) == 0);
    video_transport_pause();
    CHECK(esplus_frame_pacing_test_snapshot(NULL, &origin_set, NULL, NULL, NULL, NULL, NULL, NULL) == 0);
    CHECK(origin_set == 0);
    video_transport_resume();
    CHECK(pace_anchor(4000000000ull) == 0);
    CHECK(esplus_frame_pacing_test_snapshot(&generation, &origin_set,
          &pts, &clock_origin, NULL, NULL, NULL, NULL) == 0 && origin_set);
    video_transport_stop();
    CHECK(esplus_frame_pacing_test_snapshot(NULL, &origin_set, NULL, NULL, NULL, NULL, NULL, NULL) == 0);
    CHECK(origin_set == 0);
    esplus_set_frame_pacing_enabled(0);
    return 0;
fail:
    video_transport_stop();
    esplus_set_frame_pacing_enabled(0);
    return -1;
}

static int enqueue_idr_pts(uint64_t pts_ns)
{
    uint32_t index;
    video_payload_buffer_t *payload;
    uint64_t generation;
    video_transport_entry_t entry;
    if (video_transport_acquire(&index, &payload, &generation) != 0) return -1;
    payload->data[0] = 0x65;
    memset(&entry, 0, sizeof(entry));
    entry.buffer_index = index;
    entry.generation = generation;
    entry.packet.type = WMP_ESPLUS_STREAM_VIDEO;
    entry.packet.data = payload->data;
    entry.packet.size = 1;
    entry.packet.pts_ns = pts_ns;
    entry.packet.duration_ns = 16666667;
    entry.is_idr = 1;
    return video_transport_enqueue(index, &entry) == 1 ? 0 : -1;
}

static int enqueue_idr(void)
{
    return enqueue_idr_pts(1000000);
}

static void *seek_thread(void *arg)
{
    (void)arg;
    VidEsplus_BeginSeek();
    return NULL;
}

static void *stop_thread(void *arg)
{
    (void)arg;
    video_transport_stop();
    return NULL;
}

static int run_seek(int accepted)
{
    pthread_t thread;
    test_state_t before, after;
    int started = 0;
    int seek_started = 0;
    get_state(&before);
    CHECK(video_transport_start() == 0);
    started = 1;
    __atomic_store_n(&s_rebuilt_waiting_for_idr, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&s_need_idr, 1, __ATOMIC_RELEASE);
    CHECK(enqueue_idr() == 0);
    {
        struct timespec deadline = deadline_after_ms(TEST_TIMEOUT_MS);
        CHECK(video_mock_wait_bp(&deadline) == 0);
    }
    CHECK(pthread_create(&thread, NULL, seek_thread, NULL) == 0);
    seek_started = 1;
    CHECK(wait_state(1, 0, 0) == 0);
    video_mock_release();
    CHECK(pthread_join(thread, NULL) == 0);
    VidEsplus_EndSeek(accepted);
    CHECK(wait_state(0, 0, 1) == 0);
    get_state(&after);
    CHECK(video_mock_calls() == 1);
    CHECK(after.submit_inflight == 0 && after.queue_depth == 0);
    CHECK(after.buffers_inflight == 0 && after.free_buffers == VIDEO_TRANSPORT_CAPACITY);
    CHECK(after.rebuilt_gate == 1 && after.need_idr_gate == 1);
    CHECK(video_mock_errors() == 0);
    CHECK(__atomic_load_n(&esplus_stats.video_frames_rendered, __ATOMIC_ACQUIRE) == 0);
    CHECK((accepted && after.generation == before.generation + 2) ||
          (!accepted && after.generation == before.generation + 1));
    CHECK(enqueue_idr() == 0);
    CHECK(wait_state(0, 0, 1) == 0);
    get_state(&after);
    CHECK(video_mock_calls() == 2);
    CHECK(after.rebuilt_gate == 0 && after.need_idr_gate == 0);
    CHECK(video_mock_errors() == 0);
    video_transport_stop();
    return 0;
fail:
    video_mock_release();
    if (seek_started) pthread_join(thread, NULL);
    if (started) video_transport_stop();
    return -1;
}

static int run_stop(void)
{
    pthread_t thread;
    int started = 0;
    int stop_started = 0;
    test_state_t state;
    CHECK(video_transport_start() == 0);
    started = 1;
    __atomic_store_n(&s_rebuilt_waiting_for_idr, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&s_need_idr, 1, __ATOMIC_RELEASE);
    CHECK(enqueue_idr() == 0);
    {
        struct timespec deadline = deadline_after_ms(TEST_TIMEOUT_MS);
        CHECK(video_mock_wait_bp(&deadline) == 0);
    }
    CHECK(pthread_create(&thread, NULL, stop_thread, NULL) == 0);
    stop_started = 1;
    CHECK(wait_state(1, 1, 0) == 0);
    video_mock_release();
    CHECK(pthread_join(thread, NULL) == 0);
    get_state(&state);
    CHECK(video_mock_calls() == 1);
    CHECK(state.submit_inflight == 0 && state.queue_depth == 0);
    CHECK(state.buffers_inflight == 0 && state.free_buffers == 0);
    CHECK(state.rebuilt_gate == 1 && state.need_idr_gate == 1);
    CHECK(video_mock_errors() == 0);
    return 0;
fail:
    video_mock_release();
    if (stop_started) pthread_join(thread, NULL);
    else if (started) video_transport_stop();
    return -1;
}


static int run_stale_idr(void)
{
    uint32_t index;
    video_payload_buffer_t *payload;
    uint64_t generation;
    video_transport_entry_t entry;
    test_state_t state;

    CHECK(video_transport_start() == 0);
    __atomic_store_n(&s_rebuilt_waiting_for_idr, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&s_need_idr, 1, __ATOMIC_RELEASE);
    CHECK(video_transport_acquire(&index, &payload, &generation) == 0);
    payload->data[0] = 0x65;
    memset(&entry, 0, sizeof(entry));
    entry.buffer_index = index;
    entry.generation = generation;
    entry.packet.type = WMP_ESPLUS_STREAM_VIDEO;
    entry.packet.data = payload->data;
    entry.packet.size = 1;
    entry.is_idr = 1;

    /* Simulate an epoch change after acquisition but before publication. */
    pthread_mutex_lock(&s_video_transport_mutex);
    ++s_video_transport_generation;
    pthread_mutex_unlock(&s_video_transport_mutex);
    CHECK(video_transport_enqueue(index, &entry) == 0);
    CHECK(wait_state(0, 0, 1) == 0);
    get_state(&state);
    CHECK(video_mock_calls() == 0);
    CHECK(state.rebuilt_gate == 1 && state.need_idr_gate == 1);
    CHECK(state.buffers_inflight == 0 &&
          state.free_buffers == VIDEO_TRANSPORT_CAPACITY);
    CHECK(video_mock_errors() == 0);
    video_transport_stop();
    return 0;
fail:
    video_transport_stop();
    return -1;
}


#define SPSC_STRESS_PACKETS 40u

static int enqueue_access_unit(uint64_t pts_ns, int is_idr)
{
    uint32_t index;
    video_payload_buffer_t *payload;
    uint64_t generation;
    video_transport_entry_t entry;

    if (video_transport_acquire(&index, &payload, &generation) != 0)
        return -1;
    payload->data[0] = is_idr ? 0x65 : 0x41;
    memset(&entry, 0, sizeof(entry));
    entry.buffer_index = index;
    entry.generation = generation;
    entry.packet.type = WMP_ESPLUS_STREAM_VIDEO;
    entry.packet.data = payload->data;
    entry.packet.size = 1;
    entry.packet.pts_ns = pts_ns;
    entry.packet.duration_ns = 10000000ull;
    entry.is_idr = is_idr ? 1 : 0;
    return video_transport_enqueue(index, &entry) == 1 ? 0 : -1;
}

static int run_cancelled_reserved_idr_cleanup(void)
{
    const uint64_t pts0 = 12000000000ull;
    uint32_t queue_depth, inflight, free_buffers, errors;
    uint64_t generation;

    esplus_set_frame_pacing_enabled(1);
    esplus_frame_pacing_invalidate();
    CHECK(esplus_frame_pacing_get_generation(&generation) == 0);
    CHECK(esplus_frame_pace(pts0, generation) == ESPLUS_FRAME_PACE_COMPLETED);
    CHECK(video_transport_start() == 0);

    /* Model a rebuilt/seek recovery epoch: both gates remain active until an
     * IDR has actually reached native SUCCESS in this same generation. */
    __atomic_store_n(&s_need_idr, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&s_rebuilt_waiting_for_idr, 1, __ATOMIC_RELEASE);
    CHECK(enqueue_access_unit(pts0 + 15 * 1000000ull, 1) == 0);
    CHECK(wait_for_pacing_waiter() == 0);

    /* Pause cancels the real pacer wait, then waits for consumer cleanup and
     * pause acknowledgement. The reserved AU must never reach esplus_submit. */
    video_transport_pause();
    CHECK(wait_state(1, 0, 1) == 0);
    {
        test_state_t state;
        get_state(&state);
        queue_depth = state.queue_depth;
        inflight = state.buffers_inflight;
        free_buffers = state.free_buffers;
        errors = __atomic_load_n(&esplus_stats.transport_errors, __ATOMIC_ACQUIRE);
        CHECK(state.submit_inflight == 0);
        CHECK(state.transitioning == 1);
    }
    CHECK(queue_depth == 0);
    CHECK(inflight == 0);
    CHECK(free_buffers == VIDEO_TRANSPORT_CAPACITY);
    CHECK(errors == 0);
    CHECK(esplus_need_idr() == 1);
    CHECK(__atomic_load_n(&s_rebuilt_waiting_for_idr, __ATOMIC_ACQUIRE) == 1);
    CHECK(video_mock_calls() == 0);
    CHECK(video_mock_errors() == 0);

    video_transport_stop();
    esplus_set_frame_pacing_enabled(0);
    return 0;
fail:
    video_mock_release();
    video_transport_stop();
    esplus_set_frame_pacing_enabled(0);
    return -1;
}

typedef struct {
    uint32_t count;
    uint64_t pts_origin_ns;
    int result;
} burst_producer_args_t;

static void *burst_producer(void *opaque)
{
    burst_producer_args_t *args = opaque;
    uint32_t i;
    args->result = 0;
    for (i = 0; i < args->count; ++i) {
        uint64_t pts = args->pts_origin_ns + (uint64_t)(i + 1) * 10 * 1000000ull;
        if (enqueue_access_unit(pts, 0) != 0) {
            args->result = -1;
            break;
        }
    }
    return NULL;
}

static int wait_for_pool_wait(void)
{
    struct timespec deadline = deadline_after_ms(TEST_TIMEOUT_MS);
    struct timespec pause = {0, 1000000L};
    for (;;) {
        struct timespec now;
        uint32_t waits = __atomic_load_n(&esplus_stats.transport_pool_wait_count,
                                         __ATOMIC_ACQUIRE);
        if (waits != 0) return 0;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec > deadline.tv_sec ||
            (now.tv_sec == deadline.tv_sec && now.tv_nsec >= deadline.tv_nsec))
            return -1;
        nanosleep(&pause, NULL);
    }
}

static int wait_for_burst_drain(uint32_t expected_calls)
{
    struct timespec deadline = deadline_after_ms(TEST_TIMEOUT_MS);
    struct timespec pause = {0, 1000000L};
    for (;;) {
        test_state_t state;
        struct timespec now;
        get_state(&state);
        if (state.queue_depth == 0 && state.buffers_inflight == 0 &&
            state.free_buffers == VIDEO_TRANSPORT_CAPACITY &&
            state.submit_inflight == 0 && video_mock_calls() == (int)expected_calls)
            return 0;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec > deadline.tv_sec ||
            (now.tv_sec == deadline.tv_sec && now.tv_nsec >= deadline.tv_nsec))
            return -1;
        nanosleep(&pause, NULL);
    }
}

static int run_burst_pool_recovery(void)
{
    const uint64_t pts0 = 22000000000ull;
    pthread_t producer;
    burst_producer_args_t args = { SPSC_STRESS_PACKETS, pts0, -1 };
    uint64_t generation;
    test_state_t state;
    int producer_started = 0;

    esplus_set_frame_pacing_enabled(1);
    esplus_frame_pacing_invalidate();
    CHECK(esplus_frame_pacing_get_generation(&generation) == 0);
    CHECK(esplus_frame_pace(pts0, generation) == ESPLUS_FRAME_PACE_COMPLETED);
    CHECK(video_transport_start() == 0);

    /* Each AU advances PTS by 10 ms, below the 20 ms cap. The first native
     * submit blocks in the mock after that real pacer wait, allowing the
     * producer to lease all eight pool buffers and encounter pool backpressure. */
    CHECK(pthread_create(&producer, NULL, burst_producer, &args) == 0);
    producer_started = 1;
    {
        struct timespec deadline = deadline_after_ms(TEST_TIMEOUT_MS);
        CHECK(video_mock_wait_bp(&deadline) == 0);
    }
    CHECK(wait_for_pool_wait() == 0);
    get_state(&state);
    CHECK(state.buffers_inflight == VIDEO_TRANSPORT_CAPACITY);
    CHECK(state.free_buffers == 0);
    CHECK(state.queue_depth <= VIDEO_TRANSPORT_CAPACITY);
    CHECK(state.submit_inflight == 1);
    CHECK(__atomic_load_n(&esplus_stats.transport_pool_wait_count,
                          __ATOMIC_ACQUIRE) > 0);
    CHECK(__atomic_load_n(&esplus_stats.transport_errors, __ATOMIC_ACQUIRE) == 0);

    video_mock_release();
    CHECK(pthread_join(producer, NULL) == 0);
    producer_started = 0;
    CHECK(args.result == 0);
    /* One BACKPRESSURE attempt is retried once; every AU eventually succeeds. */
    CHECK(wait_for_burst_drain(SPSC_STRESS_PACKETS + 1) == 0);

    get_state(&state);
    CHECK(state.queue_depth == 0);
    CHECK(state.buffers_inflight == 0);
    CHECK(state.free_buffers == VIDEO_TRANSPORT_CAPACITY);
    CHECK(state.submit_inflight == 0);
    CHECK(__atomic_load_n(&esplus_stats.transport_queue_max, __ATOMIC_ACQUIRE) <=
          VIDEO_TRANSPORT_CAPACITY);
    CHECK(__atomic_load_n(&esplus_stats.transport_pool_wait_count,
                          __ATOMIC_ACQUIRE) > 0);
    CHECK(__atomic_load_n(&esplus_stats.transport_backpressure_count,
                          __ATOMIC_ACQUIRE) == 1);
    CHECK(__atomic_load_n(&esplus_stats.transport_errors, __ATOMIC_ACQUIRE) == 0);
    CHECK(video_mock_errors() == 0);

    video_transport_stop();
    esplus_set_frame_pacing_enabled(0);
    return 0;
fail:
    video_mock_release();
    if (producer_started) pthread_join(producer, NULL);
    video_transport_stop();
    esplus_set_frame_pacing_enabled(0);
    return -1;
}

int main(int argc, char **argv)
{
    int rc;
    if (argc != 2) {
        fprintf(stderr, "usage: %s seek-accepted|seek-rejected|stop|stale-idr|preroll-gate|preroll-timeout|audio-registration-timeout|prepare-timeout|prepare-callbacks-complete|prepare-missing-video-ready|prepare-missing-done|watchdog-stale-player|watchdog-stale-transport|watchdog-close-submit|watchdog-prepare-inflight|pacing-init-fallback|pacing-runtime-fallback|pacing-cancel|seek-baseline|rebuild-stop-baseline|pacing-retry-once\n", argv[0]);
        return 2;
    }
    if (video_mock_init() != 0) return 2;
    if (strcmp(argv[1], "seek-accepted") == 0) rc = run_seek(1);
    else if (strcmp(argv[1], "seek-rejected") == 0) rc = run_seek(0);
    else if (strcmp(argv[1], "stop") == 0) rc = run_stop();
    else if (strcmp(argv[1], "stale-idr") == 0) rc = run_stale_idr();
    else if (strcmp(argv[1], "preroll-gate") == 0) rc = run_preroll_gate();
    else if (strcmp(argv[1], "preroll-timeout") == 0) rc = run_watchdog_case(argv[1], ESPLUS_TEST_WATCHDOG_PREROLL, 0, 0, 0, 1, 0);
    else if (strcmp(argv[1], "audio-registration-timeout") == 0) rc = run_watchdog_case(argv[1], ESPLUS_TEST_WATCHDOG_AUDIO_REGISTRATION, 0, 0, 0, 1, 0);
    else if (strcmp(argv[1], "prepare-timeout") == 0) rc = run_watchdog_case(argv[1], ESPLUS_TEST_WATCHDOG_PREPARE, 0, 0, 0, 1, 0);
    else if (strcmp(argv[1], "prepare-callbacks-complete") == 0) rc = run_watchdog_case(argv[1], ESPLUS_TEST_WATCHDOG_PREPARE, 13, 0, 0, 0, 0);
    else if (strcmp(argv[1], "prepare-missing-video-ready") == 0) rc = run_watchdog_case(argv[1], ESPLUS_TEST_WATCHDOG_PREPARE, 12, 0, 0, 1, 0);
    else if (strcmp(argv[1], "prepare-missing-done") == 0) rc = run_watchdog_case(argv[1], ESPLUS_TEST_WATCHDOG_PREPARE, 1, 0, 0, 1, 0);
    else if (strcmp(argv[1], "watchdog-stale-player") == 0) rc = run_watchdog_case(argv[1], ESPLUS_TEST_WATCHDOG_PREPARE, 0, 1, 0, 0, 0);
    else if (strcmp(argv[1], "watchdog-stale-transport") == 0) rc = run_watchdog_case(argv[1], ESPLUS_TEST_WATCHDOG_PREPARE, 0, 0, 1, 0, 1);
    else if (strcmp(argv[1], "watchdog-close-submit") == 0) rc = run_watchdog_close_submit_race();
    else if (strcmp(argv[1], "watchdog-prepare-inflight") == 0) rc = run_watchdog_prepare_inflight();
    else if (strcmp(argv[1], "pacing-init-fallback") == 0) rc = run_pacing_init_fallback();
    else if (strcmp(argv[1], "pacing-runtime-fallback") == 0) rc = run_pacing_runtime_fallback();
    else if (strcmp(argv[1], "pacing-cancel") == 0) rc = run_pacing_cancel();
    else if (strcmp(argv[1], "pacing-waits-for-playback-ready") == 0) rc = run_pacing_waits_for_playback_ready();
    else if (strcmp(argv[1], "seek-baseline") == 0) rc = run_seek_baseline();
    else if (strcmp(argv[1], "rebuild-stop-baseline") == 0) rc = run_rebuild_stop_baseline();
    else if (strcmp(argv[1], "pacing-retry-once") == 0) rc = run_pacing_retry_once();
    else if (strcmp(argv[1], "cancelled-idr-cleanup") == 0) rc = run_cancelled_reserved_idr_cleanup();
    else if (strcmp(argv[1], "burst-pool-recovery") == 0) rc = run_burst_pool_recovery();
    else rc = -1;
    video_mock_release();
    video_mock_destroy();
    if (rc == 0) printf("PASS: %s\n", argv[1]);
    return rc == 0 ? 0 : 1;
}
