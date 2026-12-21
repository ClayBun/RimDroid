#ifndef RIMDROID_FPS_PACER_H
#define RIMDROID_FPS_PACER_H

#include <stdint.h>

/*
 * Present pacing for the RimWorld 1.7 path (see present_wrap in vulkan_wrapper.c).
 *
 * The instance's frame-rate cap (Settings -> Frame rate: 30 / 60 / no limit) used to be only
 * reported to the game as the display's refresh rate, on the assumption that RimWorld limits
 * itself to it. Waylith (1.7.5013+) does not: it paces from the real vsync, so the cap did
 * nothing. The one spot hit exactly once per presented frame is vkQueuePresentKHR, so the cap
 * is enforced there instead, the same way the 1.6 engines pace presents in rimdroid.c.
 *
 * Deadline pacing, not "sleep interval - elapsed": each present that returns early sleeps
 * until its deadline and the next deadline advances by exactly one interval, so sleep
 * overshoot shortens the next sleep instead of accumulating (a fixed sleep lands a little
 * under the cap, e.g. 29 FPS for a 30 cap). A frame that arrives late does not sleep, and
 * after a long stall (loading screen, backgrounded) the schedule restarts from that frame:
 * no catch-up burst of unpaced frames.
 */
typedef struct {
    uint64_t interval_ns;   /* 0 = uncapped */
    uint64_t next_ns;       /* earliest return time of the next present; 0 = not started */
} rd_fps_pacer;

/* The cap the settings offer is 30/60/0; anything else (a hand-set env var) is clamped to a
 * sane range so a typo cannot sleep the render thread for seconds. <= 0 = uncapped. */
static inline uint64_t rd_fps_interval_ns(long cap) {
    if (cap <= 0) return 0;
    if (cap < 10) cap = 10;
    if (cap > 240) cap = 240;
    return 1000000000ull / (uint64_t)cap;
}

/*
 * One present just returned at `now_ns` (CLOCK_MONOTONIC). Returns the absolute time to sleep
 * until before letting the engine start the next frame, or 0 to not sleep. The present itself
 * is already queued with the compositor, so sleeping here delays only the next frame's work,
 * never the frame just shown.
 */
static inline uint64_t rd_fps_pace(rd_fps_pacer* p, uint64_t now_ns) {
    if (!p->interval_ns) return 0;
    if (!p->next_ns || now_ns >= p->next_ns + p->interval_ns) {
        p->next_ns = now_ns + p->interval_ns;   /* first frame, or a stall: restart the schedule */
        return 0;
    }
    if (now_ns >= p->next_ns) {
        p->next_ns += p->interval_ns;           /* a slow frame: no sleep, keep the phase */
        return 0;
    }
    uint64_t deadline = p->next_ns;
    p->next_ns += p->interval_ns;
    return deadline;
}

#endif
