/*
 * esplus_player.c - shared native ESPlus player lifecycle for the WMP sinks.
 * The selected ADD or SET ABI is resolved once and all native calls pass
 * through the project-owned typed adapter. Moonlight Common C owns session
 * validity and disconnection. This module does not run a session watchdog or
 * decide that a session should be aborted; it can adjust video PTS and perform
 * a one-shot playback-queue catch-up seek when the configured threshold is exceeded.
 */
/* Expose POSIX.1-2008 condition-variable clock selection under -std=c11. */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <pthread.h>
#include <errno.h>
#include <stdint.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <dlfcn.h>
#ifdef MLT_TRACE
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include "esplus_player.h"
#include "esplus_idr_gate.h"
#include "frame_pacer.h"
#include "Limelight.h"
#include "esplus_stats.h"
#include "mldiag.h"
#include "mltrace.h"
#ifdef WMP_ESPLUS_PACING_HARNESS
extern void wmp_frame_pacer_test_before_reanchor_commit(void);
#endif

#define WMP_ESPLUS_ERROR_NOT_SUPPORTED_FORMAT 0xfe6c1008u

/*
 * Ecore is provided by the TV firmware. Load it at runtime instead of linking
 * against it: Ecore_Wl2 pulls in a large firmware-specific EFL/Wayland/TBM
 * dependency tree that should not become a build-time sysroot requirement.
 */
static void *s_ecore_lib, *s_ecore_wl2_lib;
static int (*p_ecore_init)(void);
static int (*p_ecore_shutdown)(void);
static int (*p_ecore_wl2_init)(void);
static int (*p_ecore_wl2_shutdown)(void);
static void *(*p_ecore_wl2_display_connect)(const char *);
static void (*p_ecore_wl2_display_disconnect)(void *);
static void *(*p_ecore_wl2_window_new)(void *, void *, int, int, int, int);
static void (*p_ecore_wl2_window_show)(void *);
static void (*p_ecore_wl2_window_lower)(void *);
static void (*p_ecore_wl2_window_alpha_set)(void *, unsigned char);
static void (*p_ecore_wl2_window_free)(void *);
static void (*p_ecore_wl2_display_flush)(void *);
static void (*p_ecore_wl2_display_screen_size_get)(void *, int *, int *);
static void (*p_ecore_wl2_display_sync)(void *);
static void *(*p_ecore_main_loop_thread_safe_call_sync)(void *(*)(void *), void *);

#define ecore_init p_ecore_init
#define ecore_shutdown p_ecore_shutdown
#define ecore_wl2_init p_ecore_wl2_init
#define ecore_wl2_shutdown p_ecore_wl2_shutdown
#define ecore_wl2_display_connect p_ecore_wl2_display_connect
#define ecore_wl2_display_disconnect p_ecore_wl2_display_disconnect
#define ecore_wl2_window_new p_ecore_wl2_window_new
#define ecore_wl2_window_show p_ecore_wl2_window_show
#define ecore_wl2_window_lower p_ecore_wl2_window_lower
#define ecore_wl2_window_alpha_set p_ecore_wl2_window_alpha_set
#define ecore_wl2_window_free p_ecore_wl2_window_free
#define ecore_wl2_display_flush p_ecore_wl2_display_flush
#define ecore_wl2_display_screen_size_get p_ecore_wl2_display_screen_size_get
#define ecore_wl2_display_sync p_ecore_wl2_display_sync
#define ecore_main_loop_thread_safe_call_sync p_ecore_main_loop_thread_safe_call_sync


#define LOAD_ECORE(handle, symbol) do { \
    *(void **)(&p_##symbol) = dlsym((handle), #symbol); \
    if (!p_##symbol) goto fail; \
} while (0)

static int ecore_runtime_load(void)
{
    const char *error;

    if (s_ecore_lib && s_ecore_wl2_lib) return 1;

    s_ecore_lib = dlopen("libecore.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!s_ecore_lib) goto fail;

    s_ecore_wl2_lib = dlopen("libecore_wl2.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!s_ecore_wl2_lib) goto fail;

    LOAD_ECORE(s_ecore_lib, ecore_init);
    LOAD_ECORE(s_ecore_lib, ecore_shutdown);
    LOAD_ECORE(s_ecore_lib, ecore_main_loop_thread_safe_call_sync);
    LOAD_ECORE(s_ecore_wl2_lib, ecore_wl2_init);
    LOAD_ECORE(s_ecore_wl2_lib, ecore_wl2_shutdown);
    LOAD_ECORE(s_ecore_wl2_lib, ecore_wl2_display_connect);
    LOAD_ECORE(s_ecore_wl2_lib, ecore_wl2_display_disconnect);
    LOAD_ECORE(s_ecore_wl2_lib, ecore_wl2_window_new);
    LOAD_ECORE(s_ecore_wl2_lib, ecore_wl2_window_show);

    /* Optional across firmware versions. Their absence is not a load failure. */
    *(void **)(&p_ecore_wl2_window_lower) =
        dlsym(s_ecore_wl2_lib, "ecore_wl2_window_lower");
    LOAD_ECORE(s_ecore_wl2_lib, ecore_wl2_window_alpha_set);
    LOAD_ECORE(s_ecore_wl2_lib, ecore_wl2_window_free);
    LOAD_ECORE(s_ecore_wl2_lib, ecore_wl2_display_flush);
    *(void **)(&p_ecore_wl2_display_screen_size_get) =
        dlsym(s_ecore_wl2_lib, "ecore_wl2_display_screen_size_get");
    *(void **)(&p_ecore_wl2_display_sync) =
        dlsym(s_ecore_wl2_lib, "ecore_wl2_display_sync");

    return 1;

fail:
    error = dlerror();
    (void)error;
    MLT("ecore runtime load failed: %s", error ? error : "missing required symbol");
    if (s_ecore_wl2_lib) dlclose(s_ecore_wl2_lib);
    if (s_ecore_lib) dlclose(s_ecore_lib);
    s_ecore_wl2_lib = s_ecore_lib = NULL;
    return 0;
}

static void ecore_runtime_unload(void)
{
    if (s_ecore_wl2_lib) dlclose(s_ecore_wl2_lib);
    if (s_ecore_lib) dlclose(s_ecore_lib);
    s_ecore_wl2_lib = s_ecore_lib = NULL;
}

static wmp_esplus_api_t s_api;
static wmp_esplus_adapter_t s_adapter;
static void *s_pl;
static void *s_disp, *s_win;
static int s_ecore;
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t s_recovery_lock = PTHREAD_MUTEX_INITIALIZER;
static int opus_recovery_worker_start(void);
static void esplus_close_internal(void);
static void drain_audio_buffer_status_events(void);
static uint64_t esplus_mono_ns(void);
static void esplus_audio_rebuild_maybe_resume_locked(void);
static int prepare_watchdog_worker_start(void);
static int esplus_start_prepare_if_ready(void);
static void esplus_prepare_watchdog_arm_locked(int stage, uint32_t timeout_ms);
static void esplus_prepare_watchdog_disarm_locked(void);
static pthread_t s_opus_recovery_thread;
static int s_opus_recovery_thread_started;
static unsigned s_player_generation;

#define ESPLUS_AUDIO_BUFFER_TRACE_CAPACITY 128u
typedef struct {
    uint32_t sequence;
    unsigned player_generation;
    int stream;
    int status;
    uint64_t mono_timestamp_ms;
} esplus_audio_buffer_trace_slot_t;

static esplus_audio_buffer_trace_slot_t
    s_audio_buffer_trace_slots[ESPLUS_AUDIO_BUFFER_TRACE_CAPACITY];
static uint32_t s_audio_buffer_trace_write_pos;
static uint32_t s_audio_buffer_trace_read_pos;
static uint32_t s_audio_buffer_trace_dropped;
static uint64_t s_audio_buffer_trace_dropped_reported;
static wmp_esplus_audio_info_t s_cached_opus_pcm_info;
static int s_cached_opus_pcm_info_valid;
static volatile int s_opus_fallback_error;
static volatile int s_opus_fallback_ready;
static int s_opus_fallback_attempted;
static wmp_esplus_video_info_t s_cached_video_info;
static void *s_cached_video_codec_data;
static int s_cached_video_info_valid;
static int s_cached_window_width, s_cached_window_height;
static pthread_cond_t s_state_cv = PTHREAD_COND_INITIALIZER;
static volatile int s_prepared, s_prepare_ok, s_started;
static volatile uint64_t s_video_start_completed_ms;
static int s_video_ready;
static int s_audio_ready;
static int s_prepare_failed, s_start_failed;
static int s_start_tried, s_player_closing;
static volatile int s_player_error;
static volatile int s_prepare_called;
static int s_audio_enabled = 1;
static int s_audio_registration_done;
static int s_prepare_requested;
static volatile int s_prepare_started;
static int s_video_preroll_ready, s_prepare_terminal;
static int s_prepare_call_inflight, s_prepare_close_waiting;
static pthread_t s_prepare_watchdog_thread;
static int s_prepare_watchdog_thread_started;
static uint64_t s_prepare_watchdog_deadline_ns, s_prepare_watchdog_epoch;
static unsigned s_prepare_watchdog_player_generation;
static int s_prepare_watchdog_stage;
static volatile uint64_t s_audio_preroll_first_ns, s_audio_preroll_packets, s_audio_preroll_bytes;
static volatile uint64_t s_audio_before_prepare, s_audio_before_ready;
static volatile uint32_t s_audio_preroll_codec;
static int s_audio_preroll_timed_out;
#ifdef WMP_ESPLUS_PACING_HARNESS
static volatile int s_test_video_feed_enabled = -1;
static volatile int s_test_video_ready = -1;
#endif
/* Give the host/capture/encoder path up to 5 s to deliver a complete IDR preroll. */
#define ESPLUS_PREROLL_TIMEOUT_MS 10000u
/* Audio registration is a separate client-side stage; keep its existing 3 s bound. */
#define ESPLUS_AUDIO_REGISTRATION_TIMEOUT_MS 10000u
#define ESPLUS_PREPARE_TIMEOUT_MS 10000u
#define ESPLUS_WATCHDOG_STAGE_NONE 0
#define ESPLUS_WATCHDOG_STAGE_PREROLL 1
#define ESPLUS_WATCHDOG_STAGE_AUDIO_REGISTRATION 2
#define ESPLUS_WATCHDOG_STAGE_PREPARE 3
#define ESPLUS_WATCHDOG_STAGE_AUDIO_PREROLL 4
#define ESPLUS_AUDIO_PREROLL_TIMEOUT_MS 3000u
static uint64_t s_idr_t0, s_idr_last;
static unsigned s_idr_n, s_video_tries;
static volatile int s_diag_submit_seen;
static volatile int s_diag_feeder_rejection_logged;
static volatile int s_diag_playback_clock_seen;
static volatile int s_diag_buffer_callbacks;
#define IDR_FIRST_MS 300
#define IDR_EVERY_MS 500
#define IDR_MAX 10

extern void LiRequestIdrFrame(void);

esplus_stats_t esplus_stats;
esplus_cfg_t esplus_cfg;
volatile int esplus_performance_stats_enabled;


static uint64_t s_last_video_pts_ms, s_last_audio_pts_ms;
static int s_last_audio_pts_valid; /* Protected by s_lock. */
static uint64_t s_last_video_t; /* monotonic time of newest accepted video packet */
volatile int s_need_idr;
typedef enum {
    CATCHUP_IDLE = 0,
    CATCHUP_PENDING,
    CATCHUP_COMPLETED,
    CATCHUP_FAILED
} catchup_state_e;

#define CATCHUP_SEEK_TIMEOUT_MS 12000

static volatile int s_catchup_state;
static volatile int s_catchup_completion_handled;
static uint64_t s_catchup_started_ms;
static int s_catchup_hits;
static uint64_t s_stream_clock_origin_ns;
/*
 * Frame pacing has an independent synchronization domain. The condition
 * variable uses CLOCK_MONOTONIC because its deadlines are derived from the
 * monotonic stream clock, not wall-clock time. These objects have process
 * lifetime and are initialized exactly once on first use.
 */
static pthread_mutex_t s_frame_pacing_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_frame_pacing_cond;
static pthread_once_t s_frame_pacing_once = PTHREAD_ONCE_INIT;
static int s_frame_pacing_sync_status = -1;
#ifdef WMP_ESPLUS_PACING_HARNESS
static int s_frame_pacing_test_force_init_failure;
void esplus_frame_pacing_test_force_init_failure(int enabled)
{
    s_frame_pacing_test_force_init_failure = enabled != 0;
}
static int s_frame_pacing_test_force_pace_error;
void esplus_frame_pacing_test_force_pace_error(int enabled)
{
    s_frame_pacing_test_force_pace_error = enabled != 0;
}
#endif
static uint64_t s_frame_pacing_generation;
static uint64_t s_frame_pacing_pts_origin_ns;
static uint64_t s_frame_pacing_clock_origin_ns;
static int s_frame_pacing_origin_set;
static uint64_t s_frame_pacing_last_pts_ns;
static int s_frame_pacing_last_pts_valid;
static uint64_t s_frame_pacing_max_pts_ns;
static int s_frame_pacing_max_pts_valid;
static unsigned s_frame_pacing_waiters;
#ifdef WMP_ESPLUS_PACING_HARNESS
static uint64_t s_frame_pacing_test_calls;
static uint64_t s_frame_pacing_test_wait_calls;
static uint64_t s_frame_pacing_test_max_wait_ns;
#endif
static volatile int s_frame_pacing_enabled;
static uint64_t s_fps_t0;
static uint32_t s_fps_sub0;

void esplus_set_performance_stats_enabled(int enabled)
{
    pthread_mutex_lock(&s_lock);
    if (enabled) {
        s_fps_t0 = 0;
        s_fps_sub0 = __atomic_load_n(&esplus_stats.submitted, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.fps_submitted, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.host_latency_total, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.host_latency_count, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.host_latency_min, UINT32_MAX, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.host_latency_max, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.host_latency_window_total, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.host_latency_window_count, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.host_latency_window_min, UINT32_MAX, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.host_latency_window_max, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.capture_timing_window_total_us, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.capture_timing_window_count, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.capture_timing_window_min_us, UINT64_MAX, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.capture_timing_window_max_us, 0, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&esplus_performance_stats_enabled, enabled != 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&s_lock);
}
static int64_t s_corr_us;
static uint64_t s_tick_prev_ms;
static volatile uint32_t s_tick_seq;

static pthread_t s_smp_th;
static pthread_mutex_t s_smp_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_smp_cv;
static int s_smp_run, s_smp_stop;

static int mlc_env_int(const char *name, int def)
{
    const char *v = getenv(name);
    char *end;
    long n;
    if (!v || !*v) return def;
    n = strtol(v, &end, 10);
    return *end || n < 0 ? def : (int)n;
}

static volatile int s_auto_nudge;
static uint64_t s_diag_nudge_log_ms;
static uint64_t s_diag_nudge_calc_log_ms;
/* Session-scoped NUDGE upper-cap saturation telemetry; sampler-thread owned. */
static uint64_t s_nudge_sat_since_ms, s_nudge_sat_last_ms, s_nudge_sat_total_ms;
static uint64_t s_nudge_sat_events;
static uint32_t s_nudge_sat_consecutive_samples, s_nudge_sat_max_consecutive_samples;
#ifndef WMP_ESPLUS_PACING_HARNESS
static uint64_t s_diag_nudge_pts_log_ms;
#endif

static void load_cfg(void)
{
    const char *m = getenv("MLENGINE_LATENCY_MODE");
    /* Use the bounded PTS nudge by default. Arrival substitution remains an
     * explicit opt-in; AVOC Game Mode is a display mode, not a PTS policy. */
    esplus_cfg.latency_mode = (!m || !strcmp(m, "nudge")) ? ESPLUS_LAT_NUDGE :
        !strcmp(m, "arrival") ? ESPLUS_LAT_ARRIVAL : ESPLUS_LAT_OFF;
    esplus_cfg.target_depth_ms = mlc_env_int("MLENGINE_TARGET_DEPTH_MS", 100);
    esplus_cfg.nudge_max_ms_per_s = mlc_env_int("MLENGINE_NUDGE_MAX_MS_PER_S", 20);
    /* Stage-1 asynchronous video transport never sheds dependent access units. */
    esplus_cfg.drop_after_ms = 0;
    esplus_cfg.depth_poll_ms = mlc_env_int("MLENGINE_DEPTH_POLL_MS", 150);
    /* Enable bounded catch-up by default: require two consecutive samples
     * above 150 ms before requesting a seek. The environment variable can
     * override the threshold; zero explicitly disables catch-up. */
    esplus_cfg.catchup_ms = mlc_env_int("MLENGINE_CATCHUP_MS", 150);
    if (!s_api.get_playing_time || !s_api.seek) esplus_cfg.catchup_ms = 0;
    /* Arrival timestamps need no player query; nudge requires the optional playback clock. */
    if (esplus_cfg.latency_mode == ESPLUS_LAT_NUDGE && !s_api.get_playing_time)
        esplus_cfg.latency_mode = ESPLUS_LAT_OFF;
    if (esplus_cfg.catchup_ms > 0)
        MLT("catchup validation ENABLED threshold=%dms consecutive_samples=2 seek_api=%d; seek_done setter registration is logged by adapter_bind",
            esplus_cfg.catchup_ms, s_api.seek != NULL);
    else
        MLT("catchup disabled by configuration or unavailable native seek API");
    MLT("cfg latency=%d target=%d nudge=%d drop_after=%d poll=%d catchup=%d family=%s",
        esplus_cfg.latency_mode, esplus_cfg.target_depth_ms,
        esplus_cfg.nudge_max_ms_per_s, esplus_cfg.drop_after_ms,
        esplus_cfg.depth_poll_ms, esplus_cfg.catchup_ms,
        wmp_esplus_family_name(s_api.selected_family));
}

int esplus_lat_mode(void)
{
    if (esplus_cfg.latency_mode == ESPLUS_LAT_OFF &&
        __atomic_load_n(&s_auto_nudge, __ATOMIC_RELAXED))
        return ESPLUS_LAT_NUDGE;
    return esplus_cfg.latency_mode;
}

#define NUDGE_FRESH_MS 100
#define NUDGE_HYST_MS 10
#define NUDGE_BASE_TICKS 4
#define NUDGE_BACKOFF 4
static int s_base_n;
static int32_t s_base_min;
static volatile int32_t s_lead0;

static void nudge_reset(void)
{
    uint64_t now_ms = esplus_mono_ms();
    if (s_nudge_sat_consecutive_samples && s_nudge_sat_last_ms &&
        now_ms >= s_nudge_sat_last_ms)
        s_nudge_sat_total_ms += now_ms - s_nudge_sat_last_ms;
    s_nudge_sat_since_ms = 0;
    s_nudge_sat_last_ms = 0;
    s_nudge_sat_consecutive_samples = 0;
    __atomic_store_n(&s_corr_us, 0, __ATOMIC_RELAXED);
    s_base_n = 0;
    s_base_min = 0;
    s_lead0 = 0;
}

static void nudge(int32_t lead, uint64_t now_ms)
{
    int64_t err, step, cap, correction_us, previous_correction_us;
    int target = esplus_cfg.target_depth_ms;

    if (esplus_lat_mode() != ESPLUS_LAT_NUDGE) return;
    if (s_base_n < NUDGE_BASE_TICKS) {
        if (!s_base_n || lead < s_base_min) s_base_min = lead;
        if (++s_base_n < NUDGE_BASE_TICKS) return;
        s_lead0 = s_base_min > 0 ? s_base_min : 1;
        MLT("nudge: baseline lead=%dms target=%dms", s_lead0, target);
    }
    if (!s_tick_prev_ms) return;

    err = (int64_t)lead - target;
    step = (int64_t)esplus_cfg.nudge_max_ms_per_s *
           (int64_t)(now_ms - s_tick_prev_ms);
    correction_us = __atomic_load_n(&s_corr_us, __ATOMIC_RELAXED);
    previous_correction_us = correction_us;
    if (err > NUDGE_HYST_MS)
        correction_us += err * 1000 < step ? err * 1000 : step;
    else if (err < -NUDGE_HYST_MS)
        correction_us -= -err * 1000 < step * NUDGE_BACKOFF
            ? -err * 1000 : step * NUDGE_BACKOFF;

    cap = ((int64_t)s_lead0 - target) * 1000;
    if (cap < 0) cap = 0;
    if (correction_us > cap) correction_us = cap;
    if (correction_us > 1000000) correction_us = 1000000;
    if (correction_us < -1000000) correction_us = -1000000;
    __atomic_store_n(&s_corr_us, correction_us, __ATOMIC_RELAXED);
    if (correction_us != previous_correction_us &&
        now_ms >= s_diag_nudge_calc_log_ms &&
        now_ms - s_diag_nudge_calc_log_ms >= 1000) {
        s_diag_nudge_calc_log_ms = now_ms;
        MLT("nudge correction calculated lead_ms=%d target_ms=%d elapsed_ms=%llu previous_corr_us=%lld new_corr_us=%lld delta_us=%lld",
            lead, target, (unsigned long long)(now_ms - s_tick_prev_ms),
            (long long)previous_correction_us, (long long)correction_us,
            (long long)(correction_us - previous_correction_us));
    }
}

int64_t esplus_correction_us(void)
{
    return __atomic_load_n(&s_corr_us, __ATOMIC_RELAXED);
}
uint32_t esplus_sample_seq(void) { return s_tick_seq; }
int esplus_video_ready(void)
{
#ifdef WMP_ESPLUS_PACING_HARNESS
    int test_override = __atomic_load_n(&s_test_video_ready, __ATOMIC_ACQUIRE);
    if (test_override >= 0)
        return test_override;
#endif
    uint64_t playing_ms = 0;
    int ready = 0;

    /* Accepted packets are not proof of playback. Wait until ESPlus reports
     * that its playback clock has advanced before revealing the video surface. */
    pthread_mutex_lock(&s_lock);
    if (s_pl && __atomic_load_n(&s_started, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&esplus_stats.submitted, __ATOMIC_ACQUIRE) > 0 &&
        wmp_esplus_adapter_get_playing_time(&s_adapter, &playing_ms) &&
        playing_ms > 0) {
        ready = 1;
    }
    pthread_mutex_unlock(&s_lock);
    return ready;
}

static uint64_t esplus_mono_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static void esplus_prepare_watchdog_arm_locked(int stage, uint32_t timeout_ms)
{
    ++s_prepare_watchdog_epoch;
    s_prepare_watchdog_stage = stage;
    s_prepare_watchdog_player_generation = __atomic_load_n(&s_player_generation, __ATOMIC_ACQUIRE);
    s_prepare_watchdog_deadline_ns = esplus_mono_ns() + (uint64_t)timeout_ms * 1000000ull;
    pthread_cond_broadcast(&s_state_cv);
}
static void esplus_prepare_watchdog_disarm_locked(void)
{
    ++s_prepare_watchdog_epoch;
    s_prepare_watchdog_stage = ESPLUS_WATCHDOG_STAGE_NONE;
    s_prepare_watchdog_deadline_ns = 0;
    pthread_cond_broadcast(&s_state_cv);
}
extern void VidEsplus_BeginPlayerRebuild(void);
extern uint64_t VidEsplus_GetTransportGeneration(void);
extern void VidEsplus_NotifyVideoReady(void);
static void esplus_prepare_watchdog_expire(unsigned player_generation,
        uint64_t watchdog_epoch, uint64_t transport_generation, int stage)
{
    int valid = 0, report_failure = 0;
    pthread_mutex_lock(&s_recovery_lock);
    pthread_mutex_lock(&s_lock);
    if (s_player_generation == player_generation &&
        s_prepare_watchdog_epoch == watchdog_epoch &&
        s_prepare_watchdog_deadline_ns == 0 && s_prepare_requested &&
        !s_prepare_failed && !s_prepare_terminal &&
        !__atomic_load_n(&s_player_closing, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&s_player_error, __ATOMIC_ACQUIRE)) {
        if (stage == ESPLUS_WATCHDOG_STAGE_PREROLL) valid = !s_video_preroll_ready;
        else if (stage == ESPLUS_WATCHDOG_STAGE_AUDIO_REGISTRATION)
            valid = s_video_preroll_ready && s_audio_enabled && !s_audio_registration_done;
        else if (stage == ESPLUS_WATCHDOG_STAGE_AUDIO_PREROLL)
            valid = s_video_preroll_ready && s_audio_enabled && s_audio_registration_done &&
                !__atomic_load_n(&s_prepare_started, __ATOMIC_ACQUIRE) &&
                !__atomic_load_n(&s_audio_preroll_packets, __ATOMIC_ACQUIRE) &&
                !s_audio_preroll_timed_out;
        else if (stage == ESPLUS_WATCHDOG_STAGE_PREPARE)
            valid = __atomic_load_n(&s_prepare_started, __ATOMIC_ACQUIRE) &&
                !(__atomic_load_n(&s_prepared, __ATOMIC_ACQUIRE) && s_prepare_ok &&
                  __atomic_load_n(&s_video_ready, __ATOMIC_ACQUIRE) &&
                  (!s_audio_enabled || __atomic_load_n(&s_audio_ready, __ATOMIC_ACQUIRE)));
        if (valid && stage != ESPLUS_WATCHDOG_STAGE_AUDIO_PREROLL) {
            s_prepare_terminal = 1;
            __atomic_store_n(&s_player_closing, 1, __ATOMIC_RELEASE);
            esplus_prepare_watchdog_disarm_locked();
        }
    }
    pthread_mutex_unlock(&s_lock);
    if (valid && stage == ESPLUS_WATCHDOG_STAGE_AUDIO_PREROLL) {
        if (VidEsplus_GetTransportGeneration() == transport_generation) {
            pthread_mutex_lock(&s_lock);
            if (s_player_generation == player_generation &&
                s_prepare_watchdog_epoch == watchdog_epoch &&
                s_prepare_requested && !s_prepare_started && !s_prepare_failed &&
                !s_prepare_terminal && !s_audio_preroll_packets) {
                s_audio_preroll_timed_out = 1;
                esplus_prepare_watchdog_disarm_locked();
            } else {
                valid = 0;
            }
            pthread_mutex_unlock(&s_lock);
            if (valid) {
                MLT("audio preroll timeout: no packet received within %ums; continuing prepare_async without audio preroll",
                    ESPLUS_AUDIO_PREROLL_TIMEOUT_MS);
                pthread_mutex_unlock(&s_recovery_lock);
                (void)esplus_start_prepare_if_ready();
                return;
            }
        } else {
            pthread_mutex_lock(&s_lock);
            if (s_player_generation == player_generation && s_prepare_requested &&
                !s_prepare_started && !s_prepare_failed)
                esplus_prepare_watchdog_arm_locked(ESPLUS_WATCHDOG_STAGE_AUDIO_PREROLL,
                                                   ESPLUS_AUDIO_PREROLL_TIMEOUT_MS);
            pthread_mutex_unlock(&s_lock);
            valid = 0;
        }
    }
    if (valid && VidEsplus_GetTransportGeneration() == transport_generation) {
        MLT("ESPlus startup watchdog timeout stage=%d player_generation=%u transport_generation=%llu",
            stage, player_generation, (unsigned long long)transport_generation);
        VidEsplus_BeginPlayerRebuild();
        esplus_close_internal();
        pthread_mutex_lock(&s_lock);
        s_prepare_terminal = 1;
        s_prepare_failed = 1;
        s_prepare_requested = 0;
        __atomic_store_n(&s_prepare_started, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&s_player_error, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&s_player_closing, 1, __ATOMIC_RELEASE);
        pthread_cond_broadcast(&s_state_cv);
        pthread_mutex_unlock(&s_lock);
        report_failure = 1;
    } else if (valid) {
        pthread_mutex_lock(&s_lock);
        s_prepare_terminal = 0;
        __atomic_store_n(&s_player_closing, 0, __ATOMIC_RELEASE);
        if (s_prepare_requested && !s_prepare_failed)
            esplus_prepare_watchdog_arm_locked(stage,
                stage == ESPLUS_WATCHDOG_STAGE_PREPARE ? ESPLUS_PREPARE_TIMEOUT_MS :
                stage == ESPLUS_WATCHDOG_STAGE_AUDIO_REGISTRATION ? ESPLUS_AUDIO_REGISTRATION_TIMEOUT_MS :
                stage == ESPLUS_WATCHDOG_STAGE_AUDIO_PREROLL ? ESPLUS_AUDIO_PREROLL_TIMEOUT_MS :
                ESPLUS_PREROLL_TIMEOUT_MS);
        pthread_cond_broadcast(&s_state_cv);
        pthread_mutex_unlock(&s_lock);
    }
    pthread_mutex_unlock(&s_recovery_lock);
    if (report_failure) LiReportVideoRendererError();
}
static void *prepare_watchdog_worker(void *unused)
{
    (void)unused;
    for (;;) {
        unsigned player_generation;
        uint64_t watchdog_epoch, transport_generation;
        int stage;
        pthread_mutex_lock(&s_lock);
        for (;;) {
            uint64_t now_ns, remaining_ns;
            struct timespec wake;
            if (!s_prepare_watchdog_deadline_ns) {
                pthread_cond_wait(&s_state_cv, &s_lock);
                continue;
            }
            now_ns = esplus_mono_ns();
            if (now_ns >= s_prepare_watchdog_deadline_ns) {
                player_generation = s_prepare_watchdog_player_generation;
                watchdog_epoch = s_prepare_watchdog_epoch;
                stage = s_prepare_watchdog_stage;
                s_prepare_watchdog_deadline_ns = 0;
                break;
            }
            remaining_ns = s_prepare_watchdog_deadline_ns - now_ns;
            if (remaining_ns > 100000000ull) remaining_ns = 100000000ull;
            clock_gettime(CLOCK_REALTIME, &wake);
            wake.tv_sec += (time_t)(remaining_ns / 1000000000ull);
            wake.tv_nsec += (long)(remaining_ns % 1000000000ull);
            if (wake.tv_nsec >= 1000000000L) { ++wake.tv_sec; wake.tv_nsec -= 1000000000L; }
            (void)pthread_cond_timedwait(&s_state_cv, &s_lock, &wake);
        }
        pthread_mutex_unlock(&s_lock);
        transport_generation = VidEsplus_GetTransportGeneration();
        esplus_prepare_watchdog_expire(player_generation, watchdog_epoch,
                                        transport_generation, stage);
    }
    return NULL;
}

#ifdef WMP_ESPLUS_PACING_HARNESS
int esplus_prepare_watchdog_test_fire(int stage, unsigned callback_mask,
                                      int stale_player, int stale_transport)
{
    unsigned player_generation;
    uint64_t watchdog_epoch, transport_generation;
    int terminal;
    pthread_mutex_lock(&s_lock);
    s_prepare_terminal = 0;
    __atomic_store_n(&s_player_closing, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_player_error, 0, __ATOMIC_RELEASE);
    s_prepare_requested = 1;
    s_prepare_failed = 0;
    s_audio_preroll_timed_out = 0;
    __atomic_store_n(&s_audio_preroll_packets, 0, __ATOMIC_RELEASE);
    s_video_preroll_ready = stage != ESPLUS_WATCHDOG_STAGE_PREROLL;
    s_audio_enabled = stage == ESPLUS_WATCHDOG_STAGE_AUDIO_REGISTRATION ||
                      stage == ESPLUS_WATCHDOG_STAGE_AUDIO_PREROLL;
    s_audio_registration_done = stage != ESPLUS_WATCHDOG_STAGE_AUDIO_REGISTRATION;
    __atomic_store_n(&s_prepare_started, stage == ESPLUS_WATCHDOG_STAGE_PREPARE, __ATOMIC_RELEASE);
    __atomic_store_n(&s_video_ready, (callback_mask & 1u) != 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_audio_ready, (callback_mask & 2u) != 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_prepared, (callback_mask & 4u) != 0, __ATOMIC_RELEASE);
    s_prepare_ok = (callback_mask & 8u) != 0;
    ++s_prepare_watchdog_epoch;
    s_prepare_watchdog_stage = stage;
    s_prepare_watchdog_deadline_ns = 0;
    player_generation = __atomic_load_n(&s_player_generation, __ATOMIC_ACQUIRE);
    if (stale_player) ++player_generation;
    s_prepare_watchdog_player_generation = player_generation;
    watchdog_epoch = s_prepare_watchdog_epoch;
    pthread_mutex_unlock(&s_lock);

    transport_generation = VidEsplus_GetTransportGeneration();
    if (stale_transport)
        transport_generation = transport_generation ? transport_generation - 1 : UINT64_MAX;
    esplus_prepare_watchdog_expire(player_generation, watchdog_epoch,
                                   transport_generation, stage);

    pthread_mutex_lock(&s_lock);
    terminal = s_prepare_terminal;
    pthread_mutex_unlock(&s_lock);
    return terminal;
}

int esplus_prepare_watchdog_test_is_armed(void)
{
    int armed;
    pthread_mutex_lock(&s_lock);
    armed = s_prepare_watchdog_deadline_ns != 0;
    pthread_mutex_unlock(&s_lock);
    return armed;
}
void esplus_prepare_watchdog_test_set_call_inflight(int active)
{
    pthread_mutex_lock(&s_lock);
    s_prepare_call_inflight = active != 0;
    pthread_cond_broadcast(&s_state_cv);
    pthread_mutex_unlock(&s_lock);
}
int esplus_prepare_watchdog_test_is_waiting_for_call(void)
{
    int waiting;
    pthread_mutex_lock(&s_lock);
    waiting = s_prepare_close_waiting;
    pthread_mutex_unlock(&s_lock);
    return waiting;
}
#endif

static int prepare_watchdog_worker_start(void)
{
    if (s_prepare_watchdog_thread_started) return 0;
    if (pthread_create(&s_prepare_watchdog_thread, NULL, prepare_watchdog_worker, NULL) != 0)
        return -1;
    pthread_detach(s_prepare_watchdog_thread);
    s_prepare_watchdog_thread_started = 1;
    return 0;
}
int esplus_video_feed_enabled(void)
{
#ifdef WMP_ESPLUS_PACING_HARNESS
    int override = __atomic_load_n(&s_test_video_feed_enabled, __ATOMIC_ACQUIRE);
    if (override >= 0) return override;
#endif
    return __atomic_load_n(&s_video_ready, __ATOMIC_ACQUIRE);
}
#ifdef WMP_ESPLUS_PACING_HARNESS
void esplus_video_feed_test_set(int enabled)
{
    __atomic_store_n(&s_test_video_feed_enabled, enabled, __ATOMIC_RELEASE);
}
void esplus_video_ready_test_set(int ready)
{
    __atomic_store_n(&s_test_video_ready, ready, __ATOMIC_RELEASE);
}
#endif

void esplus_video_preroll_ready(void)
{
    pthread_mutex_lock(&s_lock);
    if (!__atomic_load_n(&s_player_closing, __ATOMIC_ACQUIRE) && !s_prepare_terminal) {
        s_video_preroll_ready = 1;
        if (s_prepare_requested && !__atomic_load_n(&s_prepare_started, __ATOMIC_ACQUIRE) && s_audio_enabled && !s_audio_registration_done)
            esplus_prepare_watchdog_arm_locked(ESPLUS_WATCHDOG_STAGE_AUDIO_REGISTRATION,
                                               ESPLUS_AUDIO_REGISTRATION_TIMEOUT_MS);
    }
    pthread_mutex_unlock(&s_lock);
    MLT("video preroll ready: complete access units and current-generation IDR retained");
    (void)esplus_start_prepare_if_ready();
}
void esplus_audio_preroll_record(uint32_t bytes, uint32_t codec)
{
    uint64_t now_ns = esplus_mono_ns(), expected = 0;
    (void)__atomic_compare_exchange_n(&s_audio_preroll_first_ns, &expected, now_ns, 0,
                                      __ATOMIC_RELAXED, __ATOMIC_RELAXED);
    __atomic_fetch_add(&s_audio_preroll_packets, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&s_audio_preroll_bytes, bytes, __ATOMIC_RELAXED);
    __atomic_store_n(&s_audio_preroll_codec, codec, __ATOMIC_RELAXED);
    if (!__atomic_load_n(&s_prepare_started, __ATOMIC_ACQUIRE))
        __atomic_fetch_add(&s_audio_before_prepare, 1, __ATOMIC_RELAXED);
    if (!__atomic_load_n(&s_audio_ready, __ATOMIC_ACQUIRE))
        __atomic_fetch_add(&s_audio_before_ready, 1, __ATOMIC_RELAXED);
    (void)esplus_start_prepare_if_ready();
}


void esplus_stream_clock_reset(void)
{
    __atomic_store_n(&s_stream_clock_origin_ns, 0, __ATOMIC_RELEASE);
    esplus_frame_pacing_invalidate();
}

unsigned esplus_player_generation(void)
{
    return __atomic_load_n(&s_player_generation, __ATOMIC_ACQUIRE);
}

static void esplus_audio_rebuild_maybe_resume_locked(void)
{
    unsigned generation;
    /* Caller holds s_lock. Preserve the global s_lock -> audio-mutex order. */
    if (!s_audio_enabled ||
        !__atomic_load_n(&s_audio_ready, __ATOMIC_ACQUIRE) ||
        !esplus_stream_clock_pts_ns() ||
        __atomic_load_n(&s_player_closing, __ATOMIC_ACQUIRE) ||
        s_prepare_terminal || s_prepare_failed || s_start_failed ||
        __atomic_load_n(&s_player_error, __ATOMIC_ACQUIRE))
        return;
    generation = __atomic_load_n(&s_player_generation, __ATOMIC_ACQUIRE);
    AudEsplus_EndAudioRebuild(generation);
}

void esplus_stream_clock_start(void)
{
    uint64_t expected = 0;
    uint64_t now = esplus_mono_ns();
    (void)__atomic_compare_exchange_n(&s_stream_clock_origin_ns, &expected, now,
                                      0, __ATOMIC_RELEASE, __ATOMIC_ACQUIRE);
}

uint64_t esplus_stream_clock_pts_ns(void)
{
    uint64_t origin = __atomic_load_n(&s_stream_clock_origin_ns, __ATOMIC_ACQUIRE);
    uint64_t now;
    if (!origin) return 0;
    now = esplus_mono_ns();
    return now >= origin ? now - origin : 0;
}

void esplus_set_frame_pacing_enabled(int enabled)
{
    __atomic_store_n(&s_frame_pacing_enabled, enabled != 0, __ATOMIC_RELEASE);
}

int esplus_frame_pacing_enabled(void)
{
    return __atomic_load_n(&s_frame_pacing_enabled, __ATOMIC_ACQUIRE);
}

/*
 * Resolve the frame-pacing primitives through the handle of the ESPlus
 * library that owns the active player instance. Do not open separate libc or
 * libpthread handles: the player library's ELF dependency scope is the only
 * runtime lookup scope used here.
 */
static volatile int s_frame_pacing_loader_state;
static int (*p_frame_pacing_pthread_once)(pthread_once_t *, void (*)(void));
static int (*p_frame_pacing_mutex_lock)(pthread_mutex_t *);
static int (*p_frame_pacing_mutex_unlock)(pthread_mutex_t *);
static int (*p_frame_pacing_condattr_init)(pthread_condattr_t *);
static int (*p_frame_pacing_condattr_setclock)(pthread_condattr_t *, clockid_t);
static int (*p_frame_pacing_condattr_destroy)(pthread_condattr_t *);
static int (*p_frame_pacing_cond_init)(pthread_cond_t *, const pthread_condattr_t *);
static int (*p_frame_pacing_cond_broadcast)(pthread_cond_t *);
static int (*p_frame_pacing_cond_timedwait)(pthread_cond_t *, pthread_mutex_t *, const struct timespec *);
static int (*p_frame_pacing_clock_gettime)(clockid_t, struct timespec *);

#define LOAD_PACING_SYMBOL(handle, target, symbol) do { \
    *(void **)(&(target)) = dlsym((handle), (symbol)); \
    if (!(target)) goto fail; \
} while (0)

static int frame_pacing_posix_load(void)
{
#ifndef WMP_ESPLUS_PACING_HARNESS
    const char *error;
#endif
    int expected = 0;
    int state = __atomic_load_n(&s_frame_pacing_loader_state, __ATOMIC_ACQUIRE);

    if (state == 2) return 1;
    if (state == -1) return 0;
    if (!__atomic_compare_exchange_n(&s_frame_pacing_loader_state, &expected, 1,
                                     0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        do {
            state = __atomic_load_n(&s_frame_pacing_loader_state, __ATOMIC_ACQUIRE);
        } while (state == 1);
        return state == 2;
    }

#ifdef WMP_ESPLUS_PACING_HARNESS
    /* Host tests exercise the real pacer without constructing an ESPlus player. */
    p_frame_pacing_pthread_once = pthread_once;
    p_frame_pacing_mutex_lock = pthread_mutex_lock;
    p_frame_pacing_mutex_unlock = pthread_mutex_unlock;
    p_frame_pacing_condattr_init = pthread_condattr_init;
    p_frame_pacing_condattr_setclock = pthread_condattr_setclock;
    p_frame_pacing_condattr_destroy = pthread_condattr_destroy;
    p_frame_pacing_cond_init = pthread_cond_init;
    p_frame_pacing_cond_broadcast = pthread_cond_broadcast;
    p_frame_pacing_cond_timedwait = pthread_cond_timedwait;
    /* Preserve --wrap=clock_gettime in deterministic host-side pacing tests. */
    p_frame_pacing_clock_gettime = clock_gettime;
#else
    {
        void *player_library = s_api.library;
        if (!player_library) {
            MLT("frame pacing: ESPlus player library handle is unavailable");
            goto fail;
        }

        LOAD_PACING_SYMBOL(player_library, p_frame_pacing_pthread_once, "pthread_once");
        LOAD_PACING_SYMBOL(player_library, p_frame_pacing_mutex_lock, "pthread_mutex_lock");
        LOAD_PACING_SYMBOL(player_library, p_frame_pacing_mutex_unlock, "pthread_mutex_unlock");
        LOAD_PACING_SYMBOL(player_library, p_frame_pacing_condattr_init, "pthread_condattr_init");
        LOAD_PACING_SYMBOL(player_library, p_frame_pacing_condattr_setclock, "pthread_condattr_setclock");
        LOAD_PACING_SYMBOL(player_library, p_frame_pacing_condattr_destroy, "pthread_condattr_destroy");
        LOAD_PACING_SYMBOL(player_library, p_frame_pacing_cond_init, "pthread_cond_init");
        LOAD_PACING_SYMBOL(player_library, p_frame_pacing_cond_broadcast, "pthread_cond_broadcast");
        LOAD_PACING_SYMBOL(player_library, p_frame_pacing_cond_timedwait, "pthread_cond_timedwait");
        LOAD_PACING_SYMBOL(player_library, p_frame_pacing_clock_gettime, "clock_gettime");
    }
#endif
    __atomic_store_n(&s_frame_pacing_loader_state, 2, __ATOMIC_RELEASE);
    MLT("frame pacing: synchronization symbols resolved through active ESPlus player library handle");
    return 1;

#ifndef WMP_ESPLUS_PACING_HARNESS
fail:
    error = dlerror();
    (void)error; /* MLT may compile to a no-op in the test harness. */
    MLT("frame pacing: ESPlus player dependency scope lacks a required synchronization symbol: %s",
        error ? error : "symbol unavailable");
    p_frame_pacing_pthread_once = NULL;
    p_frame_pacing_mutex_lock = NULL;
    p_frame_pacing_mutex_unlock = NULL;
    p_frame_pacing_condattr_init = NULL;
    p_frame_pacing_condattr_setclock = NULL;
    p_frame_pacing_condattr_destroy = NULL;
    p_frame_pacing_cond_init = NULL;
    p_frame_pacing_cond_broadcast = NULL;
    p_frame_pacing_cond_timedwait = NULL;
    p_frame_pacing_clock_gettime = NULL;
    __atomic_store_n(&s_frame_pacing_loader_state, -1, __ATOMIC_RELEASE);
    return 0;
#endif
}

#undef LOAD_PACING_SYMBOL

static void frame_pacing_symbols_reset(void)
{
    /* Called only after the video transport has stopped using the player. */
    p_frame_pacing_pthread_once = NULL;
    p_frame_pacing_mutex_lock = NULL;
    p_frame_pacing_mutex_unlock = NULL;
    p_frame_pacing_condattr_init = NULL;
    p_frame_pacing_condattr_setclock = NULL;
    p_frame_pacing_condattr_destroy = NULL;
    p_frame_pacing_cond_init = NULL;
    p_frame_pacing_cond_broadcast = NULL;
    p_frame_pacing_cond_timedwait = NULL;
    p_frame_pacing_clock_gettime = NULL;
    __atomic_store_n(&s_frame_pacing_loader_state, 0, __ATOMIC_RELEASE);
}


static void frame_pacing_sync_init(void)
{
#ifdef WMP_ESPLUS_PACING_HARNESS
    if (s_frame_pacing_test_force_init_failure) {
        MLT("frame pacing: forced synchronization initialization failure (test)");
        return;
    }
#endif
    pthread_condattr_t attr;
    int rc;
    int attr_initialized = 0;
    int cond_initialized = 0;

    rc = p_frame_pacing_condattr_init(&attr);
    if (rc != 0) {
        MLT("frame pacing: pthread_condattr_init failed: %d", rc);
        return;
    }
    attr_initialized = 1;

    rc = p_frame_pacing_condattr_setclock(&attr, CLOCK_MONOTONIC);
    if (rc != 0) {
        MLT("frame pacing: p_frame_pacing_condattr_setclock(CLOCK_MONOTONIC) failed: %d", rc);
        goto done;
    }

    rc = p_frame_pacing_cond_init(&s_frame_pacing_cond, &attr);
    if (rc != 0) {
        MLT("frame pacing: pthread_cond_init failed: %d", rc);
        goto done;
    }
    cond_initialized = 1;

done:
    if (attr_initialized) {
        int destroy_rc = p_frame_pacing_condattr_destroy(&attr);
        if (destroy_rc != 0) {
            MLT("frame pacing: pthread_condattr_destroy failed: %d", destroy_rc);
            if (cond_initialized) {
                /* A synchronization setup error must fail pacing closed. */
                s_frame_pacing_sync_status = -1;
                return;
            }
            return;
        }
    }
    if (cond_initialized)
        s_frame_pacing_sync_status = 0;
}

int esplus_frame_pacing_get_generation(uint64_t *generation)
{
    int rc;

    if (!generation)
        return EINVAL;

    if (!frame_pacing_posix_load()) return ENOSYS;

    rc = p_frame_pacing_pthread_once(&s_frame_pacing_once, frame_pacing_sync_init);
    if (rc != 0 || s_frame_pacing_sync_status != 0) {
        MLT("frame pacing: generation snapshot unavailable once_rc=%d init_status=%d",
            rc, s_frame_pacing_sync_status);
        return rc != 0 ? rc : EINVAL;
    }

    rc = p_frame_pacing_mutex_lock(&s_frame_pacing_mutex);
    if (rc != 0) {
        MLT("frame pacing: generation snapshot mutex lock failed: %d", rc);
        return rc;
    }
    *generation = s_frame_pacing_generation;
    rc = p_frame_pacing_mutex_unlock(&s_frame_pacing_mutex);
    if (rc != 0)
        MLT("frame pacing: generation snapshot mutex unlock failed: %d", rc);
    return rc;
}

void esplus_frame_pacing_cancel_waiters(void)
{
    int rc;

    if (!frame_pacing_posix_load()) return;

    rc = p_frame_pacing_pthread_once(&s_frame_pacing_once, frame_pacing_sync_init);
    if (rc != 0 || s_frame_pacing_sync_status != 0) {
        MLT("frame pacing: cannot cancel waiters; synchronization initialization failed once_rc=%d init_status=%d",
            rc, s_frame_pacing_sync_status);
        return;
    }

    rc = p_frame_pacing_mutex_lock(&s_frame_pacing_mutex);
    if (rc != 0) {
        MLT("frame pacing: cancel-waiters mutex lock failed: %d", rc);
        return;
    }

    /* Wake current waits without changing the stream's pacing baseline. */
    ++s_frame_pacing_generation;

    rc = p_frame_pacing_cond_broadcast(&s_frame_pacing_cond);
    if (rc != 0)
        MLT("frame pacing: cancel-waiters condition broadcast failed: %d", rc);

    {
        int unlock_rc = p_frame_pacing_mutex_unlock(&s_frame_pacing_mutex);
        if (unlock_rc != 0)
            MLT("frame pacing: cancel-waiters mutex unlock failed: %d", unlock_rc);
    }
}

void esplus_frame_pacing_invalidate(void)
{
    int rc;

    if (!frame_pacing_posix_load()) return;

    rc = p_frame_pacing_pthread_once(&s_frame_pacing_once, frame_pacing_sync_init);
    if (rc != 0 || s_frame_pacing_sync_status != 0) {
        MLT("frame pacing: cannot invalidate; synchronization initialization failed once_rc=%d init_status=%d",
            rc, s_frame_pacing_sync_status);
        return;
    }

    rc = p_frame_pacing_mutex_lock(&s_frame_pacing_mutex);
    if (rc != 0) {
        MLT("frame pacing: invalidate mutex lock failed: %d", rc);
        return;
    }

    ++s_frame_pacing_generation;
    s_frame_pacing_origin_set = 0;
    s_frame_pacing_pts_origin_ns = 0;
    s_frame_pacing_clock_origin_ns = 0;
    s_frame_pacing_last_pts_ns = 0;
    s_frame_pacing_last_pts_valid = 0;
    s_frame_pacing_max_pts_ns = 0;
    s_frame_pacing_max_pts_valid = 0;
#ifdef WMP_ESPLUS_PACING_HARNESS
    s_frame_pacing_test_wait_calls = 0;
    s_frame_pacing_test_max_wait_ns = 0;
#endif

    rc = p_frame_pacing_cond_broadcast(&s_frame_pacing_cond);
    if (rc != 0)
        MLT("frame pacing: invalidate condition broadcast failed: %d", rc);

    {
        int unlock_rc = p_frame_pacing_mutex_unlock(&s_frame_pacing_mutex);
        if (unlock_rc != 0)
            MLT("frame pacing: invalidate mutex unlock failed: %d", unlock_rc);
    }
}

esplus_frame_pace_result_t esplus_frame_pace(uint64_t pts_ns, uint64_t expected_generation)
{
    uint64_t generation;
    uint64_t deadline_ns = 0;
    uint64_t now_ns = 0;
    int rc;
    int reanchor = 0;
    esplus_frame_pace_result_t result = ESPLUS_FRAME_PACE_ERROR;

    if (!esplus_frame_pacing_enabled())
        return ESPLUS_FRAME_PACE_COMPLETED;
#ifdef WMP_ESPLUS_PACING_HARNESS
    __atomic_fetch_add(&s_frame_pacing_test_calls, 1, __ATOMIC_RELAXED);
    if (s_frame_pacing_test_force_pace_error)
        return ESPLUS_FRAME_PACE_ERROR;
#endif

    if (!frame_pacing_posix_load()) return ESPLUS_FRAME_PACE_ERROR;

    rc = p_frame_pacing_pthread_once(&s_frame_pacing_once, frame_pacing_sync_init);
    if (rc != 0 || s_frame_pacing_sync_status != 0) {
        MLT("frame pacing: synchronization initialization unavailable once_rc=%d init_status=%d",
            rc, s_frame_pacing_sync_status);
        return ESPLUS_FRAME_PACE_ERROR;
    }

    rc = p_frame_pacing_mutex_lock(&s_frame_pacing_mutex);
    if (rc != 0) {
        MLT("frame pacing: mutex lock failed: %d", rc);
        return ESPLUS_FRAME_PACE_ERROR;
    }

    generation = s_frame_pacing_generation;
    /* The caller snapshots this token while reserving submit_inflight under
     * the transport lock. A seek may cancel between reservation and entry. */
    if (generation != expected_generation) {
        result = ESPLUS_FRAME_PACE_CANCELLED;
        goto unlock;
    }

    /*
     * Anchor to the first valid frame presented to the pacer, not
     * VidDecStart(). Stream setup and prepare can precede that frame by an
     * arbitrary interval.
     */
    if (!s_frame_pacing_origin_set) {
        struct timespec now;
        if (p_frame_pacing_clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
            MLT("frame pacing: p_frame_pacing_clock_gettime(CLOCK_MONOTONIC) failed: %d", errno);
            result = ESPLUS_FRAME_PACE_ERROR;
        } else {
            now_ns = (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec;
            s_frame_pacing_pts_origin_ns = pts_ns;
            s_frame_pacing_clock_origin_ns = now_ns;
            s_frame_pacing_origin_set = 1;
            s_frame_pacing_last_pts_ns = pts_ns;
            s_frame_pacing_last_pts_valid = 1;
            s_frame_pacing_max_pts_ns = pts_ns;
            s_frame_pacing_max_pts_valid = 1;
            result = ESPLUS_FRAME_PACE_COMPLETED;
        }
        goto unlock;
    }

    /* A repeated consecutive PTS does not change either temporal reference. */
    if (s_frame_pacing_last_pts_valid && pts_ns == s_frame_pacing_last_pts_ns) {
        result = ESPLUS_FRAME_PACE_COMPLETED;
        goto unlock;
    }

    /*
     * last_pts_ns tracks the immediately preceding completed packet.
     * max_pts_ns is a separate high-water mark: comparing against it makes
     * successive small regressions cumulative instead of allowing the
     * reference to walk backwards indefinitely.
     */
    if (s_frame_pacing_max_pts_valid && pts_ns < s_frame_pacing_max_pts_ns) {
        uint64_t regression_ns = s_frame_pacing_max_pts_ns - pts_ns;
        if (regression_ns >= WMP_FRAME_PACING_REGRESSION_REANCHOR_NS) {
            reanchor = 1;
        } else {
            s_frame_pacing_last_pts_ns = pts_ns;
            s_frame_pacing_last_pts_valid = 1;
            result = ESPLUS_FRAME_PACE_COMPLETED;
            goto unlock;
        }
    }

    if (!reanchor && pts_ns < s_frame_pacing_pts_origin_ns) {
        s_frame_pacing_last_pts_ns = pts_ns;
        s_frame_pacing_last_pts_valid = 1;
        result = ESPLUS_FRAME_PACE_COMPLETED;
        goto unlock;
    }

    if (!reanchor) {
        uint64_t relative_pts_ns = pts_ns - s_frame_pacing_pts_origin_ns;
        const uint64_t margin_ns = WMP_FRAME_PACING_MARGIN_NS;

        if (relative_pts_ns <= margin_ns) {
            s_frame_pacing_last_pts_ns = pts_ns;
            s_frame_pacing_last_pts_valid = 1;
            if (!s_frame_pacing_max_pts_valid ||
                pts_ns > s_frame_pacing_max_pts_ns) {
                s_frame_pacing_max_pts_ns = pts_ns;
                s_frame_pacing_max_pts_valid = 1;
            }
            result = ESPLUS_FRAME_PACE_COMPLETED;
            goto unlock;
        }
        relative_pts_ns -= margin_ns;
        if (UINT64_MAX - s_frame_pacing_clock_origin_ns < relative_pts_ns) {
            MLT("frame pacing: absolute deadline overflow");
            result = ESPLUS_FRAME_PACE_ERROR;
            goto unlock;
        }
        /* The absolute deadline is computed exactly once and never extended. */
        deadline_ns = s_frame_pacing_clock_origin_ns + relative_pts_ns;

        {
            struct timespec now;
            if (p_frame_pacing_clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
                MLT("frame pacing: clock_gettime before wait failed: %d", errno);
                result = ESPLUS_FRAME_PACE_ERROR;
                goto unlock;
            }
            now_ns = (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec;
        }

        /* Late frames preserve the current epoch; publish references immediately. */
        if (deadline_ns <= now_ns) {
            s_frame_pacing_last_pts_ns = pts_ns;
            s_frame_pacing_last_pts_valid = 1;
            if (!s_frame_pacing_max_pts_valid ||
                pts_ns > s_frame_pacing_max_pts_ns) {
                s_frame_pacing_max_pts_ns = pts_ns;
                s_frame_pacing_max_pts_valid = 1;
            }
            result = ESPLUS_FRAME_PACE_COMPLETED;
            goto unlock;
        }

        /*
         * Wait in bounded pieces against the same absolute deadline. Each
         * timeout, broadcast or spurious wake rechecks the generation and
         * monotonic clock before another piece can begin.
         */
        for (;;) {
            struct timespec now;
            struct timespec partial_deadline;
            uint64_t current_ns;
            uint64_t remaining_ns;
            uint64_t wait_ns;
            uint64_t partial_deadline_ns;

            if (s_frame_pacing_generation != generation) {
                result = ESPLUS_FRAME_PACE_CANCELLED;
                break;
            }
            if (p_frame_pacing_clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
                MLT("frame pacing: clock_gettime during wait failed: %d", errno);
                result = ESPLUS_FRAME_PACE_ERROR;
                break;
            }
            current_ns = (uint64_t)now.tv_sec * 1000000000ull +
                         (uint64_t)now.tv_nsec;
            if (current_ns >= deadline_ns) {
                result = ESPLUS_FRAME_PACE_COMPLETED;
                break;
            }

            remaining_ns = deadline_ns - current_ns;
            wait_ns = remaining_ns < WMP_FRAME_PACING_MAX_WAIT_NS
                ? remaining_ns : WMP_FRAME_PACING_MAX_WAIT_NS;
            partial_deadline_ns = current_ns + wait_ns;
            partial_deadline.tv_sec = (time_t)(partial_deadline_ns / 1000000000ull);
            partial_deadline.tv_nsec = (long)(partial_deadline_ns % 1000000000ull);

#ifdef WMP_ESPLUS_PACING_HARNESS
            ++s_frame_pacing_test_wait_calls;
            if (wait_ns > s_frame_pacing_test_max_wait_ns)
                s_frame_pacing_test_max_wait_ns = wait_ns;
#endif
            ++s_frame_pacing_waiters;
            rc = p_frame_pacing_cond_timedwait(&s_frame_pacing_cond,
                                        &s_frame_pacing_mutex, &partial_deadline);
            --s_frame_pacing_waiters;
            if (rc == 0 || rc == ETIMEDOUT)
                continue;

            MLT("frame pacing: pthread_cond_timedwait failed: %d", rc);
            result = ESPLUS_FRAME_PACE_ERROR;
            break;
        }

        /* A cancelled/failed wait must not publish the stale packet's PTS. */
        if (result == ESPLUS_FRAME_PACE_COMPLETED &&
            s_frame_pacing_generation == generation) {
            s_frame_pacing_last_pts_ns = pts_ns;
            s_frame_pacing_last_pts_valid = 1;
            if (!s_frame_pacing_max_pts_valid ||
                pts_ns > s_frame_pacing_max_pts_ns) {
                s_frame_pacing_max_pts_ns = pts_ns;
                s_frame_pacing_max_pts_valid = 1;
            }
        } else if (result == ESPLUS_FRAME_PACE_COMPLETED) {
            result = ESPLUS_FRAME_PACE_CANCELLED;
        }
        goto unlock;
    }

    if (reanchor) {
        /*
         * The harness latch deliberately runs without s_frame_pacing_mutex:
         * invalidation must be able to advance the generation while this
         * operation is paused immediately before committing its new epoch.
         */
        rc = p_frame_pacing_mutex_unlock(&s_frame_pacing_mutex);
        if (rc != 0) {
            MLT("frame pacing: mutex unlock before reanchor failed: %d", rc);
            return ESPLUS_FRAME_PACE_ERROR;
        }
#ifdef WMP_ESPLUS_PACING_HARNESS
        wmp_frame_pacer_test_before_reanchor_commit();
#endif
        rc = p_frame_pacing_mutex_lock(&s_frame_pacing_mutex);
        if (rc != 0) {
            MLT("frame pacing: mutex relock before reanchor failed: %d", rc);
            return ESPLUS_FRAME_PACE_ERROR;
        }
        if (s_frame_pacing_generation != generation) {
            result = ESPLUS_FRAME_PACE_CANCELLED;
            goto unlock;
        }

        /* Commit a fresh PTS and monotonic origin only into the captured epoch. */
        {
            struct timespec now;
            if (p_frame_pacing_clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
                MLT("frame pacing: clock_gettime for reanchor failed: %d", errno);
                result = ESPLUS_FRAME_PACE_ERROR;
                goto unlock;
            }
            now_ns = (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec;
        }
        s_frame_pacing_pts_origin_ns = pts_ns;
        s_frame_pacing_clock_origin_ns = now_ns;
        s_frame_pacing_origin_set = 1;
        s_frame_pacing_last_pts_ns = pts_ns;
        s_frame_pacing_last_pts_valid = 1;
        s_frame_pacing_max_pts_ns = pts_ns;
        s_frame_pacing_max_pts_valid = 1;
        result = ESPLUS_FRAME_PACE_COMPLETED;
    }

unlock:
    rc = p_frame_pacing_mutex_unlock(&s_frame_pacing_mutex);
    if (rc != 0) {
        MLT("frame pacing: mutex unlock failed: %d", rc);
        return ESPLUS_FRAME_PACE_ERROR;
    }
    return result;
}

#ifdef WMP_ESPLUS_PACING_HARNESS
int esplus_frame_pacing_test_snapshot(uint64_t *generation, int *origin_set,
                                      uint64_t *pts_origin_ns,
                                      uint64_t *clock_origin_ns,
                                      uint64_t *last_pts_ns, int *last_pts_valid,
                                      unsigned *waiters, uint64_t *calls)
{
    int rc = pthread_mutex_lock(&s_frame_pacing_mutex);
    if (rc != 0) return rc;
    if (generation) *generation = s_frame_pacing_generation;
    if (origin_set) *origin_set = s_frame_pacing_origin_set;
    if (pts_origin_ns) *pts_origin_ns = s_frame_pacing_pts_origin_ns;
    if (clock_origin_ns) *clock_origin_ns = s_frame_pacing_clock_origin_ns;
    if (last_pts_ns) *last_pts_ns = s_frame_pacing_last_pts_ns;
    if (last_pts_valid) *last_pts_valid = s_frame_pacing_last_pts_valid;
    if (waiters) *waiters = s_frame_pacing_waiters;
    if (calls) *calls = __atomic_load_n(&s_frame_pacing_test_calls, __ATOMIC_RELAXED);
    rc = pthread_mutex_unlock(&s_frame_pacing_mutex);
    return rc;
}

void esplus_frame_pacing_test_pts_snapshot(uint64_t *last_pts_ns,
                                           int *last_pts_valid,
                                           uint64_t *max_pts_ns,
                                           int *max_pts_valid)
{
    if (pthread_mutex_lock(&s_frame_pacing_mutex) != 0)
        return;
    if (last_pts_ns) *last_pts_ns = s_frame_pacing_last_pts_ns;
    if (last_pts_valid) *last_pts_valid = s_frame_pacing_last_pts_valid;
    if (max_pts_ns) *max_pts_ns = s_frame_pacing_max_pts_ns;
    if (max_pts_valid) *max_pts_valid = s_frame_pacing_max_pts_valid;
    (void)pthread_mutex_unlock(&s_frame_pacing_mutex);
}

void esplus_frame_pacing_test_wait_stats(uint64_t *wait_calls,
                                         uint64_t *max_wait_ns)
{
    if (pthread_mutex_lock(&s_frame_pacing_mutex) != 0)
        return;
    if (wait_calls) *wait_calls = s_frame_pacing_test_wait_calls;
    if (max_wait_ns) *max_wait_ns = s_frame_pacing_test_max_wait_ns;
    (void)pthread_mutex_unlock(&s_frame_pacing_mutex);
}

void esplus_frame_pacing_test_broadcast(void)
{
    if (pthread_mutex_lock(&s_frame_pacing_mutex) != 0)
        return;
    (void)pthread_cond_broadcast(&s_frame_pacing_cond);
    (void)pthread_mutex_unlock(&s_frame_pacing_mutex);
}
#endif

uint64_t esplus_mono_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

/* Samples the native playback clock, adjusts PTS when nudge is enabled,
 * and performs a one-shot catch-up seek when sustained queue depth exceeds
 * the configured threshold. It does not make session-validity decisions. */
void esplus_sample_tick(uint64_t now_ms)
{
    uint64_t play;
    int request_idr = 0;
    int diag_playback_clock = 0;
    int do_catchup_seek = 0;
    uint64_t catchup_seek_pts_ms = 0;
    int32_t catchup_seek_depth_ms = 0;
    pthread_mutex_lock(&s_lock);
    /* INT32_MIN means no accepted audio PTS or no current playback-clock sample. */
    esplus_stats.audio_depth_ms = INT32_MIN;
    esplus_stats.audio_depth_aligned_ms = INT32_MIN;
    if (s_pl && __atomic_load_n(&s_started, __ATOMIC_ACQUIRE)) {
        /* The completion watchdog must not depend on playback-clock reads. */
        if (__atomic_load_n(&s_catchup_state, __ATOMIC_ACQUIRE) == CATCHUP_PENDING &&
            now_ms >= s_catchup_started_ms &&
            now_ms - s_catchup_started_ms >= CATCHUP_SEEK_TIMEOUT_MS) {
            int expected = CATCHUP_PENDING;
            if (__atomic_compare_exchange_n(&s_catchup_state, &expected,
                    CATCHUP_FAILED, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                MLT("catchup: seek_done timeout after %u ms; operation failed",
                    CATCHUP_SEEK_TIMEOUT_MS);
            }
        }
        /*
         * The IDR request is issued on acceptance so ESPlus can receive a
         * keyframe while seeking. Reset the nudge baseline only after
         * seek_done confirms that the asynchronous seek has completed.
         */
        if (__atomic_load_n(&s_catchup_state, __ATOMIC_ACQUIRE) == CATCHUP_COMPLETED &&
            !__atomic_exchange_n(&s_catchup_completion_handled, 1, __ATOMIC_ACQ_REL)) {
            nudge_reset();
            s_tick_prev_ms = 0;
            MLT("catchup: completion handled; nudge baseline reset");
        }
        /* Playback-clock availability is detected independently of the
         * selected stream-registration family. Keep querying it for nudge,
         * drop handling and catch-up seek even when overlay statistics are off. */
        if ((__atomic_load_n(&esplus_performance_stats_enabled, __ATOMIC_ACQUIRE) ||
             esplus_lat_mode() == ESPLUS_LAT_NUDGE || esplus_cfg.drop_after_ms > 0 ||
             esplus_cfg.catchup_ms > 0) &&
            wmp_esplus_adapter_get_playing_time(&s_adapter, &play)) {
            esplus_stats.playing_ms = play > UINT32_MAX ? UINT32_MAX : (uint32_t)play;
            if (play > 0 &&
                !__atomic_exchange_n(&s_diag_playback_clock_seen, 1, __ATOMIC_ACQ_REL))
                diag_playback_clock = 1;
            esplus_stats.depth_ms = (int32_t)(s_last_video_pts_ms - play);
            if (s_last_audio_pts_valid)
                esplus_stats.audio_depth_ms = (int32_t)(s_last_audio_pts_ms - play);
            if (s_last_audio_pts_valid) {
                int64_t correction_ms = __atomic_load_n(&s_corr_us, __ATOMIC_RELAXED) / 1000;
                int64_t aligned_depth = (int64_t)esplus_stats.audio_depth_ms - correction_ms;
                if (aligned_depth > INT32_MAX) aligned_depth = INT32_MAX;
                if (aligned_depth < INT32_MIN + 1LL) aligned_depth = INT32_MIN + 1LL;
                esplus_stats.audio_depth_aligned_ms = (int32_t)aligned_depth;
            }
            {
                uint64_t age = s_last_video_t ? esplus_mono_ms() - s_last_video_t : UINT64_MAX;
                int fresh = age <= NUDGE_FRESH_MS;
                int32_t lead = esplus_stats.depth_ms + (fresh ? (int32_t)age : 0);
                if (play > 0 && fresh) nudge(lead, now_ms);
                if (esplus_lat_mode() == ESPLUS_LAT_NUDGE) {
                    int64_t cap_us = ((int64_t)s_lead0 - esplus_cfg.target_depth_ms) * 1000;
                    int64_t correction_us = __atomic_load_n(&s_corr_us, __ATOMIC_RELAXED);
                    int saturated = play > 0 && fresh && cap_us > 0 && correction_us >= cap_us;
                    /* Count every sampler observation (normally depth_poll_ms), not just log points. */
                    if (saturated) {
                        if (s_nudge_sat_consecutive_samples == 0) {
                            s_nudge_sat_since_ms = now_ms;
                            ++s_nudge_sat_events;
                        }
                        if (s_nudge_sat_last_ms && now_ms >= s_nudge_sat_last_ms)
                            s_nudge_sat_total_ms += now_ms - s_nudge_sat_last_ms;
                        if (s_nudge_sat_consecutive_samples < UINT32_MAX)
                            ++s_nudge_sat_consecutive_samples;
                        if (s_nudge_sat_consecutive_samples > s_nudge_sat_max_consecutive_samples)
                            s_nudge_sat_max_consecutive_samples = s_nudge_sat_consecutive_samples;
                        s_nudge_sat_last_ms = now_ms;
                    } else {
                        if (s_nudge_sat_consecutive_samples && s_nudge_sat_last_ms &&
                            now_ms >= s_nudge_sat_last_ms)
                            s_nudge_sat_total_ms += now_ms - s_nudge_sat_last_ms;
                        s_nudge_sat_since_ms = 0;
                        s_nudge_sat_last_ms = 0;
                        s_nudge_sat_consecutive_samples = 0;
                    }
                    if (now_ms >= s_diag_nudge_log_ms &&
                        now_ms - s_diag_nudge_log_ms >= 1000) {
                        s_diag_nudge_log_ms = now_ms;
                        MLT("nudge sample active=1 video_depth_ms=%d audio_depth_ms=%d audio_depth_aligned_ms=%d lead_ms=%d corr_us=%lld cap_us=%lld saturated=%d sat_consecutive_samples=%u sat_duration_ms=%llu sat_total_ms=%llu sat_events=%llu sat_max_consecutive_samples=%u accepted_pts_ms=%llu playback_ms=%llu fresh=%d",
                            esplus_stats.depth_ms, esplus_stats.audio_depth_ms, esplus_stats.audio_depth_aligned_ms, lead, (long long)correction_us,
                            (long long)cap_us, saturated, s_nudge_sat_consecutive_samples,
                            (unsigned long long)(saturated && now_ms >= s_nudge_sat_since_ms ? now_ms - s_nudge_sat_since_ms : 0),
                            (unsigned long long)s_nudge_sat_total_ms,
                            (unsigned long long)s_nudge_sat_events,
                            s_nudge_sat_max_consecutive_samples,
                            (unsigned long long)s_last_video_pts_ms,
                            (unsigned long long)play, fresh);
                    }
                }
            }
            /*
             * Catch-up is a single asynchronous operation. Only IDLE may
             * start it; PENDING waits for seek_done, and COMPLETED/FAILED
             * are terminal for this player instance.
             */
            if (esplus_cfg.catchup_ms > 0 && play > 0) {
                int catchup_state = __atomic_load_n(&s_catchup_state, __ATOMIC_ACQUIRE);

                if (catchup_state == CATCHUP_IDLE) {
                    if (esplus_stats.depth_ms > esplus_cfg.catchup_ms)
                        ++s_catchup_hits;
                    else
                        s_catchup_hits = 0;

                    if (s_catchup_hits >= 2) {
                        /*
                         * Publish PENDING while holding s_lock, but defer the
                         * transport barrier and native seek until after this
                         * lock is released. The consumer needs s_lock inside
                         * esplus_submit(), so waiting for it here deadlocks.
                         * seek_done may still arrive synchronously from seek().
                         */
                        s_catchup_started_ms = now_ms;
                        __atomic_store_n(&s_catchup_state, CATCHUP_PENDING,
                                         __ATOMIC_RELEASE);
                        catchup_seek_pts_ms = s_last_video_pts_ms;
                        catchup_seek_depth_ms = esplus_stats.depth_ms;
                        do_catchup_seek = 1;
                    }
                }
            }
            s_tick_prev_ms = now_ms;
        }

        if (__atomic_load_n(&esplus_performance_stats_enabled, __ATOMIC_ACQUIRE)) {
            uint32_t submitted = __atomic_load_n(&esplus_stats.submitted, __ATOMIC_RELAXED);
            if (submitted > 0) {
                if (!s_fps_t0) {
                    s_fps_t0 = now_ms;
                    s_fps_sub0 = submitted;
                } else if (now_ms > s_fps_t0 && now_ms - s_fps_t0 >= 1000) {
                    uint64_t elapsed = now_ms - s_fps_t0;
                    uint32_t accepted = submitted - s_fps_sub0;
                    esplus_stats.fps_submitted =
                        (uint32_t)(((uint64_t)accepted * 1000ull) / elapsed);
                    s_fps_t0 = now_ms;
                    s_fps_sub0 = submitted;
                }
            }
        }
    }
    /* Retry the initial IDR request while no video packet has reached the player.
     * This only asks the host for a keyframe; it never changes session state. */
    if (s_pl && s_prepare_called && s_video_tries == 0 && s_idr_n < IDR_MAX) {
        if (!s_idr_t0) s_idr_t0 = now_ms;
        else if (now_ms - s_idr_t0 >= IDR_FIRST_MS &&
                 (!s_idr_last || now_ms - s_idr_last >= IDR_EVERY_MS)) {
            s_idr_last = now_ms;
            ++s_idr_n;
            request_idr = 1;
        }
    }
    ++s_tick_seq;
    pthread_mutex_unlock(&s_lock);
    if (do_catchup_seek) {
        int seek_raw = INT_MIN;
        int accepted;

        /* Never wait for the consumer while holding s_lock: esplus_submit()
         * takes that lock around the native submission. */
        VidEsplus_BeginSeek();
        accepted = wmp_esplus_adapter_seek(&s_adapter, catchup_seek_pts_ms, &seek_raw);
        if (!accepted) {
            int expected = CATCHUP_PENDING;
            VidEsplus_EndSeek(0);
            (void)__atomic_compare_exchange_n(&s_catchup_state, &expected,
                CATCHUP_FAILED, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
            MLT("catchup: seek rejected depth=%dms pts=%llu ms raw=%d state=%d",
                catchup_seek_depth_ms,
                (unsigned long long)catchup_seek_pts_ms, seek_raw,
                __atomic_load_n(&s_catchup_state, __ATOMIC_ACQUIRE));
        } else {
            /* Publish the IDR gate before reopening producers in the new epoch. */
            __atomic_store_n(&s_need_idr, 1, __ATOMIC_RELEASE);
            VidEsplus_EndSeek(1);
            MLT("catchup: seek accepted depth=%dms pts=%llu ms raw=%d; awaiting seek_done",
                catchup_seek_depth_ms,
                (unsigned long long)catchup_seek_pts_ms, seek_raw);
            request_idr = 1;
        }
    }
    if (diag_playback_clock)
        MLT_DIAG("ESPlus playback clock became non-zero playing_ms=%llu",
                 (unsigned long long)play);
    if (request_idr) LiRequestIdrFrame();
    (void)catchup_seek_depth_ms; /* Used only by MLT diagnostics in trace builds. */
}

static void *sampler(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&s_smp_mu);
    while (!s_smp_stop) {
        struct timespec t;
        clock_gettime(CLOCK_MONOTONIC, &t);
        t.tv_sec += esplus_cfg.depth_poll_ms / 1000;
        t.tv_nsec += (long)(esplus_cfg.depth_poll_ms % 1000) * 1000000L;
        if (t.tv_nsec >= 1000000000L) {
            ++t.tv_sec;
            t.tv_nsec -= 1000000000L;
        }
        if (pthread_cond_timedwait(&s_smp_cv, &s_smp_mu, &t) == 0 || s_smp_stop)
            continue;
        pthread_mutex_unlock(&s_smp_mu);
        esplus_sample_tick(esplus_mono_ms());
        drain_audio_buffer_status_events();
        pthread_mutex_lock(&s_smp_mu);
    }
    pthread_mutex_unlock(&s_smp_mu);
    return NULL;
}

static void sampler_start(void)
{
    pthread_condattr_t attr;
    if (s_smp_run || esplus_cfg.depth_poll_ms < 50)
        return;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&s_smp_cv, &attr);
    pthread_condattr_destroy(&attr);
    s_smp_stop = 0;
    s_smp_run = pthread_create(&s_smp_th, NULL, sampler, NULL) == 0;
}

static void sampler_stop(void)
{
    if (!s_smp_run) return;
    pthread_mutex_lock(&s_smp_mu);
    s_smp_stop = 1;
    pthread_cond_signal(&s_smp_cv);
    pthread_mutex_unlock(&s_smp_mu);
    pthread_join(s_smp_th, NULL);
    pthread_cond_destroy(&s_smp_cv);
    s_smp_run = 0;
}

static void on_prepared(bool ok, void *context)
{
    int report_failure = 0;
    if (context && (unsigned)(uintptr_t)context != __atomic_load_n(&s_player_generation, __ATOMIC_ACQUIRE)) {
        MLT_DIAG("ignoring prepare callback from retired ESPlus instance");
        return;
    }
    /* The format rejection already owns recovery. No follow-up callback is required. */
    if (__atomic_load_n(&s_opus_fallback_error, __ATOMIC_ACQUIRE)) {
        MLT_DIAG("ignoring prepare callback after OPUS format rejection");
        return;
    }
    MLT_DIAG("prepare_async_done callback ENTER ok=%d", ok ? 1 : 0);
    pthread_mutex_lock(&s_lock);
    s_prepare_ok = ok ? 1 : 0;
    __atomic_store_n(&s_prepared, 1, __ATOMIC_RELEASE);
    if (!ok) {
        s_prepare_failed = 1;
        if (!__atomic_load_n(&s_player_closing, __ATOMIC_ACQUIRE)) {
            report_failure = !__atomic_exchange_n(&s_player_error, 1, __ATOMIC_ACQ_REL);
        }
    }
    if (!ok || (__atomic_load_n(&s_video_ready, __ATOMIC_ACQUIRE) &&
                (!s_audio_enabled || __atomic_load_n(&s_audio_ready, __ATOMIC_ACQUIRE))))
        esplus_prepare_watchdog_disarm_locked();
    pthread_cond_broadcast(&s_state_cv);
    pthread_mutex_unlock(&s_lock);
    MLT_DIAG("prepare_async_done callback state recorded ok=%d", ok ? 1 : 0);

    mldiag_player("pdone", ok ? 1 : 0);
    if (!ok) {
            MLT("prepare_async_done=false; start() skipped");
        if (report_failure && !__atomic_load_n(&s_player_closing, __ATOMIC_ACQUIRE))
            LiReportVideoRendererError();
        MLT_DIAG("prepare_async_done callback EXIT ok=0");
        return;
    }
    MLT_DIAG("prepare_async_done callback EXIT ok=1");
}
static void on_ready(wmp_esplus_stream_e stream, void *context)
{
    if (context && (unsigned)(uintptr_t)context != __atomic_load_n(&s_player_generation, __ATOMIC_ACQUIRE))
        return;
    MLT_DIAG("ready_to_prepare callback ENTER stream=%d", (int)stream);
    pthread_mutex_lock(&s_lock);
    if (!__atomic_load_n(&s_player_closing, __ATOMIC_ACQUIRE)) {
        if (stream == WMP_ESPLUS_STREAM_VIDEO)
            __atomic_store_n(&s_video_ready, 1, __ATOMIC_RELEASE);
        else if (stream == WMP_ESPLUS_STREAM_AUDIO)
            __atomic_store_n(&s_audio_ready, 1, __ATOMIC_RELEASE);
        if (__atomic_load_n(&s_prepared, __ATOMIC_ACQUIRE) && s_prepare_ok &&
            __atomic_load_n(&s_video_ready, __ATOMIC_ACQUIRE) &&
            (!s_audio_enabled || __atomic_load_n(&s_audio_ready, __ATOMIC_ACQUIRE)))
            esplus_prepare_watchdog_disarm_locked();
        pthread_cond_broadcast(&s_state_cv);
        esplus_audio_rebuild_maybe_resume_locked();
    }
    pthread_mutex_unlock(&s_lock);
    if (stream == WMP_ESPLUS_STREAM_VIDEO) VidEsplus_NotifyVideoReady();
    MLT_DIAG("ready_to_prepare callback state recorded stream=%d", (int)stream);
    MLT_DIAG("ready_to_prepare callback EXIT stream=%d", (int)stream);
}
static void on_error(int error, void *context)
{
    const char *description;
    int report_failure = 0;
    int opus_fallback_error = 0;
    if (context && (unsigned)(uintptr_t)context != __atomic_load_n(&s_player_generation, __ATOMIC_ACQUIRE)) {
        MLT_DIAG("ignoring error callback from retired ESPlus instance code=0x%08x", (unsigned)error);
        return;
    }

    description = wmp_esplus_adapter_get_error_string(&s_adapter, error);
    (void)description;
    if (__atomic_load_n(&esplus_performance_stats_enabled, __ATOMIC_ACQUIRE)) {
        __atomic_fetch_add(&esplus_stats.errors, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.last_error, (uint32_t)error, __ATOMIC_RELAXED);
    }

    /*
     * Tizen 5.0 accepts OPUS registration and fails later during preroll when
     * trackrenderer receives the first packet. 0xfe6c1008 is
     * EPPLAYER_ERROR_NOT_SUPPORTED_FORMAT. This rejection alone schedules a
     * full player rebuild; no follow-up callback from this instance is required.
     */
    if ((uint32_t)error == WMP_ESPLUS_ERROR_NOT_SUPPORTED_FORMAT &&
        __atomic_load_n(&esplus_stats.audio_codec, __ATOMIC_RELAXED) == 1u &&
        !__atomic_load_n(&s_prepared, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&s_player_closing, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&s_opus_fallback_error, 1, __ATOMIC_RELEASE);
        opus_fallback_error = 1;
        MLT("OPUS format rejected during preroll; scheduling immediate PCM player rebuild");
        /* Do not take s_lock from a native callback: it may be re-entered
         * synchronously by submit while that mutex is held. The worker uses a
         * timed condition wait as a lost-wakeup safeguard. */
        pthread_cond_broadcast(&s_state_cv);
    }

    /* ESPlusPlayer may invoke this on its own thread. Never tear down the
     * player from the callback: latch the error and ask Common C to terminate
     * through its normal asynchronous connectionTerminated path. */
    if (!opus_fallback_error && !__atomic_load_n(&s_player_closing, __ATOMIC_ACQUIRE)) {
        report_failure = !__atomic_exchange_n(&s_player_error, 1, __ATOMIC_ACQ_REL);
        if (pthread_mutex_trylock(&s_lock) == 0) {
            if (!__atomic_load_n(&s_player_closing, __ATOMIC_ACQUIRE))
                s_prepare_failed = 1;
            pthread_cond_broadcast(&s_state_cv);
            pthread_mutex_unlock(&s_lock);
        }
        else {
            /* submit may hold s_lock while the native API calls back inline.
             * The atomic error flag is checked immediately after that call. */
            pthread_cond_broadcast(&s_state_cv);
        }
    }

    MLT("ESPlus player error code=0x%08x (%d): %s",
        (unsigned)error, error, description ? description : "unavailable");
    if (report_failure && !__atomic_load_n(&s_player_closing, __ATOMIC_ACQUIRE))
        LiReportVideoRendererError();
}
static void esplus_audio_buffer_trace_push(
    unsigned player_generation, wmp_esplus_stream_e stream,
    wmp_esplus_buffer_status_e status, uint64_t mono_timestamp_ms)
{
    uint32_t pos = __atomic_load_n(&s_audio_buffer_trace_write_pos, __ATOMIC_RELAXED);

    for (;;) {
        uint32_t read_pos = __atomic_load_n(&s_audio_buffer_trace_read_pos, __ATOMIC_ACQUIRE);
        uint32_t next;

        /*
         * Use 32-bit atomics here: they are native-width on the 32-bit
         * Tizen ARM targets, unlike potentially lock-backed 64-bit atomics.
         * A stale producer snapshot behind read_pos is rebased; modular
         * subtraction still handles the normal uint32_t counter wrap.
         */
        if ((uint32_t)(pos - read_pos) > UINT32_MAX / 2u)
            pos = read_pos;

        if (pos - read_pos >= ESPLUS_AUDIO_BUFFER_TRACE_CAPACITY) {
            __atomic_fetch_add(&s_audio_buffer_trace_dropped, 1, __ATOMIC_RELAXED);
            return;
        }

        next = pos + 1;
        if (__atomic_compare_exchange_n(&s_audio_buffer_trace_write_pos, &pos, next,
                                        0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
            break;
    }

    {
        esplus_audio_buffer_trace_slot_t *slot =
            &s_audio_buffer_trace_slots[pos % ESPLUS_AUDIO_BUFFER_TRACE_CAPACITY];

        slot->player_generation = player_generation;
        slot->stream = (int)stream;
        slot->status = (int)status;
        slot->mono_timestamp_ms = mono_timestamp_ms;

        /* Publish only after every scalar field is complete. */
        __atomic_store_n(&slot->sequence, pos + 1, __ATOMIC_RELEASE);
    }
}

size_t esplus_audio_buffer_status_drain(
    esplus_audio_buffer_status_event_t *events, size_t capacity)
{
    size_t count = 0;

    if (!events || capacity == 0)
        return 0;

    while (count < capacity) {
        uint32_t pos = __atomic_load_n(&s_audio_buffer_trace_read_pos, __ATOMIC_RELAXED);
        uint32_t write_pos = __atomic_load_n(&s_audio_buffer_trace_write_pos, __ATOMIC_ACQUIRE);
        uint32_t available = write_pos - pos;
        esplus_audio_buffer_trace_slot_t *slot;
        uint32_t published;

        /* Modular distance also handles write_pos wrapping past UINT32_MAX. */
        if (available == 0 || available > UINT32_MAX / 2u)
            break;

        slot = &s_audio_buffer_trace_slots[pos % ESPLUS_AUDIO_BUFFER_TRACE_CAPACITY];
        published = __atomic_load_n(&slot->sequence, __ATOMIC_ACQUIRE);
        if (published != pos + 1)
            break; /* A producer reserved this ticket but has not published it. */

        events[count].player_generation = slot->player_generation;
        events[count].stream = slot->stream;
        events[count].status = slot->status;
        events[count].mono_timestamp_ms = slot->mono_timestamp_ms;
        ++count;

        /* Release this slot for reuse only after the record has been copied. */
        __atomic_store_n(&s_audio_buffer_trace_read_pos, pos + 1, __ATOMIC_RELEASE);
    }

    return count;
}

uint64_t esplus_audio_buffer_status_dropped(void)
{
    return (uint64_t)__atomic_load_n(&s_audio_buffer_trace_dropped, __ATOMIC_ACQUIRE);
}

/* Single consumer: sampler thread while active, then close thread after join. */
static void drain_audio_buffer_status_events(void)
{
    esplus_audio_buffer_status_event_t events[ESPLUS_AUDIO_BUFFER_TRACE_CAPACITY];
    size_t count, i;
    uint64_t dropped;

    count = esplus_audio_buffer_status_drain(
        events, ESPLUS_AUDIO_BUFFER_TRACE_CAPACITY);
    for (i = 0; i < count; ++i) {
        MLT_DIAG("audio buffer_status generation=%u stream=%d status=%d mono_ms=%llu",
            events[i].player_generation, events[i].stream, events[i].status,
            (unsigned long long)events[i].mono_timestamp_ms);
    }

    dropped = esplus_audio_buffer_status_dropped();
    if (dropped != s_audio_buffer_trace_dropped_reported) {
        MLT("audio buffer_status trace dropped_total=%llu dropped_delta=%llu",
            (unsigned long long)dropped,
            (unsigned long long)(dropped - s_audio_buffer_trace_dropped_reported));
        s_audio_buffer_trace_dropped_reported = dropped;
    }
}

static void on_buffer(wmp_esplus_stream_e stream, wmp_esplus_buffer_status_e status, void *context)
{
    if (context && (unsigned)(uintptr_t)context != __atomic_load_n(&s_player_generation, __ATOMIC_ACQUIRE))
        return;
    if (stream == WMP_ESPLUS_STREAM_AUDIO) {
        /*
         * Native callbacks may be reentrant while esplus_submit_internal()
         * holds s_lock. This path is deliberately lock-free and does not
         * touch video counters or associate queue events with packet IDs.
         */
        esplus_audio_buffer_trace_push(
            context ? (unsigned)(uintptr_t)context
                    : __atomic_load_n(&s_player_generation, __ATOMIC_ACQUIRE),
            stream, status, esplus_mono_ms());
        return;
    }

    /*
     * The overlay reports video queue events. Samsung defines UNDERRUN as
     * the ES packet queue becoming empty; it is not a dropped frame or proof
     * of a visible playback stall. Keep the existing video counters isolated.
     */
    if (stream != WMP_ESPLUS_STREAM_VIDEO)
        return;
    {
        int n = __atomic_fetch_add(&s_diag_buffer_callbacks, 1, __ATOMIC_RELAXED);
        if (n < 8)
            MLT_DIAG("video buffer_status callback #%d status=%d", n + 1, (int)status);
    }
    if (__atomic_load_n(&esplus_performance_stats_enabled, __ATOMIC_ACQUIRE)) {
        if (status == WMP_ESPLUS_BUFFER_STATUS_UNDERRUN)
            __atomic_fetch_add(&esplus_stats.underruns, 1, __ATOMIC_RELAXED);
        else if (status == WMP_ESPLUS_BUFFER_STATUS_OVERRUN)
            __atomic_fetch_add(&esplus_stats.overruns, 1, __ATOMIC_RELAXED);
    }
}
static void on_seek_done(void *context)
{
    int state_before = __atomic_load_n(&s_catchup_state, __ATOMIC_ACQUIRE);
    int expected = state_before;

    if (context && (unsigned)(uintptr_t)context !=
        __atomic_load_n(&s_player_generation, __ATOMIC_ACQUIRE)) {
        MLT_DIAG("ignoring seek_done callback from retired ESPlus instance");
        return;
    }

    MLT_DIAG("catchup: seek_done callback ENTER generation=%u state_before=%d",
             (unsigned)(uintptr_t)context, state_before);
    if (__atomic_compare_exchange_n(&s_catchup_state, &expected,
            CATCHUP_COMPLETED, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        MLT("catchup: seek_done received; operation completed");
    } else {
        MLT_DIAG("ignoring seek_done callback with catchup state=%d", expected);
    }
}
static void on_eos(void *context) { (void)context; }
static void on_conflict(void *context)
{
    if (context && (unsigned)(uintptr_t)context != __atomic_load_n(&s_player_generation, __ATOMIC_ACQUIRE))
        return;
    /* Record the native condition; Common C remains responsible for session state. */
    if (__atomic_load_n(&esplus_performance_stats_enabled, __ATOMIC_ACQUIRE))
        __atomic_store_n(&esplus_stats.recovery_state, 2, __ATOMIC_RELAXED);
    MLT("ESPlus resource conflict");
}

int esplus_detect_abi_family(void)
{
    wmp_esplus_api_t probe_api;
    char report[2048];
    wmp_esplus_probe_result_e result;
    wmp_esplus_family_e family;

    memset(&probe_api, 0, sizeof(probe_api));
    memset(report, 0, sizeof(report));
    result = wmp_esplus_probe(&probe_api, report, sizeof(report));
    family = result == WMP_ESPLUS_PROBE_OK
        ? probe_api.selected_family : WMP_ESPLUS_FAMILY_NONE;
    MLT("ESPlus ABI preflight=%s family=%s: %s",
        wmp_esplus_probe_result_name(result),
        wmp_esplus_family_name(family), report);
    wmp_esplus_close(&probe_api);
    return (int)family;
}

int esplus_create_open(void)
{
    char report[2048];
    wmp_esplus_probe_result_e probe;
    wmp_esplus_call_result_t opened;
    wmp_esplus_callbacks_t callbacks;

    pthread_mutex_lock(&s_lock);
    if (opus_recovery_worker_start() != 0 || prepare_watchdog_worker_start() != 0) {
        pthread_mutex_unlock(&s_lock);
        return 0;
    }
    if (s_prepare_terminal || __atomic_load_n(&s_player_closing, __ATOMIC_ACQUIRE)) {
        pthread_mutex_unlock(&s_lock);
        return 0;
    }
    if (s_pl) {
        pthread_mutex_unlock(&s_lock);
        return 1;
    }

    memset(&s_api, 0, sizeof(s_api));
    memset(&s_adapter, 0, sizeof(s_adapter));
    memset(report, 0, sizeof(report));
    probe = wmp_esplus_probe(&s_api, report, sizeof(report));
    MLT("ESPlus probe=%s family=%s: %s",
        wmp_esplus_probe_result_name(probe),
        wmp_esplus_family_name(s_api.selected_family), report);
    if (probe != WMP_ESPLUS_PROBE_OK) {
        wmp_esplus_close(&s_api);
        pthread_mutex_unlock(&s_lock);
        return 0;
    }

    load_cfg();
    memset(&esplus_stats, 0, sizeof(esplus_stats));
    /* Playback-clock metrics remain unavailable until the optional native query succeeds. */
    esplus_stats.depth_ms = INT32_MIN;
    esplus_stats.audio_depth_ms = INT32_MIN;
    esplus_stats.audio_depth_aligned_ms = INT32_MIN;
    esplus_stats.playing_ms = UINT32_MAX;
    __atomic_store_n(&s_prepared, 0, __ATOMIC_RELEASE);
    s_prepare_ok = 0;
    __atomic_store_n(&s_video_ready, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_audio_ready, !s_audio_enabled, __ATOMIC_RELEASE);
    s_prepare_failed = s_start_failed = 0;
    s_prepare_requested = 0;
    __atomic_store_n(&s_prepare_started, 0, __ATOMIC_RELEASE);
    s_prepare_call_inflight = 0;
    s_prepare_close_waiting = 0;
    s_video_preroll_ready = 0;
    s_audio_registration_done = 0;
    esplus_prepare_watchdog_disarm_locked();
    __atomic_store_n(&s_audio_preroll_first_ns, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_audio_preroll_packets, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_audio_preroll_bytes, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_audio_before_prepare, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_audio_before_ready, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_audio_preroll_codec, 0, __ATOMIC_RELAXED);
    s_audio_preroll_timed_out = 0;
    __atomic_store_n(&s_opus_fallback_error, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_opus_fallback_ready, 0, __ATOMIC_RELEASE);
    s_opus_fallback_attempted = 0;
    __atomic_store_n(&s_player_error, 0, __ATOMIC_RELEASE);
    s_start_tried = 0;
    __atomic_store_n(&s_player_closing, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_started, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_video_start_completed_ms, 0, __ATOMIC_RELEASE);
    s_prepare_called = 0;
    s_idr_t0 = s_idr_last = 0;
    s_idr_n = s_video_tries = 0;
    s_last_video_pts_ms = s_last_audio_pts_ms = 0;
    s_last_audio_pts_valid = 0;
    s_last_video_t = 0;
    __atomic_store_n(&s_need_idr, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_catchup_state, CATCHUP_IDLE, __ATOMIC_RELEASE);
    __atomic_store_n(&s_catchup_completion_handled, 0, __ATOMIC_RELEASE);
    s_catchup_started_ms = 0;
    s_catchup_hits = 0;
    s_fps_t0 = 0;
    s_nudge_sat_since_ms = s_nudge_sat_last_ms = s_nudge_sat_total_ms = 0;
    s_nudge_sat_events = 0;
    s_nudge_sat_consecutive_samples = s_nudge_sat_max_consecutive_samples = 0;
    nudge_reset();
    s_tick_prev_ms = 0;
    s_tick_seq = 0;
    __atomic_store_n(&s_auto_nudge, 0, __ATOMIC_RELAXED);

    s_pl = wmp_esplus_adapter_create(&s_api);
    if (!s_pl) {
        wmp_esplus_close(&s_api);
        pthread_mutex_unlock(&s_lock);
        return 0;
    }

    memset(&callbacks, 0, sizeof(callbacks));
    callbacks.error = on_error;
    callbacks.buffer_status = on_buffer;
    callbacks.resource_conflicted = on_conflict;
    callbacks.eos = on_eos;
    callbacks.seek_done = on_seek_done;
    callbacks.ready_to_prepare = on_ready;
    callbacks.prepare_async_done = on_prepared;
    __atomic_add_fetch(&s_player_generation, 1, __ATOMIC_ACQ_REL);
    if (wmp_esplus_adapter_bind(&s_adapter, &s_api, s_pl, &callbacks,
                                (void *)(uintptr_t)s_player_generation) != 0) {
        MLT("ESPlus callback registration failed");
        (void)wmp_esplus_adapter_close(&s_adapter);
        wmp_esplus_adapter_unbind(&s_adapter);
        s_pl = NULL;
        wmp_esplus_close(&s_api);
        pthread_mutex_unlock(&s_lock);
        return 0;
    }

    opened = wmp_esplus_adapter_open(&s_adapter);
    mldiag_player("open", opened.raw_status);
    if (opened.status != WMP_ESPLUS_CALL_SUCCESS) {
        MLT("ESPlus open failed status=%d raw=%d", (int)opened.status, opened.raw_status);
        (void)wmp_esplus_adapter_close(&s_adapter);
        wmp_esplus_adapter_unbind(&s_adapter);
        s_pl = NULL;
        wmp_esplus_close(&s_api);
        pthread_mutex_unlock(&s_lock);
        return 0;
    }

    pthread_mutex_unlock(&s_lock);
    return 1;
}

static int result_to_int(wmp_esplus_call_result_t result)
{
    if (result.status == WMP_ESPLUS_CALL_SUCCESS) return 0;
    /* ADD's native false result is zero; never let it look like success to callers. */
    return result.raw_status == INT_MIN || result.raw_status == 0
        ? -1 : result.raw_status;
}

int esplus_set_video_info(const wmp_esplus_video_info_t *info)
{
    wmp_esplus_call_result_t result;
    if (info) {
        __atomic_store_n(&s_auto_nudge, 0, __ATOMIC_RELAXED);
        MLT("nudge activation evaluated fps=%u mode=%d target=%dms max_rate=%dms_per_s enabled=%d",
            info->frame_rate, esplus_cfg.latency_mode,
            esplus_cfg.target_depth_ms, esplus_cfg.nudge_max_ms_per_s,
            esplus_cfg.latency_mode == ESPLUS_LAT_NUDGE);
    }
    result = wmp_esplus_adapter_set_video_info(&s_adapter, info);
    if (result.status != WMP_ESPLUS_CALL_SUCCESS) {
        MLT("video stream registration failed status=%d raw=%d", (int)result.status, result.raw_status);
        return result_to_int(result);
    }

    if (info) {
        uint32_t registered_format = 0;
        switch (info->mime_type) {
        case WMP_ESPLUS_VIDEO_MIME_H264: registered_format = VIDEO_FORMAT_MASK_H264; break;
        case WMP_ESPLUS_VIDEO_MIME_HEVC: registered_format = VIDEO_FORMAT_MASK_H265; break;
        case WMP_ESPLUS_VIDEO_MIME_AV1: registered_format = VIDEO_FORMAT_MASK_AV1; break;
        default: registered_format = 0; break;
        }
        __atomic_store_n(&esplus_stats.video_format, registered_format, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.video_width, info->width, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.video_height, info->height, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.video_fps,
            info->frame_rate ? info->frame_rate : (info->frame_rate_den ? info->frame_rate_num / info->frame_rate_den : info->frame_rate_num), __ATOMIC_RELAXED);
        void *codec_copy = NULL;
        if (info->codec_data && info->codec_data_size) {
            codec_copy = malloc(info->codec_data_size);
            if (!codec_copy) {
                pthread_mutex_lock(&s_lock);
                s_cached_video_info_valid = 0;
                pthread_mutex_unlock(&s_lock);
                MLT("cannot cache video codec data for player recovery");
                return -1;
            }
            memcpy(codec_copy, info->codec_data, info->codec_data_size);
        }

        pthread_mutex_lock(&s_lock);
        free(s_cached_video_codec_data);
        s_cached_video_codec_data = codec_copy;
        s_cached_video_info = *info;
        s_cached_video_info.codec_data = s_cached_video_codec_data;
        s_cached_video_info_valid = 1;
        pthread_mutex_unlock(&s_lock);
    }
    return 0;
}

int esplus_set_audio_info(const wmp_esplus_audio_info_t *info)
{
    wmp_esplus_call_result_t result;
    uint32_t registered_codec = 0;
    if (info && info->mime_type == WMP_ESPLUS_AUDIO_MIME_OPUS) {
        pthread_mutex_lock(&s_lock);
        s_cached_opus_pcm_info = *info;
        s_cached_opus_pcm_info.mime_type = WMP_ESPLUS_AUDIO_MIME_PCM_S16LE;
        s_cached_opus_pcm_info.codec_data = NULL;
        s_cached_opus_pcm_info.codec_data_size = 0;
        s_cached_opus_pcm_info_valid = 1;
        pthread_mutex_unlock(&s_lock);
    }
    result = wmp_esplus_adapter_set_audio_info(&s_adapter, info);
    if (result.status != WMP_ESPLUS_CALL_SUCCESS) {
        MLT("audio stream registration failed status=%d raw=%d", (int)result.status, result.raw_status);
        return result_to_int(result);
    }

    /* The overlay reports only the format accepted by the active player.
     * This function is also used by the OPUS-to-PCM recovery registration. */
    if (info) {
        switch (info->mime_type) {
        case WMP_ESPLUS_AUDIO_MIME_OPUS: registered_codec = 1; break;
        case WMP_ESPLUS_AUDIO_MIME_AC3: registered_codec = 2; break;
        case WMP_ESPLUS_AUDIO_MIME_EAC3: registered_codec = 3; break;
        case WMP_ESPLUS_AUDIO_MIME_PCM_S16LE: registered_codec = 4; break;
        default: registered_codec = 0; break;
        }
        __atomic_store_n(&esplus_stats.audio_codec, registered_codec, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.audio_channels, info->channels, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.audio_sample_rate, info->sample_rate, __ATOMIC_RELAXED);
    }
    return result_to_int(result);
}


/* Always-on diagnostics: preserve the last completed stage if Ecore blocks. */
#define WINDOW_DIAG(stage) do { \
    struct timespec _window_diag_ts; \
    clock_gettime(CLOCK_MONOTONIC, &_window_diag_ts); \
    MLT("window_diag stage=%s mono_ms=%llu tid=%lu", (stage), \
        (unsigned long long)((uint64_t)_window_diag_ts.tv_sec * 1000ull + \
                             (uint64_t)_window_diag_ts.tv_nsec / 1000000ull), \
        (unsigned long)pthread_self()); \
} while (0)

static int s_window_reveal_requested;

static void *window_reveal_main(void *arg)
{
    (void)arg;
    if (s_win && p_ecore_wl2_window_alpha_set) {
        ecore_wl2_window_alpha_set(s_win, 1);
        if (s_disp) ecore_wl2_display_flush(s_disp);
        MLT("Wayland video window revealed (alpha=1)");
    }
    return NULL;
}

void esplus_reveal_window(void)
{
    if (!s_win || !p_ecore_wl2_window_alpha_set) return;
    if (__atomic_exchange_n(&s_window_reveal_requested, 1, __ATOMIC_ACQ_REL)) return;
    if (ecore_main_loop_thread_safe_call_sync)
        ecore_main_loop_thread_safe_call_sync(window_reveal_main, NULL);
    else
        __atomic_store_n(&s_window_reveal_requested, 0, __ATOMIC_RELEASE);
}

struct win_req { int w, h, rc; };

static void *win_create_main(void *arg)
{
    struct win_req *r = arg;
    int sw = 0, sh = 0;
    wmp_esplus_call_result_t display_result, mode_result;
    int n;

    WINDOW_DIAG("callback_enter");
    WINDOW_DIAG("before_ecore_wl2_init");
    n = ecore_wl2_init();
    MLT("window_diag stage=after_ecore_wl2_init rc=%d", n);
    if (n <= 0) {
        MLT("window setup failed: ecore_wl2_init returned %d", n);
        r->rc = -1;
        return NULL;
    }
    s_ecore = 1;

    WINDOW_DIAG("before_display_connect");
    s_disp = ecore_wl2_display_connect(NULL);
    MLT("window_diag stage=after_display_connect display=%p", s_disp);
    if (!s_disp) {
        MLT("window setup failed: Wayland display connection unavailable");
        r->rc = -1;
        return NULL;
    }

    if (ecore_wl2_display_screen_size_get) {
        if (ecore_wl2_display_sync) {
            WINDOW_DIAG("before_initial_display_sync");
            ecore_wl2_display_sync(s_disp);
            WINDOW_DIAG("after_initial_display_sync");
        }
        WINDOW_DIAG("before_screen_size_get");
        ecore_wl2_display_screen_size_get(s_disp, &sw, &sh);
        MLT("window_diag stage=after_screen_size_get size=%dx%d", sw, sh);
    }
    if (sw <= 0 || sh <= 0) {
        sw = 1920;
        sh = 1080;
    }

    WINDOW_DIAG("before_window_new");
    s_win = ecore_wl2_window_new(s_disp, NULL, 0, 0, sw, sh);
    MLT("window_diag stage=after_window_new window=%p", s_win);
    if (!s_win) {
        MLT("window setup failed: ecore_wl2_window_new returned NULL");
        r->rc = -1;
        return NULL;
    }

    __atomic_store_n(&s_window_reveal_requested, 0, __ATOMIC_RELEASE);
    WINDOW_DIAG("before_window_alpha_set");
    ecore_wl2_window_alpha_set(s_win, 0);
    WINDOW_DIAG("after_window_alpha_set");
    WINDOW_DIAG("before_window_show");
    ecore_wl2_window_show(s_win);
    WINDOW_DIAG("after_window_show");
    if (ecore_wl2_window_lower) {
        WINDOW_DIAG("before_window_lower");
        ecore_wl2_window_lower(s_win);
        WINDOW_DIAG("after_window_lower");
    }
    WINDOW_DIAG("before_display_flush");
    ecore_wl2_display_flush(s_disp);
    WINDOW_DIAG("after_display_flush");
    if (ecore_wl2_display_sync) {
        WINDOW_DIAG("before_final_display_sync");
        ecore_wl2_display_sync(s_disp);
        WINDOW_DIAG("after_final_display_sync");
    }

    WINDOW_DIAG("before_set_ecore_display");
    display_result = wmp_esplus_adapter_set_ecore_display(
        &s_adapter, 1 /* OVERLAY */, s_win, 0, 0, sw, sh);
    MLT("window_diag stage=after_set_ecore_display status=%d raw=%d",
        (int)display_result.status, display_result.raw_status);
    if (display_result.status != WMP_ESPLUS_CALL_SUCCESS) {
        MLT("window setup failed: set_ecore_display status=%d raw=%d",
            (int)display_result.status, display_result.raw_status);
        r->rc = -2;
        return NULL;
    }

    WINDOW_DIAG("before_set_display_mode");
    mode_result = wmp_esplus_adapter_set_display_mode(&s_adapter, 0 /* LETTER_BOX */);
    MLT("window_diag stage=after_set_display_mode status=%d raw=%d",
        (int)mode_result.status, mode_result.raw_status);
    if (mode_result.status != WMP_ESPLUS_CALL_SUCCESS) {
        MLT("window setup warning: optional set_display_mode status=%d raw=%d",
            (int)mode_result.status, mode_result.raw_status);
    }

    r->rc = 0;
    WINDOW_DIAG("callback_exit_success");
    return NULL;
}

static void *win_destroy_main(void *arg)
{
    (void)arg;
    WINDOW_DIAG("destroy_callback_enter");
    if (s_win) {
        WINDOW_DIAG("before_window_free");
        ecore_wl2_window_free(s_win);
        s_win = NULL;
        WINDOW_DIAG("after_window_free");
    }
    if (s_disp) {
        WINDOW_DIAG("before_display_disconnect");
        ecore_wl2_display_disconnect(s_disp);
        s_disp = NULL;
        WINDOW_DIAG("after_display_disconnect");
    }
    if (s_ecore) {
        WINDOW_DIAG("before_ecore_wl2_shutdown");
        ecore_wl2_shutdown();
        s_ecore = 0;
        WINDOW_DIAG("after_ecore_wl2_shutdown");
    }
    WINDOW_DIAG("destroy_callback_exit");
    return NULL;
}

int esplus_set_window(int width, int height)
{
    struct win_req req;
    int n;

    if (!s_pl || width <= 0 || height <= 0) {
        MLT("esplus_set_window rejected invalid state pl=%p size=%dx%d",
            s_pl, width, height);
        return -1;
    }
    WINDOW_DIAG("set_window_enter");
    MLT("window_diag requested_size=%dx%d player=%p", width, height, s_pl);
    WINDOW_DIAG("before_ecore_runtime_load");
    if (!ecore_runtime_load()) {
        WINDOW_DIAG("ecore_runtime_load_failed");
        return -1;
    }
    MLT("window_diag stage=after_ecore_runtime_load sync_fn=%p", p_ecore_main_loop_thread_safe_call_sync);

    WINDOW_DIAG("before_ecore_init");
    n = ecore_init();
    MLT("window_diag stage=after_ecore_init rc=%d", n);
    if (n <= 0) {
        MLT("window setup failed: ecore_init returned %d", n);
        ecore_runtime_unload();
        return -1;
    }

    req.w = width;
    req.h = height;
    req.rc = -1;
    WINDOW_DIAG("before_thread_safe_call_sync_create");
    ecore_main_loop_thread_safe_call_sync(win_create_main, &req);
    MLT("window_diag stage=after_thread_safe_call_sync_create callback_rc=%d", req.rc);

    if (req.rc != 0) {
        ecore_main_loop_thread_safe_call_sync(win_destroy_main, NULL);
        ecore_shutdown();
        ecore_runtime_unload();
        MLT("esplus_set_window failed (%s)",
            req.rc == -2 ? "set_ecore_display" : "Wayland window setup");
        return -1;
    }
    WINDOW_DIAG("set_window_success_before_cache");
    pthread_mutex_lock(&s_lock);
    s_cached_window_width = width;
    s_cached_window_height = height;
    pthread_mutex_unlock(&s_lock);
    WINDOW_DIAG("set_window_return_success");
    return 0;
}

static int esplus_start_prepare_if_ready(void)
{
    wmp_esplus_call_result_t result;
    int requested, audio_enabled, audio_registered, started, failed, have_player;
    int preroll_ready;
    pthread_mutex_lock(&s_lock);
    requested = s_prepare_requested;
    audio_enabled = s_audio_enabled;
    audio_registered = s_audio_registration_done;
    started = __atomic_load_n(&s_prepare_started, __ATOMIC_ACQUIRE);
    failed = s_prepare_failed;
    have_player = s_pl != NULL;
    preroll_ready = s_video_preroll_ready;
    if (!requested || !preroll_ready || (audio_enabled && !audio_registered) ||
        started || failed || !have_player || s_prepare_terminal ||
        __atomic_load_n(&s_player_closing, __ATOMIC_ACQUIRE)) {
        pthread_mutex_unlock(&s_lock);
        /*
         * This readiness check is called from recurring video/audio paths.
         * Logging every ineligible call floods the diagnostic log (especially
         * once prepare_async has already started). State transitions and the
         * actual prepare/preroll decisions are logged at their call sites.
         */
        return 0;
    }
    if (audio_enabled && !__atomic_load_n(&s_audio_preroll_packets, __ATOMIC_ACQUIRE) &&
        !s_audio_preroll_timed_out) {
        esplus_prepare_watchdog_arm_locked(ESPLUS_WATCHDOG_STAGE_AUDIO_PREROLL,
                                           ESPLUS_AUDIO_PREROLL_TIMEOUT_MS);
        pthread_mutex_unlock(&s_lock);
        MLT_DIAG("prepare_async WAITING_AUDIO_PREROLL timeout_ms=%u", ESPLUS_AUDIO_PREROLL_TIMEOUT_MS);
        return 0;
    }
    if (s_prepare_watchdog_stage == ESPLUS_WATCHDOG_STAGE_AUDIO_PREROLL)
        esplus_prepare_watchdog_disarm_locked();
    __atomic_store_n(&s_prepare_started, 1, __ATOMIC_RELEASE); /* exactly once, before dropping the lock */
    s_prepare_call_inflight = 1;
    esplus_prepare_watchdog_arm_locked(ESPLUS_WATCHDOG_STAGE_PREPARE, ESPLUS_PREPARE_TIMEOUT_MS);
    pthread_mutex_unlock(&s_lock);
    MLT("audio preroll telemetry first_ns=%llu packets=%llu bytes=%llu before_prepare=%llu before_ready_to_prepare_audio=%llu codec=%u audio_enabled=%d audio_registered=%d audio_ready=%d video_preroll_ready=%d prepare_started=1",
        (unsigned long long)__atomic_load_n(&s_audio_preroll_first_ns, __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&s_audio_preroll_packets, __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&s_audio_preroll_bytes, __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&s_audio_before_prepare, __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&s_audio_before_ready, __ATOMIC_RELAXED),
        __atomic_load_n(&s_audio_preroll_codec, __ATOMIC_RELAXED),
        audio_enabled, audio_registered,
        __atomic_load_n(&s_audio_ready, __ATOMIC_ACQUIRE), preroll_ready);

    MLT_DIAG("prepare_async CALL about_to_enter");
    result = wmp_esplus_adapter_prepare_async(&s_adapter);
    MLT_DIAG("prepare_async RETURN status=%d raw=%d", (int)result.status, result.raw_status);
    MLT("prepare_async -> status=%d raw=%d", (int)result.status, result.raw_status);
    mldiag_player("prep", result.raw_status);
    if (result.status == WMP_ESPLUS_CALL_SUCCESS)
        sampler_start();

    pthread_mutex_lock(&s_lock);
    s_prepare_call_inflight = 0;
    {
        int closing = __atomic_load_n(&s_player_closing, __ATOMIC_ACQUIRE) || s_prepare_terminal;
        if (result.status != WMP_ESPLUS_CALL_SUCCESS && !closing) {
            s_prepare_failed = 1;
            esplus_prepare_watchdog_disarm_locked();
        }
        pthread_cond_broadcast(&s_state_cv);
        pthread_mutex_unlock(&s_lock);
        if (closing) return 0;
    }
    if (result.status != WMP_ESPLUS_CALL_SUCCESS) {
        if (!__atomic_exchange_n(&s_player_error, 1, __ATOMIC_ACQ_REL))
            LiReportVideoRendererError();
        return result_to_int(result);
    }
    return 0;
}

void esplus_set_audio_enabled(int enabled)
{
    pthread_mutex_lock(&s_lock);
    s_audio_enabled = enabled != 0;
    __atomic_store_n(&s_audio_ready, !s_audio_enabled, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&s_state_cv);
    pthread_mutex_unlock(&s_lock);
}

void esplus_audio_registration_complete(int success)
{
    pthread_mutex_lock(&s_lock);
    s_audio_registration_done = success != 0;
    if (!success) {
        s_prepare_failed = 1;
        pthread_cond_broadcast(&s_state_cv);
    }
    pthread_mutex_unlock(&s_lock);
    MLT_DIAG("audio_registration_complete success=%d audio_enabled=%d preroll_packets=%llu preroll_bytes=%llu first_packet_ns=%llu mono_ns=%llu",
             success != 0, __atomic_load_n(&s_audio_enabled, __ATOMIC_ACQUIRE),
             (unsigned long long)__atomic_load_n(&s_audio_preroll_packets, __ATOMIC_RELAXED),
             (unsigned long long)__atomic_load_n(&s_audio_preroll_bytes, __ATOMIC_RELAXED),
             (unsigned long long)__atomic_load_n(&s_audio_preroll_first_ns, __ATOMIC_RELAXED),
             (unsigned long long)esplus_mono_ns());
    if (!success) MLT("audio stream registration failed");
    if (!success) {
        pthread_mutex_lock(&s_lock);
        esplus_prepare_watchdog_disarm_locked();
        pthread_mutex_unlock(&s_lock);
    }
    if (success) (void)esplus_start_prepare_if_ready();
}

int esplus_prepare(void)
{
    int already_requested;

    pthread_mutex_lock(&s_lock);
    s_prepare_called = 1;
    already_requested = s_prepare_requested;
    if (!already_requested) {
        /*
         * Initialize the preparation state only once per player/session.
         * Renderer and stream-registration paths may both request prepare;
         * a duplicate request must not erase ready callbacks or audio
         * registration that arrived after the first request.
         */
        __atomic_store_n(&s_prepared, 0, __ATOMIC_RELEASE);
        s_prepare_ok = 0;
        __atomic_store_n(&s_video_ready, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&s_audio_ready, !s_audio_enabled, __ATOMIC_RELEASE);
        s_prepare_failed = s_start_failed = 0;
        s_start_tried = 0;
        s_prepare_requested = 1;
        __atomic_store_n(&s_prepare_started, 0, __ATOMIC_RELEASE);
        if (!s_video_preroll_ready)
            esplus_prepare_watchdog_arm_locked(ESPLUS_WATCHDOG_STAGE_PREROLL, ESPLUS_PREROLL_TIMEOUT_MS);
        else if (s_audio_enabled && !s_audio_registration_done)
            esplus_prepare_watchdog_arm_locked(ESPLUS_WATCHDOG_STAGE_AUDIO_REGISTRATION, ESPLUS_AUDIO_REGISTRATION_TIMEOUT_MS);
        __atomic_store_n(&s_started, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&s_video_start_completed_ms, 0, __ATOMIC_RELEASE);
        s_idr_t0 = esplus_mono_ms();
        s_idr_last = 0;
        s_idr_n = 0;
        s_video_tries = 0;
        __atomic_store_n(&s_diag_submit_seen, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&s_diag_feeder_rejection_logged, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&s_diag_playback_clock_seen, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&s_diag_buffer_callbacks, 0, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&s_lock);

    if (already_requested) {
            MLT_DIAG("esplus_prepare duplicate request ignored");
        /* Re-evaluate readiness without resetting any in-flight state. */
        return esplus_start_prepare_if_ready();
    }

    MLT_DIAG("esplus_prepare state set audio_enabled=%d; evaluating prepare_async", s_audio_enabled);
    return esplus_start_prepare_if_ready();
}

int esplus_video_payload_copy_verified(void)
{
    /* Only the conventional SET packet path is eligible for pool recycling.
     * The encrypted and TrustZone entry points are not called by this adapter. */
    if (s_api.selected_family != WMP_ESPLUS_FAMILY_SET)
        return 0;
    return wmp_esplus_adapter_validate_video_packet_abi(&s_adapter);
}

uint64_t esplus_video_start_completed_mono_ms(void)
{
    return __atomic_load_n(&s_video_start_completed_ms, __ATOMIC_ACQUIRE);
}

#ifndef WMP_ESPLUS_PACING_HARNESS
static void esplus_audio_submit_diagnostic_init(
    esplus_audio_submit_diagnostic_t *diagnostic)
{
    if (!diagnostic)
        return;

    memset(diagnostic, 0, sizeof(*diagnostic));
    diagnostic->native_called = 0;
    diagnostic->status = WMP_ESPLUS_SUBMIT_UNCLASSIFIED;
    diagnostic->raw_status = INT_MIN;
    diagnostic->mono_submit_enter_ms = esplus_mono_ms();
}

static wmp_esplus_submit_result_t esplus_submit_finish(
    esplus_video_submit_diagnostic_t *video_diagnostic,
    esplus_audio_submit_diagnostic_t *audio_diagnostic,
    wmp_esplus_submit_result_t result,
    uint64_t pts_ns_effective)
{
    if (video_diagnostic) {
        video_diagnostic->pts_ns_effective = pts_ns_effective;
        video_diagnostic->submit_result = result;
    }
    if (audio_diagnostic) {
        audio_diagnostic->status = result.status;
        audio_diagnostic->mono_submit_return_ms = esplus_mono_ms();
    }
    return result;
}

static wmp_esplus_submit_result_t esplus_submit_internal(
    const wmp_esplus_packet_t *packet,
    esplus_video_submit_diagnostic_t *video_diagnostic,
    esplus_audio_submit_diagnostic_t *audio_diagnostic)
{
    wmp_esplus_submit_result_t result;
    wmp_esplus_packet_t adjusted_packet;
    const wmp_esplus_packet_t *submit_packet = packet;
    wmp_esplus_call_result_t started;
    uint64_t audio_clock_pts_ns = 0;
    int diag_first_video_submit = 0;
    if (video_diagnostic) {
        video_diagnostic->pts_ns_effective = packet && packet->type == WMP_ESPLUS_STREAM_VIDEO
            ? packet->pts_ns : 0;
        video_diagnostic->submit_result.status = WMP_ESPLUS_SUBMIT_UNCLASSIFIED;
        video_diagnostic->submit_result.raw_status = INT_MIN;
        video_diagnostic->mono_submit_completed_ms = 0;
    }
    esplus_audio_submit_diagnostic_init(audio_diagnostic);

    if (packet && packet->type == WMP_ESPLUS_STREAM_VIDEO &&
        !__atomic_exchange_n(&s_diag_submit_seen, 1, __ATOMIC_ACQ_REL)) {
        diag_first_video_submit = 1;
        MLT_DIAG("first ESPlus video submit ENTER size=%u pts_ns=%llu",
                 packet->size, (unsigned long long)packet->pts_ns);
    }
    pthread_mutex_lock(&s_lock);
    if (audio_diagnostic) {
        uint64_t clock_origin_ns =
            __atomic_load_n(&s_stream_clock_origin_ns, __ATOMIC_ACQUIRE);
        uint64_t clock_now_ns = 0;

        audio_diagnostic->player_generation =
            __atomic_load_n(&s_player_generation, __ATOMIC_ACQUIRE);
        audio_diagnostic->audio_enabled = s_audio_enabled;
        audio_diagnostic->audio_ready =
            __atomic_load_n(&s_audio_ready, __ATOMIC_ACQUIRE);
        audio_diagnostic->video_ready =
            __atomic_load_n(&s_video_ready, __ATOMIC_ACQUIRE);
        audio_diagnostic->prepared =
            __atomic_load_n(&s_prepared, __ATOMIC_ACQUIRE);
        audio_diagnostic->started =
            __atomic_load_n(&s_started, __ATOMIC_ACQUIRE);
        audio_diagnostic->video_clock_initialized = clock_origin_ns != 0;

        if (clock_origin_ns) {
            clock_now_ns = esplus_mono_ns();
            audio_clock_pts_ns = clock_now_ns >= clock_origin_ns
                ? clock_now_ns - clock_origin_ns : 0;
        }
        audio_diagnostic->video_clock_pts_nonzero = audio_clock_pts_ns != 0;
    }
    if (__atomic_load_n(&s_player_closing, __ATOMIC_ACQUIRE) || s_prepare_terminal) {
        result.status = WMP_ESPLUS_SUBMIT_NOT_PREPARED;
        result.raw_status = INT_MIN;
        pthread_mutex_unlock(&s_lock);
        return esplus_submit_finish(video_diagnostic, audio_diagnostic, result,
            submit_packet ? submit_packet->pts_ns : (packet ? packet->pts_ns : 0));
    }
    if (__atomic_load_n(&s_opus_fallback_error, __ATOMIC_ACQUIRE)) {
        result.status = WMP_ESPLUS_SUBMIT_NOT_PREPARED;
        result.raw_status = INT_MIN;
        pthread_mutex_unlock(&s_lock);
        return esplus_submit_finish(video_diagnostic, audio_diagnostic, result,
            submit_packet ? submit_packet->pts_ns : (packet ? packet->pts_ns : 0));
    }
    if (packet && packet->type == WMP_ESPLUS_STREAM_VIDEO) {
        /*
         * ESPlusPlayer's ready_to_prepare callback opens the video feeder
         * during prepare_async. Do not wait for prepare_async_done here:
         * the native preparation itself may need incoming elementary-stream
         * packets before it can complete.
         */
        if (!__atomic_load_n(&s_video_ready, __ATOMIC_ACQUIRE)) {
            result.status = WMP_ESPLUS_SUBMIT_NOT_PREPARED;
            result.raw_status = INT_MIN;
            pthread_mutex_unlock(&s_lock);
            if (diag_first_video_submit)
                MLT_DIAG("first ESPlus video submit NOT_FORWARDED: ready_to_prepare callback has not arrived");
            return esplus_submit_finish(video_diagnostic, audio_diagnostic, result,
            submit_packet ? submit_packet->pts_ns : (packet ? packet->pts_ns : 0));
        }

        if (s_prepare_failed || s_start_failed ||
            __atomic_load_n(&s_player_error, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&s_player_closing, __ATOMIC_ACQUIRE)) {
            const char *reason = __atomic_load_n(&s_player_error, __ATOMIC_ACQUIRE) ? "native ESPlusPlayer error" :
                                 s_prepare_failed ? "prepare_async_done(false)" :
                                 s_start_failed ? "start() failed" : "player closing";
            (void)reason;
            if (!__atomic_exchange_n(&s_diag_feeder_rejection_logged, 1, __ATOMIC_ACQ_REL)) {
                MLT("video feeder released without startup readiness: %s", reason);
            }
            result.status = WMP_ESPLUS_SUBMIT_REJECTED;
            result.raw_status = INT_MIN;
            pthread_mutex_unlock(&s_lock);
            if (diag_first_video_submit)
                MLT_DIAG("first ESPlus video submit NOT_FORWARDED: startup state rejected the feeder");
            return esplus_submit_finish(video_diagnostic, audio_diagnostic, result,
            submit_packet ? submit_packet->pts_ns : (packet ? packet->pts_ns : 0));
        }

        /*
         * The first video unit establishes the common monotonic PTS origin.
         * Audio may now be submitted while prepare_async is still completing,
         * so it shares this clock instead of being discarded until start().
         */
        esplus_stream_clock_start();
        esplus_audio_rebuild_maybe_resume_locked();

        /*
         * start() remains strictly after prepare_async_done(true), but packet
         * feeding is deliberately allowed before that callback. Once both
         * conditions are true, the video feeder performs the one-time start.
         */
        if (s_prepared && s_prepare_ok &&
            !__atomic_load_n(&s_started, __ATOMIC_ACQUIRE) && !s_start_tried) {
            s_start_tried = 1;
            MLT_DIAG("ESPlus start CALL about_to_enter after prepare_async_done(true)");
            started = wmp_esplus_adapter_start(&s_adapter);
            MLT_DIAG("ESPlus start RETURN status=%d raw=%d", (int)started.status, started.raw_status);
            if (started.status == WMP_ESPLUS_CALL_SUCCESS) {
                __atomic_store_n(&s_video_start_completed_ms, esplus_mono_ms(), __ATOMIC_RELEASE);
                __atomic_store_n(&s_started, 1, __ATOMIC_RELEASE);
                pthread_cond_broadcast(&s_state_cv);
            } else {
                s_start_failed = 1;
                pthread_cond_broadcast(&s_state_cv);
                MLT("ESPlus start failed after prepare_async_done(true): status=%d raw=%d",
                    (int)started.status, started.raw_status);
                mldiag_player("start", started.raw_status);
                result.status = WMP_ESPLUS_SUBMIT_REJECTED;
                result.raw_status = INT_MIN;
                pthread_mutex_unlock(&s_lock);
                return esplus_submit_finish(video_diagnostic, audio_diagnostic, result,
            submit_packet ? submit_packet->pts_ns : (packet ? packet->pts_ns : 0));
            }
            mldiag_player("start", started.raw_status);
        }
    }
    else if (packet && packet->type == WMP_ESPLUS_STREAM_AUDIO) {
        /*
         * Audio is also part of the preparation feed. Wait only for its own
         * ready_to_prepare notification and for the shared video clock; do
         * not require start() to have completed before submitting audio.
         */
        if (!s_audio_enabled || !__atomic_load_n(&s_audio_ready, __ATOMIC_ACQUIRE) ||
            !(audio_diagnostic ? audio_clock_pts_ns : esplus_stream_clock_pts_ns())) {
            result.status = WMP_ESPLUS_SUBMIT_NOT_PREPARED;
            result.raw_status = INT_MIN;
            pthread_mutex_unlock(&s_lock);
            return esplus_submit_finish(video_diagnostic, audio_diagnostic, result,
            submit_packet ? submit_packet->pts_ns : (packet ? packet->pts_ns : 0));
        }
    }

    if (__atomic_load_n(&s_player_error, __ATOMIC_ACQUIRE)) {
        result.status = WMP_ESPLUS_SUBMIT_REJECTED;
        result.raw_status = INT_MIN;
        pthread_mutex_unlock(&s_lock);
        return esplus_submit_finish(video_diagnostic, audio_diagnostic, result,
            submit_packet ? submit_packet->pts_ns : (packet ? packet->pts_ns : 0));
    }
    if (packet && packet->type == WMP_ESPLUS_STREAM_VIDEO &&
        esplus_lat_mode() == ESPLUS_LAT_NUDGE) {
        int64_t correction_us = __atomic_load_n(&s_corr_us, __ATOMIC_RELAXED);
        if (correction_us != 0) {
            uint64_t correction_ns = (uint64_t)(correction_us < 0
                ? -correction_us : correction_us) * 1000ull;
            adjusted_packet = *packet;
            if (correction_us > 0)
                adjusted_packet.pts_ns = packet->pts_ns > correction_ns
                    ? packet->pts_ns - correction_ns : 0;
            else
                adjusted_packet.pts_ns = UINT64_MAX - packet->pts_ns < correction_ns
                    ? UINT64_MAX : packet->pts_ns + correction_ns;
            submit_packet = &adjusted_packet;
            {
                uint64_t log_now = esplus_mono_ms();
                if (log_now >= s_diag_nudge_pts_log_ms &&
                    log_now - s_diag_nudge_pts_log_ms >= 1000) {
                    s_diag_nudge_pts_log_ms = log_now;
                    MLT("nudge PTS applied raw_pts_ns=%llu effective_pts_ns=%llu correction_us=%lld",
                        (unsigned long long)packet->pts_ns,
                        (unsigned long long)adjusted_packet.pts_ns,
                        (long long)correction_us);
                }
            }
        }
    }
    if (audio_diagnostic) {
        audio_diagnostic->mono_native_enter_ms = esplus_mono_ms();
        audio_diagnostic->native_called = 1;
    }
    result = wmp_esplus_adapter_submit(&s_adapter, submit_packet);
    if (audio_diagnostic) {
        /* Preserve the adapter's raw result before player-state overrides. */
        audio_diagnostic->raw_status = result.raw_status;
        audio_diagnostic->mono_native_return_ms = esplus_mono_ms();
    }

    if (__atomic_load_n(&s_player_error, __ATOMIC_ACQUIRE)) {
        result.status = WMP_ESPLUS_SUBMIT_REJECTED;
        result.raw_status = INT_MIN;
    } else if (__atomic_load_n(&s_opus_fallback_error, __ATOMIC_ACQUIRE)) {
        result.status = WMP_ESPLUS_SUBMIT_NOT_PREPARED;
        result.raw_status = INT_MIN;
    }
    if (video_diagnostic)
        video_diagnostic->mono_submit_completed_ms = esplus_mono_ms();
    if (packet && packet->type == WMP_ESPLUS_STREAM_VIDEO)
        ++s_video_tries;
    mldiag_submit(packet && packet->type == WMP_ESPLUS_STREAM_VIDEO,
                  result.status == WMP_ESPLUS_SUBMIT_SUCCESS, result.raw_status);
    if (result.status == WMP_ESPLUS_SUBMIT_SUCCESS && packet) {
        uint64_t ms = (submit_packet ? submit_packet->pts_ns : packet->pts_ns) / 1000000ull;
        if (packet->type == WMP_ESPLUS_STREAM_VIDEO) {
            s_last_video_pts_ms = ms;
            s_last_video_t = esplus_mono_ms();
            __atomic_fetch_add(&esplus_stats.submitted, 1, __ATOMIC_RELAXED);
        } else if (packet->type == WMP_ESPLUS_STREAM_AUDIO) {
            s_last_audio_pts_ms = ms;
            s_last_audio_pts_valid = 1;
        }
    }
    pthread_mutex_unlock(&s_lock);
    /* on_error() may run inline while submit holds s_lock. Wake the worker
     * after releasing it so the error signal cannot be lost. */
    if (__atomic_load_n(&s_opus_fallback_error, __ATOMIC_ACQUIRE))
        pthread_cond_broadcast(&s_state_cv);
    if (diag_first_video_submit)
        MLT_DIAG("first ESPlus video submit RETURN status=%d raw=%d",
                 (int)result.status, result.raw_status);
    return esplus_submit_finish(video_diagnostic, audio_diagnostic, result,
            submit_packet ? submit_packet->pts_ns : (packet ? packet->pts_ns : 0));
}
wmp_esplus_submit_result_t esplus_submit(const wmp_esplus_packet_t *packet)
{
    return esplus_submit_internal(packet, NULL, NULL);
}

wmp_esplus_submit_result_t esplus_submit_video(
    const wmp_esplus_packet_t *packet,
    esplus_video_submit_diagnostic_t *diagnostic)
{
    wmp_esplus_submit_result_t result;
    if (!packet || packet->type != WMP_ESPLUS_STREAM_VIDEO) {
        if (diagnostic)
            diagnostic->mono_submit_completed_ms = 0;
        result.status = WMP_ESPLUS_SUBMIT_INVALID_PACKET;
        result.raw_status = INT_MIN;
        return esplus_submit_finish(diagnostic, NULL, result, 0);
    }
    return esplus_submit_internal(packet, diagnostic, NULL);
}

wmp_esplus_submit_result_t esplus_submit_audio(
    const wmp_esplus_packet_t *packet,
    esplus_audio_submit_diagnostic_t *diagnostic)
{
    wmp_esplus_submit_result_t result;

    if (!packet || packet->type != WMP_ESPLUS_STREAM_AUDIO) {
        esplus_audio_submit_diagnostic_init(diagnostic);
        result.status = WMP_ESPLUS_SUBMIT_INVALID_PACKET;
        result.raw_status = INT_MIN;
        return esplus_submit_finish(NULL, diagnostic, result, 0);
    }

    return esplus_submit_internal(packet, NULL, diagnostic);
}

#endif /* WMP_ESPLUS_TRANSPORT_TEST */

int esplus_opus_fallback_ready(void)
{
    return __atomic_load_n(&s_opus_fallback_ready, __ATOMIC_ACQUIRE);
}

static void *opus_recovery_worker(void *arg)
{
    (void)arg;
    for (;;) {
        wmp_esplus_audio_info_t pcm_info;
        int have_pcm;
        pthread_mutex_lock(&s_lock);
        while (!__atomic_load_n(&s_opus_fallback_error, __ATOMIC_ACQUIRE)) {
            struct timespec wake;
            clock_gettime(CLOCK_REALTIME, &wake);
            wake.tv_nsec += 100000000L;
            if (wake.tv_nsec >= 1000000000L) {
                ++wake.tv_sec;
                wake.tv_nsec -= 1000000000L;
            }
            (void)pthread_cond_timedwait(&s_state_cv, &s_lock, &wake);
        }
        pcm_info = s_cached_opus_pcm_info;
        have_pcm = s_cached_opus_pcm_info_valid;
        pthread_mutex_unlock(&s_lock);
        if (!have_pcm) {
            MLT("OPUS fallback cannot start: PCM parameters were not cached before preroll");
            if (!__atomic_exchange_n(&s_player_error, 1, __ATOMIC_ACQ_REL))
                LiReportVideoRendererError();
            pthread_mutex_lock(&s_lock);
            while (__atomic_load_n(&s_opus_fallback_error, __ATOMIC_ACQUIRE))
                pthread_cond_wait(&s_state_cv, &s_lock);
            pthread_mutex_unlock(&s_lock);
            continue;
        }
        MLT("OPUS fallback worker starting full ESPlus rebuild without waiting for another callback");
        if (esplus_recover_opus_as_pcm(&pcm_info) != 0) {
            /* A failed attempt is terminal for this player. Wait for its normal
             * teardown to clear the request instead of retrying in a hot loop. */
            pthread_mutex_lock(&s_lock);
            while (__atomic_load_n(&s_opus_fallback_error, __ATOMIC_ACQUIRE))
                pthread_cond_wait(&s_state_cv, &s_lock);
            pthread_mutex_unlock(&s_lock);
        }
    }
    return NULL;
}

static int opus_recovery_worker_start(void)
{
    if (s_opus_recovery_thread_started) return 0;
    if (pthread_create(&s_opus_recovery_thread, NULL, opus_recovery_worker, NULL) != 0) {
        MLT("cannot create OPUS recovery worker");
        return -1;
    }
    pthread_detach(s_opus_recovery_thread);
    s_opus_recovery_thread_started = 1;
    return 0;
}

extern void VidEsplus_BeginPlayerRebuild(void);
extern void VidEsplus_CancelPlayerRebuild(void);
extern void VidEsplus_ResetAfterPlayerRebuild(void);
extern void VidEsplus_CompletePlayerRebuild(void);

int esplus_recover_opus_as_pcm(const wmp_esplus_audio_info_t *pcm_info)
{
    int width, height, have_video_config, failure_already_reported;
    wmp_esplus_video_info_t video_info;

    if (!pcm_info || pcm_info->mime_type != WMP_ESPLUS_AUDIO_MIME_PCM_S16LE ||
        !__atomic_load_n(&s_opus_fallback_error, __ATOMIC_ACQUIRE))
        return -1;

    pthread_mutex_lock(&s_recovery_lock);
    if (s_opus_fallback_attempted) {
        pthread_mutex_unlock(&s_recovery_lock);
        LiReportVideoRendererError();
        return -1;
    }
    s_opus_fallback_attempted = 1;

    pthread_mutex_lock(&s_lock);
    width = s_cached_window_width;
    height = s_cached_window_height;
    video_info = s_cached_video_info;
    if (s_cached_video_codec_data)
        video_info.codec_data = s_cached_video_codec_data;
    have_video_config = s_cached_video_info_valid && width > 0 && height > 0;
    pthread_mutex_unlock(&s_lock);

    if (!have_video_config) {
        MLT("OPUS fallback cannot rebuild ESPlus: cached video configuration unavailable");
        pthread_mutex_unlock(&s_recovery_lock);
        LiReportVideoRendererError();
        return -1;
    }

    MLT("rebuilding ESPlus player after OPUS preroll rejection");
    if (!AudEsplus_BeginAudioRebuild()) {
        MLT("OPUS fallback: audio lifecycle is already closing or rebuilding");
        pthread_mutex_unlock(&s_recovery_lock);
        LiReportVideoRendererError();
        return -1;
    }
    VidEsplus_BeginPlayerRebuild();
    esplus_close_internal();
    if (!esplus_create_open()) {
        MLT("OPUS fallback: ESPlus player create/open failed");
        VidEsplus_CancelPlayerRebuild();
        pthread_mutex_unlock(&s_recovery_lock);
        LiReportVideoRendererError();
        return -1;
    }
    VidEsplus_ResetAfterPlayerRebuild();
    /* The failed OPUS registration is not the replacement track's metadata. */
    __atomic_store_n(&esplus_stats.audio_codec, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.audio_channels, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.audio_sample_rate, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_need_idr, 1, __ATOMIC_RELEASE);
    if (esplus_set_window(width, height) != 0) {
        MLT("OPUS fallback: video window recreation failed");
        goto fail_player;
    }
    if (esplus_set_video_info(&video_info) != 0) {
        MLT("OPUS fallback: video stream re-registration failed");
        goto fail_player;
    }
    if (esplus_set_audio_info(pcm_info) != 0) {
        MLT("OPUS fallback: PCM stream registration failed");
        goto fail_player;
    }

    esplus_audio_registration_complete(1);
    if (esplus_prepare() != 0) {
        MLT("OPUS fallback: prepare request failed");
        goto fail_player;
    }
    VidEsplus_CompletePlayerRebuild();
    LiRequestIdrFrame();
    __atomic_store_n(&s_opus_fallback_ready, 1, __ATOMIC_RELEASE);
    MLT("OPUS fallback: new ESPlus instance registered for PCM_S16LE");
    pthread_mutex_unlock(&s_recovery_lock);
    return 0;

fail_player:
    VidEsplus_CancelPlayerRebuild();
    failure_already_reported =
        __atomic_load_n(&s_player_error, __ATOMIC_ACQUIRE) != 0;
    esplus_close_internal();
    pthread_mutex_unlock(&s_recovery_lock);
    if (!failure_already_reported)
        LiReportVideoRendererError();
    return -1;
}

static void esplus_close_internal(void)
{

    pthread_mutex_lock(&s_lock);
    __atomic_add_fetch(&s_player_generation, 1, __ATOMIC_ACQ_REL);
    __atomic_store_n(&s_player_closing, 1, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&s_state_cv);
    while (s_prepare_call_inflight) {
        MLT_DIAG("player close waiting for in-flight native prepare_async call");
        s_prepare_close_waiting = 1;
        pthread_cond_wait(&s_state_cv, &s_lock);
    }
    s_prepare_close_waiting = 0;
    pthread_mutex_unlock(&s_lock);

    /* Stop the playback-clock sampler before its player/API pointers are closed. */
    MLT("ESPlus close phase=sampler_stop_begin");
    sampler_stop();
    if (s_nudge_sat_consecutive_samples && s_nudge_sat_last_ms) {
        uint64_t now_ms = esplus_mono_ms();
        if (now_ms >= s_nudge_sat_last_ms)
            s_nudge_sat_total_ms += now_ms - s_nudge_sat_last_ms;
    }
    MLT("ESPlus close phase=sampler_stop_complete nudge_sat_total_ms=%llu nudge_sat_events=%llu nudge_sat_max_consecutive_samples=%u",
        (unsigned long long)s_nudge_sat_total_ms,
        (unsigned long long)s_nudge_sat_events,
        s_nudge_sat_max_consecutive_samples);

    if (s_pl) {
        wmp_esplus_call_result_t stopped;
        wmp_esplus_call_result_t closed;
        MLT("ESPlus close phase=adapter_stop_begin");
        stopped = wmp_esplus_adapter_stop(&s_adapter);
        MLT("ESPlus close phase=adapter_stop_return status=%d raw=%d",
            (int)stopped.status, stopped.raw_status);
        MLT("ESPlus close phase=adapter_close_begin");
        closed = wmp_esplus_adapter_close(&s_adapter);
        MLT("ESPlus close phase=adapter_close_return status=%d raw=%d",
            (int)closed.status, closed.raw_status);
        if (stopped.status != WMP_ESPLUS_CALL_SUCCESS ||
            closed.status != WMP_ESPLUS_CALL_SUCCESS) {
            MLT("ESPlus teardown warning: stop status=%d raw=%d, close status=%d raw=%d",
                (int)stopped.status, stopped.raw_status,
                (int)closed.status, closed.raw_status);
        }
        (void)stopped;
        (void)closed;
        wmp_esplus_adapter_unbind(&s_adapter);
    }

    /* Capture events emitted during native stop/close before resetting state. */
    drain_audio_buffer_status_events();

    pthread_mutex_lock(&s_lock);
    s_pl = NULL;
    esplus_prepare_watchdog_disarm_locked();
    s_video_preroll_ready = 0;
    __atomic_store_n(&s_prepared, 0, __ATOMIC_RELEASE);
    s_prepare_ok = 0;
    __atomic_store_n(&s_video_ready, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_audio_ready, !s_audio_enabled, __ATOMIC_RELEASE);
    s_prepare_failed = s_start_failed = 0;
    __atomic_store_n(&s_player_error, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_opus_fallback_error, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_opus_fallback_ready, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_started, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_video_start_completed_ms, 0, __ATOMIC_RELEASE);
    s_start_tried = 0;
    s_prepare_called = 0;
    s_idr_t0 = s_idr_last = 0;
    s_idr_n = s_video_tries = 0;
    s_last_video_pts_ms = s_last_audio_pts_ms = 0;
    s_last_audio_pts_valid = 0;
    s_last_video_t = 0;
    __atomic_store_n(&s_need_idr, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_catchup_state, CATCHUP_IDLE, __ATOMIC_RELEASE);
    __atomic_store_n(&s_catchup_completion_handled, 0, __ATOMIC_RELEASE);
    s_catchup_started_ms = 0;
    s_catchup_hits = 0;
    s_fps_t0 = 0;
    nudge_reset(); s_tick_prev_ms = 0;
    __atomic_store_n(&s_auto_nudge, 0, __ATOMIC_RELAXED);
    /* The pacer resolves through this handle; invalidate those pointers before dlclose. */
    frame_pacing_symbols_reset();
    /* Serialize dlclose with a possible next esplus_create_open(). */
    wmp_esplus_close(&s_api);
    if (!s_prepare_terminal)
        __atomic_store_n(&s_player_closing, 0, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&s_state_cv);
    pthread_mutex_unlock(&s_lock);
    if (s_win || s_disp || s_ecore) {
        ecore_main_loop_thread_safe_call_sync(win_destroy_main, NULL);
        ecore_shutdown();
        ecore_runtime_unload();
    } else {
        ecore_runtime_unload();
    }
}

void esplus_close(void)
{
    pthread_mutex_lock(&s_recovery_lock);
    esplus_close_internal();
    pthread_mutex_lock(&s_lock);
    s_prepare_terminal = 0;
    __atomic_store_n(&s_player_closing, 0, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&s_state_cv);
    pthread_mutex_unlock(&s_lock);
    pthread_mutex_unlock(&s_recovery_lock);
}


