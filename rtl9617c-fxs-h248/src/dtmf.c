// SPDX-License-Identifier: GPL-2.0-only
/*
 * Clean-room 8 kHz Goertzel DTMF detector for FXS PCM streams.
 */
#include "dtmf.h"

#include <math.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static const double ROW_FREQS[4] = { 697.0, 770.0, 852.0, 941.0 };
static const double COL_FREQS[4] = { 1209.0, 1336.0, 1477.0, 1633.0 };
static const char DTMF_MAP[4][4] = {
	{ '1', '2', '3', 'A' },
	{ '4', '5', '6', 'B' },
	{ '7', '8', '9', 'C' },
	{ '*', '0', '#', 'D' },
};

static double goertzel_power(const int16_t *samples, size_t n, double freq)
{
	double w = 2.0 * M_PI * freq / 8000.0;
	double coeff = 2.0 * cos(w);
	double s0 = 0.0, s1 = 0.0, s2 = 0.0;

	for (size_t i = 0; i < n; i++) {
		s0 = (double)samples[i] + coeff * s1 - s2;
		s2 = s1;
		s1 = s0;
	}
	double p = s1 * s1 + s2 * s2 - coeff * s1 * s2;
	return (p > 0.0) ? p : 0.0;
}

void dtmf_reset(struct dtmf_detector *det)
{
	memset(det, 0, sizeof(*det));
}

char dtmf_detect_frame(const int16_t *samples, size_t n)
{
	if (!samples || n < 80)
		return 0;

	/* Compute DC-removed frame energy */
	double mean = 0.0;
	for (size_t i = 0; i < n; i++)
		mean += (double)samples[i];
	mean /= (double)n;

	double total_e = 0.0;
	for (size_t i = 0; i < n; i++) {
		double d = (double)samples[i] - mean;
		total_e += d * d;
	}
	/* Minimum RMS threshold (~-32 dBm0) to reject idle line noise */
	double min_frame_e = (double)n * 250.0 * 250.0;
	if (total_e < min_frame_e)
		return 0;

	double row_p[4], col_p[4];
	int r_best = 0, c_best = 0;
	double r_max = -1.0, r_second = 0.0;
	double c_max = -1.0, c_second = 0.0;

	for (int i = 0; i < 4; i++) {
		row_p[i] = goertzel_power(samples, n, ROW_FREQS[i]);
		if (row_p[i] > r_max) {
			r_second = r_max;
			r_max = row_p[i];
			r_best = i;
		} else if (row_p[i] > r_second) {
			r_second = row_p[i];
		}

		col_p[i] = goertzel_power(samples, n, COL_FREQS[i]);
		if (col_p[i] > c_max) {
			c_second = c_max;
			c_max = col_p[i];
			c_best = i;
		} else if (col_p[i] > c_second) {
			c_second = col_p[i];
		}
	}

	/* Both tones must be clearly above noise floor */
	double min_tone_p = total_e * (double)n * 0.06;
	if (r_max < min_tone_p || c_max < min_tone_p)
		return 0;

	/* ITU-T Q.24 twist bounds: normal twist <= 8 dB (6.3x), reverse <= 6 dB (4.0x) */
	if (c_max > r_max * 6.5 || r_max > c_max * 4.5)
		return 0;

	/* Dominance over next-strongest tone in same group (>= ~10 dB = 10x power) */
	if (r_second > 0.0 && r_max < r_second * 10.0)
		return 0;
	if (c_second > 0.0 && c_max < c_second * 10.0)
		return 0;

	/* Parseval relation: Goertzel power = (N/2) * tone_energy, so sum / (N/2) <= total_e.
	 * Require the two DTMF tones to account for >= 45% of total frame energy. */
	double tone_e = (r_max + c_max) / ((double)n * 0.5);
	if (tone_e < total_e * 0.45)
		return 0;

	/* Reject speech/square-wave false positives via 2nd harmonic check */
	double h2_row = goertzel_power(samples, n, ROW_FREQS[r_best] * 2.0);
	double h2_col = goertzel_power(samples, n, COL_FREQS[c_best] * 2.0);
	if (h2_row > r_max * 0.25 || h2_col > c_max * 0.25)
		return 0;

	return DTMF_MAP[r_best][c_best];
}

char dtmf_feed(struct dtmf_detector *det, const int16_t *samples, size_t n)
{
	char d = dtmf_detect_frame(samples, n);

	if (d == 0) {
		det->candidate = 0;
		det->candidate_hits = 0;
		if (det->latched) {
			if (++det->silence_hits >= 2) {
				det->latched = 0;
				det->silence_hits = 0;
			}
		}
		return 0;
	}

	det->silence_hits = 0;
	if (d == det->latched)
		return 0;

	if (d == det->candidate) {
		det->candidate_hits++;
	} else {
		det->candidate = d;
		det->candidate_hits = 1;
	}

	/* 2 consecutive 20 ms frames = 40 ms minimum tone duration (ITU-T Q.24) */
	if (det->candidate_hits >= 2) {
		det->latched = d;
		det->candidate = 0;
		det->candidate_hits = 0;
		return d;
	}

	return 0;
}
