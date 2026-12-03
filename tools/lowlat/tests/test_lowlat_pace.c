// Runs the pacing rule against a simulated display in virtual time.
#include "lowlat_pace.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

struct out { double fps, mean, worst, late; };
struct in { int fps; double hz, cpu, jitter, gpu, gpu_later; int fits; double blips; };
enum { COMPOSITOR = 7, IMAGES = 3, FRAMES = 14400 };

// Frames are shown on the first refresh after the GPU and compositor are done, one per refresh, and reported when shown.
// `blips` percent of frames appear half a refresh late without delaying the next one, as seen on a 120 Hz panel.
// A present waits while IMAGES frames are still queued, as a swapchain makes it.
static struct out run(struct in c, int follow) {
    static double at[FRAMES];
    struct lowlat_pace p = {0};
    double refresh = 1e9 / c.hz, shown = 0, lat[8] = {0};
    int64_t start = 0, first = 0;
    int tail = 0, n = 0;
    struct out o = {0};
    srand(1);
    for (int i = 0; i < FRAMES; i++) {
        double gpu = i > FRAMES / 4 ? c.gpu_later : c.gpu;
        int64_t present = start + (int64_t)((c.cpu + (rand() % 1000 / 1000.0 - 0.5) * c.jitter) * 1e6);
        if (i >= IMAGES && present < at[i - IMAGES]) present = (int64_t)at[i - IMAGES];
        double ready = present + (gpu + COMPOSITOR) * 1e6, line = ceil(ready / refresh) * refresh, was = shown;
        if (line < shown + refresh * 0.5) line = shown + refresh;
        shown = line;
        double seen = shown + (rand() % 10000 < c.blips * 100 ? refresh / 2 : 0);
        at[i] = seen;
        lat[i % 8] = seen - present;
        for (; tail <= i && at[tail] <= present; tail++) lowlat_shown(&p, (int64_t)at[tail], (int64_t)lat[tail % 8]);
        if (i == FRAMES / 2) first = present;
        if (i > FRAMES / 2) {
            double l = (shown - present) / 1e6;
            o.mean += l; n++;
            if (l > o.worst) o.worst = l;
            if (shown - was > 1e9 / c.fps + refresh * 0.75) o.late++;
            o.fps = n * 1e9 / (double)(present - first);
        }
        start = lowlat_next(&p, present, c.fps, follow);
    }
    o.mean /= n; o.late *= 100.0 / n;
    return o;
}

int main(void) {
    static const struct in cases[] = {
        {60, 60.0, 4, 1, 1, 1, 1}, {60, 60.15, 4, 1, 1, 1, 1}, {60, 59.9, 4, 1, 1, 1, 1}, {60, 119.8, 4, 1, 1, 1, 1},
        {60, 120.3, 4, 1, 1, 1, 1}, {40, 120, 4, 1, 1, 1, 1}, {30, 60.1, 8, 1, 3, 3, 1}, {60, 59.9, 4, 1, 1, 8, 1},
        {60, 59.9, 4, 1, 8, 1, 1}, {60, 60.1, 4, 1, 10, 10, 1}, {60, 59.9, 5, 4, 2, 2, 1}, {60, 59.9, 5, 8, 2, 2, 1},
        {45, 120, 4, 1, 1, 1, 0}, {60, 90, 4, 1, 1, 1, 0}, {40, 60, 4, 1, 1, 1, 0},
        {60, 59.95, 4, 1, 1, 1, 1, 1.3}, {60, 60.1, 4, 3, 2, 2, 1, 1.3}, {60, 59.9, 4, 1, 1, 8, 1, 1.3}, {60, 59.95, 4, 3, 2, 2, 1, 4}};
    int fails = 0;
    for (unsigned i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        struct in c = cases[i];
        struct out t = run(c, 0), f = run(c, 1);
        double wanted = c.fps < c.hz ? c.fps : c.hz;
        int ok = fabs(f.fps / wanted - 1) < 0.012;
        ok &= c.fits ? f.mean < c.gpu_later + COMPOSITOR + 5 + c.jitter && f.late < 1 : f.mean < c.gpu_later + COMPOSITOR + 1e3 / c.hz && f.late < t.late + 1;
        fails += !ok;
        printf("%s %d on %.2f Hz gpu %g>%g jitter %g blips %g%% | timer %.2f fps %.1f ms worst %.1f late %.2f%% | follow %.2f fps %.1f ms worst %.1f late %.2f%%\n",
               ok ? "ok  " : "FAIL", c.fps, c.hz, c.gpu, c.gpu_later, c.jitter, c.blips, t.fps, t.mean, t.worst, t.late, f.fps, f.mean, f.worst, f.late);
    }
    puts(fails ? "FAILED" : "PASSED");
    return fails != 0;
}
