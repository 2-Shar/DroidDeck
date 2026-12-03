#pragma once
#include <stdint.h>
#include <stdlib.h>

#define LOWLAT_MS 1000000ll
#define LOWLAT_LATE (4 * LOWLAT_MS)      // a frame shown this long after its time is late
#define LOWLAT_STEP (LOWLAT_MS / 2)      // most a frame start moves
#define LOWLAT_BUDGET (60 * LOWLAT_MS)   // delay it may add at once; refilled by 1% of each frame, so the cap stays within 1%
#define LOWLAT_CONFIRM 5                 // frames looked at before a change counts as lasting
#define LOWLAT_SPARE (5 * LOWLAT_MS / 2) // how far above the lowest latency a miss counts as too tight, for even frames
#define LOWLAT_WINDOW 240                // frames per half of the window the lowest latency is taken from
#define LOWLAT_TRY (3 * LOWLAT_MS)       // delay added without the latency falling that shows it cannot go lower
#define LOWLAT_TRY_FRAMES 30
#define LOWLAT_TRY_AFTER 24             // frames the average needs to settle after one came off its time
#define LOWLAT_TRY_LIMIT 45             // a display slower than the cap needs a little delay all the time; that takes longer to add up
#define LOWLAT_GOOD 40                  // frames on time at a latency that show the miss there was the display's own
#define LOWLAT_FLOOR 1800                // frames a floor found that way is trusted for
#define LOWLAT_REST 600                  // frames on the timer alone when refreshes keep being missed

struct lowlat_pace {
    int fps, follow;
    int64_t due;
    int64_t target;   // present-to-shown time to hold; 0 until the first missed refresh shows how low it can go
    int64_t latency;  // newest measured present-to-shown time not used yet
    int64_t last, average, uneven, at, budget;  // uneven: average distance from the average latency
    int64_t lowest, low[2];  // lowest latency two frames in a row had in the last one to two windows, and in each
    int seen;
    int64_t before, edge;  // average and last latency when a frame came off its time
    int suspect, side, held;
    int64_t missed;       // latency before a miss that may have been too tight
    int good;             // frames on time at that latency since
    int64_t from, added;  // average latency, and the delay added since, of the current try
    int tried, floor;     // floor: frames left for which the display is known to show frames as they arrive
    int misses, rest, raised, slipped;
};

static inline int64_t lowlat_spare(const struct lowlat_pace *p) { return LOWLAT_SPARE + p->uneven * 3 / 2; }

static inline void lowlat_shown(struct lowlat_pace *p, int64_t at, int64_t latency) {
    if (!p->follow || p->rest) return;
    int64_t period = 1000000000ll / p->fps, gap = at - p->at;
    p->at = at;
    if (!p->suspect && p->last && gap < 3 * period && llabs(gap - period) > LOWLAT_LATE) {
        p->suspect = LOWLAT_CONFIRM;
        p->before = p->average;
        p->edge = p->last;
        p->side = gap > period ? 1 : -1;
        p->held = 0;
        p->tried = -LOWLAT_TRY_AFTER - LOWLAT_CONFIRM;
    }
    if (p->suspect) {
        // Only a change that lasts moved the frames to another refresh; a single late frame is followed by one on time.
        if ((latency - p->before) * p->side > LOWLAT_LATE) p->held++;
        if (--p->suspect == 0 && p->held >= LOWLAT_CONFIRM - 1) {
            if (p->side > 0 && (p->floor || (p->target && p->before > p->lowest + lowlat_spare(p)))) {
                p->slipped++;
            } else if (p->side > 0 && (!p->missed || p->good > LOWLAT_GOOD || llabs(p->edge - p->missed) > lowlat_spare(p))) {
                p->missed = p->edge;
                p->good = 0;
                p->slipped++;
            } else if (p->side > 0) {
                p->target = p->target ? p->target + 2 * LOWLAT_MS : p->before + LOWLAT_SPARE;
                p->missed = p->good = 0;
                p->misses += 60;
                p->raised++;
            } else if (p->target > 2 * LOWLAT_MS) {
                p->target -= 2 * LOWLAT_MS;
            }
            if (p->misses > 480) {
                p->rest = LOWLAT_REST;
                p->misses = 0;
                p->target = p->missed = p->last = p->latency = p->average = p->lowest = p->low[0] = p->low[1] = 0;
                return;
            }
        }
    }
    if (!p->suspect && p->missed && latency < p->missed + LOWLAT_MS / 2) p->good++;
    if (p->average) {
        int64_t off = llabs(latency - p->average);
        p->uneven += ((off < LOWLAT_LATE ? off : LOWLAT_LATE) - p->uneven) / 32;
    }
    p->average = p->average ? p->average + (latency - p->average) / 8 : latency;
    if (++p->seen >= LOWLAT_WINDOW) {
        p->seen = 0;
        p->low[1] = p->low[0];
        p->low[0] = 0;
    }
    int64_t both = latency > p->last ? latency : p->last;
    if (p->last && (!p->low[0] || both < p->low[0])) p->low[0] = both;
    p->lowest = p->low[1] && (!p->low[0] || p->low[1] < p->low[0]) ? p->low[1] : p->low[0];
    if (p->target > p->lowest + 2 * lowlat_spare(p)) p->target = p->lowest + 2 * lowlat_spare(p);
    p->last = p->latency = latency;

    if (p->floor) p->floor--;
    if (p->tried <= 0) {
        p->from = p->average;
        p->added = 0;
        p->tried++;
    } else if (++p->tried > LOWLAT_TRY_FRAMES && p->added > LOWLAT_TRY) {
        if (llabs(p->from - p->average) < LOWLAT_MS) {
            p->floor = LOWLAT_FLOOR;
            p->target = p->average + LOWLAT_MS;
        }
        p->tried = 0;
    } else if (p->tried > LOWLAT_TRY_LIMIT) {
        p->tried = 0;
    }
    if (p->floor && p->target > p->average + LOWLAT_MS) p->target = p->average + LOWLAT_MS;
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
    if (step < 0 && p->floor) step = 0;
    if (step > p->budget) step = p->budget;
    if (step < 0 && p->budget - step > LOWLAT_BUDGET + 10 * LOWLAT_MS) step = 0;
    p->budget -= step;
    p->added += step;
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
