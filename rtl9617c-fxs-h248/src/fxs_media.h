// SPDX-License-Identifier: GPL-2.0-only
/* Common FXS line, PCM and RTP support for the voice daemons. */
#ifndef FXS_MEDIA_H
#define FXS_MEDIA_H

#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include "g711.h"

#define FXS_DEFAULT_DEV         "/dev/fxs0"
#define FXS_DEFAULT_SYS         "/sys/class/fxs/fxs0"
#define FXS_RUN_DIR             "/var/run/rtl9617c-fxs"
#define FXS_LOCK_PATH           FXS_RUN_DIR "/fxs0.lock"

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
#define DTMF_QUEUE_CAP          64
#define MAX_DIAL_DIGITS         32

struct fxs_media {
	const char *fxs_dev;
	const char *fxs_sys;
	const char *local_ip;
	uint16_t rtp_port;
	bool symmetric_rtp;
	int rtp_sock;
	/* Shared audio/media state (guarded by audio_lock) */
	pthread_mutex_t  audio_lock;
	pthread_cond_t   audio_cond;
	pthread_t        audio_tid;
	bool             audio_thread_started;
	bool             audio_want;
	bool             audio_open;
	bool             ring_active;
	bool             rtp_active;
	bool             transmit, receive;
	int              packet_samples, event_pt;
	uint32_t         rtp_gen;
	struct sockaddr_in rtp_peer;
	char             peer_ip[INET_ADDRSTRLEN];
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

extern volatile sig_atomic_t g_stop;
extern const char *const daemon_name;
int64_t now_mono_ms(void);
void log_msg(const char *lvl, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#define LOGI(...) log_msg("INFO", __VA_ARGS__)
#define LOGW(...) log_msg("WARN", __VA_ARGS__)
#define LOGE(...) log_msg("ERR",  __VA_ARGS__)
#define LOGD(st, ...) do { if ((st)->opt.verbose) log_msg("DBG", __VA_ARGS__); } while (0)

int fxs_lock(const char *path);
int bind_udp(const char *ip, uint16_t port, const char *ifname);
int fxs_media_start(struct fxs_media *st, const char *dev, const char *sys,
		    const char *ip, uint16_t port, const char *ifname,
		    bool symmetric, enum g711_codec codec, int profile);
void fxs_media_stop(struct fxs_media *st);
int sysfs_read_hook(const struct fxs_media *st);
void fxs_set_tone(struct fxs_media *st, int tone);
void fxs_set_ring(struct fxs_media *st, bool on);
void fxs_ring_caller(struct fxs_media *st, const char *format, const char *caller);
bool fxs_audio_want(struct fxs_media *st, bool want, bool detect);
void fxs_detect_digits(struct fxs_media *st, bool detect);
char dtmf_queue_pop(struct fxs_media *st);
void dtmf_queue_clear(struct fxs_media *st);
bool is_valid_rtp_peer_ip(const struct fxs_media *st, const struct in_addr *addr);
void media_configure_rtp(struct fxs_media *st, const char *ip, uint16_t port,
			 enum g711_codec codec, bool transmit, bool receive,
			 int ptime_ms, int event_pt);
void media_set_rtp_peer(struct fxs_media *st, const char *ip, uint16_t port,
			enum g711_codec codec);
void media_stop_rtp(struct fxs_media *st);
void json_escape(FILE *f, const char *s);
#endif
