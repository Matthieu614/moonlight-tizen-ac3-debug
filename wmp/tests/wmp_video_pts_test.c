#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#include "../engine/mlclient/video_pts.h"

static void test_source_pts_keeps_microsecond_precision(void)
{
    uint64_t first = wmp_video_pts_from_source_us(9016683ull, 9000000ull, 0);
    uint64_t second = wmp_video_pts_from_source_us(9033367ull, 9000000ull, 0);

    assert(first == 16683000ull);
    assert(second == 33367000ull);
    assert(second - first == 16684000ull);
}

static void test_nudge_correction_keeps_microsecond_precision(void)
{
    assert(wmp_video_pts_from_source_us(9016683ull, 9000000ull, 125) ==
           16558000ull);
    assert(wmp_video_pts_from_source_us(9016683ull, 9000000ull, -125) ==
           16808000ull);
    assert(wmp_video_pts_from_source_us(8999999ull, 9000000ull, 0) == 0);
    assert(wmp_video_pts_from_source_us(UINT64_MAX, 0, 0) == UINT64_MAX);
    assert(wmp_video_pts_from_source_us(UINT64_MAX, 0, -1) == UINT64_MAX);
}

static void test_arrival_pts_keeps_nanosecond_precision(void)
{
    uint64_t base = 0;
    int have_base = 0;

    assert(wmp_video_pts_from_arrival_ns(1234567890ull, &base, &have_base) == 0);
    assert(base == 1234567890ull && have_base);
    assert(wmp_video_pts_from_arrival_ns(1251234567ull, &base, &have_base) ==
           16666677ull);
}

static void test_monotonic_guard_only_adds_one_microsecond(void)
{
    assert(wmp_video_pts_make_monotonic_ns(16666000ull, 16666000ull, 1) ==
           16667000ull);
    assert(wmp_video_pts_make_monotonic_ns(16667001ull, 16666000ull, 1) ==
           16667001ull);
    assert(wmp_video_pts_make_monotonic_ns(1000ull, 0, 0) == 1000ull);
}

int main(void)
{
    test_source_pts_keeps_microsecond_precision();
    test_nudge_correction_keeps_microsecond_precision();
    test_arrival_pts_keeps_nanosecond_precision();
    test_monotonic_guard_only_adds_one_microsecond();
    puts("WMP video PTS precision tests passed.");
    return 0;
}
