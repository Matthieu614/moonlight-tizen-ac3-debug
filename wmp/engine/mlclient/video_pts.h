#ifndef WMP_VIDEO_PTS_H
#define WMP_VIDEO_PTS_H

#include <stdint.h>

/*
 * Keep Moonlight Common C's microsecond PTS intact until the ABI adapter.
 * SET's native packet format converts ns to ms there; ADD accepts ns directly.
 */
static inline uint64_t wmp_video_pts_from_source_us(
    uint64_t presentation_time_us, uint64_t base_pts_us, int64_t correction_us)
{
    uint64_t delta_us = presentation_time_us >= base_pts_us
        ? presentation_time_us - base_pts_us : 0;
    uint64_t adjusted_us;

    if (correction_us >= 0) {
        uint64_t correction = (uint64_t)correction_us;
        if (delta_us <= correction)
            return 0;
        adjusted_us = delta_us - correction;
    } else {
        uint64_t correction = (uint64_t)(-(correction_us + 1)) + 1ull;
        if (delta_us > UINT64_MAX - correction)
            return UINT64_MAX;
        adjusted_us = delta_us + correction;
    }
    if (adjusted_us > UINT64_MAX / 1000ull)
        return UINT64_MAX;
    return adjusted_us * 1000ull;
}

/* Arrival mode uses the shared nanosecond monotonic stream clock. */
static inline uint64_t wmp_video_pts_from_arrival_ns(
    uint64_t now_ns, uint64_t *base_ns, int *have_base)
{
    if (!*have_base) {
        *base_ns = now_ns;
        *have_base = 1;
    }
    return now_ns >= *base_ns ? now_ns - *base_ns : 0;
}

/* Retain a 1 us minimum increment only for duplicate/backwards timestamps. */
static inline uint64_t wmp_video_pts_make_monotonic_ns(
    uint64_t pts_ns, uint64_t previous_pts_ns, int have_previous)
{
    if (have_previous && pts_ns <= previous_pts_ns)
        return previous_pts_ns <= UINT64_MAX - 1000ull
            ? previous_pts_ns + 1000ull : UINT64_MAX;
    return pts_ns;
}

#endif
