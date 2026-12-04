#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

#include "../engine/mlclient/esplus_player.h"
#include "../engine/mlclient/frame_pacer.h"
#include "wmp_frame_pacer_test_support.h"

#define NS_PER_MS 1000000ull
#define TEST_TIMEOUT_MS 2000u

typedef struct {
    uint64_t pts_ns;
    uint64_t generation;
    esplus_frame_pace_result_t result;
    volatile int done;
} pace_thread_args_t;

static void *pace_thread(void *opaque)
{
    pace_thread_args_t *args = (pace_thread_args_t *)opaque;
    args->result = esplus_frame_pace(args->pts_ns, args->generation);
    __atomic_store_n(&args->done, 1, __ATOMIC_RELEASE);
    return NULL;
}

static void snapshot(uint64_t *generation, int *origin_set,
                     uint64_t *pts_origin, uint64_t *clock_origin,
                     uint64_t *last_pts, int *last_valid,
                     uint64_t *max_pts, int *max_valid,
                     unsigned *waiters)
{
    assert(esplus_frame_pacing_test_snapshot(generation, origin_set,
        pts_origin, clock_origin, last_pts, last_valid, waiters, NULL) == 0);
    esplus_frame_pacing_test_pts_snapshot(last_pts, last_valid,
                                          max_pts, max_valid);
}

static uint64_t current_generation(void)
{
    uint64_t generation = 0;
    assert(esplus_frame_pacing_get_generation(&generation) == 0);
    return generation;
}

static uint64_t monotonic_now_ns(void)
{
    struct timespec now;
    assert(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    return (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec;
}

static void begin_virtual_epoch(uint64_t clock_ns, uint64_t first_pts_ns,
                                uint64_t *generation)
{
    assert(wmp_frame_pacer_test_clock_enable(clock_ns) == 0);
    esplus_set_frame_pacing_enabled(1);
    esplus_frame_pacing_invalidate();
    *generation = current_generation();
    assert(esplus_frame_pace(first_pts_ns, *generation) ==
           ESPLUS_FRAME_PACE_COMPLETED);
}

static void test_nominal_cadences_keep_epoch(void)
{
    static const struct {
        const char *name;
        uint64_t interval_ns;
    } cadences[] = {
        { "24 FPS", 41666667ull },
        { "30 FPS", 33333333ull },
        { "50 FPS", 20000000ull },
        { "60 FPS", 16666667ull }
    };
    const uint64_t clock0 = 1000000000ull;
    const uint64_t pts0 = 5000000000ull;
    uint64_t generation;
    size_t i;

    for (i = 0; i < sizeof(cadences) / sizeof(cadences[0]); ++i) {
        uint64_t pts_origin, clock_origin, last_pts, max_pts;
        int origin_set, last_valid, max_valid;
        unsigned frame;

        begin_virtual_epoch(clock0, pts0, &generation);
        for (frame = 1; frame <= 4; ++frame) {
            uint64_t pts = pts0 + (uint64_t)frame * cadences[i].interval_ns;
            assert(wmp_frame_pacer_test_clock_advance(cadences[i].interval_ns) == 0);
            assert(esplus_frame_pace(pts, generation) == ESPLUS_FRAME_PACE_COMPLETED);
        }
        snapshot(NULL, &origin_set, &pts_origin, &clock_origin,
                 &last_pts, &last_valid, &max_pts, &max_valid, NULL);
        assert(origin_set == 1);
        assert(pts_origin == pts0);
        assert(clock_origin == clock0);
        assert(last_valid == 1 && max_valid == 1);
        assert(last_pts == pts0 + 4 * cadences[i].interval_ns);
        assert(max_pts == last_pts);
        wmp_frame_pacer_test_clock_disable();
    }
}

static void test_large_positive_gap_keeps_epoch(void)
{
    const uint64_t clock0 = 1000000000ull;
    const uint64_t pts0 = 5000000000ull;
    const uint64_t gap_ns = 250 * NS_PER_MS;
    uint64_t generation, pts_origin, clock_origin, last_pts, max_pts;
    int origin_set, last_valid, max_valid;

    begin_virtual_epoch(clock0, pts0, &generation);
    assert(wmp_frame_pacer_test_clock_advance(gap_ns) == 0);
    /* A large positive gap is not classified as an epoch change. */
    assert(esplus_frame_pace(pts0 + gap_ns, generation) ==
           ESPLUS_FRAME_PACE_COMPLETED);
    snapshot(NULL, &origin_set, &pts_origin, &clock_origin,
             &last_pts, &last_valid, &max_pts, &max_valid, NULL);
    assert(origin_set == 1);
    assert(pts_origin == pts0);
    assert(clock_origin == clock0);
    assert(last_valid && max_valid);
    assert(last_pts == pts0 + gap_ns);
    assert(max_pts == pts0 + gap_ns);
    wmp_frame_pacer_test_clock_disable();
}

static void test_small_regression_and_intermediate_recovery(void)
{
    const uint64_t clock0 = 2000000000ull;
    const uint64_t pts0 = 7000000000ull;
    uint64_t generation, pts_origin, clock_origin, last_pts, max_pts;
    int origin_set, last_valid, max_valid;

    begin_virtual_epoch(clock0, pts0, &generation);
    assert(esplus_frame_pace(pts0 - 50 * NS_PER_MS, generation) ==
           ESPLUS_FRAME_PACE_COMPLETED);
    snapshot(NULL, &origin_set, &pts_origin, &clock_origin,
             &last_pts, &last_valid, &max_pts, &max_valid, NULL);
    assert(origin_set && pts_origin == pts0 && clock_origin == clock0);
    assert(last_valid && max_valid);
    assert(last_pts == pts0 - 50 * NS_PER_MS);
    assert(max_pts == pts0);

    /* This frame advances from last_pts but remains below the high-water mark. */
    assert(esplus_frame_pace(pts0 - 30 * NS_PER_MS, generation) ==
           ESPLUS_FRAME_PACE_COMPLETED);
    snapshot(NULL, NULL, NULL, NULL, &last_pts, &last_valid,
             &max_pts, &max_valid, NULL);
    assert(last_pts == pts0 - 30 * NS_PER_MS);
    assert(max_pts == pts0);

    /* Returning to the high-water mark is not a regression or a reanchor. */
    assert(esplus_frame_pace(pts0, generation) == ESPLUS_FRAME_PACE_COMPLETED);
    snapshot(NULL, &origin_set, &pts_origin, &clock_origin,
             &last_pts, &last_valid, &max_pts, &max_valid, NULL);
    assert(origin_set && pts_origin == pts0 && clock_origin == clock0);
    assert(last_pts == pts0 && max_pts == pts0);
    wmp_frame_pacer_test_clock_disable();
}

static void test_accumulated_regression_reanchors_from_maximum(void)
{
    const uint64_t clock0 = 3000000000ull;
    const uint64_t pts0 = 9000000000ull;
    uint64_t generation, pts_origin, clock_origin, last_pts, max_pts;
    int origin_set, last_valid, max_valid;

    begin_virtual_epoch(clock0, pts0, &generation);
    assert(esplus_frame_pace(pts0 - 90 * NS_PER_MS, generation) ==
           ESPLUS_FRAME_PACE_COMPLETED);
    snapshot(NULL, NULL, NULL, NULL, &last_pts, &last_valid,
             &max_pts, &max_valid, NULL);
    assert(last_pts == pts0 - 90 * NS_PER_MS);
    assert(max_pts == pts0);

    /* Another 90 ms regression is 180 ms below max_pts, despite only
     * 90 ms relative to last_pts. It must therefore reanchor. */
    assert(esplus_frame_pace(pts0 - 180 * NS_PER_MS, generation) ==
           ESPLUS_FRAME_PACE_COMPLETED);
    snapshot(NULL, &origin_set, &pts_origin, &clock_origin,
             &last_pts, &last_valid, &max_pts, &max_valid, NULL);
    assert(origin_set);
    assert(pts_origin == pts0 - 180 * NS_PER_MS);
    assert(clock_origin == clock0);
    assert(last_valid && max_valid);
    assert(last_pts == pts0 - 180 * NS_PER_MS);
    assert(max_pts == pts0 - 180 * NS_PER_MS);
    wmp_frame_pacer_test_clock_disable();
}

static void test_exact_100ms_regression_reanchors(void)
{
    const uint64_t clock0 = 4000000000ull;
    const uint64_t pts0 = 11000000000ull;
    uint64_t generation, pts_origin, clock_origin, last_pts, max_pts;
    int origin_set, last_valid, max_valid;

    begin_virtual_epoch(clock0, pts0, &generation);
    assert(esplus_frame_pace(pts0 - 100 * NS_PER_MS, generation) ==
           ESPLUS_FRAME_PACE_COMPLETED);
    snapshot(NULL, &origin_set, &pts_origin, &clock_origin,
             &last_pts, &last_valid, &max_pts, &max_valid, NULL);
    assert(origin_set);
    assert(pts_origin == pts0 - 100 * NS_PER_MS);
    assert(clock_origin == clock0);
    assert(last_valid && max_valid);
    assert(last_pts == pts0 - 100 * NS_PER_MS);
    assert(max_pts == pts0 - 100 * NS_PER_MS);
    wmp_frame_pacer_test_clock_disable();
}

static void test_repeated_pts_is_immediate_without_state_change(void)
{
    const uint64_t clock0 = 5000000000ull;
    const uint64_t pts0 = 13000000000ull;
    uint64_t generation, pts_origin, clock_origin, last_pts, max_pts;
    int origin_set, last_valid, max_valid;

    begin_virtual_epoch(clock0, pts0, &generation);
    assert(esplus_frame_pace(pts0, generation) == ESPLUS_FRAME_PACE_COMPLETED);
    snapshot(NULL, &origin_set, &pts_origin, &clock_origin,
             &last_pts, &last_valid, &max_pts, &max_valid, NULL);
    assert(origin_set && pts_origin == pts0 && clock_origin == clock0);
    assert(last_valid && max_valid);
    assert(last_pts == pts0 && max_pts == pts0);
    wmp_frame_pacer_test_clock_disable();
}

static void test_late_frame_preserves_baseline_and_advances_references(void)
{
    const uint64_t clock0 = 6000000000ull;
    const uint64_t pts0 = 15000000000ull;
    uint64_t generation, pts_origin, clock_origin, last_pts, max_pts;
    int origin_set, last_valid, max_valid;

    begin_virtual_epoch(clock0, pts0, &generation);
    assert(wmp_frame_pacer_test_clock_advance(40 * NS_PER_MS) == 0);
    assert(esplus_frame_pace(pts0 + 30 * NS_PER_MS, generation) ==
           ESPLUS_FRAME_PACE_COMPLETED);
    snapshot(NULL, &origin_set, &pts_origin, &clock_origin,
             &last_pts, &last_valid, &max_pts, &max_valid, NULL);
    assert(origin_set && pts_origin == pts0 && clock_origin == clock0);
    assert(last_valid && max_valid);
    assert(last_pts == pts0 + 30 * NS_PER_MS);
    assert(max_pts == pts0 + 30 * NS_PER_MS);
    wmp_frame_pacer_test_clock_disable();
}

static void wait_for_pacer_waiter(void)
{
    struct timespec pause = { 0, 1000000L };
    uint64_t start_ns = monotonic_now_ns();

    for (;;) {
        unsigned waiters = 0;
        snapshot(NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, &waiters);
        if (waiters != 0)
            return;
        assert(monotonic_now_ns() - start_ns <
               (uint64_t)TEST_TIMEOUT_MS * NS_PER_MS);
        (void)nanosleep(&pause, NULL);
    }
}

static void wait_for_wait_calls(uint64_t minimum)
{
    struct timespec pause = { 0, 1000000L };
    uint64_t start_ns = monotonic_now_ns();

    for (;;) {
        uint64_t calls = 0;
        esplus_frame_pacing_test_wait_stats(&calls, NULL);
        if (calls >= minimum)
            return;
        assert(monotonic_now_ns() - start_ns <
               (uint64_t)TEST_TIMEOUT_MS * NS_PER_MS);
        (void)nanosleep(&pause, NULL);
    }
}

static void test_real_deadline_uses_partial_waits_and_ignores_broadcast(void)
{
    const uint64_t pts0 = 17000000000ull;
    uint64_t generation, start_ns, elapsed_ns, wait_calls, max_wait_ns;
    pthread_t thread;
    pace_thread_args_t args;

    wmp_frame_pacer_test_clock_disable();
    esplus_set_frame_pacing_enabled(1);
    esplus_frame_pacing_invalidate();
    generation = current_generation();
    assert(esplus_frame_pace(pts0, generation) == ESPLUS_FRAME_PACE_COMPLETED);

    args.pts_ns = pts0 + 55 * NS_PER_MS;
    args.generation = generation;
    args.result = ESPLUS_FRAME_PACE_ERROR;
    args.done = 0;
    start_ns = monotonic_now_ns();
    assert(pthread_create(&thread, NULL, pace_thread, &args) == 0);
    wait_for_pacer_waiter();

    /* A broadcast without a generation change behaves like a spurious wake. */
    esplus_frame_pacing_test_broadcast();
    wait_for_wait_calls(2);
    assert(__atomic_load_n(&args.done, __ATOMIC_ACQUIRE) == 0);
    assert(pthread_join(thread, NULL) == 0);
    elapsed_ns = monotonic_now_ns() - start_ns;
    assert(args.result == ESPLUS_FRAME_PACE_COMPLETED);
    assert(elapsed_ns >= 45 * NS_PER_MS);
    assert(elapsed_ns < 500 * NS_PER_MS);

    esplus_frame_pacing_test_wait_stats(&wait_calls, &max_wait_ns);
    assert(wait_calls >= 3);
    assert(max_wait_ns <= WMP_FRAME_PACING_MAX_WAIT_NS);
    esplus_set_frame_pacing_enabled(0);
}

static void test_cancel_during_partial_wait_does_not_mutate_pts_state(void)
{
    const uint64_t pts0 = 19000000000ull;
    uint64_t generation, after_generation, last_pts, max_pts;
    int last_valid, max_valid;
    pthread_t thread;
    pace_thread_args_t args;

    wmp_frame_pacer_test_clock_disable();
    esplus_set_frame_pacing_enabled(1);
    esplus_frame_pacing_invalidate();
    generation = current_generation();
    assert(esplus_frame_pace(pts0, generation) == ESPLUS_FRAME_PACE_COMPLETED);

    args.pts_ns = pts0 + 85 * NS_PER_MS;
    args.generation = generation;
    args.result = ESPLUS_FRAME_PACE_ERROR;
    args.done = 0;
    assert(pthread_create(&thread, NULL, pace_thread, &args) == 0);
    wait_for_pacer_waiter();
    esplus_frame_pacing_cancel_waiters();
    assert(pthread_join(thread, NULL) == 0);
    assert(args.result == ESPLUS_FRAME_PACE_CANCELLED);

    snapshot(&after_generation, NULL, NULL, NULL,
             &last_pts, &last_valid, &max_pts, &max_valid, NULL);
    assert(after_generation == generation + 1);
    assert(last_valid && max_valid);
    assert(last_pts == pts0);
    assert(max_pts == pts0);

    {
        uint64_t wait_calls, max_wait_ns;
        esplus_frame_pacing_test_wait_stats(&wait_calls, &max_wait_ns);
        assert(wait_calls >= 1);
        assert(max_wait_ns <= WMP_FRAME_PACING_MAX_WAIT_NS);
    }
    esplus_set_frame_pacing_enabled(0);
}

static void test_invalidate_wins_regression_reanchor_commit_race(void)
{
    const uint64_t clock0 = 7000000000ull;
    const uint64_t pts0 = 21000000000ull;
    uint64_t generation, after_generation, pts_origin, clock_origin;
    uint64_t last_pts, max_pts;
    int origin_set, last_valid, max_valid;
    pthread_t thread;
    pace_thread_args_t args;
    wmp_frame_pacer_test_latch_t latch;

    begin_virtual_epoch(clock0, pts0, &generation);
    assert(wmp_frame_pacer_test_latch_init(&latch) == 0);
    wmp_frame_pacer_test_set_reanchor_latch(&latch, TEST_TIMEOUT_MS);

    args.pts_ns = pts0 - 100 * NS_PER_MS;
    args.generation = generation;
    args.result = ESPLUS_FRAME_PACE_ERROR;
    args.done = 0;
    assert(pthread_create(&thread, NULL, pace_thread, &args) == 0);
    assert(wmp_frame_pacer_test_latch_wait_reached(&latch, TEST_TIMEOUT_MS) == 0);

    esplus_frame_pacing_invalidate();
    assert(wmp_frame_pacer_test_latch_release(&latch) == 0);
    assert(pthread_join(thread, NULL) == 0);
    wmp_frame_pacer_test_set_reanchor_latch(NULL, 0);

    assert(args.result == ESPLUS_FRAME_PACE_CANCELLED);
    snapshot(&after_generation, &origin_set, &pts_origin, &clock_origin,
             &last_pts, &last_valid, &max_pts, &max_valid, NULL);
    assert(after_generation == generation + 1);
    assert(origin_set == 0);
    assert(pts_origin == 0);
    assert(clock_origin == 0);
    assert(last_valid == 0 && last_pts == 0);
    assert(max_valid == 0 && max_pts == 0);
    assert(wmp_frame_pacer_test_latch_destroy(&latch) == 0);
    wmp_frame_pacer_test_clock_disable();
}

static void test_audio_preroll_timeout_is_nonterminal(void)
{
    assert(esplus_prepare_watchdog_test_fire(
        ESPLUS_TEST_WATCHDOG_AUDIO_PREROLL, 0, 0, 0) == 0);
    assert(!esplus_prepare_watchdog_test_is_armed());

    /* A stale transport must re-arm the bounded wait, not fail the player. */
    assert(esplus_prepare_watchdog_test_fire(
        ESPLUS_TEST_WATCHDOG_AUDIO_PREROLL, 0, 0, 1) == 0);
    assert(esplus_prepare_watchdog_test_is_armed());

    assert(esplus_prepare_watchdog_test_fire(
        ESPLUS_TEST_WATCHDOG_AUDIO_PREROLL, 0, 0, 0) == 0);
    assert(!esplus_prepare_watchdog_test_is_armed());
}

static void test_frame_pacer_helper_contract(void)
{
    assert(wmp_frame_pacer_wait_ns(0, 100000000ull, 0) == 0);
    assert(wmp_frame_pacer_wait_ns(1, 20000000ull, 5000000ull) == 14500000ull);
    assert(wmp_frame_pacer_wait_ns(1, 20000000ull, 19500000ull) == 0);
    assert(wmp_frame_pacer_wait_ns(1, 20000000ull, 20000000ull) == 0);
    assert(wmp_frame_pacer_wait_ns(1, 18000000ull, 20000000ull) == 0);
}

int main(void)
{
    test_audio_preroll_timeout_is_nonterminal();
    test_frame_pacer_helper_contract();
    test_nominal_cadences_keep_epoch();
    test_large_positive_gap_keeps_epoch();
    test_small_regression_and_intermediate_recovery();
    test_accumulated_regression_reanchors_from_maximum();
    test_exact_100ms_regression_reanchors();
    test_repeated_pts_is_immediate_without_state_change();
    test_late_frame_preserves_baseline_and_advances_references();
    test_real_deadline_uses_partial_waits_and_ignores_broadcast();
    test_cancel_during_partial_wait_does_not_mutate_pts_state();
    test_invalidate_wins_regression_reanchor_commit_race();

    wmp_frame_pacer_test_clock_disable();
    esplus_set_frame_pacing_enabled(0);
    assert(wmp_frame_pacer_test_sync_error_count() == 0);
    puts("WMP native frame-pacer scenarios passed.");
    return 0;
}
