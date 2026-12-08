// SPDX-License-Identifier: GPL-2.0-only
/*
 * fxs-h248d: Lightweight pure-C11 H.248.1 / MEGACO (RFC 3525) Media Gateway
 * daemon for Realtek RTL9617C native FXS ports (/dev/fxs0).
 *
 * Zero Python3 / heavy runtime dependencies; runs directly on /dev/fxs0
 * (8 kHz S16_LE PCM + ioctl) and /sys/class/fxs/fxs0 with strict MGC/RTP
 * source validation, transaction deduplication, backup MGC failover,
 * in-process Goertzel DTMF detection, and ITU-T G.711 PCMA/PCMU RTP bridging.
 */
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
#include "megaco.h"

#define FXS_DEFAULT_DEV         "/dev/fxs0"
#define FXS_DEFAULT_SYS         "/sys/class/fxs/fxs0"
#define FXS_RUN_DIR             "/var/run/rtl9617c-fxs"
#define FXS_LOCK_PATH           FXS_RUN_DIR "/fxs0.lock"
#define FXS_STATUS_PATH         FXS_RUN_DIR "/h248_status.json"

/* FXS driver UAPI (matches rtl9617c-fxs.c) */
#define FXS_IOC_MAGIC           'F'
#define FXS_IOC_GET_HOOK        _IOR(FXS_IOC_MAGIC, 1, int)
#define FXS_IOC_SET_STATE       _IOW(FXS_IOC_MAGIC, 2, int)
#define FXS_IOC_SET_RING        _IOW(FXS_IOC_MAGIC, 3, int)
#define FXS_IOC_SET_TONE        _IOW(FXS_IOC_MAGIC, 4, int)
#define FXS_IOC_SET_AC_PROFILE  _IOW(FXS_IOC_MAGIC, 6, int)

enum fxs_line_state {
	FXS_ST_DISCONNECT = 0,
	FXS_ST_STANDBY    = 1,
	FXS_ST_ACTIVE     = 2,
	FXS_ST_POLREV     = 3,
	FXS_ST_RING       = 4,
};

enum fxs_ac_profile {
	FXS_AC_600R = 0,
	FXS_AC_CN   = 1,
	FXS_AC_RAW  = 2,
};

enum fxs_tone_mode {
	FXS_TONE_OFF      = 0,
	FXS_TONE_DIAL     = 1,
	FXS_TONE_US_DIAL  = 2,
	FXS_TONE_JP_DIAL  = 3,
	FXS_TONE_BUSY     = 4,
	FXS_TONE_RINGBACK = 5,
	FXS_TONE_CED      = 6,
	FXS_TONE_1KHZ     = 7,
};

#define PCM_FRAME_SAMPLES       160     /* 20 ms @ 8 kHz */
#define PCM_FRAME_BYTES         320
#define RTP_HDR_LEN             12
#define JBUF_SLOTS              8       /* 160 ms bounded jitter cap */
#define TX_CACHE_SIZE           16
#define TX_CACHE_TTL_MS         30000
#define DTMF_QUEUE_CAP          64
#define MAX_DIAL_DIGITS         32
#define UDP_BUF_SIZE            4096

enum reg_state {
	REG_UNREGISTERED = 0,
	REG_ROOT_SENT,
	REG_REGISTERED,
};

enum call_state {
	CALL_IDLE = 0,
	CALL_DIALING,
	CALL_RINGING,
	CALL_ACTIVE,
};

struct h248_opts {
	char            local_ip[MEGACO_IP_MAX];
	char            bind_ifname[32];
	uint16_t        local_port;
	char            mgc_ip[MEGACO_IP_MAX];
	uint16_t        mgc_port;
	char            backup_mgc_ip[MEGACO_IP_MAX];
	uint16_t        backup_mgc_port;
	char            mid[MEGACO_MID_MAX];
	char            mid_format[16]; /* angle | bracket | raw */
	char            term_id[MEGACO_TERM_MAX];
	char            rtp_prefix[24];
	uint16_t        rtp_port;
	enum g711_codec codec;
	int             ac_profile;
	int             dial_tone;
	int             proto_ver;
	int             digit_timeout_sec;
	int             max_digits;
	int             keepalive_sec;
	bool            use_timestamp;
	bool            symmetric_rtp;
	bool            allow_handoff;
	bool            verbose;
	char            fxs_dev[128];
	char            fxs_sys[128];
	char            status_path[128];
	char            lock_path[128];
};

struct tx_cache_entry {
	bool       valid;
	uint32_t   src_ip;
	uint16_t   src_port;
	uint32_t   tid;
	int64_t    ts_ms;
	size_t     len;
	char       reply[1024];
};

struct jbuf_frame {
	int16_t pcm[PCM_FRAME_SAMPLES];
};

struct h248_state {
	struct h248_opts opt;

	int              mgc_sock;
	int              rtp_sock;
	int              lock_fd;
	int64_t          start_ms;

	/* Active MGC endpoint (primary, backup, or handoff) */
	char             active_mgc_ip[MEGACO_IP_MAX];
	uint16_t         active_mgc_port;
	bool             using_backup;
	int              missed_reg;

	/* Registration & transaction tracking */
	enum reg_state   reg;
	int              active_ver;
	uint32_t         next_tid;
	uint32_t         root_tid;
	uint32_t         term_tid;
	uint32_t         ka_tid;
	uint32_t         last_rx_tid;
	int64_t          last_reg_tx_ms;
	int64_t          last_ka_ok_ms;
	int64_t          ka_tx_ms;
	bool             ka_pending;
	int              missed_ka;
	int64_t          last_mgc_rx_ms;
	int64_t          last_bad_src_log_ms;
	uint32_t         reg_count;
	int              last_error;
	bool             status_dirty;

	/* Armed event RequestIDs from SBC Modify */
	uint32_t         req_id_hook;
	uint32_t         req_id_digits;
	bool             flash_armed;

	/* Call & context state */
	enum call_state  call;
	uint32_t         next_ctx_id;
	uint32_t         ctx_id;
	char             rtp_term[MEGACO_TERM_MAX];
	char             caller_id[MEGACO_CID_MAX];
	char             dial_buf[MAX_DIAL_DIGITS + 1];
	size_t           dial_len;
	int64_t          last_digit_ms;
	char             last_dialed[MAX_DIAL_DIGITS + 1];
	uint32_t         calls_total;

	/* Hook debounce & flash state */
	bool             hook_off;
	bool             raw_hook_last;
	int              hook_stable_cnt;
	bool             pending_flash_check;
	int64_t          onhook_edge_ms;

	/* Signaling counters */
	uint64_t         mgc_tx;
	uint64_t         mgc_rx;
	uint64_t         mgc_bad_src;

	/* Transaction dedup cache */
	struct tx_cache_entry tx_cache[TX_CACHE_SIZE];
	size_t           tx_cache_next;

	/* Shared audio/media state (guarded by audio_lock) */
	pthread_mutex_t  audio_lock;
	pthread_cond_t   audio_cond;
	pthread_t        audio_tid;
	bool             audio_thread_started;
	bool             audio_want;
	bool             audio_open;
	bool             ring_active;
	bool             rtp_active;
	uint32_t         rtp_gen;
	struct sockaddr_in rtp_peer;
	char             peer_ip[MEGACO_IP_MAX];
	uint16_t         peer_port;
	enum g711_codec  rtp_codec;
	bool             dtmf_enabled;
	int              want_tone; /* FXS_TONE_* requested while /dev/fxs0 open */
	bool             tone_dirty;

	/* DTMF digit queue from audio thread -> main thread */
	char             dtmf_q[DTMF_QUEUE_CAP];
	size_t           dtmf_head;
	size_t           dtmf_tail;

	/* RTP stats */
	uint64_t         rtp_tx;
	uint64_t         rtp_rx;
	uint64_t         rtp_drops;
	uint64_t         rtp_bad_src;
};

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig)
{
	(void)sig;
	g_stop = 1;
}

static int64_t now_mono_ms(void)
{
	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		return 0;
	return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

static void log_msg(const char *lvl, const char *fmt, ...)
{
	va_list ap;
	fprintf(stderr, "fxs-h248d [%s] ", lvl);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	fflush(stderr);
}

#define LOGI(...) log_msg("INFO", __VA_ARGS__)
#define LOGW(...) log_msg("WARN", __VA_ARGS__)
#define LOGE(...) log_msg("ERR",  __VA_ARGS__)
#define LOGD(st, ...) do { if ((st)->opt.verbose) log_msg("DBG", __VA_ARGS__); } while (0)

static bool safe_id_str(const char *s, size_t max_len)
{
	if (!s || !s[0])
		return false;
	size_t n = strlen(s);
	if (n == 0 || n >= max_len)
		return false;
	for (size_t i = 0; i < n; i++) {
		unsigned char c = (unsigned char)s[i];
		if (!(isalnum(c) || c == '/' || c == '_' || c == '-' || c == '.' ||
		      c == ':' || c == '[' || c == ']' || c == '<' || c == '>'))
			return false;
	}
	return true;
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

static int sysfs_write(const struct h248_state *st, const char *attr, const char *val)
{
	char path[256];
	int r = snprintf(path, sizeof(path), "%s/%s", st->opt.fxs_sys, attr);
	if (r <= 0 || (size_t)r >= sizeof(path))
		return -1;
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	ssize_t n = write(fd, val, strlen(val));
	close(fd);
	return (n >= 0) ? 0 : -1;
}

static int sysfs_read_hook(const struct h248_state *st)
{
	char path[256];
	char buf[16];
	int r = snprintf(path, sizeof(path), "%s/hook", st->opt.fxs_sys);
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

static void fxs_set_tone(struct h248_state *st, int tone)
{
	pthread_mutex_lock(&st->audio_lock);
	st->want_tone = tone;
	st->tone_dirty = true;
	bool open_now = st->audio_want;
	pthread_mutex_unlock(&st->audio_lock);

	if (!open_now)
		(void)sysfs_write(st, "tone", tone_to_sysfs(tone));
}

static void fxs_set_ring(struct h248_state *st, bool on)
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

	(void)sysfs_write(st, "ring", on ? "1" : "0");
}

static void dtmf_queue_push(struct h248_state *st, char digit)
{
	size_t next = (st->dtmf_head + 1) % DTMF_QUEUE_CAP;
	if (next != st->dtmf_tail) {
		st->dtmf_q[st->dtmf_head] = digit;
		st->dtmf_head = next;
	}
}

static char dtmf_queue_pop(struct h248_state *st)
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

static void dtmf_queue_clear(struct h248_state *st)
{
	pthread_mutex_lock(&st->audio_lock);
	st->dtmf_head = st->dtmf_tail = 0;
	pthread_mutex_unlock(&st->audio_lock);
}

/* Read exact N bytes from /dev/fxs0 with poll timeout so stop/on-hook exits promptly */
static ssize_t fxs_read_frame(int fd, int16_t *pcm, struct h248_state *st)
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
	struct h248_state *st = (struct h248_state *)arg;
	struct jbuf_frame jbuf[JBUF_SLOTS];
	size_t jb_head = 0, jb_tail = 0, jb_count = 0;
	struct dtmf_detector dtmf;
	uint16_t rtp_seq = (uint16_t)(getpid() ^ (unsigned)time(NULL));
	uint32_t rtp_ts = 0;
	uint32_t rtp_ssrc = ((uint32_t)getpid() << 16) ^ (uint32_t)time(NULL) ^ 0x5A3C9617u;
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

		fxs_fd = open(st->opt.fxs_dev, O_RDWR | O_CLOEXEC);
		if (fxs_fd < 0) {
			LOGE("Cannot open %s: %s", st->opt.fxs_dev, strerror(errno));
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

			/* Active RTP TX: encode 160 samples -> 172-byte RFC 3550 RTP v2 packet */
			uint8_t pkt[RTP_HDR_LEN + PCM_FRAME_SAMPLES];
			pkt[0] = 0x80; /* V=2, P=0, X=0, CC=0 */
			pkt[1] = (uint8_t)(codec == G711_PCMU ? 0 : 8);
			pkt[2] = (uint8_t)(rtp_seq >> 8);
			pkt[3] = (uint8_t)(rtp_seq & 0xff);
			pkt[4] = (uint8_t)(rtp_ts >> 24);
			pkt[5] = (uint8_t)((rtp_ts >> 16) & 0xff);
			pkt[6] = (uint8_t)((rtp_ts >> 8) & 0xff);
			pkt[7] = (uint8_t)(rtp_ts & 0xff);
			pkt[8] = (uint8_t)(rtp_ssrc >> 24);
			pkt[9] = (uint8_t)((rtp_ssrc >> 16) & 0xff);
			pkt[10] = (uint8_t)((rtp_ssrc >> 8) & 0xff);
			pkt[11] = (uint8_t)(rtp_ssrc & 0xff);

			g711_encode_buf(codec, rx_pcm, pkt + RTP_HDR_LEN, PCM_FRAME_SAMPLES);
			if (peer.sin_addr.s_addr != 0 && peer.sin_port != 0) {
				if (sendto(st->rtp_sock, pkt, sizeof(pkt), 0,
					   (const struct sockaddr *)&peer, sizeof(peer)) > 0) {
					pthread_mutex_lock(&st->audio_lock);
					st->rtp_tx++;
					pthread_mutex_unlock(&st->audio_lock);
				}
			}
			rtp_seq++;
			rtp_ts += PCM_FRAME_SAMPLES;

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
				    (!st->opt.symmetric_rtp && from.sin_port != peer.sin_port)) {
					bad_src_batch++;
					continue;
				}

				if (n < RTP_HDR_LEN)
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
				if (plen < PCM_FRAME_SAMPLES)
					continue;

				/* Only learn symmetric RTP port after validating RFC 3550 G.711 packet */
				if (st->opt.symmetric_rtp && from.sin_port != peer.sin_port && from.sin_port != 0) {
					peer.sin_port = from.sin_port;
					pthread_mutex_lock(&st->audio_lock);
					if (st->rtp_gen == rgen) {
						st->rtp_peer.sin_port = from.sin_port;
						st->peer_port = ntohs(from.sin_port);
					}
					pthread_mutex_unlock(&st->audio_lock);
				}

				enum g711_codec rx_c = (pt == 0) ? G711_PCMU : G711_PCMA;
				/* Support 20ms (160B) or 40ms (320B) peer packets */
				for (size_t off_b = 0; off_b + PCM_FRAME_SAMPLES <= plen; off_b += PCM_FRAME_SAMPLES) {
					if (jb_count == JBUF_SLOTS) {
						/* Bounded latency: drop oldest frame on overflow */
						jb_tail = (jb_tail + 1) % JBUF_SLOTS;
						jb_count--;
						drop_batch++;
					}
					g711_decode_buf(rx_c, rbuf + hdr + off_b,
							jbuf[jb_head].pcm, PCM_FRAME_SAMPLES);
					jb_head = (jb_head + 1) % JBUF_SLOTS;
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
			if (jb_count > 0) {
				memcpy(tx_pcm, jbuf[jb_tail].pcm, sizeof(tx_pcm));
				jb_tail = (jb_tail + 1) % JBUF_SLOTS;
				jb_count--;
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

static void json_escape(FILE *f, const char *s)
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

static void write_status_json(struct h248_state *st)
{
	char tmp_path[160];
	snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", st->opt.status_path);

	int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0640);
	if (fd < 0)
		return;
	FILE *f = fdopen(fd, "w");
	if (!f) {
		close(fd);
		return;
	}

	const char *reg_s = (st->reg == REG_REGISTERED) ? "registered" :
			    (st->reg == REG_ROOT_SENT) ? "registering" : "unregistered";
	const char *call_s = (st->call == CALL_ACTIVE) ? "active" :
			     (st->call == CALL_RINGING) ? "ringing" :
			     (st->call == CALL_DIALING) ? "dialing" : "idle";

	pthread_mutex_lock(&st->audio_lock);
	uint64_t rtx = st->rtp_tx;
	uint64_t rrx = st->rtp_rx;
	uint64_t rdr = st->rtp_drops;
	uint64_t rbs = st->rtp_bad_src;
	char peer_ip[MEGACO_IP_MAX];
	memcpy(peer_ip, st->peer_ip, sizeof(peer_ip));
	uint16_t peer_port = st->peer_port;
	enum g711_codec codec = st->rtp_codec;
	pthread_mutex_unlock(&st->audio_lock);

	int64_t now = now_mono_ms();
	long uptime = (long)((now - st->start_ms) / 1000LL);
	long rx_ago = (st->last_mgc_rx_ms > 0) ? (long)((now - st->last_mgc_rx_ms) / 1000LL) : -1;

	fprintf(f, "{\n");
	fprintf(f, "  \"pid\": %d,\n", (int)getpid());
	fprintf(f, "  \"uptime_sec\": %ld,\n", uptime);
	fprintf(f, "  \"registered\": %s,\n", st->reg == REG_REGISTERED ? "true" : "false");
	fprintf(f, "  \"reg_state\": \"%s\",\n", reg_s);
	fprintf(f, "  \"protocol_ver\": %d,\n", st->active_ver);
	fprintf(f, "  \"active_mgc_ip\": "); json_escape(f, st->active_mgc_ip); fprintf(f, ",\n");
	fprintf(f, "  \"active_mgc_port\": %u,\n", (unsigned)st->active_mgc_port);
	fprintf(f, "  \"using_backup\": %s,\n", st->using_backup ? "true" : "false");
	fprintf(f, "  \"local_ip\": "); json_escape(f, st->opt.local_ip); fprintf(f, ",\n");
	fprintf(f, "  \"local_port\": %u,\n", (unsigned)st->opt.local_port);
	fprintf(f, "  \"mid\": "); json_escape(f, st->opt.mid); fprintf(f, ",\n");
	fprintf(f, "  \"term_id\": "); json_escape(f, st->opt.term_id); fprintf(f, ",\n");
	fprintf(f, "  \"call_state\": \"%s\",\n", call_s);
	fprintf(f, "  \"hook_off\": %s,\n", st->hook_off ? "true" : "false");
	fprintf(f, "  \"ctx_id\": %u,\n", st->ctx_id);
	fprintf(f, "  \"rtp_term\": "); json_escape(f, st->rtp_term); fprintf(f, ",\n");
	fprintf(f, "  \"peer_ip\": "); json_escape(f, peer_ip); fprintf(f, ",\n");
	fprintf(f, "  \"peer_port\": %u,\n", (unsigned)peer_port);
	fprintf(f, "  \"codec\": \"%s\",\n", codec == G711_PCMU ? "PCMU" : "PCMA");
	fprintf(f, "  \"caller_id\": "); json_escape(f, st->caller_id); fprintf(f, ",\n");
	fprintf(f, "  \"last_dialed\": "); json_escape(f, st->last_dialed); fprintf(f, ",\n");
	fprintf(f, "  \"last_error\": %d,\n", st->last_error);
	fprintf(f, "  \"reg_count\": %u,\n", st->reg_count);
	fprintf(f, "  \"calls_total\": %u,\n", st->calls_total);
	fprintf(f, "  \"mgc_tx\": %llu,\n", (unsigned long long)st->mgc_tx);
	fprintf(f, "  \"mgc_rx\": %llu,\n", (unsigned long long)st->mgc_rx);
	fprintf(f, "  \"mgc_bad_src\": %llu,\n", (unsigned long long)st->mgc_bad_src);
	fprintf(f, "  \"rtp_tx\": %llu,\n", (unsigned long long)rtx);
	fprintf(f, "  \"rtp_rx\": %llu,\n", (unsigned long long)rrx);
	fprintf(f, "  \"rtp_drops\": %llu,\n", (unsigned long long)rdr);
	fprintf(f, "  \"rtp_bad_src\": %llu,\n", (unsigned long long)rbs);
	fprintf(f, "  \"last_mgc_rx_ago\": %ld\n", rx_ago);
	fprintf(f, "}\n");
	fclose(f);
	(void)chmod(tmp_path, 0640);
	(void)rename(tmp_path, st->opt.status_path);
}

static int send_mgc(struct h248_state *st, const char *msg, size_t len,
		    const struct sockaddr_in *dest_override)
{
	struct sockaddr_in dst;
	if (dest_override) {
		dst = *dest_override;
	} else {
		memset(&dst, 0, sizeof(dst));
		dst.sin_family = AF_INET;
		dst.sin_port = htons(st->active_mgc_port);
		if (inet_pton(AF_INET, st->active_mgc_ip, &dst.sin_addr) != 1)
			return -1;
	}
	ssize_t n = sendto(st->mgc_sock, msg, len, 0,
			   (const struct sockaddr *)&dst, sizeof(dst));
	if (n > 0) {
		char dip[INET_ADDRSTRLEN];
		inet_ntop(AF_INET, &dst.sin_addr, dip, sizeof(dip));
		st->mgc_tx++;
		LOGD(st, "TX -> %s:%u (%zu B): %.180s",
		     dip, (unsigned)ntohs(dst.sin_port), len, msg);
		return 0;
	}
	char dip[INET_ADDRSTRLEN];
	inet_ntop(AF_INET, &dst.sin_addr, dip, sizeof(dip));
	LOGW("UDP send to %s:%u failed: %s",
	     dip, (unsigned)ntohs(dst.sin_port), strerror(errno));
	return -1;
}

static bool is_active_mgc(const struct h248_state *st, const struct sockaddr_in *from)
{
	char ip[INET_ADDRSTRLEN];
	if (!inet_ntop(AF_INET, &from->sin_addr, ip, sizeof(ip)))
		return false;
	return ntohs(from->sin_port) == st->active_mgc_port &&
	       strcmp(ip, st->active_mgc_ip) == 0;
}

static bool is_allowed_mgc(const struct h248_state *st, const struct sockaddr_in *from)
{
	char ip[INET_ADDRSTRLEN];
	if (!inet_ntop(AF_INET, &from->sin_addr, ip, sizeof(ip)))
		return false;
	uint16_t port = ntohs(from->sin_port);

	if (port == st->active_mgc_port && strcmp(ip, st->active_mgc_ip) == 0)
		return true;
	if (port == st->opt.mgc_port && strcmp(ip, st->opt.mgc_ip) == 0)
		return true;
	if (st->opt.backup_mgc_ip[0] &&
	    port == st->opt.backup_mgc_port && strcmp(ip, st->opt.backup_mgc_ip) == 0)
		return true;
	return false;
}

static void tx_cache_put(struct h248_state *st, const struct sockaddr_in *from,
			 uint32_t tid, const char *reply, size_t len)
{
	if (len >= sizeof(st->tx_cache[0].reply))
		return;
	struct tx_cache_entry *e = &st->tx_cache[st->tx_cache_next];
	st->tx_cache_next = (st->tx_cache_next + 1) % TX_CACHE_SIZE;
	e->valid = true;
	e->src_ip = from->sin_addr.s_addr;
	e->src_port = from->sin_port;
	e->tid = tid;
	e->ts_ms = now_mono_ms();
	e->len = len;
	memcpy(e->reply, reply, len);
}

static const struct tx_cache_entry *tx_cache_find(const struct h248_state *st,
						  const struct sockaddr_in *from,
						  uint32_t tid)
{
	int64_t now = now_mono_ms();
	for (size_t i = 0; i < TX_CACHE_SIZE; i++) {
		const struct tx_cache_entry *e = &st->tx_cache[i];
		if (e->valid && e->tid == tid &&
		    e->src_ip == from->sin_addr.s_addr &&
		    e->src_port == from->sin_port &&
		    (now - e->ts_ms) <= TX_CACHE_TTL_MS) {
			return e;
		}
	}
	return NULL;
}

static bool is_valid_rtp_peer_ip(const struct h248_state *st, const struct in_addr *addr)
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
	if (inet_pton(AF_INET, st->opt.local_ip, &local) == 1 &&
	    local.s_addr == addr->s_addr)
		return false;

	return true;
}

static void media_set_rtp_peer(struct h248_state *st, const char *ip, uint16_t port,
			       enum g711_codec codec)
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
	st->rtp_active = true;
	st->dtmf_enabled = false;
	st->rtp_gen++;
	pthread_cond_signal(&st->audio_cond);
	pthread_mutex_unlock(&st->audio_lock);

	LOGI("RTP media active: %s:%u <-> %s:%u (%s)",
	     st->opt.local_ip, (unsigned)st->opt.rtp_port,
	     ip, (unsigned)port, codec == G711_PCMU ? "PCMU" : "PCMA");
}

static void media_stop_rtp(struct h248_state *st)
{
	pthread_mutex_lock(&st->audio_lock);
	st->rtp_active = false;
	st->peer_ip[0] = '\0';
	st->peer_port = 0;
	memset(&st->rtp_peer, 0, sizeof(st->rtp_peer));
	pthread_mutex_unlock(&st->audio_lock);
}

static void clear_call_state(struct h248_state *st)
{
	media_stop_rtp(st);
	fxs_set_ring(st, false);
	fxs_set_tone(st, FXS_TONE_OFF);
	st->ctx_id = 0;
	st->rtp_term[0] = '\0';
	st->caller_id[0] = '\0';
	st->dial_len = 0;
	st->dial_buf[0] = '\0';
	st->call = CALL_IDLE;
	dtmf_queue_clear(st);
}

static void send_register_root(struct h248_state *st)
{
	char buf[512];
	uint32_t tid = st->next_tid++;
	/* RFC 3525 Sec 11.3: advertise v1 in initial header with V=<proto_ver> in SV */
	int n = megaco_fmt_sc_root(buf, sizeof(buf), 1, st->opt.proto_ver,
				   st->opt.mid, tid, st->opt.use_timestamp);
	if (n > 0) {
		st->root_tid = tid;
		if (st->reg == REG_UNREGISTERED)
			st->reg = REG_ROOT_SENT;
		st->last_reg_tx_ms = now_mono_ms();
		(void)send_mgc(st, buf, (size_t)n, NULL);
		LOGI("Sent SC=ROOT (tid=%u) to %s:%u",
		     tid, st->active_mgc_ip, (unsigned)st->active_mgc_port);
	}
}

static void send_register_term(struct h248_state *st, uint32_t ack_tid)
{
	char buf[512];
	uint32_t tid = st->next_tid++;
	int n = megaco_fmt_sc_term(buf, sizeof(buf), st->active_ver,
				   st->opt.mid, tid, st->opt.term_id, ack_tid);
	if (n > 0) {
		st->term_tid = tid;
		(void)send_mgc(st, buf, (size_t)n, NULL);
		LOGI("Sent SC=%s (tid=%u) to %s:%u",
		     st->opt.term_id, tid, st->active_mgc_ip, (unsigned)st->active_mgc_port);
	}
}

static void send_keepalive(struct h248_state *st, int64_t now)
{
	char buf[256];
	uint32_t tid = st->next_tid++;
	int n = megaco_fmt_keepalive(buf, sizeof(buf), st->active_ver, st->opt.mid, tid);
	if (n > 0) {
		st->ka_tid = tid;
		st->ka_pending = true;
		st->ka_tx_ms = now;
		(void)send_mgc(st, buf, (size_t)n, NULL);
		LOGD(st, "Sent keepalive AV=ROOT (tid=%u) to %s:%u",
		     tid, st->active_mgc_ip, (unsigned)st->active_mgc_port);
	}
}

static void send_notify_hook(struct h248_state *st, const char *evt_name)
{
	if (st->reg != REG_REGISTERED)
		return;
	char buf[512];
	uint32_t tid = st->next_tid++;
	uint32_t rid = st->req_id_hook ? st->req_id_hook : 1;
	int n = megaco_fmt_notify_hook(buf, sizeof(buf), st->active_ver, st->opt.mid,
				       tid, st->ctx_id, st->opt.term_id, rid,
				       evt_name, st->opt.use_timestamp);
	if (n > 0) {
		(void)send_mgc(st, buf, (size_t)n, NULL);
		LOGI("Sent Notify %s (ctx=%u, req=%u, tid=%u)",
		     evt_name, st->ctx_id, rid, tid);
	}
}

static void send_notify_digits(struct h248_state *st)
{
	if (st->dial_len == 0)
		return;
	st->dial_buf[st->dial_len] = '\0';
	snprintf(st->last_dialed, sizeof(st->last_dialed), "%s", st->dial_buf);

	if (st->reg == REG_REGISTERED) {
		char buf[512];
		uint32_t tid = st->next_tid++;
		uint32_t rid = st->req_id_digits ? st->req_id_digits :
			       (st->req_id_hook ? st->req_id_hook : 1);
		int n = megaco_fmt_notify_digits(buf, sizeof(buf), st->active_ver, st->opt.mid,
						 tid, st->ctx_id, st->opt.term_id, rid,
						 st->dial_buf, st->opt.use_timestamp);
		if (n > 0) {
			(void)send_mgc(st, buf, (size_t)n, NULL);
			LOGI("Sent Notify dd/ce digits=\"%s\" (req=%u, tid=%u)",
			     st->dial_buf, rid, tid);
		}
	}

	st->dial_len = 0;
	st->dial_buf[0] = '\0';
	pthread_mutex_lock(&st->audio_lock);
	st->dtmf_enabled = false;
	pthread_mutex_unlock(&st->audio_lock);
}

static void apply_armed_events(struct h248_state *st, const struct megaco_cmd *c)
{
	if (!c->has_events)
		return;
	if (c->events_req_id > 0) {
		if (c->events_mask & (MEGACO_EVT_AL_OF | MEGACO_EVT_AL_ON | MEGACO_EVT_AL_FL))
			st->req_id_hook = c->events_req_id;
		if (c->events_mask & MEGACO_EVT_DD_CE)
			st->req_id_digits = c->events_req_id;
		if (c->events_mask == 0) {
			/* Fallback if SBC sent custom event syntax */
			st->req_id_hook = c->events_req_id;
		}
	}
	st->flash_armed = ((c->events_mask & MEGACO_EVT_AL_FL) != 0);
	if (c->events_mask & MEGACO_EVT_DD_CE) {
		pthread_mutex_lock(&st->audio_lock);
		st->dtmf_enabled = true;
		pthread_mutex_unlock(&st->audio_lock);
	}
}

static void apply_signals(struct h248_state *st, const struct megaco_cmd *c)
{
	if (!c->has_signals)
		return;
	if (c->signals_empty || c->signals_mask == 0) {
		fxs_set_ring(st, false);
		fxs_set_tone(st, FXS_TONE_OFF);
		return;
	}
	if (c->signals_mask & MEGACO_SIG_RING) {
		if (c->caller_id[0])
			snprintf(st->caller_id, sizeof(st->caller_id), "%s", c->caller_id);
		if (!st->hook_off) {
			st->call = CALL_RINGING;
			fxs_set_tone(st, FXS_TONE_OFF);
			fxs_set_ring(st, true);
			LOGI("Incoming call ringing (caller_id=%s)",
			     st->caller_id[0] ? st->caller_id : "unknown");
		}
	} else if (c->signals_mask & MEGACO_SIG_DIAL) {
		fxs_set_ring(st, false);
		if (st->hook_off && !st->dial_len)
			fxs_set_tone(st, st->opt.dial_tone);
	} else if (c->signals_mask & MEGACO_SIG_RINGBACK) {
		fxs_set_ring(st, false);
		if (st->hook_off)
			fxs_set_tone(st, FXS_TONE_RINGBACK);
	} else if (c->signals_mask & MEGACO_SIG_BUSY) {
		fxs_set_ring(st, false);
		if (st->hook_off)
			fxs_set_tone(st, FXS_TONE_BUSY);
	}
}

static bool validate_handoff_ip(const struct h248_state *st, const char *ip)
{
	struct in_addr addr;
	if (!ip || !ip[0] || inet_pton(AF_INET, ip, &addr) != 1)
		return false;
	return is_valid_rtp_peer_ip(st, &addr);
}

static void handle_request(struct h248_state *st, const struct megaco_msg *msg,
			   const struct sockaddr_in *from)
{
	/* Retransmission dedup check */
	const struct tx_cache_entry *cached = tx_cache_find(st, from, msg->tx_id);
	if (cached) {
		LOGD(st, "Re-sending cached reply for duplicate tid=%u", msg->tx_id);
		(void)send_mgc(st, cached->reply, cached->len, from);
		return;
	}

	st->last_rx_tid = msg->tx_id;
	if (msg->version >= 1 && msg->version <= 3)
		st->active_ver = msg->version;

	char reply[1024];
	int rlen = -1;
	struct megaco_reply_entry entries[MEGACO_MAX_CMDS * 2];
	size_t nentries = 0;
	bool add_cid_assigned = false;
	uint32_t add_cid = 0;
	bool trigger_rereg = false;

	/*
	 * Execute every command in transaction order so mixed-command and
	 * multi-context transactions (e.g. C=1{S=*}, C=-{MF=USER{E=2{al/of}}}
	 * or C=${A=USER,A=$}, C=-{MF=...}) apply all actions and reply under
	 * their exact RFC 3525 Context IDs.
	 */
	for (size_t i = 0; i < msg->num_cmds; i++) {
		const struct megaco_cmd *c = &msg->cmds[i];

		if (c->type == MEGACO_CMD_ADD) {
			uint32_t cid;
			if (c->ctx_kind == MEGACO_CTX_SPECIFIC && c->ctx_id > 0) {
				cid = c->ctx_id;
			} else if (add_cid_assigned) {
				cid = add_cid;
			} else if (c->ctx_kind == MEGACO_CTX_CHOOSE || st->ctx_id == 0) {
				cid = st->next_ctx_id++;
				if (st->next_ctx_id > 999999)
					st->next_ctx_id = 1;
			} else {
				cid = st->ctx_id;
			}
			if (!add_cid_assigned) {
				add_cid_assigned = true;
				add_cid = cid;
				st->ctx_id = cid;
				st->calls_total++;
			}

			bool is_eph = (strcmp(c->term, "$") == 0 ||
				       strncasecmp(c->term, st->opt.rtp_prefix,
						   strlen(st->opt.rtp_prefix)) == 0);
			enum g711_codec chosen = st->opt.codec;
			if (is_eph) {
				if (strcmp(c->term, "$") == 0)
					snprintf(st->rtp_term, sizeof(st->rtp_term),
						 "%s0", st->opt.rtp_prefix);
				else
					snprintf(st->rtp_term, sizeof(st->rtp_term),
						 "%s", c->term);

				if (c->has_remote_sdp) {
					if (st->opt.codec == G711_PCMA && c->remote_sdp.has_pcma)
						chosen = G711_PCMA;
					else if (st->opt.codec == G711_PCMU && c->remote_sdp.has_pcmu)
						chosen = G711_PCMU;
					else
						chosen = c->remote_sdp.preferred;
				}
			}

			apply_armed_events(st, c);
			apply_signals(st, c);

			if (nentries < (sizeof(entries) / sizeof(entries[0]))) {
				struct megaco_reply_entry *e = &entries[nentries++];
				memset(e, 0, sizeof(*e));
				e->ctx_kind = MEGACO_CTX_SPECIFIC;
				e->ctx_id = cid;
				e->type = MEGACO_CMD_ADD;
				snprintf(e->term, sizeof(e->term), "%s",
					 is_eph ? st->rtp_term : c->term);
				if (is_eph) {
					e->has_local_sdp = true;
					snprintf(e->sdp_ip, sizeof(e->sdp_ip), "%s", st->opt.local_ip);
					e->sdp_port = st->opt.rtp_port;
					e->sdp_codec = chosen;
				}
			}

			if (is_eph && c->has_remote_sdp && c->remote_sdp.port > 0) {
				if (st->hook_off)
					st->call = CALL_ACTIVE;
				media_set_rtp_peer(st, c->remote_sdp.ip,
						   c->remote_sdp.port, chosen);
			}
			LOGI("Context Add C=%u term=%s (tid=%u)",
			     cid, is_eph ? st->rtp_term : c->term, msg->tx_id);
		} else if (c->type == MEGACO_CMD_SUBTRACT) {
			uint32_t cid = (c->ctx_kind == MEGACO_CTX_SPECIFIC && c->ctx_id > 0)
					? c->ctx_id : (st->ctx_id ? st->ctx_id : 1);
			if (strcmp(c->term, "*") == 0) {
				if (nentries < (sizeof(entries) / sizeof(entries[0]))) {
					struct megaco_reply_entry *e = &entries[nentries++];
					memset(e, 0, sizeof(*e));
					e->ctx_kind = MEGACO_CTX_SPECIFIC;
					e->ctx_id = cid;
					e->type = MEGACO_CMD_SUBTRACT;
					snprintf(e->term, sizeof(e->term), "%s", st->opt.term_id);
				}
				if (st->rtp_term[0] && nentries < (sizeof(entries) / sizeof(entries[0]))) {
					struct megaco_reply_entry *e = &entries[nentries++];
					memset(e, 0, sizeof(*e));
					e->ctx_kind = MEGACO_CTX_SPECIFIC;
					e->ctx_id = cid;
					e->type = MEGACO_CMD_SUBTRACT;
					snprintf(e->term, sizeof(e->term), "%s", st->rtp_term);
				}
			} else if (nentries < (sizeof(entries) / sizeof(entries[0]))) {
				struct megaco_reply_entry *e = &entries[nentries++];
				memset(e, 0, sizeof(*e));
				e->ctx_kind = MEGACO_CTX_SPECIFIC;
				e->ctx_id = cid;
				e->type = MEGACO_CMD_SUBTRACT;
				snprintf(e->term, sizeof(e->term), "%s", c->term);
			}
			LOGI("Context Subtract C=%u term=%s (tid=%u)", cid, c->term, msg->tx_id);
			clear_call_state(st);
		} else {
			apply_armed_events(st, c);
			apply_signals(st, c);

			if (c->type == MEGACO_CMD_MODIFY && c->has_remote_sdp && c->remote_sdp.port > 0) {
				enum g711_codec chosen = st->opt.codec;
				if (st->opt.codec == G711_PCMA && c->remote_sdp.has_pcma)
					chosen = G711_PCMA;
				else if (st->opt.codec == G711_PCMU && c->remote_sdp.has_pcmu)
					chosen = G711_PCMU;
				else
					chosen = c->remote_sdp.preferred;

				if (st->hook_off)
					st->call = CALL_ACTIVE;
				media_set_rtp_peer(st, c->remote_sdp.ip, c->remote_sdp.port, chosen);
			} else if (c->type == MEGACO_CMD_SERVICE_CHANGE && c->has_sc) {
				if (st->opt.allow_handoff &&
				    c->sc_handoff_ip[0] &&
				    (strcasecmp(c->sc_method, "HO") == 0 ||
				     strcasecmp(c->sc_method, "HandOff") == 0)) {
					if (validate_handoff_ip(st, c->sc_handoff_ip)) {
						snprintf(st->active_mgc_ip, sizeof(st->active_mgc_ip),
							 "%s", c->sc_handoff_ip);
						if (c->sc_handoff_port > 0)
							st->active_mgc_port = c->sc_handoff_port;
						trigger_rereg = true;
						LOGI("MGC HandOff accepted -> %s:%u (re-registering)",
						     st->active_mgc_ip, (unsigned)st->active_mgc_port);
					} else {
						LOGW("Rejected invalid MGC HandOff IP: %s", c->sc_handoff_ip);
					}
				} else if (strcasecmp(c->sc_method, "RS") == 0 ||
					   strcasecmp(c->sc_method, "FO") == 0 ||
					   strcasecmp(c->sc_method, "Restart") == 0 ||
					   strcasecmp(c->sc_method, "Forced") == 0) {
					trigger_rereg = true;
					LOGI("SBC requested ServiceChange %s on %s (re-registering)",
					     c->sc_method, c->term);
				}
			}

			if (nentries < (sizeof(entries) / sizeof(entries[0]))) {
				struct megaco_reply_entry *e = &entries[nentries++];
				memset(e, 0, sizeof(*e));
				e->ctx_kind = c->ctx_kind;
				e->ctx_id = c->ctx_id;
				e->type = c->type;
				snprintf(e->term, sizeof(e->term), "%s", c->term);
			}
		}
	}

	if (nentries > 0) {
		rlen = megaco_fmt_reply_entries(reply, sizeof(reply), st->active_ver,
						st->opt.mid, msg->tx_id,
						entries, nentries);
	}
	if (trigger_rereg) {
		st->reg = REG_UNREGISTERED;
		st->ka_pending = false;
		st->missed_ka = 0;
		st->last_reg_tx_ms = 0;
		st->status_dirty = true;
	}

	if (rlen > 0) {
		tx_cache_put(st, from, msg->tx_id, reply, (size_t)rlen);
		(void)send_mgc(st, reply, (size_t)rlen, from);
	}
}

static void handle_reply(struct h248_state *st, const struct megaco_msg *msg,
			 bool from_active)
{
	int64_t now = now_mono_ms();

	if (msg->version >= 1 && msg->version <= 3)
		st->active_ver = msg->version;

	if (msg->error_code != 0) {
		st->last_error = msg->error_code;
		LOGW("MGC returned error ER=%d for tid=%u", msg->error_code, msg->tx_id);
		if (msg->error_code == 500 || msg->error_code == 510 || msg->error_code == 430) {
			st->reg = REG_UNREGISTERED;
			st->ka_pending = false;
			st->missed_ka = 0;
			st->last_reg_tx_ms = 0;
			st->status_dirty = true;
		} else if (from_active && st->ka_pending && msg->tx_id == st->ka_tid) {
			/*
			 * RFC 3525 s7.2.5 defines AuditValue as MGC->MG; any non-500/510/430
			 * reply (e.g. ER=400/401/442/501) for our keepalive tid proves the
			 * active MGC is reachable and prevents spurious re-registration loops.
			 */
			st->ka_pending = false;
			st->missed_ka = 0;
			st->last_ka_ok_ms = now;
		}
		return;
	}

	st->last_error = 0;
	st->missed_reg = 0;

	/* Check for Handoff address inside ServiceChange Reply */
	for (size_t i = 0; i < msg->num_cmds; i++) {
		const struct megaco_cmd *c = &msg->cmds[i];
		if (st->opt.allow_handoff && c->sc_handoff_ip[0]) {
			if (validate_handoff_ip(st, c->sc_handoff_ip)) {
				snprintf(st->active_mgc_ip, sizeof(st->active_mgc_ip),
					 "%s", c->sc_handoff_ip);
				if (c->sc_handoff_port > 0)
					st->active_mgc_port = c->sc_handoff_port;
				LOGI("MGC registration redirect -> %s:%u",
				     st->active_mgc_ip, (unsigned)st->active_mgc_port);
			} else {
				LOGW("Rejected invalid MGC redirect IP: %s", c->sc_handoff_ip);
			}
		}
	}

	if (from_active && st->ka_pending && msg->tx_id == st->ka_tid) {
		st->ka_pending = false;
		st->missed_ka = 0;
		st->last_ka_ok_ms = now;
		LOGD(st, "Keepalive AV=ROOT acknowledged (tid=%u)", msg->tx_id);
	} else if (msg->tx_id == st->root_tid) {
		LOGI("SC=ROOT accepted (tid=%u, ver=%d); registering %s",
		     msg->tx_id, st->active_ver, st->opt.term_id);
		send_register_term(st, msg->tx_id);
	} else if (msg->tx_id == st->term_tid) {
		bool newly_reg = (st->reg != REG_REGISTERED);
		if (newly_reg) {
			st->reg_count++;
			LOGI("H.248 registered with MGC %s:%u (term=%s, ver=%d)",
			     st->active_mgc_ip, (unsigned)st->active_mgc_port,
			     st->opt.term_id, st->active_ver);
		}
		st->reg = REG_REGISTERED;
		st->ka_pending = false;
		st->missed_ka = 0;
		st->last_ka_ok_ms = now;
		st->status_dirty = true;
		/* If handset was already off-hook before registration finished, notify now */
		if (newly_reg && st->hook_off && st->call == CALL_DIALING)
			send_notify_hook(st, "al/of");
	}
}

static bool handle_udp_packet(struct h248_state *st, const char *buf, size_t len,
			      const struct sockaddr_in *from)
{
	if (!is_allowed_mgc(st, from)) {
		st->mgc_bad_src++;
		int64_t now = now_mono_ms();
		if (now - st->last_bad_src_log_ms >= 10000) {
			char sip[INET_ADDRSTRLEN];
			inet_ntop(AF_INET, &from->sin_addr, sip, sizeof(sip));
			st->last_bad_src_log_ms = now;
			LOGW("Dropped unauthorized UDP packet from %s:%u (count=%llu)",
			     sip, (unsigned)ntohs(from->sin_port),
			     (unsigned long long)st->mgc_bad_src);
		}
		return false;
	}

	int64_t now = now_mono_ms();
	st->mgc_rx++;
	st->last_mgc_rx_ms = now;
	st->status_dirty = true;
	if (st->opt.verbose) {
		char sip[INET_ADDRSTRLEN];
		inet_ntop(AF_INET, &from->sin_addr, sip, sizeof(sip));
		LOGD(st, "RX <- %s:%u (%zu B): %.180s",
		     sip, (unsigned)ntohs(from->sin_port), len, buf);
	}

	bool from_active = is_active_mgc(st, from);

	struct megaco_slice slices[MEGACO_MAX_MSGS];
	size_t nmsgs = megaco_split_messages(buf, len, slices, MEGACO_MAX_MSGS);
	for (size_t i = 0; i < nmsgs; i++) {
		struct megaco_msg txs[MEGACO_MAX_MSGS];
		size_t ntx = megaco_parse_all(slices[i].ptr, slices[i].len, txs, MEGACO_MAX_MSGS);
		if (ntx == 0) {
			LOGD(st, "Ignored unparseable MEGACO slice (%zu B)", slices[i].len);
			continue;
		}
		for (size_t j = 0; j < ntx; j++) {
			if (txs[j].tx_type == MEGACO_TX_REQUEST) {
				/* Only packets from the currently active MGC confirm active liveness */
				if (from_active) {
					st->last_ka_ok_ms = now;
					st->ka_pending = false;
					st->missed_ka = 0;
				}
				handle_request(st, &txs[j], from);
			} else if (txs[j].tx_type == MEGACO_TX_REPLY) {
				handle_reply(st, &txs[j], from_active);
			}
			/* PN (Pending) and K (Ack) require no response */
		}
	}
	return true;
}

static void handle_hook_change(struct h248_state *st, bool new_off)
{
	st->hook_off = new_off;

	if (new_off) {
		LOGI("Handset OFF-HOOK (prev_call=%d, ctx=%u)", (int)st->call, st->ctx_id);
		fxs_set_ring(st, false);

		pthread_mutex_lock(&st->audio_lock);
		st->audio_want = true;
		bool rtp_ready = st->rtp_active;
		if (!rtp_ready)
			st->dtmf_enabled = true;
		pthread_cond_signal(&st->audio_cond);
		pthread_mutex_unlock(&st->audio_lock);

		if (st->call == CALL_RINGING || rtp_ready) {
			st->call = CALL_ACTIVE;
			fxs_set_tone(st, FXS_TONE_OFF);
		} else {
			st->call = CALL_DIALING;
			st->dial_len = 0;
			st->dial_buf[0] = '\0';
			st->last_digit_ms = 0;
		}
		send_notify_hook(st, "al/of");
	} else {
		LOGI("Handset ON-HOOK (ctx=%u)", st->ctx_id);
		pthread_mutex_lock(&st->audio_lock);
		st->audio_want = false;
		st->dtmf_enabled = false;
		pthread_cond_signal(&st->audio_cond);
		pthread_mutex_unlock(&st->audio_lock);

		send_notify_hook(st, "al/on");
		clear_call_state(st);
	}
}

static void poll_hook_and_digits(struct h248_state *st, int64_t now)
{
	int raw = sysfs_read_hook(st);
	if (raw >= 0) {
		bool raw_off = (raw == 1);
		if (raw_off == st->raw_hook_last) {
			if (st->hook_stable_cnt < 10)
				st->hook_stable_cnt++;
		} else {
			st->raw_hook_last = raw_off;
			st->hook_stable_cnt = 1;
		}

		/* 4 consecutive 20 ms polls = 80 ms debounce */
		if (st->hook_stable_cnt >= 4) {
			if (raw_off && st->pending_flash_check) {
				/* Returned off-hook quickly during active call -> Hook-Flash! */
				int64_t dur = now - st->onhook_edge_ms;
				st->pending_flash_check = false;
				if (dur >= 100 && dur <= 700) {
					LOGI("Handset HOOK-FLASH (%ld ms)", (long)dur);
					send_notify_hook(st, "al/fl");
				}
			} else if (raw_off != st->hook_off) {
				if (!raw_off && st->hook_off && st->flash_armed && st->call == CALL_ACTIVE) {
					if (!st->pending_flash_check) {
						st->pending_flash_check = true;
						st->onhook_edge_ms = now;
					}
				} else {
					st->pending_flash_check = false;
					handle_hook_change(st, raw_off);
				}
			}
		}

		if (st->pending_flash_check && !raw_off && (now - st->onhook_edge_ms) >= 750) {
			st->pending_flash_check = false;
			handle_hook_change(st, false);
		}
	}

	/* Process queued DTMF digits from audio thread */
	char d;
	while ((d = dtmf_queue_pop(st)) != 0) {
		if (!st->hook_off || st->call != CALL_DIALING)
			continue;
		LOGI("DTMF digit detected: '%c'", d);
		if (d == '#') {
			if (st->dial_len > 0)
				send_notify_digits(st);
			continue;
		}
		if (st->dial_len < MAX_DIAL_DIGITS) {
			st->dial_buf[st->dial_len++] = d;
			st->dial_buf[st->dial_len] = '\0';
			st->last_digit_ms = now;
		}
		if ((int)st->dial_len >= st->opt.max_digits) {
			send_notify_digits(st);
		}
	}

	/* Inter-digit timeout flush */
	if (st->call == CALL_DIALING && st->dial_len > 0 && st->last_digit_ms > 0) {
		int64_t timeout_ms = (int64_t)st->opt.digit_timeout_sec * 1000LL;
		if (now - st->last_digit_ms >= timeout_ms)
			send_notify_digits(st);
	}
}

static void tick_registration(struct h248_state *st, int64_t now)
{
	if (st->reg != REG_REGISTERED) {
		/* Fast retry every 10 s when unregistered; failover to backup after 3 misses */
		if (st->last_reg_tx_ms == 0 || (now - st->last_reg_tx_ms) >= 10000) {
			if (st->last_reg_tx_ms > 0) {
				st->missed_reg++;
				if (st->missed_reg >= 3) {
					bool on_handoff = (strcmp(st->active_mgc_ip, st->opt.mgc_ip) != 0 ||
							   st->active_mgc_port != st->opt.mgc_port) &&
							  (!st->opt.backup_mgc_ip[0] ||
							   strcmp(st->active_mgc_ip, st->opt.backup_mgc_ip) != 0 ||
							   st->active_mgc_port != st->opt.backup_mgc_port);
					if (st->opt.backup_mgc_ip[0]) {
						st->missed_reg = 0;
						st->using_backup = on_handoff ? true : !st->using_backup;
						if (st->using_backup) {
							snprintf(st->active_mgc_ip, sizeof(st->active_mgc_ip),
								 "%s", st->opt.backup_mgc_ip);
							st->active_mgc_port = st->opt.backup_mgc_port;
						} else {
							snprintf(st->active_mgc_ip, sizeof(st->active_mgc_ip),
								 "%s", st->opt.mgc_ip);
							st->active_mgc_port = st->opt.mgc_port;
						}
						st->status_dirty = true;
						LOGW("MGC registration timeout -> switching to %s MGC %s:%u",
						     st->using_backup ? "backup" : "primary",
						     st->active_mgc_ip, (unsigned)st->active_mgc_port);
					} else if (on_handoff) {
						st->missed_reg = 0;
						st->using_backup = false;
						snprintf(st->active_mgc_ip, sizeof(st->active_mgc_ip),
							 "%s", st->opt.mgc_ip);
						st->active_mgc_port = st->opt.mgc_port;
						st->status_dirty = true;
						LOGW("HandOff MGC unreachable -> falling back to primary MGC %s:%u",
						     st->active_mgc_ip, (unsigned)st->active_mgc_port);
					}
				}
			}
			send_register_root(st);
		}
	} else if (st->ka_pending) {
		/* Wait up to 10 s for keepalive reply; drop to unregistered after 2 misses */
		if ((now - st->ka_tx_ms) >= 10000) {
			st->missed_ka++;
			if (st->missed_ka >= 2) {
				LOGW("MGC %s:%u keepalive timeout (%d misses) -> dropping to unregistered for failover/re-register",
				     st->active_mgc_ip, (unsigned)st->active_mgc_port, st->missed_ka);
				st->reg = REG_UNREGISTERED;
				st->ka_pending = false;
				st->missed_ka = 0;
				st->last_reg_tx_ms = 0;
				st->status_dirty = true;
			} else {
				send_keepalive(st, now);
			}
		}
	} else {
		/* Periodic lightweight AV=ROOT keepalive when idle (does not reset SBC events) */
		int64_t ka_ms = (int64_t)st->opt.keepalive_sec * 1000LL;
		int64_t ref_ms = (st->last_ka_ok_ms > 0) ? st->last_ka_ok_ms : st->last_reg_tx_ms;
		if (st->call == CALL_IDLE && (now - ref_ms) >= ka_ms) {
			send_keepalive(st, now);
		}
	}
}

static int bind_udp(const char *ip, uint16_t port, const char *ifname)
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

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s -L <local_ip> -M <mgc_ip> [options]\n"
		"  -L <ip>      Local voice IPv4 address (required)\n"
		"  -i <netdev>  Optional voice Linux netdev for SO_BINDTODEVICE\n"
		"  -P <port>    Local H.248 UDP port (default: 2944)\n"
		"  -M <ip>      Primary MGC/SBC IPv4 address (required)\n"
		"  -p <port>    Primary MGC/SBC UDP port (default: 2944)\n"
		"  -B <ip>      Optional backup MGC IPv4 address\n"
		"  -b <port>    Backup MGC UDP port (default: 2944)\n"
		"  -I <mid>     Explicit MID string (overrides -F)\n"
		"  -F <fmt>     MID format: angle (<ip>:port, default) | bracket ([ip]:port)\n"
		"  -T <term>    Physical FXS termination ID (default: USER0010100)\n"
		"  -E <prefix>  Ephemeral RTP termination prefix (default: RTP/)\n"
		"  -R <port>    Local RTP UDP port (default: 9000)\n"
		"  -c <codec>   Preferred G.711 codec: pcma (default) | pcmu\n"
		"  -a <prof>    SLIC AC profile: cn (default) | 600r | raw\n"
		"  -d <tone>    Dial tone: dial (default) | us_dial | jp_dial | off\n"
		"  -V <ver>     H.248 protocol version: 1 | 2 (default) | 3\n"
		"  -t <sec>     Inter-digit timeout in seconds (1..15, default: 4)\n"
		"  -m <digits>  Max dial digits before flush (1..32, default: 11)\n"
		"  -k <sec>     Keepalive interval in seconds (30..3600, default: 180)\n"
		"  -n           Disable 17-char timestamp prefix in Notify/ServiceChange\n"
		"  -s           Enable symmetric RTP port learning from same peer IP\n"
		"  -H           Allow MGC ServiceChange HandOff (AD=) redirect\n"
		"  -D <dev>     FXS character device path (default: /dev/fxs0)\n"
		"  -S <sysdir>  FXS sysfs directory path (default: /sys/class/fxs/fxs0)\n"
		"  -J <json>    Status JSON path (default: %s)\n"
		"  -K <lock>    Lock file path (default: %s)\n"
		"  -v           Verbose signaling logging\n",
		prog, FXS_STATUS_PATH, FXS_LOCK_PATH);
}

static bool parse_port(const char *s, uint16_t *out)
{
	char *end = NULL;
	long v = strtol(s, &end, 10);
	if (!s[0] || !end || *end != '\0' || v < 1 || v > 65535)
		return false;
	*out = (uint16_t)v;
	return true;
}

int main(int argc, char **argv)
{
	struct h248_state st;
	memset(&st, 0, sizeof(st));
	st.mgc_sock = -1;
	st.rtp_sock = -1;
	st.lock_fd = -1;

	/* Defaults tuned for Chinese carrier H.248 FXS interop */
	st.opt.local_port = 2944;
	st.opt.mgc_port = 2944;
	st.opt.backup_mgc_port = 2944;
	snprintf(st.opt.mid_format, sizeof(st.opt.mid_format), "angle");
	snprintf(st.opt.term_id, sizeof(st.opt.term_id), "USER0010100");
	snprintf(st.opt.rtp_prefix, sizeof(st.opt.rtp_prefix), "RTP/");
	st.opt.rtp_port = 9000;
	st.opt.codec = G711_PCMA;
	st.opt.ac_profile = FXS_AC_CN;
	st.opt.dial_tone = FXS_TONE_DIAL;
	st.opt.proto_ver = 2;
	st.opt.digit_timeout_sec = 4;
	st.opt.max_digits = 11;
	st.opt.keepalive_sec = 180;
	st.opt.use_timestamp = true;
	st.opt.symmetric_rtp = false;
	st.opt.allow_handoff = false;
	snprintf(st.opt.fxs_dev, sizeof(st.opt.fxs_dev), "%s", FXS_DEFAULT_DEV);
	snprintf(st.opt.fxs_sys, sizeof(st.opt.fxs_sys), "%s", FXS_DEFAULT_SYS);
	snprintf(st.opt.status_path, sizeof(st.opt.status_path), "%s", FXS_STATUS_PATH);
	snprintf(st.opt.lock_path, sizeof(st.opt.lock_path), "%s", FXS_LOCK_PATH);

	int optc;
	while ((optc = getopt(argc, argv, "L:i:P:M:p:B:b:I:F:T:E:R:c:a:d:V:t:m:k:nsHD:S:J:K:vh")) != -1) {
		switch (optc) {
		case 'L':
			if (!megaco_valid_ipv4(optarg)) { LOGE("Invalid local IP: %s", optarg); return 2; }
			snprintf(st.opt.local_ip, sizeof(st.opt.local_ip), "%s", optarg);
			break;
		case 'i':
			if (!safe_id_str(optarg, sizeof(st.opt.bind_ifname))) { LOGE("Invalid netdev: %s", optarg); return 2; }
			snprintf(st.opt.bind_ifname, sizeof(st.opt.bind_ifname), "%s", optarg);
			break;
		case 'P':
			if (!parse_port(optarg, &st.opt.local_port)) { LOGE("Invalid local port: %s", optarg); return 2; }
			break;
		case 'M':
			if (!megaco_valid_ipv4(optarg)) { LOGE("Invalid MGC IP: %s", optarg); return 2; }
			snprintf(st.opt.mgc_ip, sizeof(st.opt.mgc_ip), "%s", optarg);
			break;
		case 'p':
			if (!parse_port(optarg, &st.opt.mgc_port)) { LOGE("Invalid MGC port: %s", optarg); return 2; }
			break;
		case 'B':
			if (optarg[0] && !megaco_valid_ipv4(optarg)) { LOGE("Invalid backup MGC IP: %s", optarg); return 2; }
			snprintf(st.opt.backup_mgc_ip, sizeof(st.opt.backup_mgc_ip), "%s", optarg);
			break;
		case 'b':
			if (!parse_port(optarg, &st.opt.backup_mgc_port)) { LOGE("Invalid backup MGC port: %s", optarg); return 2; }
			break;
		case 'I':
			if (!safe_id_str(optarg, sizeof(st.opt.mid))) { LOGE("Invalid MID: %s", optarg); return 2; }
			snprintf(st.opt.mid, sizeof(st.opt.mid), "%s", optarg);
			break;
		case 'F':
			if (strcmp(optarg, "angle") != 0 && strcmp(optarg, "bracket") != 0) {
				LOGE("Invalid MID format: %s", optarg); return 2;
			}
			snprintf(st.opt.mid_format, sizeof(st.opt.mid_format), "%s", optarg);
			break;
		case 'T':
			if (!safe_id_str(optarg, sizeof(st.opt.term_id))) { LOGE("Invalid termination ID: %s", optarg); return 2; }
			snprintf(st.opt.term_id, sizeof(st.opt.term_id), "%s", optarg);
			break;
		case 'E':
			if (!safe_id_str(optarg, sizeof(st.opt.rtp_prefix))) { LOGE("Invalid RTP prefix: %s", optarg); return 2; }
			snprintf(st.opt.rtp_prefix, sizeof(st.opt.rtp_prefix), "%s", optarg);
			break;
		case 'R':
			if (!parse_port(optarg, &st.opt.rtp_port)) { LOGE("Invalid RTP port: %s", optarg); return 2; }
			break;
		case 'c':
			if (strcmp(optarg, "pcma") == 0) st.opt.codec = G711_PCMA;
			else if (strcmp(optarg, "pcmu") == 0) st.opt.codec = G711_PCMU;
			else { LOGE("Unknown codec: %s", optarg); return 2; }
			break;
		case 'a':
			if (strcmp(optarg, "cn") == 0) st.opt.ac_profile = FXS_AC_CN;
			else if (strcmp(optarg, "600r") == 0) st.opt.ac_profile = FXS_AC_600R;
			else if (strcmp(optarg, "raw") == 0) st.opt.ac_profile = FXS_AC_RAW;
			else { LOGE("Unknown AC profile: %s", optarg); return 2; }
			break;
		case 'd':
			if (strcmp(optarg, "dial") == 0) st.opt.dial_tone = FXS_TONE_DIAL;
			else if (strcmp(optarg, "us_dial") == 0) st.opt.dial_tone = FXS_TONE_US_DIAL;
			else if (strcmp(optarg, "jp_dial") == 0) st.opt.dial_tone = FXS_TONE_JP_DIAL;
			else if (strcmp(optarg, "off") == 0) st.opt.dial_tone = FXS_TONE_OFF;
			else { LOGE("Unknown dial tone: %s", optarg); return 2; }
			break;
		case 'V': {
			int v = atoi(optarg);
			if (v < 1 || v > 3) { LOGE("Invalid H.248 version: %s", optarg); return 2; }
			st.opt.proto_ver = v;
			break;
		}
		case 't': {
			int v = atoi(optarg);
			if (v < 1 || v > 15) { LOGE("Invalid digit timeout: %s", optarg); return 2; }
			st.opt.digit_timeout_sec = v;
			break;
		}
		case 'm': {
			int v = atoi(optarg);
			if (v < 1 || v > MAX_DIAL_DIGITS) { LOGE("Invalid max digits: %s", optarg); return 2; }
			st.opt.max_digits = v;
			break;
		}
		case 'k': {
			int v = atoi(optarg);
			if (v < 30 || v > 3600) { LOGE("Invalid keepalive: %s", optarg); return 2; }
			st.opt.keepalive_sec = v;
			break;
		}
		case 'n': st.opt.use_timestamp = false; break;
		case 's': st.opt.symmetric_rtp = true; break;
		case 'H': st.opt.allow_handoff = true; break;
		case 'D': snprintf(st.opt.fxs_dev, sizeof(st.opt.fxs_dev), "%s", optarg); break;
		case 'S': snprintf(st.opt.fxs_sys, sizeof(st.opt.fxs_sys), "%s", optarg); break;
		case 'J': snprintf(st.opt.status_path, sizeof(st.opt.status_path), "%s", optarg); break;
		case 'K': snprintf(st.opt.lock_path, sizeof(st.opt.lock_path), "%s", optarg); break;
		case 'v': st.opt.verbose = true; break;
		case 'h': usage(argv[0]); return 0;
		default: usage(argv[0]); return 2;
		}
	}

	if (!st.opt.local_ip[0] || !st.opt.mgc_ip[0]) {
		LOGE("Both -L <local_ip> and -M <mgc_ip> are required");
		usage(argv[0]);
		return 2;
	}

	if (!st.opt.mid[0]) {
		if (strcmp(st.opt.mid_format, "bracket") == 0)
			snprintf(st.opt.mid, sizeof(st.opt.mid), "[%s]:%u",
				 st.opt.local_ip, (unsigned)st.opt.local_port);
		else
			snprintf(st.opt.mid, sizeof(st.opt.mid), "<%s>:%u",
				 st.opt.local_ip, (unsigned)st.opt.local_port);
	}

	(void)ensure_dir_mode(FXS_RUN_DIR, 0700);

	/* Exclusive flock on /dev/fxs0 lockfile to prevent concurrent daemons */
	st.lock_fd = open(st.opt.lock_path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (st.lock_fd < 0 || flock(st.lock_fd, LOCK_EX | LOCK_NB) != 0) {
		LOGE("Cannot acquire exclusive FXS lock %s (another daemon active?): %s",
		     st.opt.lock_path, strerror(errno));
		if (st.lock_fd >= 0)
			close(st.lock_fd);
		return 1;
	}

	st.mgc_sock = bind_udp(st.opt.local_ip, st.opt.local_port, st.opt.bind_ifname);
	if (st.mgc_sock < 0) {
		LOGE("Failed to bind H.248 UDP %s:%u: %s",
		     st.opt.local_ip, (unsigned)st.opt.local_port, strerror(errno));
		close(st.lock_fd);
		return 1;
	}

	st.rtp_sock = bind_udp(st.opt.local_ip, st.opt.rtp_port, st.opt.bind_ifname);
	if (st.rtp_sock < 0) {
		LOGE("Failed to bind RTP UDP %s:%u: %s",
		     st.opt.local_ip, (unsigned)st.opt.rtp_port, strerror(errno));
		close(st.mgc_sock);
		close(st.lock_fd);
		return 1;
	}

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);
	signal(SIGPIPE, SIG_IGN);

	pthread_mutex_init(&st.audio_lock, NULL);
	{
		pthread_condattr_t cattr;
		pthread_condattr_init(&cattr);
		pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC);
		pthread_cond_init(&st.audio_cond, &cattr);
		pthread_condattr_destroy(&cattr);
	}

	st.start_ms = now_mono_ms();
	snprintf(st.active_mgc_ip, sizeof(st.active_mgc_ip), "%s", st.opt.mgc_ip);
	st.active_mgc_port = st.opt.mgc_port;
	st.active_ver = st.opt.proto_ver;
	st.next_tid = 1;
	st.next_ctx_id = 1;
	st.rtp_codec = st.opt.codec;

	/* Take explicit control of SLIC hardware */
	if (sysfs_write(&st, "auto_mode", "0") < 0)
		LOGW("Could not set %s/auto_mode=0", st.opt.fxs_sys);
	(void)sysfs_write(&st, "ac_profile",
			  st.opt.ac_profile == FXS_AC_600R ? "600r" :
			  st.opt.ac_profile == FXS_AC_RAW ? "raw" : "cn");
	(void)sysfs_write(&st, "highpass", "1");
	(void)sysfs_write(&st, "ring", "0");
	(void)sysfs_write(&st, "tone", "off");
	(void)sysfs_write(&st, "state", "standby");

	if (pthread_create(&st.audio_tid, NULL, audio_thread_main, &st) != 0) {
		LOGE("Failed to start audio thread: %s", strerror(errno));
		goto cleanup;
	}
	st.audio_thread_started = true;

	LOGI("fxs-h248d started: local=%s:%u mid=%s mgc=%s:%u term=%s rtp=%s:%u (%s)",
	     st.opt.local_ip, (unsigned)st.opt.local_port, st.opt.mid,
	     st.active_mgc_ip, (unsigned)st.active_mgc_port, st.opt.term_id,
	     st.opt.local_ip, (unsigned)st.opt.rtp_port,
	     st.opt.codec == G711_PCMU ? "PCMU" : "PCMA");

	int64_t last_status_ms = now_mono_ms();
	int64_t next_hook_ms = last_status_ms + 20;
	enum reg_state prev_reg = st.reg;
	enum call_state prev_call = st.call;
	write_status_json(&st);

	while (!g_stop) {
		int64_t now = now_mono_ms();
		tick_registration(&st, now);

		int poll_ms = (int)(next_hook_ms - now);
		if (poll_ms < 0)
			poll_ms = 0;
		else if (poll_ms > 20)
			poll_ms = 20;

		struct pollfd pfd = { .fd = st.mgc_sock, .events = POLLIN };
		int pr = poll(&pfd, 1, poll_ms);
		if (pr > 0 && (pfd.revents & POLLIN)) {
			/* Bounded non-blocking drain prevents UDP flood from starving hook timer */
			for (unsigned int i = 0; i < 16; i++) {
				char buf[UDP_BUF_SIZE];
				struct sockaddr_in from;
				socklen_t flen = sizeof(from);
				ssize_t n = recvfrom(st.mgc_sock, buf, sizeof(buf) - 1,
						     MSG_DONTWAIT,
						     (struct sockaddr *)&from, &flen);
				if (n <= 0)
					break;
				buf[n] = '\0';
				(void)handle_udp_packet(&st, buf, (size_t)n, &from);
			}
		}

		now = now_mono_ms();
		if (now >= next_hook_ms) {
			poll_hook_and_digits(&st, now);
			next_hook_ms = now + 20;
		}

		bool state_changed = (st.reg != prev_reg || st.call != prev_call);
		if (state_changed ||
		    (st.status_dirty && (now - last_status_ms) >= 250) ||
		    (now - last_status_ms) >= 2000) {
			write_status_json(&st);
			last_status_ms = now;
			prev_reg = st.reg;
			prev_call = st.call;
			st.status_dirty = false;
		}
	}

	LOGI("Shutting down; restoring FXS standby + auto_mode=1");

cleanup:
	pthread_mutex_lock(&st.audio_lock);
	st.audio_want = false;
	st.rtp_active = false;
	pthread_cond_signal(&st.audio_cond);
	pthread_mutex_unlock(&st.audio_lock);

	if (st.audio_thread_started)
		pthread_join(st.audio_tid, NULL);

	(void)sysfs_write(&st, "ring", "0");
	(void)sysfs_write(&st, "tone", "off");
	(void)sysfs_write(&st, "state", "standby");
	(void)sysfs_write(&st, "auto_mode", "1");

	unlink(st.opt.status_path);
	pthread_cond_destroy(&st.audio_cond);
	pthread_mutex_destroy(&st.audio_lock);

	if (st.rtp_sock >= 0)
		close(st.rtp_sock);
	if (st.mgc_sock >= 0)
		close(st.mgc_sock);
	if (st.lock_fd >= 0) {
		(void)flock(st.lock_fd, LOCK_UN);
		close(st.lock_fd);
	}
	return 0;
}
