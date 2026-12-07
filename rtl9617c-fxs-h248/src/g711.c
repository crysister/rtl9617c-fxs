// SPDX-License-Identifier: GPL-2.0-only
/*
 * ITU-T G.711 A-law and mu-law pure C11 codec implementation.
 * Zero heap allocation, zero floating point.
 */
#include "g711.h"

uint8_t g711_alaw_encode(int16_t pcm)
{
	int sign;
	int val;
	int exp;
	int mant;

	if (pcm < 0) {
		sign = 0x00;
		val = (pcm == INT16_MIN) ? 32767 : -pcm;
	} else {
		sign = 0x80;
		val = pcm;
	}

	if (val >= 256) {
		exp = 1;
		int tmp = val >> 8;
		while (tmp > 1 && exp < 7) {
			tmp >>= 1;
			exp++;
		}
		mant = (val >> (exp + 3)) & 0x0f;
	} else {
		exp = 0;
		mant = (val >> 4) & 0x0f;
	}

	return (uint8_t)((sign | (exp << 4) | mant) ^ 0x55);
}

int16_t g711_alaw_decode(uint8_t alaw)
{
	int v = (int)(alaw ^ 0x55);
	int sign = v & 0x80;
	int exp = (v >> 4) & 0x07;
	int mant = v & 0x0f;
	int sample;

	if (exp == 0)
		sample = (mant << 4) + 8;
	else
		sample = ((mant << 4) + 0x108) << (exp - 1);

	return (int16_t)(sign ? sample : -sample);
}

uint8_t g711_ulaw_encode(int16_t pcm)
{
	const int bias = 0x84;
	const int clip = 32635;
	int sign;
	int val;
	int exp = 7;
	int mant;

	if (pcm < 0) {
		sign = 0x80;
		val = (pcm == INT16_MIN) ? clip : -pcm;
	} else {
		sign = 0x00;
		val = pcm;
	}

	if (val > clip)
		val = clip;
	val += bias;

	for (int mask = 0x4000; (val & mask) == 0 && exp > 0; mask >>= 1)
		exp--;

	mant = (val >> (exp + 3)) & 0x0f;
	return (uint8_t)(~(sign | (exp << 4) | mant));
}

int16_t g711_ulaw_decode(uint8_t ulaw)
{
	int v = (int)(~ulaw) & 0xff;
	int sign = v & 0x80;
	int exp = (v >> 4) & 0x07;
	int mant = v & 0x0f;
	int sample = (((mant << 3) + 0x84) << exp) - 0x84;

	return (int16_t)(sign ? -sample : sample);
}

void g711_encode_buf(enum g711_codec codec, const int16_t *pcm, uint8_t *out, size_t n)
{
	if (codec == G711_PCMU) {
		for (size_t i = 0; i < n; i++)
			out[i] = g711_ulaw_encode(pcm[i]);
	} else {
		for (size_t i = 0; i < n; i++)
			out[i] = g711_alaw_encode(pcm[i]);
	}
}

void g711_decode_buf(enum g711_codec codec, const uint8_t *in, int16_t *pcm, size_t n)
{
	if (codec == G711_PCMU) {
		for (size_t i = 0; i < n; i++)
			pcm[i] = g711_ulaw_decode(in[i]);
	} else {
		for (size_t i = 0; i < n; i++)
			pcm[i] = g711_alaw_decode(in[i]);
	}
}
