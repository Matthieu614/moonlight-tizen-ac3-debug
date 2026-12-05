#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <stdio.h>
#include <time.h>

/* Keep the production implementation in this translation unit so its static
 * NUDGE state and callbacks are exercised directly by the tests. */
#include "../engine/mlclient/esplus_player.c"

static uint64_t test_clock_ns;
static uint64_t test_playing_ms;
static int test_seek_accepted = 1;
static unsigned test_seek_calls;
static unsigned test_begin_seek_calls;
static unsigned test_end_seek_calls;

int __wrap_clock_gettime(clockid_t clock_id, struct timespec *value)
{
    if (!value) return -1;
    if (clock_id != CLOCK_MONOTONIC) {
        value->tv_sec = 0;
        value->tv_nsec = 0;
        return 0;
    }
    value->tv_sec = (time_t)(test_clock_ns / 1000000000ull);
    value->tv_nsec = (long)(test_clock_ns % 1000000000ull);
    return 0;
}

int wmp_esplus_adapter_get_playing_time(wmp_esplus_adapter_t *adapter,
                                        uint64_t *playing_time_ms)
{
    (void)adapter;
    if (!playing_time_ms) return 0;
    *playing_time_ms = test_playing_ms;
    return 1;
}

int wmp_esplus_adapter_seek(wmp_esplus_adapter_t *adapter,
                            uint64_t playing_time_ms, int *raw_status)
{
    (void)adapter;
    (void)playing_time_ms;
    ++test_seek_calls;
    if (raw_status) *raw_status = 0;
    return test_seek_accepted;
}

void VidEsplus_BeginSeek(void) { ++test_begin_seek_calls; }
void VidEsplus_EndSeek(int accepted) { (void)accepted; ++test_end_seek_calls; }
void LiRequestIdrFrame(void) {}

static void reset_test_state(void)
{
    memset(&esplus_cfg, 0, sizeof(esplus_cfg));
    memset(&esplus_stats, 0, sizeof(esplus_stats));
    esplus_cfg.latency_mode = ESPLUS_LAT_NUDGE;
    esplus_cfg.target_depth_ms = 100;
    esplus_cfg.nudge_max_ms_per_s = 20;
    esplus_cfg.catchup_ms = 0;
    s_auto_nudge = 0;
    s_base_n = 0;
    s_base_min = 0;
    s_lead0 = 0;
    s_corr_us = 0;
    s_tick_prev_ms = 0;
    s_nudge_sat_since_ms = 0;
    s_nudge_sat_last_ms = 0;
    s_nudge_sat_total_ms = 0;
    s_nudge_sat_events = 0;
    s_nudge_sat_consecutive_samples = 0;
    s_nudge_sat_max_consecutive_samples = 0;
    s_diag_nudge_log_ms = 0;
    s_diag_nudge_calc_log_ms = 0;
    s_catchup_state = CATCHUP_IDLE;
    s_catchup_completion_handled = 0;
    s_catchup_started_ms = 0;
    s_catchup_hits = 0;
    s_last_video_pts_ms = 0;
    s_last_video_t = 0;
    s_last_audio_pts_valid = 0;
    s_pl = NULL;
    s_started = 0;
    s_prepare_called = 0;
    s_video_tries = 1;
    s_idr_n = 0;
    s_tick_seq = 0;
    test_clock_ns = 1000000000ull;
    test_playing_ms = 0;
    test_seek_accepted = 1;
    test_seek_calls = 0;
    test_begin_seek_calls = 0;
    test_end_seek_calls = 0;
}

static void test_reference_four_samples(void)
{
    reset_test_state();
    esplus_cfg.target_depth_ms = 20;
    s_tick_prev_ms = 100;
    nudge(50, 101);
    assert(s_base_n == 1 && s_base_min == 50 && s_lead0 == 0);
    assert(s_corr_us == 0);
    nudge(40, 102);
    assert(s_base_n == 2 && s_base_min == 40 && s_lead0 == 0);
    assert(s_corr_us == 0);
    nudge(30, 103);
    assert(s_base_n == 3 && s_base_min == 30 && s_lead0 == 0);
    assert(s_corr_us == 0);
    nudge(60, 2100);
    assert(s_base_n == 4 && s_lead0 == 30);
    /* The fourth sample immediately runs correction: +40 ms, capped at 10 ms. */
    assert(s_corr_us == 10000);

    reset_test_state();
    nudge(50, 101);
    nudge(40, 102);
    nudge(30, 103);
    nudge(60, 104);
    assert(s_lead0 == 30);
    assert(s_corr_us == 0); /* No previous sampler tick: fourth sample returns. */
}

static void test_hysteresis_and_asymmetric_backoff(void)
{
    reset_test_state();
    s_base_n = NUDGE_BASE_TICKS;
    s_lead0 = 1000;
    s_tick_prev_ms = 1000;
    s_corr_us = 50000;
    nudge(110, 1100); /* +10 ms: inclusive deadband edge. */
    assert(s_corr_us == 50000);
    nudge(90, 1200);  /* -10 ms: inclusive deadband edge. */
    assert(s_corr_us == 50000);
    nudge(109, 1300);
    nudge(91, 1400);
    assert(s_corr_us == 50000);

    nudge(111, 1500); /* +11 ms: increase limited by elapsed-time step. */
    assert(s_corr_us == 60000);
    nudge(89, 1600);  /* -11 ms: backoff is four times faster. */
    assert(s_corr_us == 49000);
}

static void test_dynamic_and_global_limits(void)
{
    reset_test_state();
    s_base_n = NUDGE_BASE_TICKS;
    s_lead0 = 100;
    s_tick_prev_ms = 1000;
    s_corr_us = 50000;
    nudge(200, 2000);
    assert(s_corr_us == 0); /* Dynamic cap is zero when baseline <= target. */

    reset_test_state();
    s_base_n = NUDGE_BASE_TICKS;
    s_lead0 = 3000;
    esplus_cfg.target_depth_ms = 100;
    s_tick_prev_ms = 1000;
    s_corr_us = 999000;
    nudge(3000, 1100);
    assert(s_corr_us == 1000000); /* Global positive limit. */

    s_corr_us = -999000;
    nudge(0, 1200);
    assert(s_corr_us == -1000000); /* Global negative limit. */
}

static void test_sampler_saturation_exit_and_reset_counters(void)
{
    reset_test_state();
    s_pl = (void *)1;
    s_started = 1;
    s_base_n = NUDGE_BASE_TICKS;
    s_lead0 = 200;
    s_tick_prev_ms = 1000;
    s_corr_us = 100000;
    s_last_video_pts_ms = 200;
    s_last_video_t = 1000;
    test_playing_ms = 100;
    esplus_cfg.target_depth_ms = 100;
    esplus_cfg.catchup_ms = 0;

    esplus_sample_tick(1000);
    assert(s_nudge_sat_consecutive_samples == 1);
    assert(s_nudge_sat_events == 1);
    esplus_sample_tick(1150);
    assert(s_nudge_sat_consecutive_samples == 2);
    assert(s_nudge_sat_total_ms == 150);

    /* Bring lead to target and remove correction; saturation must end now. */
    s_last_video_pts_ms = 200;
    s_corr_us = 0;
    esplus_sample_tick(1300);
    assert(s_nudge_sat_consecutive_samples == 0);
    assert(s_nudge_sat_since_ms == 0 && s_nudge_sat_last_ms == 0);
    assert(s_nudge_sat_total_ms == 300);
    assert(s_nudge_sat_max_consecutive_samples == 2);

    s_corr_us = 123456;
    s_base_n = NUDGE_BASE_TICKS;
    s_base_min = 77;
    s_lead0 = 200;
    s_nudge_sat_since_ms = 1400;
    s_nudge_sat_last_ms = 1500;
    s_nudge_sat_consecutive_samples = 3;
    s_nudge_sat_total_ms = 900;
    s_nudge_sat_events = 4;
    s_nudge_sat_max_consecutive_samples = 8;
    test_clock_ns = 1600000000ull;
    nudge_reset();
    assert(s_corr_us == 0 && s_base_n == 0 && s_base_min == 0 && s_lead0 == 0);
    assert(s_nudge_sat_since_ms == 0 && s_nudge_sat_last_ms == 0);
    assert(s_nudge_sat_consecutive_samples == 0);
    assert(s_nudge_sat_total_ms == 1000);
    assert(s_nudge_sat_events == 4);
    assert(s_nudge_sat_max_consecutive_samples == 8);
}

static void test_catchup_resets_only_in_sampler_after_seek_done(void)
{
    reset_test_state();
    s_pl = (void *)1;
    s_started = 1;
    s_player_generation = 7;
    s_base_n = NUDGE_BASE_TICKS;
    s_base_min = 180;
    s_lead0 = 180;
    s_corr_us = 40000;
    s_tick_prev_ms = 900;
    s_last_video_pts_ms = 1000;
    s_last_video_t = 0; /* Stale video sample: catch-up proceeds without NUDGE updates. */
    test_playing_ms = 100;
    esplus_cfg.target_depth_ms = 100;
    esplus_cfg.catchup_ms = 150;

    esplus_sample_tick(1000);
    assert(s_catchup_state == CATCHUP_IDLE);
    assert(s_corr_us == 40000);
    esplus_sample_tick(1150);
    assert(s_catchup_state == CATCHUP_PENDING);
    assert(test_seek_calls == 1 && test_begin_seek_calls == 1 && test_end_seek_calls == 1);
    assert(s_corr_us != 0 && s_base_n == NUDGE_BASE_TICKS);

    on_seek_done((void *)(uintptr_t)7);
    assert(s_catchup_state == CATCHUP_COMPLETED);
    assert(s_catchup_completion_handled == 0);
    assert(s_corr_us != 0 && s_base_n == NUDGE_BASE_TICKS);

    esplus_sample_tick(1300);
    assert(s_catchup_completion_handled == 1);
    assert(s_corr_us == 0 && s_base_n == 0 && s_lead0 == 0);
    /* The completion branch clears the previous tick; this same sampler then records now_ms. */
    assert(s_tick_prev_ms == 1300);
    esplus_sample_tick(1450);
    assert(s_catchup_completion_handled == 1);
    assert(test_seek_calls == 1);
}

int main(void)
{
    test_reference_four_samples();
    test_hysteresis_and_asymmetric_backoff();
    test_dynamic_and_global_limits();
    test_sampler_saturation_exit_and_reset_counters();
    test_catchup_resets_only_in_sampler_after_seek_done();
    puts("NUDGE tests passed");
    return 0;
}
