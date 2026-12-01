#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "../engine/mlclient/frame_pacer.h"

static void test_disabled_mode_never_waits(void)
{
    assert(wmp_frame_pacer_wait_ns(0, 100000000ull, 0) == 0);
}

static void test_early_frame_waits_until_margin(void)
{
    assert(wmp_frame_pacer_wait_ns(1, 20000000ull, 5000000ull) == 14500000ull);
    assert(wmp_frame_pacer_wait_ns(1, 20000000ull, 19500000ull) == 0);
}

static void test_on_time_or_late_frame_is_submitted_immediately(void)
{
    assert(wmp_frame_pacer_wait_ns(1, 20000000ull, 20000000ull) == 0);
    assert(wmp_frame_pacer_wait_ns(1, 18000000ull, 20000000ull) == 0);
}

int main(void)
{
    test_disabled_mode_never_waits();
    test_early_frame_waits_until_margin();
    test_on_time_or_late_frame_is_submitted_immediately();
    puts("WMP frame-pacing tests passed.");
    return 0;
}
