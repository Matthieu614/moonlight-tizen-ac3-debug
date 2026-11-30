/*
 * engine_avoc.c - Samsung AVOC Cloud Game Mode integration for native WMP.
 *
 * Cloud Game Mode is enabled only after LiStartConnectionEx succeeds and is
 * disabled after the ESPlus player has been released. The Low Input Lag
 * Cloud Game Mode and Low Input Lag getters are resolved and called only in
 * MLT_TRACE builds for post-setter diagnostics.
 */
#define _GNU_SOURCE
#include "engine_avoc.h"

#include <dlfcn.h>
#include <pthread.h>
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

static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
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
    /* Give the TV firmware time to apply the requested state before readback. */
    MLT("AVOC debug: phase=%s waiting 1000 ms before state readback", phase);
    usleep(1000 * 1000);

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

int ml_avoc_set_cloud_game_mode_with_retry(int on, int max_retries)
{
    int enabled = on != 0;
    int rc = -1;
    int attempt = 0;
    const char *phase = enabled ? "START/ENABLE" : "STOP/DISABLE";

    if (max_retries < 0)
        max_retries = 0;

    pthread_mutex_lock(&s_lock);

    if (!resolve_avoc()) {
        MLT("AVOC Cloud Game Mode: libavoc unavailable (phase=%s on=%d)",
            phase, enabled);
        pthread_mutex_unlock(&s_lock);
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

#ifdef MLT_TRACE
    /* Read back the firmware state even when the setter reports failure. */
    log_avoc_state(phase);
#endif

    pthread_mutex_unlock(&s_lock);
    return rc;
}
