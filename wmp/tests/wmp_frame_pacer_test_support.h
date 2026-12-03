#ifndef WMP_FRAME_PACER_TEST_SUPPORT_H
#define WMP_FRAME_PACER_TEST_SUPPORT_H

/*
 * Shared native frame-pacer harness support.
 *
 * The virtual CLOCK_MONOTONIC source is intended only for deterministic
 * timestamp/deadline calculations. pthread_cond_timedwait continues to use
 * the kernel's real CLOCK_MONOTONIC clock; latch timeouts also use that real
 * clock so the harness never mixes virtual deadlines with kernel waits.
 *
 * Link the test executable with -Wl,--wrap=clock_gettime and compile the
 * support implementation with WMP_ESPLUS_PACING_HARNESS.
 */
#include <pthread.h>
#include <stdint.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct wmp_frame_pacer_test_latch {
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    int initialized;
    int reached;
    int released;
    int error;
} wmp_frame_pacer_test_latch_t;

/* Virtual clock controls. Values are nanoseconds in CLOCK_MONOTONIC domain. */
int wmp_frame_pacer_test_clock_enable(uint64_t initial_ns);
int wmp_frame_pacer_test_clock_set(uint64_t now_ns);
int wmp_frame_pacer_test_clock_advance(uint64_t delta_ns);
void wmp_frame_pacer_test_clock_disable(void);
uint64_t wmp_frame_pacer_test_clock_now(void);

/*
 * A reusable one-shot latch with real-kernel-clock timeout handling.
 * reset requires externally guaranteed quiescence: no thread may be entering,
 * waiting in, or leaving any operation on this latch during reset.
 */
int wmp_frame_pacer_test_latch_init(wmp_frame_pacer_test_latch_t *latch);
int wmp_frame_pacer_test_latch_reset(wmp_frame_pacer_test_latch_t *latch);
int wmp_frame_pacer_test_latch_wait(wmp_frame_pacer_test_latch_t *latch,
                                    uint32_t timeout_ms);
int wmp_frame_pacer_test_latch_wait_reached(wmp_frame_pacer_test_latch_t *latch,
                                            uint32_t timeout_ms);
int wmp_frame_pacer_test_latch_release(wmp_frame_pacer_test_latch_t *latch);
/*
 * Before destroy, disarm the hook with set_reanchor_latch(NULL, 0) and ensure
 * no thread is inside or can enter before_reanchor_commit(). The caller must
 * also guarantee that no latch operation is active.
 */
int wmp_frame_pacer_test_latch_destroy(wmp_frame_pacer_test_latch_t *latch);

/* Optional deterministic pause immediately before a baseline/reanchor commit. */
void wmp_frame_pacer_test_set_reanchor_latch(wmp_frame_pacer_test_latch_t *latch,
                                             uint32_t timeout_ms);
void wmp_frame_pacer_test_before_reanchor_commit(void);

/*
 * Synchronization failures are tracked separately from product assertions.
 * If sync_error cannot acquire or release the internal clock mutex, it cannot
 * reliably record/report the supplied error; callers must treat that as a
 * harness-level reporting limit.
 */
void wmp_frame_pacer_test_sync_error(int error_code);
unsigned wmp_frame_pacer_test_sync_error_count(void);
int wmp_frame_pacer_test_sync_last_error(void);
void wmp_frame_pacer_test_sync_error_reset(void);

/* Linker --wrap entry point; tests should call the controls above instead. */
int __wrap_clock_gettime(clockid_t clock_id, struct timespec *time_value);

#ifdef __cplusplus
}
#endif

#endif
