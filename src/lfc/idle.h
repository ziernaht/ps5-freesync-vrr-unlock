/* idle.h - when LFC (lfcd.c) may poll slowly. Pure logic: the host test (tests/hostidle.c) runs it on made-up readings.
 *
 * LFC polls the display every 0.5 ms (about 1.5 kHz) to time each flip. That is only needed near the bottom of the VRR
 * range, where it may have to step in. With the frame time well inside the range for a while (frame generation at 60 or
 * 120 fps, most games at 60), it polls every LFC_IDLE_US instead and watches the hardware's line count of each sampled
 * refresh: a refresh near the range's bottom (a frame running long, or the display refreshing by itself with no flip)
 * or registers that changed wake it, and the flip history starts again at full rate. Frame times and line counts are in
 * lines; bmax is the range's longest refresh (its lowest rate). */
#ifndef LFC_IDLE_H
#define LFC_IDLE_H
#include <stdint.h>

#define LFC_IDLE_US 20000     /* the slow poll: 50 a second */
#define LFC_IDLE_ENTER 0.80   /* frame time below this x bmax ... */
#define LFC_IDLE_CALM_S 2     /* ... for this long: poll slowly */
#define LFC_IDLE_WAKE 0.88    /* a sampled refresh longer than this x bmax: full rate (LFC steps in at 0.92) */

/* 1 = this frame time (lines; 0 = not known) counts towards the slow poll */
static inline int lfc_idle_calm(double frame_lines, uint32_t bmax, int lfc_on)
{
    return !lfc_on && frame_lines > 0 && frame_lines < LFC_IDLE_ENTER * bmax;
}

/* 1 = leave the slow poll: last_lines = the hardware's line count of the last refresh; mn / mx = the range now */
static inline int lfc_idle_wake(uint32_t last_lines, uint32_t bmin, uint32_t bmax, uint32_t mn, uint32_t mx)
{
    return mn != bmin || mx != bmax || last_lines > LFC_IDLE_WAKE * bmax;
}

#endif
