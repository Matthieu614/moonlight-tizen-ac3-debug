/*
 * engine_avoc.c - Samsung AVOC Cloud Game Mode integration for native WMP.
 *
 * Cloud Game Mode is enabled only after LiStartConnectionEx succeeds and is
 * disabled after the ESPlus player has been released. The Low Input Lag
 * getter is resolved and called only in MLT_TRACE builds for diagnostics.
 */
#define _GNU_SOURCE
#include "engine_avoc.h"

#include <dlfcn.h>
#include <pthread.h>
#include <unistd.h>

#include "mltrace.h"

typedef int (*avoc_set_cloud_game_mode_fn)(int onoff);
#ifdef MLT_TRACE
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

int ml_avoc_set_cloud_game_mode_with_retry(int on, int max_retries)
{
    int enabled = on != 0;
    int rc = -1;
    int attempt;

    if (max_retries < 0)
        max_retries = 0;

    pthread_mutex_lock(&s_lock);

    if (!resolve_avoc() || !s_set_cloud_game_mode) {
        MLT("AVOC Cloud Game Mode: setter API unavailable (on=%d)", enabled);
        pthread_mutex_unlock(&s_lock);
        return -1;
    }

    for (attempt = 0; attempt <= max_retries; ++attempt) {
        rc = s_set_cloud_game_mode(enabled);
        MLT("AVOC: avoc_set_cloud_game_mode(%d) attempt %d/%d returned rc=%d",
            enabled, attempt + 1, max_retries + 1, rc);

        if (rc == 0)
            break;

        if (rc != -2 || attempt == max_retries)
            break;

        MLT("AVOC Cloud Game Mode: transient error -2; retrying in 200 ms");
        usleep(200 * 1000);
    }

    if (rc != 0) {
        MLT("AVOC: avoc_set_cloud_game_mode(%d) failed after %d attempt(s): rc=%d",
            enabled, attempt + 1, rc);
    } else {
        MLT("AVOC Cloud Game Mode: %s request accepted",
            enabled ? "activation" : "deactivation");
#ifdef MLT_TRACE
        /* Diagnostic only: this observation never changes setter success. */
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
                MLT("AVOC debug: AVE Low Input Lag: %s (status=%d)",
                    description, observed_status);
            } else {
                MLT("AVOC debug: avoc_get_low_input_lag_status() failed: ret=%d",
                    get_rc);
            }
        } else {
            MLT("AVOC debug: avoc_get_low_input_lag_status unavailable");
        }
#endif
    }

    pthread_mutex_unlock(&s_lock);
    return rc;
}
