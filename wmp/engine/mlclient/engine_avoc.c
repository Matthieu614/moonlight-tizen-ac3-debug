/*
 * engine_avoc.c - Samsung AVOC Cloud Game Mode integration for native WMP.
 *
 * Cloud Game Mode is enabled one second after ESPlus video readiness and is
 * disabled after the ESPlus player has been released. The Low Input Lag
 * Cloud Game Mode and Low Input Lag getters are resolved and called only in
 * MLT_TRACE builds for post-setter diagnostics.
 */
#define _GNU_SOURCE
#include "engine_avoc.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include "mltrace.h"

typedef int (*avoc_set_cloud_game_mode_fn)(int onoff);
#ifdef MLT_TRACE
typedef int (*avoc_get_cloud_game_mode_fn)(int *onoff);
typedef int (*avoc_get_low_input_lag_status_fn)(int *status);

enum avoc_low_input_lag_status {
    AVOC_LOW_INPUT_LAG_OFF = 0,
    AVOC_LOW_INPUT_LAG_ON = 1,
    AVOC_LOW_INPUT_LAG_FAST = 2
};
#endif

static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER; /* Serializes all libavoc operations. */

/* Deferred Cloud Game Mode session state; never hold this lock across AVOC calls. */
#define CGM_SET_MAX_RETRIES 3
static pthread_mutex_t s_cgm_mu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint32_t s_cgm_gen = 0;
static int s_cgm_enabled_cfg;
static int s_cgm_triggered;
static int s_cgm_done = 1;
static int s_cgm_active;       /* ON accepted for the current session. */
static int s_cgm_needs_off;    /* A confirmed ON still requires a successful OFF. */
static uint64_t s_video_ready_t0_ms;

typedef struct {
    uint32_t gen;
} cgm_worker_arg_t;

static uint64_t cgm_mono_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000ull +
        (uint64_t)(ts.tv_nsec / 1000000ull);
}
static void *s_library;
static avoc_set_cloud_game_mode_fn s_set_cloud_game_mode;
static int s_lookup_attempted;
#ifdef MLT_TRACE
static avoc_get_cloud_game_mode_fn s_get_cloud_game_mode;
static avoc_get_low_input_lag_status_fn s_get_low_input_lag_status;
#endif

static int resolve_avoc(void)
{
    const char *error;

    if (s_lookup_attempted)
        return s_library != NULL;

    s_lookup_attempted = 1;
    (void)dlerror();
    s_library = dlopen("libavoc.so", RTLD_NOW | RTLD_LOCAL);
    error = dlerror();
    if (!s_library) {
        MLT("AVOC Cloud Game Mode: dlopen(libavoc.so) failed: %s",
            error ? error : "no dynamic-loader diagnostic");
        return 0;
    }

    (void)dlerror();
    *(void **)(&s_set_cloud_game_mode) =
        dlsym(s_library, "avoc_set_cloud_game_mode");
    error = dlerror();
    if (error || !s_set_cloud_game_mode) {
        MLT("AVOC Cloud Game Mode: dlsym(avoc_set_cloud_game_mode) failed: %s",
            error ? error : "symbol address is NULL");
        s_set_cloud_game_mode = NULL;
    }

#ifdef MLT_TRACE
    (void)dlerror();
    *(void **)(&s_get_cloud_game_mode) =
        dlsym(s_library, "avoc_get_cloud_game_mode");
    error = dlerror();
    if (error || !s_get_cloud_game_mode) {
        MLT("AVOC debug: dlsym(avoc_get_cloud_game_mode) failed: %s",
            error ? error : "symbol address is NULL");
        s_get_cloud_game_mode = NULL;
    }

    (void)dlerror();
    *(void **)(&s_get_low_input_lag_status) =
        dlsym(s_library, "avoc_get_low_input_lag_status");
    error = dlerror();
    if (error || !s_get_low_input_lag_status) {
        MLT("AVOC debug: dlsym(avoc_get_low_input_lag_status) failed: %s",
            error ? error : "symbol address is NULL");
        s_get_low_input_lag_status = NULL;
    }
#endif

    MLT("AVOC Cloud Game Mode: libavoc.so loaded; setter %s",
        s_set_cloud_game_mode ? "resolved" : "unavailable");
    return 1;
}

#ifdef MLT_TRACE
/*
 * Read back both AVOC states after each setter request. The return code and
 * output value are logged separately because these APIs use output pointers.
 */
static void log_avoc_state(const char *phase)
{
    if (s_get_cloud_game_mode) {
        int observed_onoff = -1;
        int get_rc = s_get_cloud_game_mode(&observed_onoff);
        if (get_rc == 0) {
            MLT("AVOC debug: phase=%s avoc_get_cloud_game_mode() rc=%d onoff=%d (%s)",
                phase, get_rc, observed_onoff,
                observed_onoff ? "ON" : "OFF");
        } else {
            MLT("AVOC debug: phase=%s avoc_get_cloud_game_mode() failed: rc=%d output=%d",
                phase, get_rc, observed_onoff);
        }
    } else {
        MLT("AVOC debug: phase=%s avoc_get_cloud_game_mode unavailable",
            phase);
    }

    if (s_get_low_input_lag_status) {
        int observed_status = -1;
        int get_rc = s_get_low_input_lag_status(&observed_status);
        if (get_rc == 0) {
            const char *description;
            switch (observed_status) {
            case AVOC_LOW_INPUT_LAG_OFF:
                description = "Normal (OFF)";
                break;
            case AVOC_LOW_INPUT_LAG_ON:
                description = "Low latency";
                break;
            case AVOC_LOW_INPUT_LAG_FAST:
                description = "Ultra-low latency (FAST)";
                break;
            default:
                description = "Unknown";
                break;
            }
            MLT("AVOC debug: phase=%s avoc_get_low_input_lag_status() rc=%d status=%d (%s)",
                phase, get_rc, observed_status, description);
        } else {
            MLT("AVOC debug: phase=%s avoc_get_low_input_lag_status() failed: rc=%d output=%d",
                phase, get_rc, observed_status);
        }
    } else {
        MLT("AVOC debug: phase=%s avoc_get_low_input_lag_status unavailable",
            phase);
    }
}
#endif

static int avoc_set_cloud_game_mode_locked(int on, int max_retries)
{
    int enabled = on != 0;
    int rc = -1;
    int attempt = 0;
    const char *phase = enabled ? "START/ENABLE" : "STOP/DISABLE";
    (void)phase; /* MLT compiles away in Release builds. */

    if (max_retries < 0)
        max_retries = 0;

    if (!resolve_avoc()) {
        MLT("AVOC Cloud Game Mode: libavoc unavailable (phase=%s on=%d)",
            phase, enabled);
        return -1;
    }

    if (!s_set_cloud_game_mode) {
        MLT("AVOC Cloud Game Mode: setter API unavailable (phase=%s on=%d)",
            phase, enabled);
    } else {
        for (attempt = 0; attempt <= max_retries; ++attempt) {
            rc = s_set_cloud_game_mode(enabled);
            MLT("AVOC: phase=%s avoc_set_cloud_game_mode(%d) attempt %d/%d returned rc=%d",
                phase, enabled, attempt + 1, max_retries + 1, rc);

            if (rc == 0)
                break;

            if (rc != -2 || attempt == max_retries)
                break;

            MLT("AVOC Cloud Game Mode: phase=%s transient error -2; retrying in 200 ms",
                phase);
            usleep(200 * 1000);
        }

        if (rc != 0) {
            MLT("AVOC: phase=%s avoc_set_cloud_game_mode(%d) failed after %d attempt(s): rc=%d",
                phase, enabled, attempt + 1, rc);
        } else {
            MLT("AVOC Cloud Game Mode: phase=%s %s request accepted on attempt %d/%d",
                phase, enabled ? "activation" : "deactivation",
                attempt + 1, max_retries + 1);
        }
    }

    return rc;
}

/* Public synchronous API retained for callers outside the session worker. */
int ml_avoc_set_cloud_game_mode_with_retry(int on, int max_retries)
{
    int rc;
#ifdef MLT_TRACE
    const char *phase = on ? "START/ENABLE" : "STOP/DISABLE";
#endif
    pthread_mutex_lock(&s_lock);
    rc = avoc_set_cloud_game_mode_locked(on, max_retries);
#ifdef MLT_TRACE
    MLT("AVOC debug: phase=%s waiting 1000 ms before state readback", phase);
    usleep(1000 * 1000);
    log_avoc_state(phase);
#endif
    pthread_mutex_unlock(&s_lock);
    return rc;
}

/* One worker owns one session generation. s_lock serializes ON and rollback. */
static void *cgm_enable_worker(void *arg)
{
    cgm_worker_arg_t *warg = (cgm_worker_arg_t *)arg;
    uint32_t my_gen = warg->gen;
    int rc, need_rollback = 0;
    free(warg);

    if (atomic_load_explicit(&s_cgm_gen, memory_order_acquire) != my_gen)
        return NULL;

    pthread_mutex_lock(&s_lock);
    if (atomic_load_explicit(&s_cgm_gen, memory_order_acquire) != my_gen) {
        pthread_mutex_unlock(&s_lock);
        return NULL;
    }

    rc = avoc_set_cloud_game_mode_locked(1, CGM_SET_MAX_RETRIES);

    pthread_mutex_lock(&s_cgm_mu);
    if (atomic_load_explicit(&s_cgm_gen, memory_order_acquire) == my_gen) {
        if (rc == 0) {
            s_cgm_active = 1;
            s_cgm_needs_off = 1;
        }
        s_cgm_done = 1;
    } else if (rc == 0) {
        s_cgm_needs_off = 1;
        need_rollback = 1;
    }
    pthread_mutex_unlock(&s_cgm_mu);

    if (need_rollback) {
        MLT("AVOC Cloud Game Mode: stale generation=%u; rolling back activation", my_gen);
        int rollback_rc = avoc_set_cloud_game_mode_locked(0, CGM_SET_MAX_RETRIES);
        if (rollback_rc == 0) {
            pthread_mutex_lock(&s_cgm_mu);
            s_cgm_needs_off = 0;
            pthread_mutex_unlock(&s_cgm_mu);
        }
    }
    pthread_mutex_unlock(&s_lock);

    if (need_rollback)
        return NULL;

#ifdef MLT_TRACE
    /* Keep the one-second diagnostic delay outside both the WMP loop and s_lock. */
    MLT("AVOC debug: phase=START/ENABLE waiting 1000 ms before state readback");
    sleep(1);
    pthread_mutex_lock(&s_lock);
    if (atomic_load_explicit(&s_cgm_gen, memory_order_acquire) == my_gen)
        log_avoc_state("START/ENABLE");
    pthread_mutex_unlock(&s_lock);
#endif
    return NULL;
}

void ml_avoc_cloud_game_mode_session_begin(int enable)
{
    uint32_t session_gen;

    pthread_mutex_lock(&s_cgm_mu);
    session_gen = atomic_fetch_add_explicit(&s_cgm_gen, 1, memory_order_acq_rel) + 1u;
    s_cgm_enabled_cfg = 0;
    s_cgm_triggered = 0;
    s_cgm_done = 0;
    s_cgm_active = 0;
    s_video_ready_t0_ms = 0;
    pthread_mutex_unlock(&s_cgm_mu);

    /* Drain old-generation operations before enabling the new session. */
    pthread_mutex_lock(&s_lock);
    pthread_mutex_lock(&s_cgm_mu);
    int current = atomic_load_explicit(&s_cgm_gen, memory_order_acquire) == session_gen;
    int needs_off = current && s_cgm_needs_off;
    pthread_mutex_unlock(&s_cgm_mu);

    if (needs_off) {
        int rc = avoc_set_cloud_game_mode_locked(0, CGM_SET_MAX_RETRIES);
        if (rc == 0) {
            pthread_mutex_lock(&s_cgm_mu);
            s_cgm_needs_off = 0;
            pthread_mutex_unlock(&s_cgm_mu);
        }
    }
    pthread_mutex_unlock(&s_lock);

    pthread_mutex_lock(&s_cgm_mu);
    if (atomic_load_explicit(&s_cgm_gen, memory_order_acquire) == session_gen) {
        s_cgm_enabled_cfg = enable != 0;
        s_cgm_done = enable == 0;
    }
    pthread_mutex_unlock(&s_cgm_mu);
    MLT("AVOC Cloud Game Mode: session begin generation=%u enabled=%d",
        session_gen, enable != 0);
}

void ml_avoc_cloud_game_mode_on_video_ready_tick(void)
{
    uint32_t current_gen = 0;
    int spawn_worker = 0;

    pthread_mutex_lock(&s_cgm_mu);
    if (s_cgm_enabled_cfg && !s_cgm_triggered) {
        uint64_t now_ms = cgm_mono_ms();
        if (now_ms != 0 && s_video_ready_t0_ms == 0) {
            s_video_ready_t0_ms = now_ms;
        } else if (now_ms != 0 && now_ms >= s_video_ready_t0_ms &&
                   now_ms - s_video_ready_t0_ms >= 1000ull) {
            s_cgm_triggered = 1;
            current_gen = atomic_load_explicit(&s_cgm_gen, memory_order_acquire);
            spawn_worker = 1;
        }
    }
    pthread_mutex_unlock(&s_cgm_mu);

    if (spawn_worker) {
        cgm_worker_arg_t *arg = malloc(sizeof(*arg));
        if (arg) {
            arg->gen = current_gen;
            pthread_t thread;
            if (pthread_create(&thread, NULL, cgm_enable_worker, arg) == 0) {
                pthread_detach(thread);
            } else {
                free(arg);
                MLT("AVOC Cloud Game Mode: worker creation failed; retrying on next tick");
                pthread_mutex_lock(&s_cgm_mu);
                if (atomic_load_explicit(&s_cgm_gen, memory_order_acquire) == current_gen)
                    s_cgm_triggered = 0;
                pthread_mutex_unlock(&s_cgm_mu);
            }
        } else {
            MLT("AVOC Cloud Game Mode: worker allocation failed; retrying on next tick");
            pthread_mutex_lock(&s_cgm_mu);
            if (atomic_load_explicit(&s_cgm_gen, memory_order_acquire) == current_gen)
                s_cgm_triggered = 0;
            pthread_mutex_unlock(&s_cgm_mu);
        }
    }
}

void ml_avoc_cloud_game_mode_session_end(void)
{
    uint32_t session_gen;
    int should_deactivate = 0;
    int off_rc = 0;

    pthread_mutex_lock(&s_cgm_mu);
    session_gen = atomic_fetch_add_explicit(&s_cgm_gen, 1, memory_order_acq_rel) + 1u;
    s_cgm_enabled_cfg = 0;
    s_cgm_triggered = 0;
    s_cgm_done = 1;
    s_cgm_active = 0;
    s_video_ready_t0_ms = 0;
    pthread_mutex_unlock(&s_cgm_mu);

    pthread_mutex_lock(&s_lock);
    pthread_mutex_lock(&s_cgm_mu);
    if (atomic_load_explicit(&s_cgm_gen, memory_order_acquire) == session_gen)
        should_deactivate = s_cgm_needs_off;
    pthread_mutex_unlock(&s_cgm_mu);

    if (should_deactivate) {
        off_rc = avoc_set_cloud_game_mode_locked(0, CGM_SET_MAX_RETRIES);
        if (off_rc == 0) {
            pthread_mutex_lock(&s_cgm_mu);
            s_cgm_needs_off = 0;
            pthread_mutex_unlock(&s_cgm_mu);
        }
    }
    pthread_mutex_unlock(&s_lock);

    if (should_deactivate) {
        MLT("TV AVOC: Cloud Game Mode deactivation completed with raw ret=%d", off_rc);
#ifdef MLT_TRACE
        MLT("AVOC debug: phase=STOP/DISABLE waiting 1000 ms before state readback");
        sleep(1);
        pthread_mutex_lock(&s_lock);
        if (atomic_load_explicit(&s_cgm_gen, memory_order_acquire) == session_gen)
            log_avoc_state("STOP/DISABLE");
        pthread_mutex_unlock(&s_lock);
#endif
    }
    MLT("AVOC Cloud Game Mode: session end generation=%u", session_gen);
}

int ml_avoc_cloud_game_mode_status(void)
{
    int status;
    pthread_mutex_lock(&s_cgm_mu);
    if (s_cgm_enabled_cfg && !s_cgm_done)
        status = -1;
    else
        status = s_cgm_active ? 1 : 0;
    pthread_mutex_unlock(&s_cgm_mu);
    return status;
}
