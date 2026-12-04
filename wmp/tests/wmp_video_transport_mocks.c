#include <pthread.h>
#include <stdint.h>
#include <time.h>

#include "esplus_stats.h"
#include "esplus_player.h"


static pthread_mutex_t mock_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t mock_cond;
static int mock_sync_ready;
static int mock_bp_entered;
static int mock_release_bp;
static int mock_submit_calls;
static int mock_renderer_errors;

int video_mock_init(void)
{
    pthread_condattr_t attr;
    esplus_video_feed_test_set(1);
    esplus_video_ready_test_set(1);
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
    esplus_video_feed_test_set(-1);
    esplus_video_ready_test_set(-1);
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

/*
 * The transport harness builds esplus_player.c with WMP_ESPLUS_PACING_HARNESS,
 * which excludes the production diagnostic submit wrappers. Keep the
 * transport test linked against the same API used by video_esplus.c while
 * routing the actual submit result through the existing controllable mock.
 */
wmp_esplus_submit_result_t esplus_submit_video(
    const wmp_esplus_packet_t *packet,
    esplus_video_submit_diagnostic_t *diagnostic)
{
    wmp_esplus_submit_result_t result = esplus_submit(packet);
    struct timespec now;

    if (diagnostic) {
        diagnostic->pts_ns_effective = packet ? packet->pts_ns : 0;
        diagnostic->submit_result = result;
        if (clock_gettime(CLOCK_MONOTONIC, &now) == 0) {
            diagnostic->mono_submit_completed_ms =
                (uint64_t)now.tv_sec * 1000u + (uint64_t)now.tv_nsec / 1000000u;
        } else {
            diagnostic->mono_submit_completed_ms = 0;
        }
    }
    return result;
}

uint64_t LiGetMicroseconds(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

void LiReportVideoRendererError(void)
{
    pthread_mutex_lock(&mock_mutex);
    ++mock_renderer_errors;
    pthread_mutex_unlock(&mock_mutex);
}

wmp_esplus_call_result_t wmp_esplus_adapter_prepare_async(wmp_esplus_adapter_t *adapter)
{
    wmp_esplus_call_result_t result;
    (void)adapter;
    result.status = WMP_ESPLUS_CALL_SUCCESS;
    result.raw_status = 0;
    return result;
}

int wmp_esplus_adapter_get_playing_time(wmp_esplus_adapter_t *adapter, uint64_t *playing_time_ms)
{
    (void)adapter;
    if (playing_time_ms) *playing_time_ms = 0;
    return 0;
}

int wmp_esplus_adapter_seek(wmp_esplus_adapter_t *adapter, uint64_t playing_time_ms, int *raw_status)
{
    (void)adapter;
    (void)playing_time_ms;
    if (raw_status) *raw_status = 0;
    return 0;
}

void LiRequestIdrFrame(void) {}
void mldiag_player(const char *what, int rc) { (void)what; (void)rc; }

void wmp_esplus_close(wmp_esplus_api_t *api) { (void)api; }

wmp_esplus_call_result_t wmp_esplus_adapter_stop(wmp_esplus_adapter_t *adapter)
{
    wmp_esplus_call_result_t result;
    (void)adapter;
    result.status = WMP_ESPLUS_CALL_SUCCESS;
    result.raw_status = 0;
    return result;
}
wmp_esplus_call_result_t wmp_esplus_adapter_close(wmp_esplus_adapter_t *adapter)
{
    wmp_esplus_call_result_t result;
    (void)adapter;
    result.status = WMP_ESPLUS_CALL_SUCCESS;
    result.raw_status = 0;
    return result;
}
void wmp_esplus_adapter_unbind(wmp_esplus_adapter_t *adapter) { (void)adapter; }

/*
 * The transport harness includes video_esplus.c but intentionally does not
 * link the Moonlight depacketizer. Its PTS-origin trace is not exercised by
 * these transport tests, so provide inert diagnostic symbols here.
 */
#include "VideoPtsOrigin.h"

bool LiTakeVideoPtsOriginRecord(uint32_t frameNumber, VIDEO_PTS_ORIGIN_RECORD *record)
{
    (void)frameNumber;
    (void)record;
    return false;
}

void LiGetVideoPtsOriginStats(VIDEO_PTS_ORIGIN_STATS *stats)
{
    if (!stats)
        return;
    stats->captured = 0;
    stats->matched = 0;
    stats->stale = 0;
    stats->dropped_full = 0;
    stats->dropped_contention = 0;
}
