#ifndef ENGINE_AVOC_H
#define ENGINE_AVOC_H

#ifdef __cplusplus
extern "C" {
#endif

int ml_avoc_set_cloud_game_mode_with_retry(int on, int max_retries);

/* Session-scoped deferred Cloud Game Mode activation for ESPlus playback. */
void ml_avoc_cloud_game_mode_session_begin(int enable);
void ml_avoc_cloud_game_mode_on_video_ready_tick(void);
void ml_avoc_cloud_game_mode_session_end(void);

/* -1 while an enabled request is pending, otherwise 0 (off) or 1 (ON accepted). */
int ml_avoc_cloud_game_mode_status(void);

#ifdef __cplusplus
}
#endif

#endif
