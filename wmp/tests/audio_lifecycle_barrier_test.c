#include <pthread.h>
#include <errno.h>
#include <time.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern int __real_pthread_mutex_lock(pthread_mutex_t *mutex);
extern int __real_pthread_mutex_unlock(pthread_mutex_t *mutex);
extern int __real_pthread_cond_wait(pthread_cond_t *cond, pthread_mutex_t *mutex);

void esplus_audio_preroll_record(uint32_t bytes, uint32_t codec);
static pthread_mutex_t s_lock;
static pthread_mutex_t s_audio_lifecycle_lock;
static pthread_cond_t s_audio_lifecycle_cond;

static pthread_mutex_t g_gate_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_gate_cond = PTHREAD_COND_INITIALIZER;
static bool g_block_preroll;
static bool g_preroll_entered;
static bool g_release_preroll;
static unsigned g_preroll_waiters;
static bool g_lifecycle_wait_seen;

#define MAX_TRACKED_THREADS 64
#define MAX_TRACKED_LOCKS 16

typedef struct {
    bool active;
    pthread_t tid;
    const pthread_mutex_t *pending[MAX_TRACKED_LOCKS];
    size_t pending_count;
    const pthread_mutex_t *held[MAX_TRACKED_LOCKS];
    size_t held_count;
    bool inversion_detected;
    bool saw_slock_then_audio;
} thread_lock_entry_t;

static pthread_mutex_t g_tracker_lock = PTHREAD_MUTEX_INITIALIZER;
static thread_lock_entry_t g_threads[MAX_TRACKED_THREADS];
static bool g_tracker_overflow;
static size_t g_preroll_stub_calls;
static uint32_t g_last_preroll_bytes;
static uint32_t g_last_preroll_codec;
static int g_adapter_submit_status = 2; /* WMP_ESPLUS_SUBMIT_NOT_PREPARED */
static uint64_t g_adapter_attempted_pts[8];
static size_t g_adapter_attempt_count;
static uint64_t g_adapter_accepted_pts[8];
static size_t g_adapter_accepted_count;

static thread_lock_entry_t *get_or_create_thread_locked(pthread_t tid, bool create)
{
    for (size_t i = 0; i < MAX_TRACKED_THREADS; ++i) {
        if (g_threads[i].active && pthread_equal(g_threads[i].tid, tid))
            return &g_threads[i];
    }
    if (!create)
        return NULL;
    for (size_t i = 0; i < MAX_TRACKED_THREADS; ++i) {
        if (!g_threads[i].active) {
            memset(&g_threads[i], 0, sizeof(g_threads[i]));
            g_threads[i].active = true;
            g_threads[i].tid = tid;
            return &g_threads[i];
        }
    }
    g_tracker_overflow = true;
    return NULL;
}

static bool has_lock(const pthread_mutex_t *const *list, size_t count,
                     const pthread_mutex_t *target)
{
    for (size_t i = 0; i < count; ++i)
        if (list[i] == target)
            return true;
    return false;
}

static bool add_lock(const pthread_mutex_t **list, size_t *count, size_t cap,
                     const pthread_mutex_t *target)
{
    if (*count >= cap)
        return false;
    list[(*count)++] = target;
    return true;
}

static void remove_lock(const pthread_mutex_t **list, size_t *count,
                        const pthread_mutex_t *target)
{
    for (size_t i = *count; i > 0; --i) {
        if (list[i - 1] == target) {
            for (size_t j = i - 1; j + 1 < *count; ++j)
                list[j] = list[j + 1];
            --*count;
            return;
        }
    }
}

static bool tracked_mutex(const pthread_mutex_t *mutex)
{
    return mutex == &s_lock || mutex == &s_audio_lifecycle_lock;
}

static void record_pending(const pthread_mutex_t *mutex)
{
    if (!tracked_mutex(mutex))
        return;
    pthread_t self = pthread_self();
    __real_pthread_mutex_lock(&g_tracker_lock);
    thread_lock_entry_t *ent = get_or_create_thread_locked(self, true);
    if (ent != NULL) {
        bool held_slock = has_lock(ent->held, ent->held_count, &s_lock);
        bool held_audio = has_lock(ent->held, ent->held_count, &s_audio_lifecycle_lock);
        if (mutex == &s_lock && held_audio)
            ent->inversion_detected = true;
        if (mutex == &s_audio_lifecycle_lock && held_slock)
            ent->saw_slock_then_audio = true;
        if (!add_lock(ent->pending, &ent->pending_count, MAX_TRACKED_LOCKS, mutex)) {
            g_tracker_overflow = true;
            ent->inversion_detected = true;
        }
    }
    __real_pthread_mutex_unlock(&g_tracker_lock);
}

static void promote_pending(const pthread_mutex_t *mutex)
{
    if (!tracked_mutex(mutex))
        return;
    __real_pthread_mutex_lock(&g_tracker_lock);
    thread_lock_entry_t *ent = get_or_create_thread_locked(pthread_self(), true);
    if (ent != NULL) {
        remove_lock(ent->pending, &ent->pending_count, mutex);
        if (!add_lock(ent->held, &ent->held_count, MAX_TRACKED_LOCKS, mutex)) {
            g_tracker_overflow = true;
            ent->inversion_detected = true;
        }
    }
    __real_pthread_mutex_unlock(&g_tracker_lock);
}

static void discard_pending(const pthread_mutex_t *mutex)
{
    if (!tracked_mutex(mutex))
        return;
    __real_pthread_mutex_lock(&g_tracker_lock);
    thread_lock_entry_t *ent = get_or_create_thread_locked(pthread_self(), false);
    if (ent != NULL)
        remove_lock(ent->pending, &ent->pending_count, mutex);
    __real_pthread_mutex_unlock(&g_tracker_lock);
}

static void release_held(const pthread_mutex_t *mutex)
{
    if (!tracked_mutex(mutex))
        return;
    __real_pthread_mutex_lock(&g_tracker_lock);
    thread_lock_entry_t *ent = get_or_create_thread_locked(pthread_self(), false);
    if (ent != NULL)
        remove_lock(ent->held, &ent->held_count, mutex);
    __real_pthread_mutex_unlock(&g_tracker_lock);
}

static void restore_held_after_cond_wait(const pthread_mutex_t *mutex)
{
    if (!tracked_mutex(mutex))
        return;
    __real_pthread_mutex_lock(&g_tracker_lock);
    thread_lock_entry_t *ent = get_or_create_thread_locked(pthread_self(), true);
    if (ent != NULL && !add_lock(ent->held, &ent->held_count, MAX_TRACKED_LOCKS, mutex)) {
        g_tracker_overflow = true;
        ent->inversion_detected = true;
    }
    __real_pthread_mutex_unlock(&g_tracker_lock);
}

int __wrap_pthread_mutex_lock(pthread_mutex_t *mutex)
{
    record_pending(mutex);
    int rc = __real_pthread_mutex_lock(mutex);
    if (rc == 0)
        promote_pending(mutex);
    else
        discard_pending(mutex);
    return rc;
}

int __wrap_pthread_mutex_unlock(pthread_mutex_t *mutex)
{
    int rc = __real_pthread_mutex_unlock(mutex);
    if (rc == 0)
        release_held(mutex);
    return rc;
}

int __wrap_pthread_cond_wait(pthread_cond_t *cond, pthread_mutex_t *mutex)
{
    if (cond == &s_audio_lifecycle_cond) {
        pthread_mutex_lock(&g_gate_lock);
        g_lifecycle_wait_seen = true;
        pthread_cond_broadcast(&g_gate_cond);
        pthread_mutex_unlock(&g_gate_lock);
    }
    release_held(mutex);
    int rc = __real_pthread_cond_wait(cond, mutex);
    restore_held_after_cond_wait(mutex);
    return rc;
}

void esplus_audio_preroll_record(uint32_t bytes, uint32_t codec)
{
    __real_pthread_mutex_lock(&g_tracker_lock);
    ++g_preroll_stub_calls;
    g_last_preroll_bytes = bytes;
    g_last_preroll_codec = codec;
    __real_pthread_mutex_unlock(&g_tracker_lock);

    pthread_mutex_lock(&g_gate_lock);
    if (g_block_preroll) {
        g_preroll_entered = true;
        ++g_preroll_waiters;
        pthread_cond_broadcast(&g_gate_cond);
        while (!g_release_preroll)
            pthread_cond_wait(&g_gate_cond, &g_gate_lock);
        --g_preroll_waiters;
    }
    pthread_mutex_unlock(&g_gate_lock);
}

int esplus_opus_fallback_ready(void) { return 0; }
void LiReportVideoRendererError(void) {}

#include "../engine/mlclient/audio_opus.c"

#define esplus_audio_preroll_record real_esplus_audio_preroll_record_unused
void real_esplus_audio_preroll_record_unused(uint32_t bytes, uint32_t codec);
#define esplus_opus_fallback_ready real_esplus_opus_fallback_ready_unused
int real_esplus_opus_fallback_ready_unused(void);
#include "../engine/mlclient/esplus_player.c"
#undef esplus_opus_fallback_ready
#undef esplus_audio_preroll_record

static bool check_tracker_clean(bool *saw_ordered_pair)
{
    bool ok = true, ordered = false;
    __real_pthread_mutex_lock(&g_tracker_lock);
    if (g_tracker_overflow) {
        fprintf(stderr, "Tracker capacity exceeded; observations incomplete\n");
        ok = false;
    }
    for (size_t i = 0; i < MAX_TRACKED_THREADS; ++i) {
        thread_lock_entry_t *ent = &g_threads[i];
        if (!ent->active)
            continue;
        if (ent->inversion_detected) {
            fprintf(stderr, "Lock inversion or tracker capacity error in slot %zu\n", i);
            ok = false;
        }
        if (ent->pending_count != 0 || ent->held_count != 0) {
            fprintf(stderr, "Unbalanced locks in slot %zu: pending=%zu held=%zu\n",
                    i, ent->pending_count, ent->held_count);
            ok = false;
        }
        ordered = ordered || ent->saw_slock_then_audio;
    }
    __real_pthread_mutex_unlock(&g_tracker_lock);
    if (saw_ordered_pair != NULL)
        *saw_ordered_pair = ordered;
    return ok;
}

static bool run_smoke_check(void)
{
    __real_pthread_mutex_lock(&g_tracker_lock);
    memset(g_threads, 0, sizeof(g_threads));
    g_tracker_overflow = false;
    g_preroll_stub_calls = 0;
    g_last_preroll_bytes = 0;
    g_last_preroll_codec = 0;
    __real_pthread_mutex_unlock(&g_tracker_lock);

    if (&s_lock == &s_audio_lifecycle_lock) {
        fprintf(stderr, "Player and audio lifecycle mutexes alias\n");
        return false;
    }

    pthread_mutex_lock(&s_lock);
    s_audio_enabled = true;
    __atomic_store_n(&s_audio_ready, true, __ATOMIC_SEQ_CST);
    __atomic_store_n(&s_player_closing, false, __ATOMIC_SEQ_CST);
    s_prepare_terminal = false;
    s_prepare_failed = false;
    s_start_failed = false;
    __atomic_store_n(&s_player_error, 0, __ATOMIC_SEQ_CST);
    esplus_stream_clock_start_locked();

    pthread_mutex_lock(&s_audio_lifecycle_lock);
    s_audio_accepting = true;
    s_audio_closing = false;
    s_audio_rebuilding = true;
    s_audio_active_producers = 0;
    pthread_mutex_unlock(&s_audio_lifecycle_lock);

    esplus_audio_rebuild_maybe_resume_locked();
    pthread_mutex_unlock(&s_lock);

    pthread_mutex_lock(&s_audio_lifecycle_lock);
    s_audio_rebuilding = false;
    s_audio_active_producers = 0;
    pthread_mutex_unlock(&s_audio_lifecycle_lock);

    /* Keep this smoke check out of the packet pipeline. */
    bool ordered_seen = false;
    if (!check_tracker_clean(&ordered_seen))
        return false;
    if (!ordered_seen) {
        fprintf(stderr, "Did not observe s_lock -> s_audio_lifecycle_lock order\n");
        return false;
    }

    printf("Smoke check OK: lock_order_observed=1\n");
    return true;
}


/* External dependencies are deliberately stubbed at the test boundary. */
int opus_eac3_transcoder_process(const uint8_t *data, int size, int collect_stats,
    const uint8_t **packet_data, int *packet_sizes, int packet_capacity,
    int *packet_count)
{
    (void)data; (void)size; (void)collect_stats; (void)packet_data;
    (void)packet_sizes; (void)packet_capacity; (void)packet_count;
    return -1;
}
int opus_eac3_transcoder_frame_samples(void) { return 0; }
uint32_t opus_eac3_transcoder_average_latency_us(void) { return 0; }
int opus_multistream_decode(OpusMSDecoder *st, const unsigned char *data,
    opus_int32 len, opus_int16 *pcm, int frame_size, int decode_fec)
{
    (void)st; (void)data; (void)len; (void)pcm; (void)frame_size; (void)decode_fec;
    return -1;
}
wmp_esplus_call_result_t wmp_esplus_adapter_start(wmp_esplus_adapter_t *adapter)
{
    wmp_esplus_call_result_t r = { WMP_ESPLUS_CALL_SUCCESS, 0 };
    (void)adapter; return r;
}
wmp_esplus_submit_result_t wmp_esplus_adapter_submit(
    wmp_esplus_adapter_t *adapter, const wmp_esplus_packet_t *packet)
{
    wmp_esplus_submit_result_t r = {
        (wmp_esplus_submit_status_e)g_adapter_submit_status, 0
    };
    (void)adapter;
    if (packet && g_adapter_attempt_count <
        sizeof(g_adapter_attempted_pts) / sizeof(g_adapter_attempted_pts[0]))
        g_adapter_attempted_pts[g_adapter_attempt_count++] = packet->pts_ns;
    if (packet && r.status == WMP_ESPLUS_SUBMIT_SUCCESS &&
        g_adapter_accepted_count <
        sizeof(g_adapter_accepted_pts) / sizeof(g_adapter_accepted_pts[0]))
        g_adapter_accepted_pts[g_adapter_accepted_count++] = packet->pts_ns;
    return r;
}
void mldiag_player(const char *what, int rc) { (void)what; (void)rc; }
void mldiag_submit(int is_video, int ok, int status)
{ (void)is_video; (void)ok; (void)status; }
void opus_eac3_transcoder_cleanup(void) {}
void opus_multistream_decoder_destroy(OpusMSDecoder *st) { (void)st; }

static void gate_reset(bool block)
{
    pthread_mutex_lock(&g_gate_lock);
    g_block_preroll = block;
    g_preroll_entered = false;
    g_preroll_waiters = 0;
    g_release_preroll = false;
    g_lifecycle_wait_seen = false;
    pthread_mutex_unlock(&g_gate_lock);
}
static void gate_timed_wait_or_fail(const char *what)
{
    struct timespec deadline;
    int rc;
    if (clock_gettime(CLOCK_REALTIME, &deadline) != 0) {
        fprintf(stderr, "clock_gettime failed while waiting for %s\n", what);
        pthread_mutex_unlock(&g_gate_lock);
        exit(1);
    }
    deadline.tv_sec += 15;
    rc = pthread_cond_timedwait(&g_gate_cond, &g_gate_lock, &deadline);
    if (rc == ETIMEDOUT) {
        fprintf(stderr, "Timed out after 15s waiting for %s\n", what);
        pthread_mutex_unlock(&g_gate_lock);
        exit(1);
    }
    if (rc != 0) {
        fprintf(stderr, "pthread_cond_timedwait failed for %s: %d\n", what, rc);
        pthread_mutex_unlock(&g_gate_lock);
        exit(1);
    }
}
static void wait_preroll_entered(void)
{
    pthread_mutex_lock(&g_gate_lock);
    while (!g_preroll_entered) gate_timed_wait_or_fail("producer to enter preroll gate");
    pthread_mutex_unlock(&g_gate_lock);
}
static void wait_preroll_waiters(unsigned count)
{
    pthread_mutex_lock(&g_gate_lock);
    while (g_preroll_waiters < count) gate_timed_wait_or_fail("all producers to reach preroll gate");
    pthread_mutex_unlock(&g_gate_lock);
}
static void wait_lifecycle_wait(void)
{
    pthread_mutex_lock(&g_gate_lock);
    while (!g_lifecycle_wait_seen) gate_timed_wait_or_fail("lifecycle drain wait");
    pthread_mutex_unlock(&g_gate_lock);
}
static void release_preroll(void)
{
    pthread_mutex_lock(&g_gate_lock);
    g_release_preroll = true;
    pthread_cond_broadcast(&g_gate_cond);
    pthread_mutex_unlock(&g_gate_lock);
}
static void *producer_thread(void *unused)
{
    static char data[8] = { 1,2,3,4,5,6,7,8 };
    (void)unused; ar_decodePlay(data, sizeof(data)); return NULL;
}
static void *begin_thread(void *result)
{
    *(int *)result = AudEsplus_BeginAudioRebuild(); return NULL;
}
static void *cleanup_thread(void *unused)
{
    (void)unused; ar_cleanup(); return NULL;
}
static void *stop_thread(void *unused)
{
    (void)unused; ar_stop(); return NULL;
}
static bool reset_lifecycle(void)
{
    pthread_mutex_lock(&s_audio_lifecycle_lock);
    s_audio_accepting = 1; s_audio_rebuilding = 0; s_audio_closing = 0;
    s_audio_active_producers = 0; s_audio_rebuild_target_generation = 0;
    pthread_mutex_unlock(&s_audio_lifecycle_lock);
    s_opus_fallback_failed = 0;
    return true;
}
static bool test_begin_waits_for_producer(void)
{
    pthread_t producer, begin;
    int begin_result = -1;
    reset_lifecycle(); gate_reset(true);
    if (pthread_create(&producer, NULL, producer_thread, NULL) != 0) return false;
    wait_preroll_entered();
    if (pthread_create(&begin, NULL, begin_thread, &begin_result) != 0) {
        release_preroll(); pthread_join(producer, NULL); return false;
    }
    wait_lifecycle_wait();
    pthread_mutex_lock(&s_audio_lifecycle_lock);
    bool waiting = s_audio_rebuilding && !s_audio_accepting &&
                   s_audio_active_producers == 1;
    pthread_mutex_unlock(&s_audio_lifecycle_lock);
    size_t before;
    __real_pthread_mutex_lock(&g_tracker_lock); before = g_preroll_stub_calls;
    __real_pthread_mutex_unlock(&g_tracker_lock);
    static char rejected_data[4] = { 9,8,7,6 };
    ar_decodePlay(rejected_data, sizeof(rejected_data));
    __real_pthread_mutex_lock(&g_tracker_lock);
    bool rejected_during_rebuild = before == g_preroll_stub_calls;
    __real_pthread_mutex_unlock(&g_tracker_lock);
    release_preroll();
    pthread_join(producer, NULL); pthread_join(begin, NULL);
    if (!waiting || !rejected_during_rebuild) return false;
    pthread_mutex_lock(&s_audio_lifecycle_lock);
    bool ok = begin_result == 1 && s_audio_active_producers == 0 &&
              s_audio_rebuilding && !s_audio_accepting;
    pthread_mutex_unlock(&s_audio_lifecycle_lock);
    return ok;
}
static bool test_begin_waits_for_all_producers(void)
{
    pthread_t first, second, begin;
    int begin_result = -1;
    reset_lifecycle(); gate_reset(true);
    if (pthread_create(&first, NULL, producer_thread, NULL) != 0) return false;
    if (pthread_create(&second, NULL, producer_thread, NULL) != 0) {
        release_preroll(); pthread_join(first, NULL); return false;
    }
    wait_preroll_waiters(2);
    if (pthread_create(&begin, NULL, begin_thread, &begin_result) != 0) {
        release_preroll(); pthread_join(first, NULL); pthread_join(second, NULL); return false;
    }
    wait_lifecycle_wait();
    pthread_mutex_lock(&s_audio_lifecycle_lock);
    bool both_active = s_audio_rebuilding && s_audio_active_producers == 2;
    pthread_mutex_unlock(&s_audio_lifecycle_lock);
    release_preroll();
    pthread_join(first, NULL); pthread_join(second, NULL); pthread_join(begin, NULL);
    pthread_mutex_lock(&s_audio_lifecycle_lock);
    bool drained = s_audio_active_producers == 0 && begin_result == 1;
    pthread_mutex_unlock(&s_audio_lifecycle_lock);
    return both_active && drained;
}
static bool test_cleanup_waits_and_wins(void)
{
    pthread_t first, second, cleanup;
    reset_lifecycle(); gate_reset(true);
    if (pthread_create(&first, NULL, producer_thread, NULL) != 0) return false;
    if (pthread_create(&second, NULL, producer_thread, NULL) != 0) {
        release_preroll(); pthread_join(first, NULL); return false;
    }
    wait_preroll_waiters(2);
    if (pthread_create(&cleanup, NULL, cleanup_thread, NULL) != 0) {
        release_preroll(); pthread_join(first, NULL); pthread_join(second, NULL); return false;
    }
    wait_lifecycle_wait();
    pthread_mutex_lock(&s_audio_lifecycle_lock);
    bool both_active = s_audio_closing && s_audio_active_producers == 2;
    pthread_mutex_unlock(&s_audio_lifecycle_lock);
    release_preroll();
    pthread_join(first, NULL); pthread_join(second, NULL); pthread_join(cleanup, NULL);
    pthread_mutex_lock(&s_audio_lifecycle_lock);
    bool drained = s_audio_closing && !s_audio_accepting &&
                   !s_audio_rebuilding && s_audio_active_producers == 0;
    pthread_mutex_unlock(&s_audio_lifecycle_lock);
    return both_active && drained;
}
static bool test_stop_rejects_new_producers(void)
{
    pthread_t producer;
    reset_lifecycle(); gate_reset(true);
    if (pthread_create(&producer, NULL, producer_thread, NULL) != 0) return false;
    wait_preroll_entered();
    ar_stop();
    pthread_mutex_lock(&s_audio_lifecycle_lock);
    bool stopped = s_audio_closing && !s_audio_accepting &&
                   s_audio_active_producers == 1;
    pthread_mutex_unlock(&s_audio_lifecycle_lock);
    static char data[4] = { 1,2,3,4 };
    size_t before;
    __real_pthread_mutex_lock(&g_tracker_lock); before = g_preroll_stub_calls;
    __real_pthread_mutex_unlock(&g_tracker_lock);
    ar_decodePlay(data, sizeof(data));
    __real_pthread_mutex_lock(&g_tracker_lock);
    bool rejected = before == g_preroll_stub_calls;
    __real_pthread_mutex_unlock(&g_tracker_lock);
    release_preroll(); pthread_join(producer, NULL);
    pthread_mutex_lock(&s_audio_lifecycle_lock);
    bool balanced = s_audio_active_producers == 0;
    pthread_mutex_unlock(&s_audio_lifecycle_lock);
    return stopped && rejected && balanced;
}
static bool test_begin_exclusion_and_generation(void)
{
    reset_lifecycle();
    unsigned generation = esplus_player_generation();
    if (!AudEsplus_BeginAudioRebuild()) return false;
    if (AudEsplus_BeginAudioRebuild()) return false;
    AudEsplus_EndAudioRebuild(generation + 1u);
    __atomic_store_n(&s_player_generation, generation + 2u, __ATOMIC_RELEASE);
    AudEsplus_EndAudioRebuild(generation + 1u);
    pthread_mutex_lock(&s_audio_lifecycle_lock);
    bool stale_rejected = s_audio_rebuilding && !s_audio_accepting;
    pthread_mutex_unlock(&s_audio_lifecycle_lock);
    AudEsplus_EndAudioRebuild(generation + 2u);
    __atomic_store_n(&s_player_generation, generation, __ATOMIC_RELEASE);
    pthread_mutex_lock(&s_audio_lifecycle_lock);
    bool current_accepted = !s_audio_rebuilding && s_audio_accepting;
    pthread_mutex_unlock(&s_audio_lifecycle_lock);
    return stale_rejected && current_accepted;
}
static bool test_cleanup_prevents_late_resume(void)
{
    reset_lifecycle();
    unsigned generation = esplus_player_generation();
    if (!AudEsplus_BeginAudioRebuild()) return false;
    ar_cleanup();
    __atomic_store_n(&s_player_generation, generation + 2u, __ATOMIC_RELEASE);
    AudEsplus_EndAudioRebuild(generation + 2u);
    __atomic_store_n(&s_player_generation, generation, __ATOMIC_RELEASE);
    pthread_mutex_lock(&s_audio_lifecycle_lock);
    bool ok = s_audio_closing && !s_audio_accepting && !s_audio_rebuilding;
    pthread_mutex_unlock(&s_audio_lifecycle_lock);
    return ok;
}
static bool test_readiness_matrix(void)
{
    bool ok = true;
    unsigned generation = esplus_player_generation();
    for (unsigned mask = 0; mask < 16; ++mask) {
        bool enabled = (mask & 1u) != 0;
        bool ready = (mask & 2u) != 0;
        bool clock = (mask & 4u) != 0;
        bool healthy = (mask & 8u) != 0;
        pthread_mutex_lock(&s_lock);
        s_audio_enabled = enabled;
        __atomic_store_n(&s_audio_ready, ready, __ATOMIC_RELEASE);
        __atomic_store_n(&s_stream_clock_origin_ns, clock ? 1u : 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&s_player_closing, 0, __ATOMIC_RELEASE);
        s_prepare_terminal = false; s_prepare_failed = false; s_start_failed = false;
        __atomic_store_n(&s_player_error, 0, __ATOMIC_RELEASE);
        if (!healthy) {
            switch (mask % 5u) {
            case 0: __atomic_store_n(&s_player_closing, 1, __ATOMIC_RELEASE); break;
            case 1: s_prepare_terminal = true; break;
            case 2: s_prepare_failed = true; break;
            case 3: s_start_failed = true; break;
            default: __atomic_store_n(&s_player_error, 1, __ATOMIC_RELEASE); break;
            }
        }
        pthread_mutex_lock(&s_audio_lifecycle_lock);
        s_audio_accepting = 0; s_audio_rebuilding = 1; s_audio_closing = 0;
        s_audio_rebuild_target_generation = generation;
        pthread_mutex_unlock(&s_audio_lifecycle_lock);
        esplus_audio_rebuild_maybe_resume_locked();
        pthread_mutex_unlock(&s_lock);
        pthread_mutex_lock(&s_audio_lifecycle_lock);
        bool opened = s_audio_accepting && !s_audio_rebuilding;
        pthread_mutex_unlock(&s_audio_lifecycle_lock);
        if (opened != (enabled && ready && healthy)) {
            fprintf(stderr, "Readiness matrix mismatch mask=%u opened=%d\n", mask, opened);
            ok = false;
        }
    }
    return ok;
}
static bool test_readiness_arrival_orders(void)
{
    unsigned generation = esplus_player_generation();

    /* Audio readiness alone must reopen the audio producer after rebuild. */
    pthread_mutex_lock(&s_lock);
    s_audio_enabled = 1;
    __atomic_store_n(&s_audio_ready, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&s_stream_clock_origin_ns, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_player_closing, 0, __ATOMIC_RELEASE);
    s_prepare_terminal = 0; s_prepare_failed = 0; s_start_failed = 0;
    __atomic_store_n(&s_player_error, 0, __ATOMIC_RELEASE);
    pthread_mutex_lock(&s_audio_lifecycle_lock);
    s_audio_accepting = 0; s_audio_rebuilding = 1; s_audio_closing = 0;
    s_audio_rebuild_target_generation = generation;
    pthread_mutex_unlock(&s_audio_lifecycle_lock);
    esplus_audio_rebuild_maybe_resume_locked();
    pthread_mutex_unlock(&s_lock);

    pthread_mutex_lock(&s_audio_lifecycle_lock);
    bool resumed_without_video_clock = !s_audio_rebuilding && s_audio_accepting;
    pthread_mutex_unlock(&s_audio_lifecycle_lock);
    if (!resumed_without_video_clock) return false;

    /* A clock without audio readiness must not reopen audio. */
    pthread_mutex_lock(&s_lock);
    __atomic_store_n(&s_audio_ready, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_stream_clock_origin_ns, 1u, __ATOMIC_RELEASE);
    pthread_mutex_lock(&s_audio_lifecycle_lock);
    s_audio_accepting = 0; s_audio_rebuilding = 1; s_audio_closing = 0;
    s_audio_rebuild_target_generation = generation;
    pthread_mutex_unlock(&s_audio_lifecycle_lock);
    esplus_audio_rebuild_maybe_resume_locked();
    pthread_mutex_unlock(&s_lock);

    pthread_mutex_lock(&s_audio_lifecycle_lock);
    bool remained_closed = s_audio_rebuilding && !s_audio_accepting;
    pthread_mutex_unlock(&s_audio_lifecycle_lock);
    if (!remained_closed) return false;

    pthread_mutex_lock(&s_lock);
    __atomic_store_n(&s_audio_ready, 1, __ATOMIC_RELEASE);
    esplus_audio_rebuild_maybe_resume_locked();
    pthread_mutex_unlock(&s_lock);
    pthread_mutex_lock(&s_audio_lifecycle_lock);
    bool resumed_after_audio_ready = !s_audio_rebuilding && s_audio_accepting;
    pthread_mutex_unlock(&s_audio_lifecycle_lock);

    __atomic_store_n(&s_stream_clock_origin_ns, 0u, __ATOMIC_RELEASE);
    return resumed_after_audio_ready;
}

static bool test_audio_clock_and_pts_preservation(void)
{
    char payload[8] = { 0 };
    wmp_esplus_packet_t first, second;
    bool ok = false;

    audio_pending_clear("test_audio_clock_and_pts_preservation");
    pthread_mutex_lock(&s_lock);
    s_audio_enabled = 1;
    __atomic_store_n(&s_audio_ready, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&s_player_closing, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_player_error, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_opus_fallback_error, 0, __ATOMIC_RELEASE);
    s_prepare_terminal = 0; s_prepare_failed = 0; s_start_failed = 0;
    pthread_mutex_unlock(&s_lock);

    pthread_mutex_lock(&s_audio_lifecycle_lock);
    s_audio_accepting = 1; s_audio_rebuilding = 0; s_audio_closing = 0;
    s_audio_active_producers = 0;
    pthread_mutex_unlock(&s_audio_lifecycle_lock);

    s_dolby = 1;
    esplus_stream_clock_reset();
    g_adapter_submit_status = WMP_ESPLUS_SUBMIT_SUCCESS;
    g_adapter_attempt_count = 0;
    g_adapter_accepted_count = 0;
    ar_decodePlay(payload, sizeof(payload));
    if (__atomic_load_n(&s_stream_clock_origin_ns, __ATOMIC_ACQUIRE) == 0 ||
        g_adapter_attempt_count != 1 || g_adapter_accepted_count != 1)
        goto done;

    /* A queued packet must retain its exact PTS when retried before newer data. */
    audio_pending_clear("test_pts_retry_setup");
    memset(&first, 0, sizeof(first));
    first.type = WMP_ESPLUS_STREAM_AUDIO;
    first.data = payload;
    first.size = sizeof(payload);
    first.pts_ns = 123456789ull;
    first.duration_ns = 32000000ull;
    memset(&second, 0, sizeof(second));
    second.type = WMP_ESPLUS_STREAM_AUDIO;
    second.data = payload;
    second.size = sizeof(payload);
    second.pts_ns = 223456789ull;
    second.duration_ns = 32000000ull;

    g_adapter_submit_status = WMP_ESPLUS_SUBMIT_NOT_PREPARED;
    g_adapter_attempt_count = 0;
    g_adapter_accepted_count = 0;
    audio_submit_or_queue(&first, 1);
    if (s_audio_pending_count != 1) goto done;
    g_adapter_submit_status = WMP_ESPLUS_SUBMIT_SUCCESS;
    audio_submit_or_queue(&second, 1);
    ok = g_adapter_attempt_count == 3 &&
         g_adapter_attempted_pts[0] == first.pts_ns &&
         g_adapter_attempted_pts[1] == first.pts_ns &&
         g_adapter_attempted_pts[2] == second.pts_ns &&
         g_adapter_accepted_count == 2 &&
         g_adapter_accepted_pts[0] == first.pts_ns &&
         g_adapter_accepted_pts[1] == second.pts_ns &&
         s_audio_pending_count == 0;

done:
    audio_pending_clear("test_audio_clock_and_pts_preservation_cleanup");
    s_dolby = 0;
    s_audio_accepting = 0;
    esplus_stream_clock_reset();
    g_adapter_submit_status = WMP_ESPLUS_SUBMIT_NOT_PREPARED;
    return ok;
}

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    unsigned ready;
    bool go;
    unsigned generation;
} cleanup_end_race_t;

static void race_wait_for_start(cleanup_end_race_t *race)
{
    pthread_mutex_lock(&race->lock);
    ++race->ready;
    pthread_cond_broadcast(&race->cond);
    while (!race->go) pthread_cond_wait(&race->cond, &race->lock);
    pthread_mutex_unlock(&race->lock);
}
static void *race_cleanup_thread(void *arg)
{
    cleanup_end_race_t *race = arg;
    race_wait_for_start(race);
    ar_cleanup();
    return NULL;
}
static void *race_end_thread(void *arg)
{
    cleanup_end_race_t *race = arg;
    race_wait_for_start(race);
    AudEsplus_EndAudioRebuild(race->generation);
    return NULL;
}
static bool test_cleanup_races_with_late_resume(void)
{
    for (unsigned iteration = 0; iteration < 64; ++iteration) {
        cleanup_end_race_t race = {
            .lock = PTHREAD_MUTEX_INITIALIZER,
            .cond = PTHREAD_COND_INITIALIZER,
            .ready = 0, .go = false, .generation = 0
        };
        pthread_t cleanup, end;
        reset_lifecycle();
        unsigned generation = esplus_player_generation();
        if (!AudEsplus_BeginAudioRebuild()) return false;
        race.generation = generation + 2u;
        __atomic_store_n(&s_player_generation, race.generation, __ATOMIC_RELEASE);
        if (pthread_create(&cleanup, NULL, race_cleanup_thread, &race) != 0) {
            __atomic_store_n(&s_player_generation, generation, __ATOMIC_RELEASE);
            return false;
        }
        if (pthread_create(&end, NULL, race_end_thread, &race) != 0) {
            pthread_mutex_lock(&race.lock);
            race.go = true;
            pthread_cond_broadcast(&race.cond);
            pthread_mutex_unlock(&race.lock);
            pthread_join(cleanup, NULL);
            __atomic_store_n(&s_player_generation, generation, __ATOMIC_RELEASE);
            return false;
        }
        pthread_mutex_lock(&race.lock);
        while (race.ready != 2) pthread_cond_wait(&race.cond, &race.lock);
        race.go = true;
        pthread_cond_broadcast(&race.cond);
        pthread_mutex_unlock(&race.lock);
        pthread_join(cleanup, NULL);
        pthread_join(end, NULL);
        pthread_mutex_lock(&s_audio_lifecycle_lock);
        bool closed = s_audio_closing && !s_audio_accepting && !s_audio_rebuilding;
        pthread_mutex_unlock(&s_audio_lifecycle_lock);
        __atomic_store_n(&s_player_generation, generation, __ATOMIC_RELEASE);
        pthread_cond_destroy(&race.cond);
        pthread_mutex_destroy(&race.lock);
        if (!closed) {
            fprintf(stderr, "Cleanup/End race reopened audio at iteration %u\n", iteration);
            return false;
        }
    }
    return true;
}

static bool run_concurrency_suite(void)
{
    bool ok = true;
    if (!test_begin_waits_for_producer()) { fprintf(stderr, "Begin did not drain producer\n"); ok = false; }
    if (!test_begin_waits_for_all_producers()) { fprintf(stderr, "Begin did not drain all producers\n"); ok = false; }
    if (!test_cleanup_waits_and_wins()) { fprintf(stderr, "Cleanup did not drain producer\n"); ok = false; }
    if (!test_stop_rejects_new_producers()) { fprintf(stderr, "Stop did not reject producer\n"); ok = false; }
    if (!test_begin_exclusion_and_generation()) { fprintf(stderr, "Begin exclusion/generation failed\n"); ok = false; }
    if (!test_cleanup_prevents_late_resume()) { fprintf(stderr, "Late End reopened after cleanup\n"); ok = false; }
    if (!test_cleanup_races_with_late_resume()) { fprintf(stderr, "Cleanup/End concurrent race failed\n"); ok = false; }
    if (!test_readiness_matrix()) { fprintf(stderr, "Readiness matrix failed\n"); ok = false; }
    if (!test_readiness_arrival_orders()) { fprintf(stderr, "Readiness arrival order failed\n"); ok = false; }
    if (!test_audio_clock_and_pts_preservation()) { fprintf(stderr, "Audio clock/PTS preservation failed\\n"); ok = false; }
    bool ordered = false;
    if (!check_tracker_clean(&ordered)) ok = false;
    if (!ordered) { fprintf(stderr, "No s_lock -> audio lock order observed\n"); ok = false; }
    return ok;
}
int main(void)
{
    if (!run_smoke_check()) return 1;
    if (!run_concurrency_suite()) return 1;
    printf("Audio lifecycle concurrency tests passed.\n");
    return 0;
}

