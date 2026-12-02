#include <pthread.h>
#include <stdint.h>
#include <time.h>

#include "esplus_stats.h"
#include "esplus_player.h"

esplus_stats_t esplus_stats;
volatile int esplus_performance_stats_enabled;

static pthread_mutex_t mock_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t mock_cond;
static int mock_sync_ready;
static int mock_bp_entered;
static int mock_release_bp;
static int mock_submit_calls;
static int mock_renderer_errors;
static int mock_idr_gate;

int video_mock_init(void)
{
    pthread_condattr_t attr;
    int rc;
    if ((rc = pthread_condattr_init(&attr)) != 0) return rc;
    if ((rc = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC)) != 0) {
        pthread_condattr_destroy(&attr);
        return rc;
    }
    rc = pthread_cond_init(&mock_cond, &attr);
    pthread_condattr_destroy(&attr);
    if (rc == 0) mock_sync_ready = 1;
    return rc;
}

void video_mock_destroy(void)
{
    if (mock_sync_ready) {
        pthread_cond_destroy(&mock_cond);
        mock_sync_ready = 0;
    }
}

void video_mock_release(void)
{
    pthread_mutex_lock(&mock_mutex);
    mock_release_bp = 1;
    pthread_cond_broadcast(&mock_cond);
    pthread_mutex_unlock(&mock_mutex);
}

int video_mock_wait_bp(const struct timespec *deadline)
{
    int rc = 0;
    pthread_mutex_lock(&mock_mutex);
    while (!mock_bp_entered && rc == 0)
        rc = pthread_cond_timedwait(&mock_cond, &mock_mutex, deadline);
    pthread_mutex_unlock(&mock_mutex);
    return rc;
}

int video_mock_calls(void)
{
    int value;
    pthread_mutex_lock(&mock_mutex);
    value = mock_submit_calls;
    pthread_mutex_unlock(&mock_mutex);
    return value;
}

int video_mock_errors(void)
{
    int value;
    pthread_mutex_lock(&mock_mutex);
    value = mock_renderer_errors;
    pthread_mutex_unlock(&mock_mutex);
    return value;
}

void video_mock_set_idr_gate(int enabled)
{
    __atomic_store_n(&mock_idr_gate, enabled, __ATOMIC_RELEASE);
}

int esplus_need_idr(void)
{
    return __atomic_load_n(&mock_idr_gate, __ATOMIC_ACQUIRE);
}

int esplus_take_need_idr(void)
{
    return __atomic_exchange_n(&mock_idr_gate, 0, __ATOMIC_ACQ_REL);
}

wmp_esplus_submit_result_t esplus_submit(const wmp_esplus_packet_t *packet)
{
    wmp_esplus_submit_result_t result;
    int call;
    (void)packet;
    pthread_mutex_lock(&mock_mutex);
    call = ++mock_submit_calls;
    if (call == 1) {
        mock_bp_entered = 1;
        pthread_cond_broadcast(&mock_cond);
        while (!mock_release_bp)
            pthread_cond_wait(&mock_cond, &mock_mutex);
    }
    pthread_mutex_unlock(&mock_mutex);
    result.status = call == 1 ? WMP_ESPLUS_SUBMIT_BACKPRESSURE : WMP_ESPLUS_SUBMIT_SUCCESS;
    result.raw_status = call == 1 ? 3 : 4;
    return result;
}

uint64_t esplus_mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

uint64_t LiGetMicroseconds(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

void esplus_reveal_window(void) {}
void LiReportVideoRendererError(void)
{
    pthread_mutex_lock(&mock_mutex);
    ++mock_renderer_errors;
    pthread_mutex_unlock(&mock_mutex);
}
