#ifndef ESPLUS_PLAYER_H
#define ESPLUS_PLAYER_H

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
int esplus_frame_pacing_test_snapshot(uint64_t *generation, int *origin_set,
                                      uint64_t *pts_origin_ns,
                                      uint64_t *clock_origin_ns,
                                      unsigned *waiters, uint64_t *calls);
#endif
int64_t esplus_correction_us(void);
wmp_esplus_submit_result_t esplus_submit(const wmp_esplus_packet_t *packet);
/* True only for the SET ABI whose synchronous input-payload copy was audited. */
int esplus_video_payload_copy_verified(void);
int esplus_video_ready(void);
/* Serialize accepted catch-up seeks with the asynchronous video transport. */
void VidEsplus_BeginSeek(void);
void VidEsplus_EndSeek(int accepted);
void esplus_close(void);

#endif
