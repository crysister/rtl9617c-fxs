// SPDX-License-Identifier: GPL-2.0-only
/*
 * 8 kHz Goertzel DTMF detector with twist, dominance, and 2nd-harmonic checks.
 */
#ifndef FXS_H248_DTMF_H
#define FXS_H248_DTMF_H

#include <stddef.h>
#include <stdint.h>

#define DTMF_FRAME_SAMPLES 160 /* 20 ms @ 8000 Hz */

struct dtmf_detector {
	char candidate;
	int  candidate_hits;
	char latched;
	int  silence_hits;
};

void dtmf_reset(struct dtmf_detector *det);

/* Analyze one 8 kHz mono S16_LE frame (typically 160 samples).
 * Returns raw detected digit ('0'-'9','*','#','A'-'D') or 0 if none. */
char dtmf_detect_frame(const int16_t *samples, size_t n);

/* Stateful debounced detector: returns a newly pressed digit once per key press,
 * or 0 if no new digit transition occurred on this frame. */
char dtmf_feed(struct dtmf_detector *det, const int16_t *samples, size_t n);

#endif /* FXS_H248_DTMF_H */
