// SPDX-License-Identifier: GPL-2.0-only
/* Decode the driver's 8 kHz PCM using independent mark/space correlators. */
#undef NDEBUG
#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef int16_t s16;
typedef uint8_t u8;
#include "../../rtl9617c-fxs/kmod/fxs-cid.h"

static s16 sine[64], pcm[16000];

static double energy(int begin, int end, int hz)
{
	double re = 0, im = 0;
	for (int i = begin; i < end; i++) {
		double angle = 2 * M_PI * hz * i / 8000;
		re += pcm[i] * cos(angle);
		im += pcm[i] * sin(angle);
	}
	return re * re + im * im;
}

static int symbol(unsigned index)
{
	int begin = 4400 + (int)ceil(index * 8000.0 / 1200);
	int end = 4400 + (int)ceil((index + 1) * 8000.0 / 1200);
	double mark = energy(begin, end, 1200);
	double space = energy(begin, end, 2200);
	assert(mark + space > 1e6);
	return mark > space;
}

static void decode(const char *request, const char *expected, size_t n)
{
	struct fxs_cid cid = {0};
	unsigned samples = 0, bit = 0;
	u8 sum = 0;
	assert(fxs_cid_prepare(&cid, request, strlen(request)));
	cid.playing = true;
	while (cid.playing) {
		assert(samples < sizeof(pcm) / sizeof(pcm[0]));
		pcm[samples++] = fxs_cid_sample(&cid, sine);
	}
	for (unsigned i = 0; i < 4400; i++)
		assert(!pcm[i]);
	for (; bit < 300; bit++)
		assert(symbol(bit) == (int)(bit & 1));
	for (; bit < 480; bit++)
		assert(symbol(bit));
	for (size_t i = 0; i <= n; i++) {
		u8 byte = 0;
		assert(!symbol(bit++));
		for (int j = 0; j < 8; j++)
			byte |= symbol(bit++) << j;
		assert(symbol(bit++));
		if (i < n)
			assert(byte == (u8)expected[i]);
		sum += byte;
	}
	assert(!sum);
	unsigned end = 4400 + (unsigned)ceil(bit * 8000.0 / 1200);
	assert(samples >= end + 400 && samples < end + 410);
	for (; end < samples; end++)
		assert(!pcm[end]);
}

int main(void)
{
	struct fxs_cid cid = {0};
	for (int i = 0; i < 64; i++)
		sine[i] = (s16)lround(5000 * sin(2 * M_PI * i / 64));
	decode("sdmf 12312359 02155550123", "\x04\x13" "1231235902155550123", 21);
	decode("mdmf 01010000 12345678901234567890\n",
	       "\x80\x20\x01\x08" "01010000" "\x02\x14" "12345678901234567890", 34);
	assert(!fxs_cid_prepare(&cid, "sdmf 01010000 ", 14));
	assert(!fxs_cid_prepare(&cid, "sdmf 01010000 123456789012345678901", 35));
	assert(!fxs_cid_prepare(&cid, "mdmf 01010000 1a2", 17));
	assert(!fxs_cid_prepare(&cid, "oops 01010000 123", 17));
	puts("Bell 202 SDMF and MDMF PCM decode passed");
	return 0;
}
