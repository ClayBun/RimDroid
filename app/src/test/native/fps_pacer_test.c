/* cc -std=c11 -Wall -Wextra -Werror app/src/test/native/fps_pacer_test.c -o /tmp/fps_pacer_test && /tmp/fps_pacer_test */
#include "../../main/cpp/vulkan_wrapper/fps_pacer.h"
#include <assert.h>
#include <stdio.h>

#define MS(x) ((uint64_t)(x) * 1000000ull)

int main(void) {
    /* Cap parsing/clamping: 0 and negative are uncapped, absurd values clamp. */
    assert(rd_fps_interval_ns(0) == 0);
    assert(rd_fps_interval_ns(-30) == 0);
    assert(rd_fps_interval_ns(30) == 1000000000ull / 30);
    assert(rd_fps_interval_ns(60) == 1000000000ull / 60);
    assert(rd_fps_interval_ns(1) == 1000000000ull / 10);
    assert(rd_fps_interval_ns(10000) == 1000000000ull / 240);

    /* Uncapped never sleeps. */
    rd_fps_pacer off = {0, 0};
    assert(rd_fps_pace(&off, MS(1000)) == 0);
    assert(rd_fps_pace(&off, MS(1001)) == 0);

    const uint64_t iv = rd_fps_interval_ns(30);   /* 33.333 ms */
    rd_fps_pacer p = {iv, 0};

    /* First present: no sleep, schedule starts. */
    uint64_t t = MS(1000);
    assert(rd_fps_pace(&p, t) == 0);

    /* Fast frames (5 ms of work) sleep until each deadline; deadlines advance by
     * exactly one interval, so the average period is the cap interval even when a
     * sleep overshoots by 1 ms (the next sleep is 1 ms shorter). */
    uint64_t wake = t;
    for (int i = 1; i <= 10; i++) {
        uint64_t present = wake + MS(5);              /* render+present took 5 ms */
        uint64_t deadline = rd_fps_pace(&p, present);
        assert(deadline == t + (uint64_t)i * iv);
        wake = deadline + MS(1);                      /* nanosleep overshoot */
    }

    /* A slow frame (40 ms > interval) does not sleep and keeps the phase: the next
     * fast frame's deadline is one interval after the missed one, so presents stay
     * spaced by the interval on average instead of bursting. */
    uint64_t slow = wake + MS(40);
    assert(rd_fps_pace(&p, slow) == 0);
    uint64_t after_slow = slow + MS(5);
    uint64_t d = rd_fps_pace(&p, after_slow);
    assert(d > after_slow && d <= slow + iv);

    /* A long stall (loading/background, 5 s) restarts the schedule: that frame and
     * the pacing after it behave like a fresh start, no catch-up burst. */
    uint64_t stall = after_slow + MS(5000);
    assert(rd_fps_pace(&p, stall) == 0);
    assert(rd_fps_pace(&p, stall + MS(5)) == stall + iv);

    /* Cap above the work rate (60 cap, 20 ms frames): never sleeps. */
    rd_fps_pacer p60 = {rd_fps_interval_ns(60), 0};
    for (int i = 0; i < 5; i++)
        assert(rd_fps_pace(&p60, MS(2000) + (uint64_t)i * MS(20)) == 0);

    puts("fps_pacer_test: OK");
    return 0;
}
