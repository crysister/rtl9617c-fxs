// SPDX-License-Identifier: GPL-2.0-only
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "dtmf.h"
#include "g711.h"
#include "fxs_media.h"

/* A 10 ms slot lets a 30 ms packet span two 20 ms FXS reads. */
#define CHUNK (PCM_FRAME_SAMPLES / 2)
#define CHUNKS (JBUF_SLOTS * 2)
struct jbuf_frame {
	int16_t pcm[CHUNK];
};

struct sender {
	uint16_t seq;
	uint32_t timestamp, ssrc;
	uint8_t audio[PCM_FRAME_SAMPLES * 3];
	size_t used;
	struct dtmf_detector detector;
	int event, repeats;
	unsigned duration;
	uint32_t onset;
};

static void send_payload(struct fxs_media *st, const struct sockaddr_in *peer,
			 struct sender *tx, unsigned pt, uint32_t ts,
			 const uint8_t *data, size_t bytes)
{
	uint8_t pkt[RTP_HDR_LEN + 2 * PCM_FRAME_SAMPLES];
	pkt[0] = 0x80;
	pkt[1] = (uint8_t)pt;
	uint16_t seq = htons(tx->seq++);
	uint32_t stamp = htonl(ts), ssrc = htonl(tx->ssrc);
	memcpy(pkt + 2, &seq, 2);
	memcpy(pkt + 4, &stamp, 4);
	memcpy(pkt + 8, &ssrc, 4);
	memcpy(pkt + RTP_HDR_LEN, data, bytes);
	if (sendto(st->rtp_sock, pkt, bytes + RTP_HDR_LEN, 0,
		   (const struct sockaddr *)peer, sizeof(*peer)) > 0) {
		pthread_mutex_lock(&st->audio_lock);
		st->rtp_tx++;
		pthread_mutex_unlock(&st->audio_lock);
	}
}

static void transmit_frame(struct fxs_media *st, const struct sockaddr_in *peer,
			   struct sender *tx, const int16_t *pcm, enum g711_codec codec,
			   size_t samples, int event_pt)
{
	uint32_t now = tx->timestamp;
	tx->timestamp += PCM_FRAME_SAMPLES;
	if (event_pt) {
		char key = dtmf_feed(&tx->detector, pcm, PCM_FRAME_SAMPLES);
		const char *keys = "0123456789*#ABCD";
		const char *match = key ? strchr(keys, key) : NULL;
		if (match) {
			tx->event = (int)(match - keys);
			tx->onset = now;
			tx->duration = 0;
			tx->repeats = 3;
			tx->used = 0;
		}
		if (tx->repeats) {
			/* RFC 4733: one timestamp, cumulative duration, three end packets. */
			bool end = !tx->detector.latched || tx->duration >= 65280;
			if (!end || !tx->duration)
				tx->duration += PCM_FRAME_SAMPLES;
			uint8_t event[4] = { (uint8_t)tx->event, (uint8_t)(10 | (end ? 128 : 0)),
					     (uint8_t)(tx->duration >> 8), (uint8_t)tx->duration };
			send_payload(st, peer, tx, (unsigned)event_pt | (tx->onset == now ? 128u : 0),
				     tx->onset, event, sizeof(event));
			if (end)
				tx->repeats--;
			return;
		}
		/* Suppress the first candidate frame to avoid sending the key twice. */
		if (tx->detector.candidate)
			memset(tx->audio + tx->used, codec == G711_PCMA ? 0xd5 : 0xff, PCM_FRAME_SAMPLES);
		else
			g711_encode_buf(codec, pcm, tx->audio + tx->used, PCM_FRAME_SAMPLES);
	} else {
		g711_encode_buf(codec, pcm, tx->audio + tx->used, PCM_FRAME_SAMPLES);
	}
	tx->used += PCM_FRAME_SAMPLES;
	while (tx->used >= samples) {
		send_payload(st, peer, tx, (unsigned)codec, tx->timestamp - (uint32_t)tx->used,
			     tx->audio, samples);
		tx->used -= samples;
		memmove(tx->audio, tx->audio + samples, tx->used);
	}
}

volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig)
{
	(void)sig;
	g_stop = 1;
}

int64_t now_mono_ms(void)
{
	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		return 0;
	return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

void log_msg(const char *lvl, const char *fmt, ...)
{
	va_list ap;
	fprintf(stderr, "%s [%s] ", daemon_name, lvl);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	fflush(stderr);
}

static int ensure_dir_mode(const char *path, mode_t mode)
{
	struct stat st;
	if (lstat(path, &st) == 0) {
		if (S_ISDIR(st.st_mode)) {
			(void)chmod(path, mode);
			return 0;
		}
		return -1;
	}
	if (mkdir(path, mode) != 0 && errno != EEXIST)
		return -1;
	(void)chmod(path, mode);
	return 0;
}

static int sysfs_write(const struct fxs_media *st, const char *attr, const char *val)
{
	char path[256];
	int r = snprintf(path, sizeof(path), "%s/%s", st->fxs_sys, attr);
	if (r <= 0 || (size_t)r >= sizeof(path))
		return -1;
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	ssize_t n = write(fd, val, strlen(val));
	close(fd);
	return n == (ssize_t)strlen(val) ? 0 : -1;
}

int sysfs_read_hook(const struct fxs_media *st)
{
	char path[256];
	char buf[16];
	int r = snprintf(path, sizeof(path), "%s/hook", st->fxs_sys);
	if (r <= 0 || (size_t)r >= sizeof(path))
		return -1;
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	ssize_t n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return -1;
	buf[n] = '\0';
	return (buf[0] == '1') ? 1 : 0;
}

static const char *tone_to_sysfs(int tone)
{
	switch (tone) {
	case FXS_TONE_DIAL:     return "dial";
	case FXS_TONE_US_DIAL:  return "us_dial";
	case FXS_TONE_JP_DIAL:  return "jp_dial";
	case FXS_TONE_BUSY:     return "busy";
	case FXS_TONE_RINGBACK: return "ringback";
	case FXS_TONE_CED:      return "ced";
	case FXS_TONE_1KHZ:     return "1khz";
	default:                return "off";
	}
}

void fxs_set_tone(struct fxs_media *st, int tone)
{
	pthread_mutex_lock(&st->audio_lock);
	st->want_tone = tone;
	st->tone_dirty = true;
	bool open_now = st->audio_want;
	pthread_mutex_unlock(&st->audio_lock);

	if (!open_now)
		(void)sysfs_write(st, "tone", tone_to_sysfs(tone));
}

static void prepare_ring(struct fxs_media *st, bool on)
{
	pthread_mutex_lock(&st->audio_lock);
	st->ring_active = on;
	if (on && !st->audio_want && st->audio_open) {
		/* Wait briefly for audio thread teardown to finish closing /dev/fxs0
		 * so its final STANDBY ioctl cannot race with and cancel incoming ring. */
		struct timespec ts;
		clock_gettime(CLOCK_MONOTONIC, &ts);
		ts.tv_nsec += 100000000L;
		if (ts.tv_nsec >= 1000000000L) {
			ts.tv_sec++;
			ts.tv_nsec -= 1000000000L;
		}
		while (st->audio_open && !st->audio_want && !g_stop) {
			if (pthread_cond_timedwait(&st->audio_cond, &st->audio_lock, &ts) == ETIMEDOUT)
				break;
		}
	}
	pthread_mutex_unlock(&st->audio_lock);
}

void fxs_set_ring(struct fxs_media *st, bool on)
{
	prepare_ring(st, on);
	(void)sysfs_write(st, "ring", on ? "1" : "0");
}

void fxs_ring_caller(struct fxs_media *st, const char *format, const char *caller)
{
	/* Analogue displays accept digits only. Preserve the country code. */
	const char *digits = caller + (*caller == '+');
	if (!*digits || !strcmp(format, "off") || strlen(digits) > 20 ||
	    digits[strspn(digits, "0123456789")]) {
		fxs_set_ring(st, true);
		return;
	}
	prepare_ring(st, true);
	time_t now = time(NULL);
	struct tm local;
	char stamp[9], value[40];
	if (localtime_r(&now, &local) && strftime(stamp, sizeof(stamp), "%m%d%H%M", &local)) {
		int n = snprintf(value, sizeof(value), "%s %s %s", format, stamp, digits);
		if (n > 0 && (size_t)n < sizeof(value) && !sysfs_write(st, "ring_cid", value))
			return;
	}
	LOGW("FXS caller ID unavailable, using plain ringing");
	(void)sysfs_write(st, "ring", "1");
}

static void dtmf_queue_push(struct fxs_media *st, char digit)
{
	size_t next = (st->dtmf_head + 1) % DTMF_QUEUE_CAP;
	if (next != st->dtmf_tail) {
		st->dtmf_q[st->dtmf_head] = digit;
		st->dtmf_head = next;
	}
}

char dtmf_queue_pop(struct fxs_media *st)
{
	char d = 0;
	pthread_mutex_lock(&st->audio_lock);
	if (st->dtmf_tail != st->dtmf_head) {
		d = st->dtmf_q[st->dtmf_tail];
		st->dtmf_tail = (st->dtmf_tail + 1) % DTMF_QUEUE_CAP;
	}
	pthread_mutex_unlock(&st->audio_lock);
	return d;
}

void dtmf_queue_clear(struct fxs_media *st)
{
	pthread_mutex_lock(&st->audio_lock);
	st->dtmf_head = st->dtmf_tail = 0;
	pthread_mutex_unlock(&st->audio_lock);
}

/* Read exact N bytes from /dev/fxs0 with poll timeout so stop/on-hook exits promptly */
static ssize_t fxs_read_frame(int fd, int16_t *pcm, struct fxs_media *st)
{
	uint8_t *dst = (uint8_t *)pcm;
	size_t got = 0;

	while (got < PCM_FRAME_BYTES && !g_stop) {
		pthread_mutex_lock(&st->audio_lock);
		bool want = st->audio_want;
		pthread_mutex_unlock(&st->audio_lock);
		if (!want)
			return 0;

		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		int pr = poll(&pfd, 1, 40);
		if (pr < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (pr == 0)
			continue;
		if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))
			return -1;

		ssize_t n = read(fd, dst + got, PCM_FRAME_BYTES - got);
		if (n < 0) {
			if (errno == EINTR || errno == EAGAIN)
				continue;
			return -1;
		}
		if (n == 0)
			return 0;
		got += (size_t)n;
	}
	return (got == PCM_FRAME_BYTES) ? (ssize_t)got : 0;
}

static void drain_rtp_socket(int sock)
{
	uint8_t tmp[512];
	for (unsigned int i = 0; i < 128; i++) {
		if (recv(sock, tmp, sizeof(tmp), MSG_DONTWAIT) <= 0)
			break;
	}
}

static void *audio_thread_main(void *arg)
{
	struct fxs_media *st = (struct fxs_media *)arg;
	struct jbuf_frame jbuf[CHUNKS];
	size_t jb_head = 0, jb_tail = 0, jb_count = 0;
	struct dtmf_detector dtmf;
	struct sender tx = {
		.seq = (uint16_t)(getpid() ^ (unsigned)time(NULL)),
		.ssrc = ((uint32_t)getpid() << 16) ^ (uint32_t)time(NULL) ^ 0x5A3C9617u
	};
	uint32_t last_rtp_gen = 0;
	int fxs_fd = -1;
	bool tone_cleared_for_rtp = false;

	dtmf_reset(&dtmf);

	while (!g_stop) {
		pthread_mutex_lock(&st->audio_lock);
		while (!g_stop && !st->audio_want) {
			struct timespec ts;
			clock_gettime(CLOCK_MONOTONIC, &ts);
			ts.tv_nsec += 100000000L;
			if (ts.tv_nsec >= 1000000000L) {
				ts.tv_sec++;
				ts.tv_nsec -= 1000000000L;
			}
			(void)pthread_cond_timedwait(&st->audio_cond, &st->audio_lock, &ts);
		}
		bool want = st->audio_want;
		pthread_mutex_unlock(&st->audio_lock);

		if (g_stop || !want)
			continue;

		fxs_fd = open(st->fxs_dev, O_RDWR | O_CLOEXEC);
		if (fxs_fd < 0) {
			LOGE("Cannot open %s: %s", st->fxs_dev, strerror(errno));
			usleep(100000);
			continue;
		}
		pthread_mutex_lock(&st->audio_lock);
		st->audio_open = true;
		pthread_mutex_unlock(&st->audio_lock);

		int active = FXS_ST_ACTIVE;
		(void)ioctl(fxs_fd, FXS_IOC_SET_STATE, &active);

		dtmf_reset(&dtmf);
		jb_head = jb_tail = jb_count = 0;
		tone_cleared_for_rtp = false;

		while (!g_stop) {
			pthread_mutex_lock(&st->audio_lock);
			want = st->audio_want;
			bool rtp_on = st->rtp_active;
			bool transmit = st->transmit, receive = st->receive;
			size_t samples = (size_t)st->packet_samples;
			int event_pt = st->event_pt;
			uint32_t rgen = st->rtp_gen;
			struct sockaddr_in peer = st->rtp_peer;
			enum g711_codec codec = st->rtp_codec;
			bool dtmf_on = st->dtmf_enabled;
			int req_tone = st->want_tone;
			bool tdirty = st->tone_dirty;
			st->tone_dirty = false;
			pthread_mutex_unlock(&st->audio_lock);

			if (!want)
				break;

			if (tdirty && !rtp_on) {
				(void)ioctl(fxs_fd, FXS_IOC_SET_TONE, &req_tone);
			}

			if (rtp_on && rgen != last_rtp_gen) {
				last_rtp_gen = rgen;
				tx.used = 0;
				tx.repeats = 0;
				dtmf_reset(&tx.detector);
				jb_head = jb_tail = jb_count = 0;
				drain_rtp_socket(st->rtp_sock);
				tone_cleared_for_rtp = false;
			}

			if (rtp_on && !tone_cleared_for_rtp) {
				int off = FXS_TONE_OFF;
				(void)ioctl(fxs_fd, FXS_IOC_SET_TONE, &off);
				tone_cleared_for_rtp = true;
			}

			/* Paced by 8 kHz hardware clock: exactly 160 samples = 20 ms */
			int16_t rx_pcm[PCM_FRAME_SAMPLES];
			ssize_t r = fxs_read_frame(fxs_fd, rx_pcm, st);
			if (r <= 0) {
				if (r < 0)
					LOGW("FXS PCM read error: %s", strerror(errno));
				break;
			}

			if (!rtp_on) {
				/* Pre-media dialing phase: detect DTMF in-process */
				if (dtmf_on) {
					char d = dtmf_feed(&dtmf, rx_pcm, PCM_FRAME_SAMPLES);
					if (d) {
						int off = FXS_TONE_OFF;
						(void)ioctl(fxs_fd, FXS_IOC_SET_TONE, &off);
						pthread_mutex_lock(&st->audio_lock);
						st->want_tone = FXS_TONE_OFF;
						dtmf_queue_push(st, d);
						pthread_mutex_unlock(&st->audio_lock);
					}
				}
				/* Discard any stray RTP packets while idle */
				drain_rtp_socket(st->rtp_sock);
				continue;
			}

			if (transmit)
				transmit_frame(st, &peer, &tx, rx_pcm, codec, samples, event_pt);

			/* Active RTP RX: bounded per-tick drain with strict peer IP/port & RFC 3550 validation */
			uint64_t bad_src_batch = 0;
			uint64_t rx_batch = 0;
			uint64_t drop_batch = 0;
			for (unsigned int pkts = 0; pkts < 64; pkts++) {
				uint8_t rbuf[512];
				struct sockaddr_in from;
				socklen_t flen = sizeof(from);
				ssize_t n = recvfrom(st->rtp_sock, rbuf, sizeof(rbuf), MSG_DONTWAIT,
						     (struct sockaddr *)&from, &flen);
				if (n <= 0)
					break;

				/* Strict peer IP check; port check with optional symmetric-NAT learning */
				if (from.sin_addr.s_addr != peer.sin_addr.s_addr ||
				    (!st->symmetric_rtp && from.sin_port != peer.sin_port)) {
					bad_src_batch++;
					continue;
				}

				if (!receive || n < RTP_HDR_LEN)
					continue;
				if ((rbuf[0] >> 6) != 2)
					continue;
				size_t cc = (size_t)(rbuf[0] & 0x0f);
				size_t hdr = RTP_HDR_LEN + cc * 4;
				if ((size_t)n < hdr)
					continue;
				if (rbuf[0] & 0x10) {
					if ((size_t)n < hdr + 4)
						continue;
					size_t ext_w = ((size_t)rbuf[hdr + 2] << 8) | rbuf[hdr + 3];
					hdr += 4 + ext_w * 4;
					if ((size_t)n < hdr)
						continue;
				}
				size_t end = (size_t)n;
				if (rbuf[0] & 0x20) {
					size_t pad = rbuf[end - 1];
					if (pad == 0 || end - hdr < pad)
						continue;
					end -= pad;
				}
				uint8_t pt = rbuf[1] & 0x7f;
				if (pt != 8 && pt != 0)
					continue; /* Ignore CN (13), RFC2833 (101), etc. */

				size_t plen = end - hdr;
				if (plen < CHUNK || plen % CHUNK)
					continue;

				/* Only learn symmetric RTP port after validating RFC 3550 G.711 packet */
				if (st->symmetric_rtp && from.sin_port != peer.sin_port && from.sin_port != 0) {
					peer.sin_port = from.sin_port;
					pthread_mutex_lock(&st->audio_lock);
					if (st->rtp_gen == rgen) {
						st->rtp_peer.sin_port = from.sin_port;
						st->peer_port = ntohs(from.sin_port);
					}
					pthread_mutex_unlock(&st->audio_lock);
				}

				enum g711_codec rx_c = (pt == 0) ? G711_PCMU : G711_PCMA;
				/* Keep all complete 10 ms chunks, including a trailing half-frame. */
				for (size_t off_b = 0; off_b + CHUNK <= plen; off_b += CHUNK) {
					if (jb_count == CHUNKS) {
						/* Bounded latency: drop oldest frame on overflow */
						jb_tail = (jb_tail + 1) % CHUNKS;
						jb_count--;
						drop_batch++;
					}
					g711_decode_buf(rx_c, rbuf + hdr + off_b,
							jbuf[jb_head].pcm, CHUNK);
					jb_head = (jb_head + 1) % CHUNKS;
					jb_count++;
				}
				rx_batch++;
			}
			if (bad_src_batch || rx_batch || drop_batch) {
				pthread_mutex_lock(&st->audio_lock);
				st->rtp_bad_src += bad_src_batch;
				st->rtp_rx += rx_batch;
				st->rtp_drops += drop_batch;
				pthread_mutex_unlock(&st->audio_lock);
			}

			/* Play exactly 20 ms to /dev/fxs0 (decoded RTP or comfort silence) */
			int16_t tx_pcm[PCM_FRAME_SAMPLES];
			if (jb_count >= 2) {
				for (size_t i = 0; i < 2; i++) {
					memcpy(tx_pcm + i * CHUNK, jbuf[jb_tail].pcm, sizeof(jbuf[0].pcm));
					jb_tail = (jb_tail + 1) % CHUNKS;
					jb_count--;
				}
			} else {
				memset(tx_pcm, 0, sizeof(tx_pcm));
			}
			ssize_t wn = write(fxs_fd, tx_pcm, sizeof(tx_pcm));
			if (wn < 0 && errno != EINTR && errno != EAGAIN) {
				LOGW("FXS PCM write error: %s", strerror(errno));
				break;
			}
		}

		/* Cleanly stop tones & put SLIC back to standby (unless incoming ring took over) */
		int off = FXS_TONE_OFF;
		int stby = FXS_ST_STANDBY;
		pthread_mutex_lock(&st->audio_lock);
		bool set_standby = (!st->ring_active && !st->audio_want);
		pthread_mutex_unlock(&st->audio_lock);
		(void)ioctl(fxs_fd, FXS_IOC_SET_TONE, &off);
		if (set_standby)
			(void)ioctl(fxs_fd, FXS_IOC_SET_STATE, &stby);
		close(fxs_fd);
		fxs_fd = -1;
		pthread_mutex_lock(&st->audio_lock);
		st->audio_open = false;
		pthread_cond_broadcast(&st->audio_cond);
		pthread_mutex_unlock(&st->audio_lock);
	}

	return NULL;
}

void json_escape(FILE *f, const char *s)
{
	fputc('"', f);
	if (s) {
		for (; *s; s++) {
			unsigned char c = (unsigned char)*s;
			if (c == '"' || c == '\\') {
				fputc('\\', f);
				fputc((char)c, f);
			} else if (c >= 0x20 && c < 0x7f) {
				fputc((char)c, f);
			}
		}
	}
	fputc('"', f);
}

bool is_valid_rtp_peer_ip(const struct fxs_media *st, const struct in_addr *addr)
{
	uint32_t ip = ntohl(addr->s_addr);
	uint8_t a = (uint8_t)(ip >> 24);
	uint8_t b = (uint8_t)((ip >> 16) & 0xffu);

	/* Reject 0.0.0.0/8, loopback 127.0.0.0/8, link-local 169.254.0.0/16,
	 * multicast 224.0.0.0/4, reserved/broadcast 240.0.0.0/4. */
	if (a == 0 || a == 127 || a >= 224)
		return false;
	if (a == 169 && b == 254)
		return false;

	struct in_addr local;
	if (inet_pton(AF_INET, st->local_ip, &local) == 1 &&
	    local.s_addr == addr->s_addr)
		return false;

	return true;
}

void media_set_rtp_peer(struct fxs_media *st, const char *ip, uint16_t port,
			enum g711_codec codec)
{
	media_configure_rtp(st, ip, port, codec, true, true, 20, 0);
}

void media_configure_rtp(struct fxs_media *st, const char *ip, uint16_t port,
			 enum g711_codec codec, bool transmit, bool receive,
			 int ptime_ms, int event_pt)
{
	struct sockaddr_in peer;
	memset(&peer, 0, sizeof(peer));
	peer.sin_family = AF_INET;
	peer.sin_port = htons(port);
	if (port == 0 || inet_pton(AF_INET, ip, &peer.sin_addr) != 1 ||
	    !is_valid_rtp_peer_ip(st, &peer.sin_addr)) {
		LOGW("Rejected invalid/disallowed RTP peer %s:%u in SDP",
		     ip ? ip : "(null)", (unsigned)port);
		return;
	}

	pthread_mutex_lock(&st->audio_lock);
	st->rtp_peer = peer;
	snprintf(st->peer_ip, sizeof(st->peer_ip), "%s", ip);
	st->peer_port = port;
	st->rtp_codec = codec;
	st->transmit = transmit;
	st->receive = receive;
	st->packet_samples = (ptime_ms >= 10 && ptime_ms <= 40 && !(ptime_ms % 10)) ?
			     ptime_ms * 8 : PCM_FRAME_SAMPLES;
	st->event_pt = event_pt >= 96 && event_pt <= 127 ? event_pt : 0;
	st->rtp_active = true;
	st->dtmf_enabled = false;
	st->rtp_gen++;
	pthread_cond_signal(&st->audio_cond);
	pthread_mutex_unlock(&st->audio_lock);

	LOGI("RTP media active: %s:%u <-> %s:%u (%s)",
	     st->local_ip, (unsigned)st->rtp_port,
	     ip, (unsigned)port, codec == G711_PCMU ? "PCMU" : "PCMA");
}

void media_stop_rtp(struct fxs_media *st)
{
	pthread_mutex_lock(&st->audio_lock);
	st->rtp_active = false;
	st->peer_ip[0] = '\0';
	st->peer_port = 0;
	memset(&st->rtp_peer, 0, sizeof(st->rtp_peer));
	pthread_mutex_unlock(&st->audio_lock);
}

int bind_udp(const char *ip, uint16_t port, const char *ifname)
{
	int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;

	int one = 1;
	(void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	if (ifname && ifname[0]) {
		if (setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE,
			       ifname, (socklen_t)(strlen(ifname) + 1)) != 0) {
			LOGW("SO_BINDTODEVICE(%s) failed: %s (continuing with IP bind %s:%u)",
			     ifname, strerror(errno), ip ? ip : "*", (unsigned)port);
		}
	}

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons(port);
	if (ip && ip[0] && strcmp(ip, "0.0.0.0") != 0) {
		if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1) {
			close(fd);
			return -1;
		}
	} else {
		addr.sin_addr.s_addr = htonl(INADDR_ANY);
	}

	if (bind(fd, (const struct sockaddr *)&addr, sizeof(addr)) != 0) {
		close(fd);
		return -1;
	}
	return fd;
}

int fxs_lock(const char *path)
{
	if (!strcmp(path, FXS_LOCK_PATH) && ensure_dir_mode(FXS_RUN_DIR, 0700))
		return -1;
	int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) != 0) {
		close(fd);
		return -1;
	}
	return fd;
}

bool fxs_audio_want(struct fxs_media *st, bool want, bool detect)
{
	pthread_mutex_lock(&st->audio_lock);
	st->audio_want = want;
	bool ready = st->rtp_active;
	st->dtmf_enabled = want && detect && !ready;
	pthread_cond_signal(&st->audio_cond);
	pthread_mutex_unlock(&st->audio_lock);
	return ready;
}

void fxs_detect_digits(struct fxs_media *st, bool detect)
{
	pthread_mutex_lock(&st->audio_lock);
	st->dtmf_enabled = detect;
	pthread_mutex_unlock(&st->audio_lock);
}

int fxs_media_start(struct fxs_media *st, const char *dev, const char *sys,
		    const char *ip, uint16_t port, const char *ifname,
		    bool symmetric, enum g711_codec codec, int profile)
{
	st->fxs_dev = dev;
	st->fxs_sys = sys;
	st->local_ip = ip;
	st->rtp_port = port;
	st->symmetric_rtp = symmetric;
	st->rtp_codec = codec;
	st->rtp_sock = bind_udp(ip, port, ifname);
	if (st->rtp_sock < 0) {
		LOGE("Failed to bind RTP UDP %s:%u: %s", ip, (unsigned)port, strerror(errno));
		return -1;
	}

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);
	signal(SIGPIPE, SIG_IGN);

	pthread_mutex_init(&st->audio_lock, NULL);
	{
		pthread_condattr_t cattr;
		pthread_condattr_init(&cattr);
		pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC);
		pthread_cond_init(&st->audio_cond, &cattr);
		pthread_condattr_destroy(&cattr);
	}

	/* Take explicit control of SLIC hardware */
	if (sysfs_write(st, "auto_mode", "0") < 0)
		LOGW("Could not set %s/auto_mode=0", sys);
	(void)sysfs_write(st, "ac_profile",
			  profile == FXS_AC_600R ? "600r" :
			  profile == FXS_AC_RAW ? "raw" : "cn");
	(void)sysfs_write(st, "highpass", "1");
	(void)sysfs_write(st, "ring", "0");
	(void)sysfs_write(st, "tone", "off");
	(void)sysfs_write(st, "state", "standby");

	int err = pthread_create(&st->audio_tid, NULL, audio_thread_main, st);
	if (err != 0) {
		LOGE("Failed to start audio thread: %s", strerror(err));
		fxs_media_stop(st);
		return -1;
	}
	st->audio_thread_started = true;
	return 0;
}

void fxs_media_stop(struct fxs_media *st)
{
	g_stop = 1;
	pthread_mutex_lock(&st->audio_lock);
	st->audio_want = false;
	st->rtp_active = false;
	pthread_cond_signal(&st->audio_cond);
	pthread_mutex_unlock(&st->audio_lock);

	if (st->audio_thread_started)
		pthread_join(st->audio_tid, NULL);

	(void)sysfs_write(st, "ring", "0");
	(void)sysfs_write(st, "tone", "off");
	(void)sysfs_write(st, "state", "standby");
	(void)sysfs_write(st, "auto_mode", "1");
	pthread_cond_destroy(&st->audio_cond);
	pthread_mutex_destroy(&st->audio_lock);

	if (st->rtp_sock >= 0)
		close(st->rtp_sock);
}
