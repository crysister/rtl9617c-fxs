// SPDX-License-Identifier: GPL-2.0-only
/*
 * ITU-T G.711 A-law (PCMA, PT=8) and mu-law (PCMU, PT=0) codecs.
 */
#ifndef FXS_H248_G711_H
#define FXS_H248_G711_H

#include <stddef.h>
#include <stdint.h>

enum g711_codec {
	G711_PCMA = 8,
	G711_PCMU = 0,
};

uint8_t g711_alaw_encode(int16_t pcm);
int16_t g711_alaw_decode(uint8_t alaw);

uint8_t g711_ulaw_encode(int16_t pcm);
int16_t g711_ulaw_decode(uint8_t ulaw);

void g711_encode_buf(enum g711_codec codec, const int16_t *pcm, uint8_t *out, size_t n);
void g711_decode_buf(enum g711_codec codec, const uint8_t *in, int16_t *pcm, size_t n);

#endif /* FXS_H248_G711_H */
