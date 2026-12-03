#pragma once
#include <stdint.h>

#define LOWLAT_MS 1000000ll
#define LOWLAT_LATE (4 * LOWLAT_MS)      // a frame shown this long after its time is late
#define LOWLAT_STEP (LOWLAT_MS / 2)      // most a frame start moves
#define LOWLAT_BUDGET (60 * LOWLAT_MS)   // delay it may add at once; refilled by 1% of each frame, so the cap stays within 1%
#define LOWLAT_REST 600                  // frames on the timer alone when refreshes keep being missed

struct lowlat_pace {
    int fps, follow;
    int64_t due;
    int64_t target;   // present-to-shown time to hold; 0 until the first missed refresh shows how low it can go
    int64_t latency;  // newest measured present-to-shown time not used yet
    int64_t last, average, at, budget;
    int misses, rest;
};

static inline void lowlat_shown(struct lowlat_pace *p, int64_t at, int64_t latency) {
    if (!p->follow || p->rest) return;
    int64_t period = 1000000000ll / p->fps, gap = at - p->at;
    p->at = at;
    // A late frame that waited longer missed a refresh; one that did not was late from the game.
    if (p->last && gap > period + LOWLAT_LATE && gap < 3 * period && latency - p->last > LOWLAT_MS) {
        p->target = p->target ? p->target + 2 * LOWLAT_MS : p->average + 5 * LOWLAT_MS / 2;
        p->misses += 60;
        if (p->misses > 480) {
            p->rest = LOWLAT_REST;
            p->misses = 0;
            p->target = p->last = p->latency = p->average = 0;
            return;
        }
    }
    // A frame shown a refresh early: the target is higher than this refresh rate can hold.
    if (p->last && p->target > 2 * LOWLAT_MS && gap < period - LOWLAT_LATE && p->last - latency > LOWLAT_MS) p->target -= 2 * LOWLAT_MS;
    p->average = p->average ? p->average + (latency - p->average) / 8 : latency;
    p->last = p->latency = latency;
}

static inline int64_t lowlat_step(struct lowlat_pace *p, int64_t period) {
    p->budget += p->budget < LOWLAT_BUDGET ? period / 100 : -period / 100;
    if (p->misses) p->misses--;
    if (p->rest) { p->rest--; return 0; }
    if (p->target) p->target -= LOWLAT_MS / 400;
    if (!p->latency) return 0;
    int64_t step = (p->latency - p->target) / 10;
    p->latency = 0;
    if (step > LOWLAT_STEP) step = LOWLAT_STEP;
    if (step < -LOWLAT_STEP) step = -LOWLAT_STEP;
    if (step > p->budget) step = p->budget;
    if (step < 0 && p->budget - step > LOWLAT_BUDGET + 10 * LOWLAT_MS) step = 0;
    p->budget -= step;
    return step;
}

// When the next frame may start, at or after now. A late frame restarts the line, so a stall is not followed by a burst.
static inline int64_t lowlat_next(struct lowlat_pace *p, int64_t now, int fps, int follow) {
    int64_t period = 1000000000ll / fps;
    if (p->fps != fps || p->follow != follow) {
        *p = (struct lowlat_pace){.fps = fps, .follow = follow, .due = now + period, .budget = LOWLAT_BUDGET};
        return p->due;
    }
    p->due += period + (follow ? lowlat_step(p, period) : 0);
    if (p->due < now) p->due = now;
    return p->due;
}
