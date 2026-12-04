#ifndef ESPLUS_PLAYER_H
#define ESPLUS_PLAYER_H

#include <stddef.h>

#include "wmp_esplus_adapter.h"
#include "esplus_idr_gate.h"

int esplus_detect_abi_family(void);
int esplus_create_open(void);
int esplus_set_video_info(const wmp_esplus_video_info_t *info);
int esplus_set_audio_info(const wmp_esplus_audio_info_t *info);
int esplus_set_window(int width, int height);
/* Reveal the initially transparent video window after the first video submit. */
void esplus_reveal_window(void);
int esplus_prepare(void);
void esplus_video_preroll_ready(void);
int esplus_video_feed_enabled(void);
void esplus_audio_preroll_record(uint32_t bytes, uint32_t codec);
unsigned esplus_player_generation(void);
int AudEsplus_BeginAudioRebuild(void);
void AudEsplus_EndAudioRebuild(unsigned generation);

#ifdef WMP_ESPLUS_PACING_HARNESS
#define ESPLUS_TEST_WATCHDOG_PREROLL 1
#define ESPLUS_TEST_WATCHDOG_AUDIO_REGISTRATION 2
#define ESPLUS_TEST_WATCHDOG_PREPARE 3
#define ESPLUS_TEST_WATCHDOG_AUDIO_PREROLL 4
int esplus_prepare_watchdog_test_fire(int stage, unsigned callback_mask,
                                      int stale_player, int stale_transport);
int esplus_prepare_watchdog_test_is_armed(void);
void esplus_prepare_watchdog_test_set_call_inflight(int active);
int esplus_prepare_watchdog_test_is_waiting_for_call(void);
#endif
#ifdef WMP_ESPLUS_PACING_HARNESS
void esplus_video_feed_test_set(int enabled);
#endif
void esplus_set_audio_enabled(int enabled);
void esplus_audio_registration_complete(int success);
/* True after an OPUS format rejection has been recovered by a fresh PCM player registration. */
int esplus_opus_fallback_ready(void);
int esplus_recover_opus_as_pcm(const wmp_esplus_audio_info_t *pcm_info);
/* Shared monotonic PTS origin: set by the first video frame, read by audio. */
void esplus_stream_clock_reset(void);
void esplus_stream_clock_start(void);
uint64_t esplus_stream_clock_pts_ns(void);
void esplus_set_frame_pacing_enabled(int enabled);
int esplus_frame_pacing_enabled(void);
typedef enum {
    ESPLUS_FRAME_PACE_COMPLETED = 0,
    ESPLUS_FRAME_PACE_CANCELLED,
    ESPLUS_FRAME_PACE_ERROR
} esplus_frame_pace_result_t;

int esplus_frame_pacing_get_generation(uint64_t *generation);
esplus_frame_pace_result_t esplus_frame_pace(uint64_t pts_ns, uint64_t expected_generation);
void esplus_frame_pacing_cancel_waiters(void);
void esplus_frame_pacing_invalidate(void);
#ifdef WMP_ESPLUS_PACING_HARNESS
void esplus_video_ready_test_set(int ready);
void esplus_frame_pacing_test_force_init_failure(int enabled);
void esplus_frame_pacing_test_force_pace_error(int enabled);
int esplus_frame_pacing_test_snapshot(uint64_t *generation, int *origin_set,
                                      uint64_t *pts_origin_ns,
                                      uint64_t *clock_origin_ns,
                                      uint64_t *last_pts_ns, int *last_pts_valid,
                                      unsigned *waiters, uint64_t *calls);
void esplus_frame_pacing_test_pts_snapshot(uint64_t *last_pts_ns,
                                           int *last_pts_valid,
                                           uint64_t *max_pts_ns,
                                           int *max_pts_valid);
void esplus_frame_pacing_test_wait_stats(uint64_t *wait_calls,
                                         uint64_t *max_wait_ns);
void esplus_frame_pacing_test_broadcast(void);
#endif
int64_t esplus_correction_us(void);
typedef struct {
    uint64_t pts_ns_effective;
    uint64_t mono_submit_completed_ms;
    wmp_esplus_submit_result_t submit_result;
} esplus_video_submit_diagnostic_t;

typedef struct {
    unsigned player_generation;
    int audio_enabled;
    int audio_ready;
    int video_ready;
    int prepared;
    int started;
    int video_clock_initialized;
    int video_clock_pts_nonzero;
    int native_called;
    int status;
    int raw_status;
    uint64_t mono_submit_enter_ms;
    uint64_t mono_native_enter_ms;
    uint64_t mono_native_return_ms;
    uint64_t mono_submit_return_ms;
} esplus_audio_submit_diagnostic_t;

typedef struct {
    unsigned player_generation;
    int stream;
    int status;
    uint64_t mono_timestamp_ms;
} esplus_audio_buffer_status_event_t;

/* Single-consumer drain; call outside s_lock and transport mutexes. */
size_t esplus_audio_buffer_status_drain(
    esplus_audio_buffer_status_event_t *events, size_t capacity);
uint64_t esplus_audio_buffer_status_dropped(void);

wmp_esplus_submit_result_t esplus_submit(const wmp_esplus_packet_t *packet);
wmp_esplus_submit_result_t esplus_submit_video(
    const wmp_esplus_packet_t *packet,
    esplus_video_submit_diagnostic_t *diagnostic);
wmp_esplus_submit_result_t esplus_submit_audio(
    const wmp_esplus_packet_t *packet,
    esplus_audio_submit_diagnostic_t *diagnostic);
uint64_t esplus_video_start_completed_mono_ms(void);
/* True only for the SET ABI whose synchronous input-payload copy was audited. */
int esplus_video_payload_copy_verified(void);
int esplus_video_ready(void);
/* Serialize accepted catch-up seeks with the asynchronous video transport. */
void VidEsplus_BeginSeek(void);
void VidEsplus_EndSeek(int accepted);
void VidEsplus_NotifyVideoReady(void);
uint64_t VidEsplus_GetTransportGeneration(void);
void esplus_close(void);

#endif
