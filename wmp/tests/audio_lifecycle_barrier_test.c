#include <pthread.h>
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
}

int esplus_opus_fallback_ready(void) { return 1; }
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

    static char dummy_buf[4] = { 0x01, 0x02, 0x03, 0x04 };
    ar_decodePlay(dummy_buf, (int)sizeof(dummy_buf));

    bool ordered_seen = false;
    if (!check_tracker_clean(&ordered_seen))
        return false;
    if (!ordered_seen) {
        fprintf(stderr, "Did not observe s_lock -> s_audio_lifecycle_lock order\n");
        return false;
    }

    __real_pthread_mutex_lock(&g_tracker_lock);
    size_t calls = g_preroll_stub_calls;
    uint32_t bytes = g_last_preroll_bytes;
    uint32_t codec = g_last_preroll_codec;
    __real_pthread_mutex_unlock(&g_tracker_lock);
    if (calls == 0) {
        fprintf(stderr, "ar_decodePlay() did not reach preroll stub\n");
        return false;
    }
    printf("Smoke check OK: stub_calls=%zu last_bytes=%u last_codec=%u\n",
           calls, bytes, codec);
    return true;
}

int main(void)
{
    return run_smoke_check() ? 0 : 1;
}
