#pragma once
#include <stdint.h>

struct lowlat_pace { int fps; int64_t due; };

// When the next frame may start, at or after now. A late frame restarts the line, so a stall is not followed by a burst.
static inline int64_t lowlat_next(struct lowlat_pace *p, int64_t now, int fps) {
    int64_t period = 1000000000ll / fps;
    if (p->fps != fps) {
        p->fps = fps;
        p->due = now + period;
        return p->due;
    }
    p->due += period;
    if (p->due < now) p->due = now;
    return p->due;
}
