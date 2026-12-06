/*
 * The input frames a device never delivered, from the ADC time of each block: haybale-audio's
 * AdcGaps (#344), the same arithmetic.
 *
 * While the program holds the interpreter, the device's callback waits for it, and Core Audio
 * drops the cycles it missed without flagging them. The block after the wait was recorded later
 * than the last block's end: the frames between are gone. A host API that reports no time (0)
 * counts nothing.
 *
 * Python's round() rounds halves to even; rint() does the same in the default rounding mode, so
 * the two agree on every row of the shared table (adc_gaps.tsv).
 */
#ifndef RT_ADC_H
#define RT_ADC_H

#include <math.h>
#include <stdint.h>

typedef struct rt_adc_gaps {
    double rate;
    double next;  /* the ADC time the next block starts at when nothing is lost */
    int has_next; /* 0 before a first block, and after one with no time */
} rt_adc_gaps;

static inline void rt_adc_init(rt_adc_gaps *g, double rate) {
    g->rate = rate;
    g->next = 0.0;
    g->has_next = 0;
}

/* Forget the last block: a stream started again after a pause has a gap that is no loss. */
static inline void rt_adc_reset(rt_adc_gaps *g) { g->has_next = 0; }

/* The frames missing before a block of `frames` recorded at `adc_time` seconds. */
static inline uint64_t rt_adc_missed(rt_adc_gaps *g, double adc_time, uint32_t frames) {
    int had = g->has_next;
    double expected = g->next;
    g->has_next = adc_time > 0;
    g->next = g->has_next ? adc_time + (double)frames / g->rate : 0.0;
    if (!had || !g->has_next) return 0;
    double gap = rint((adc_time - expected) * g->rate);
    /* Half a block of tolerance: the clock's rounding is no loss, and a clock that went back
       (the device restarted) only sets the next expected time. */
    return gap > (double)(frames / 2) ? (uint64_t)gap : 0;
}

#endif /* RT_ADC_H */
