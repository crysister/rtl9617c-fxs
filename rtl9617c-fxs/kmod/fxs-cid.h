/* SPDX-License-Identifier: GPL-2.0-only */
/* Type I caller ID on the existing 8 kHz transmit clock. */
#ifndef FXS_CID_H
#define FXS_CID_H

#define CID_MAX_DIGITS 20
#define CID_SEIZURE_BITS 300
#define CID_MARK_BITS 180
#define CID_LEAD_SAMPLES (550 * 8)
#define CID_DRAIN_SAMPLES (50 * 8) /* allow the 30 ms DMA queue to drain */

struct fxs_cid {
	u8 frame[15 + CID_MAX_DIGITS];
	unsigned int len;
	unsigned int sample;
	unsigned int phase;
	bool playing;
};

/* One write starts one ring train. Local time comes from userspace.
 * Input is "sdmf MMDDhhmm digits" or "mdmf MMDDhhmm digits". */
static inline bool fxs_cid_prepare(struct fxs_cid *cid, const char *buf, size_t len)
{
	unsigned int i, n = 0, digits;
	u8 sum = 0;
	bool mdmf;

	if (len && buf[len - 1] == '\n')
		len--;
	if (len < 15 || len > 14 + CID_MAX_DIGITS || buf[13] != ' ')
		return false;
	mdmf = !memcmp(buf, "mdmf ", 5);
	if (!mdmf && memcmp(buf, "sdmf ", 5))
		return false;
	for (i = 5; i < len; i++)
		if (i != 13 && (buf[i] < '0' || buf[i] > '9'))
			return false;

	digits = len - 14;
	cid->frame[n++] = mdmf ? 0x80 : 0x04;
	cid->frame[n++] = (mdmf ? 12 : 8) + digits;
	if (mdmf) {
		cid->frame[n++] = 0x01;
		cid->frame[n++] = 8;
	}
	memcpy(cid->frame + n, buf + 5, 8);
	n += 8;
	if (mdmf) {
		cid->frame[n++] = 0x02;
		cid->frame[n++] = digits;
	}
	memcpy(cid->frame + n, buf + 14, digits);
	n += digits;
	for (i = 0; i < n; i++)
		sum += cid->frame[i];
	cid->frame[n++] = -sum;
	cid->len = n;
	return true;
}

/* Bell 202, continuous phase. One bit lasts 20/3 samples. */
static inline s16 fxs_cid_sample(struct fxs_cid *cid, const s16 *sine)
{
	unsigned int bit, pos;
	bool mark;

	if (cid->sample < CID_LEAD_SAMPLES) {
		cid->sample++;
		return 0;
	}
	bit = (cid->sample - CID_LEAD_SAMPLES) * 3 / 20;
	if (bit < CID_SEIZURE_BITS) {
		mark = bit & 1;
	} else if (bit < CID_SEIZURE_BITS + CID_MARK_BITS) {
		mark = true;
	} else {
		bit -= CID_SEIZURE_BITS + CID_MARK_BITS;
		if (bit >= cid->len * 10) {
			/* Keep the line quiet until the control worker restores standby. */
			if (bit < cid->len * 10 + CID_DRAIN_SAMPLES * 3 / 20)
				cid->sample++;
			else
				cid->playing = false;
			return 0;
		}
		/* Each byte is 8N1, least significant bit first. */
		pos = bit % 10;
		mark = pos == 9 || (pos && (cid->frame[bit / 10] & (1U << (pos - 1))));
	}
	cid->sample++;
	cid->phase += mark ? 644245094U : 1181116006U; /* 1200 / 2200 Hz */
	return sine[cid->phase >> 26];
}

#endif
