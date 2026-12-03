#define _POSIX_C_SOURCE 200809L
#include "wmp_frame_pacer_test_support.h"

#include <errno.h>
#include <limits.h>
#include <stddef.h>

static pthread_mutex_t s_clock_mutex = PTHREAD_MUTEX_INITIALIZER;
static uint64_t s_virtual_clock_ns;
static int s_virtual_clock_enabled;
static unsigned s_sync_errors;
static int s_sync_last_error;
static wmp_frame_pacer_test_latch_t *s_reanchor_latch;
static uint32_t s_reanchor_latch_timeout_ms = 5000;

extern int __real_clock_gettime(clockid_t clock_id, struct timespec *time_value);

static void ns_to_timespec(uint64_t value, struct timespec *out)
{
    out->tv_sec = (time_t)(value / 1000000000ull);
    out->tv_nsec = (long)(value % 1000000000ull);
}

static int real_monotonic_deadline(uint32_t timeout_ms, struct timespec *deadline)
{
    uint64_t seconds;
    uint64_t nanoseconds;
    uint64_t ns;
    uint64_t timeout_ns;
    uint64_t deadline_seconds;
    uintmax_t time_t_max;

    if (!deadline)
        return EINVAL;
    if (__real_clock_gettime(CLOCK_MONOTONIC, deadline) != 0)
        return errno ? errno : EIO;
    if (deadline->tv_sec < (time_t)0 ||
        deadline->tv_nsec < 0 || deadline->tv_nsec >= 1000000000L)
        return EOVERFLOW;

    seconds = (uint64_t)deadline->tv_sec;
    nanoseconds = (uint64_t)deadline->tv_nsec;
    if (seconds > (UINT64_MAX - nanoseconds) / 1000000000ull)
        return EOVERFLOW;
    ns = seconds * 1000000000ull + nanoseconds;

    timeout_ns = (uint64_t)timeout_ms * 1000000ull;
    if (UINT64_MAX - ns < timeout_ns)
        return EOVERFLOW;
    ns += timeout_ns;

    deadline_seconds = ns / 1000000000ull;
    time_t_max = ((uintmax_t)1 << (sizeof(time_t) * CHAR_BIT - 1)) - 1;
    if ((uintmax_t)deadline_seconds > time_t_max)
        return EOVERFLOW;
    ns_to_timespec(ns, deadline);
    return 0;
}

int wmp_frame_pacer_test_clock_enable(uint64_t initial_ns)
{
    int rc = pthread_mutex_lock(&s_clock_mutex);
    if (rc != 0) return rc;
    s_virtual_clock_ns = initial_ns;
    s_virtual_clock_enabled = 1;
    rc = pthread_mutex_unlock(&s_clock_mutex);
    return rc;
}

int wmp_frame_pacer_test_clock_set(uint64_t now_ns)
{
    int rc = pthread_mutex_lock(&s_clock_mutex);
    if (rc != 0) return rc;
    if (!s_virtual_clock_enabled) {
        int unlock_rc = pthread_mutex_unlock(&s_clock_mutex);
        return unlock_rc != 0 ? unlock_rc : EINVAL;
    }
    s_virtual_clock_ns = now_ns;
    rc = pthread_mutex_unlock(&s_clock_mutex);
    return rc;
}

int wmp_frame_pacer_test_clock_advance(uint64_t delta_ns)
{
    int rc = pthread_mutex_lock(&s_clock_mutex);
    if (rc != 0) return rc;
    if (!s_virtual_clock_enabled) {
        int unlock_rc = pthread_mutex_unlock(&s_clock_mutex);
        return unlock_rc != 0 ? unlock_rc : EINVAL;
    }
    if (UINT64_MAX - s_virtual_clock_ns < delta_ns) {
        int unlock_rc = pthread_mutex_unlock(&s_clock_mutex);
        return unlock_rc != 0 ? unlock_rc : EOVERFLOW;
    }
    s_virtual_clock_ns += delta_ns;
    rc = pthread_mutex_unlock(&s_clock_mutex);
    return rc;
}

void wmp_frame_pacer_test_clock_disable(void)
{
    int rc = pthread_mutex_lock(&s_clock_mutex);
    if (rc != 0) {
        wmp_frame_pacer_test_sync_error(rc);
        return;
    }
    s_virtual_clock_enabled = 0;
    rc = pthread_mutex_unlock(&s_clock_mutex);
    if (rc != 0)
        wmp_frame_pacer_test_sync_error(rc);
}

uint64_t wmp_frame_pacer_test_clock_now(void)
{
    uint64_t now = 0;
    int rc = pthread_mutex_lock(&s_clock_mutex);
    if (rc != 0) {
        wmp_frame_pacer_test_sync_error(rc);
        return 0;
    }
    now = s_virtual_clock_ns;
    rc = pthread_mutex_unlock(&s_clock_mutex);
    if (rc != 0) {
        wmp_frame_pacer_test_sync_error(rc);
        return 0;
    }
    return now;
}

int __wrap_clock_gettime(clockid_t clock_id, struct timespec *time_value)
{
    int enabled;
    uint64_t now;
    int rc;

    if (!time_value) { errno = EFAULT; return -1; }
    if (clock_id != CLOCK_MONOTONIC)
        return __real_clock_gettime(clock_id, time_value);

    rc = pthread_mutex_lock(&s_clock_mutex);
    if (rc != 0) { errno = rc; return -1; }
    enabled = s_virtual_clock_enabled;
    now = s_virtual_clock_ns;
    rc = pthread_mutex_unlock(&s_clock_mutex);
    if (rc != 0) { errno = rc; return -1; }

    if (!enabled)
        return __real_clock_gettime(clock_id, time_value);
    ns_to_timespec(now, time_value);
    return 0;
}

int wmp_frame_pacer_test_latch_init(wmp_frame_pacer_test_latch_t *latch)
{
    pthread_condattr_t attr;
    int cond_initialized = 0;
    int rc;

    if (!latch)
        return EINVAL;
    latch->initialized = 0;
    latch->reached = 0;
    latch->released = 0;
    latch->error = 0;

    rc = pthread_mutex_init(&latch->mutex, NULL);
    if (rc != 0)
        return rc;
    rc = pthread_condattr_init(&attr);
    if (rc != 0) {
        int destroy_rc = pthread_mutex_destroy(&latch->mutex);
        if (destroy_rc != 0)
            wmp_frame_pacer_test_sync_error(destroy_rc);
        return rc;
    }

    rc = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    if (rc == 0) {
        rc = pthread_cond_init(&latch->cond, &attr);
        if (rc == 0)
            cond_initialized = 1;
    }
    {
        int destroy_rc = pthread_condattr_destroy(&attr);
        if (rc == 0)
            rc = destroy_rc;
        else if (destroy_rc != 0)
            wmp_frame_pacer_test_sync_error(destroy_rc);
    }
    if (rc != 0) {
        if (cond_initialized) {
            int cond_destroy_rc = pthread_cond_destroy(&latch->cond);
            if (cond_destroy_rc != 0)
                wmp_frame_pacer_test_sync_error(cond_destroy_rc);
        }
        {
            int mutex_destroy_rc = pthread_mutex_destroy(&latch->mutex);
            if (mutex_destroy_rc != 0)
                wmp_frame_pacer_test_sync_error(mutex_destroy_rc);
        }
        return rc;
    }

    latch->initialized = 1;
    return 0;
}

int wmp_frame_pacer_test_latch_reset(wmp_frame_pacer_test_latch_t *latch)
{
    int rc;

    if (!latch || !latch->initialized)
        return EINVAL;
    rc = pthread_mutex_lock(&latch->mutex);
    if (rc != 0) {
        wmp_frame_pacer_test_sync_error(rc);
        return rc;
    }
    if (!latch->initialized) {
        rc = EINVAL;
    } else if (latch->reached && !latch->released) {
        rc = EBUSY;
    } else {
        latch->reached = 0;
        latch->released = 0;
        latch->error = 0;
        rc = 0;
    }
    {
        int unlock_rc = pthread_mutex_unlock(&latch->mutex);
        if (unlock_rc != 0) {
            wmp_frame_pacer_test_sync_error(unlock_rc);
            return unlock_rc;
        }
    }
    return rc;
}

/* Worker-side operation: announce arrival, then wait for explicit release. */
int wmp_frame_pacer_test_latch_wait(wmp_frame_pacer_test_latch_t *latch,
                                    uint32_t timeout_ms)
{
    struct timespec deadline;
    int rc;
    if (!latch || !latch->initialized) return EINVAL;
    rc = real_monotonic_deadline(timeout_ms, &deadline);
    if (rc != 0) goto record;
    rc = pthread_mutex_lock(&latch->mutex);
    if (rc != 0) goto record;
    latch->reached = 1;
    rc = pthread_cond_broadcast(&latch->cond);
    if (rc != 0) {
        latch->error = rc;
        goto unlock;
    }
    while (!latch->released) {
        rc = pthread_cond_timedwait(&latch->cond, &latch->mutex, &deadline);
        if (rc == ETIMEDOUT) break;
        if (rc != 0) {
            latch->error = rc;
            break;
        }
    }
    if (rc == 0 && !latch->released) rc = ETIMEDOUT;
unlock:
    {
        int unlock_rc = pthread_mutex_unlock(&latch->mutex);
        if (unlock_rc != 0) {
            wmp_frame_pacer_test_sync_error(unlock_rc);
            if (rc == 0)
                rc = unlock_rc;
        }
    }
record:
    if (rc != 0) wmp_frame_pacer_test_sync_error(rc);
    return rc;
}

/* Controller-side operation: wait until the worker has reached the latch. */
int wmp_frame_pacer_test_latch_wait_reached(wmp_frame_pacer_test_latch_t *latch,
                                            uint32_t timeout_ms)
{
    struct timespec deadline;
    int rc;
    if (!latch || !latch->initialized) return EINVAL;
    rc = real_monotonic_deadline(timeout_ms, &deadline);
    if (rc != 0) goto record;
    rc = pthread_mutex_lock(&latch->mutex);
    if (rc != 0) goto record;
    while (!latch->reached) {
        rc = pthread_cond_timedwait(&latch->cond, &latch->mutex, &deadline);
        if (rc != 0) break;
    }
    {
        int unlock_rc = pthread_mutex_unlock(&latch->mutex);
        if (unlock_rc != 0) {
            wmp_frame_pacer_test_sync_error(unlock_rc);
            if (rc == 0)
                rc = unlock_rc;
        }
    }
record:
    if (rc != 0) wmp_frame_pacer_test_sync_error(rc);
    return rc;
}

int wmp_frame_pacer_test_latch_release(wmp_frame_pacer_test_latch_t *latch)
{
    int rc;
    if (!latch || !latch->initialized) return EINVAL;
    rc = pthread_mutex_lock(&latch->mutex);
    if (rc != 0) goto record;
    latch->released = 1;
    rc = pthread_cond_broadcast(&latch->cond);
    {
        int unlock_rc = pthread_mutex_unlock(&latch->mutex);
        if (unlock_rc != 0) {
            wmp_frame_pacer_test_sync_error(unlock_rc);
            if (rc == 0)
                rc = unlock_rc;
        }
    }
record:
    if (rc != 0) wmp_frame_pacer_test_sync_error(rc);
    return rc;
}

int wmp_frame_pacer_test_latch_destroy(wmp_frame_pacer_test_latch_t *latch)
{
    int rc;

    if (!latch || !latch->initialized)
        return EINVAL;
    rc = pthread_cond_destroy(&latch->cond);
    if (rc != 0) {
        wmp_frame_pacer_test_sync_error(rc);
        return rc;
    }
    /* The condition variable is gone even if mutex destruction now fails. */
    latch->initialized = 0;
    rc = pthread_mutex_destroy(&latch->mutex);
    if (rc != 0)
        wmp_frame_pacer_test_sync_error(rc);
    return rc;
}

void wmp_frame_pacer_test_set_reanchor_latch(wmp_frame_pacer_test_latch_t *latch,
                                             uint32_t timeout_ms)
{
    int rc = pthread_mutex_lock(&s_clock_mutex);
    if (rc != 0) {
        wmp_frame_pacer_test_sync_error(rc);
        return;
    }
    s_reanchor_latch = latch;
    s_reanchor_latch_timeout_ms = timeout_ms ? timeout_ms : 5000;
    rc = pthread_mutex_unlock(&s_clock_mutex);
    if (rc != 0)
        wmp_frame_pacer_test_sync_error(rc);
}

void wmp_frame_pacer_test_before_reanchor_commit(void)
{
    wmp_frame_pacer_test_latch_t *latch;
    uint32_t timeout_ms;
    int rc = pthread_mutex_lock(&s_clock_mutex);
    if (rc != 0) {
        wmp_frame_pacer_test_sync_error(rc);
        return;
    }
    latch = s_reanchor_latch;
    timeout_ms = s_reanchor_latch_timeout_ms;
    rc = pthread_mutex_unlock(&s_clock_mutex);
    if (rc != 0) {
        wmp_frame_pacer_test_sync_error(rc);
        return;
    }
    if (latch)
        (void)wmp_frame_pacer_test_latch_wait(latch, timeout_ms);
}

void wmp_frame_pacer_test_sync_error(int error_code)
{
    int rc = pthread_mutex_lock(&s_clock_mutex);
    if (rc != 0)
        return;
    ++s_sync_errors;
    s_sync_last_error = error_code;
    rc = pthread_mutex_unlock(&s_clock_mutex);
    (void)rc; /* No safe secondary channel exists if the tracker unlock fails. */
}

unsigned wmp_frame_pacer_test_sync_error_count(void)
{
    unsigned count;
    int rc = pthread_mutex_lock(&s_clock_mutex);
    if (rc != 0)
        return UINT_MAX;
    count = s_sync_errors;
    rc = pthread_mutex_unlock(&s_clock_mutex);
    return rc != 0 ? UINT_MAX : count;
}

int wmp_frame_pacer_test_sync_last_error(void)
{
    int error;
    int rc = pthread_mutex_lock(&s_clock_mutex);
    if (rc != 0)
        return rc;
    error = s_sync_last_error;
    rc = pthread_mutex_unlock(&s_clock_mutex);
    return rc != 0 ? rc : error;
}

void wmp_frame_pacer_test_sync_error_reset(void)
{
    int rc = pthread_mutex_lock(&s_clock_mutex);
    if (rc != 0)
        return;
    s_sync_errors = 0;
    s_sync_last_error = 0;
    rc = pthread_mutex_unlock(&s_clock_mutex);
    (void)rc; /* Reset is best-effort; see the documented tracker limitation. */
}
