#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct _VIDEO_PTS_ORIGIN_RECORD {
    uint32_t frame_number;
    uint32_t rtp_timestamp;
    uint64_t presentation_us;
    uint64_t presentation_us_final;
    uint32_t synthetic_pts;
    uint64_t receive_us;
} VIDEO_PTS_ORIGIN_RECORD;

typedef struct _VIDEO_PTS_ORIGIN_STATS {
    uint64_t captured;
    uint64_t matched;
    uint64_t stale;
    uint64_t dropped_full;
    uint64_t dropped_contention;
} VIDEO_PTS_ORIGIN_STATS;

bool LiTakeVideoPtsOriginRecord(uint32_t frameNumber, VIDEO_PTS_ORIGIN_RECORD* record);
void LiGetVideoPtsOriginStats(VIDEO_PTS_ORIGIN_STATS* stats);
