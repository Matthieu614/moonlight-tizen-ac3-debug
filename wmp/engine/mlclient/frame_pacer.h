#ifndef WMP_FRAME_PACER_H
#define WMP_FRAME_PACER_H

#include <stdint.h>

/* Match EMSS's 0.5 ms presentation margin without a final busy-spin phase. */
#define WMP_FRAME_PACING_MARGIN_NS 500000ull
#define WMP_FRAME_PACING_MAX_WAIT_NS 20000000ull
#define WMP_FRAME_PACING_REGRESSION_REANCHOR_NS 100000000ull

static inline uint64_t wmp_frame_pacer_wait_ns(
    int enabled, uint64_t pts_ns, uint64_t elapsed_ns)
{
    if (!enabled || pts_ns <= elapsed_ns ||
        pts_ns - elapsed_ns <= WMP_FRAME_PACING_MARGIN_NS)
        return 0;
    return pts_ns - elapsed_ns - WMP_FRAME_PACING_MARGIN_NS;
}

#endif
