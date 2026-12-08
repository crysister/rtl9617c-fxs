// SPDX-License-Identifier: GPL-2.0-only
/*
 * fxs-v90d: Native V.92 / V.90 / V.34 / V.32bis / V.22bis / V.21 dial-up
 * answering server for Youhua PT1500-H10 (/dev/fxs0 -> libv90modem -> pppd).
 *
 * Bridges retro 56k modems (e.g. Conexant CX93010, USR, Dreamcast, Win98/XP)
 * plugged directly into the PT1500-H10 RJ11 FXS port straight onto the LAN
 * (192.168.1.0/24 via proxyarp) and WAN without touching MIPS PE0/PE1.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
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
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "v90modem.h"
#include "mon_http.h"

#define FXS_DEV                 "/dev/fxs0"
#define FXS_SYS_DIR             "/sys/class/fxs/fxs0"

#define FXS_IOC_MAGIC           'F'
#define FXS_IOC_GET_HOOK        _IOR(FXS_IOC_MAGIC, 1, int)
#define FXS_IOC_SET_STATE       _IOW(FXS_IOC_MAGIC, 2, int)
#define FXS_IOC_SET_RING        _IOW(FXS_IOC_MAGIC, 3, int)
#define FXS_IOC_SET_TONE        _IOW(FXS_IOC_MAGIC, 4, int)
#define FXS_IOC_SET_LOOPBACK    _IOW(FXS_IOC_MAGIC, 5, int)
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

#define FXS_RUN_DIR             "/var/run/rtl9617c-fxs"
#define FXS_LOCK_PATH           FXS_RUN_DIR "/fxs0.lock"
#define FXS_DEFAULT_PPPD_LOG    FXS_RUN_DIR "/fxs-pppd.log"
#define FXS_DEFAULT_PPP_IFNAME  "ppp-fxs0"
#define FXS_DBM0_MIN            (-40)
#define FXS_DBM0_MAX            0

#define SAMPLE_RATE             8000
#define BLOCK_SAMPLES           80      /* 10 ms */
#define DTMF_BLOCK_SAMPLES      160     /* 20 ms */
#define MAX_REC_BLOCKS          12000   /* 120 s (~2.88 MB cap for tmpfs) */

struct opts {
	int         dial_tone;
	int         ac_profile;
	int         alaw;
	int         v92;
	int         no_qc;
	int         v34_only;
	int         x2;
	int         k56;
	int         dbm0;
	int         max_tx_code;
	int         max_down;
	int         max_up;
	int         echo_delay;
	int         wait_no_dtmf_ms;
	int         post_dtmf_ms;
	int         mode_echo;
	int         verbose;
	int         http_port;
	const char *http_bind;
	const char *local_ip;
	const char *remote_ip;
	const char *dns_ip;
	const char *ppp_ifname;
	const char *rec_path;
	const char *pppd_log;
};

struct call_ctx {
	const struct opts *opt;
	v90m_t            *modem;
	v90m_ec_t         *ec;
	int                ec_on;
	int                connected;
	int                data_started;
	int                clearing;
	int                clear_blocks;
	int                ec_last_state;
	v90m_phase         last_phase;
	v90m_conn          last_trying;
	v90m_basis         last_basis;
	unsigned           last_cm_modes;
	int                pty_master;
	pid_t              pppd_pid;
	uint8_t            to_pty[4096];
	size_t             to_pty_len;
	uint64_t           bytes_to_pty;
	uint64_t           bytes_from_pty;
	int                call_id;
};

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig)
{
	(void)sig;
	g_stop = 1;
}

static void log_ts(void)
{
	struct timespec ts;
	struct tm tm;
	clock_gettime(CLOCK_REALTIME, &ts);
	localtime_r(&ts.tv_sec, &tm);
	fprintf(stderr, "[%02d:%02d:%02d.%03ld] ",
		tm.tm_hour, tm.tm_min, tm.tm_sec, ts.tv_nsec / 1000000L);
}

#define LOG(fmt, ...) do { \
	log_ts(); \
	fprintf(stderr, fmt "\n", ##__VA_ARGS__); \
	fflush(stderr); \
} while (0)

static int sysfs_write_str(const char *attr, const char *val)
{
	char path[256];
	int fd;
	ssize_t n;

	snprintf(path, sizeof(path), "%s/%s", FXS_SYS_DIR, attr);
	fd = open(path, O_WRONLY);
	if (fd < 0)
		return -1;
	n = write(fd, val, strlen(val));
	close(fd);
	return n == (ssize_t)strlen(val) ? 0 : -1;
}

static int sysfs_read_hook(void)
{
	char path[256], buf[16];
	int fd;
	ssize_t n;

	snprintf(path, sizeof(path), "%s/hook", FXS_SYS_DIR);
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return -1;
	buf[n] = '\0';
	return atoi(buf) ? 1 : 0;
}

static int ensure_runtime_dir(const char *dir)
{
	struct stat st;

	if (mkdir(dir, 0700) < 0 && errno != EEXIST)
		return -1;
	if (lstat(dir, &st) < 0 || !S_ISDIR(st.st_mode))
		return -1;
	if (st.st_uid != geteuid())
		return -1;
	if (chmod(dir, 0700) < 0)
		return -1;
	return 0;
}

static int open_secure_file(const char *path, int extra_flags)
{
	struct stat st;
	int fd;

	if (!path || !path[0])
		return -1;
	if (strncmp(path, FXS_RUN_DIR "/", sizeof(FXS_RUN_DIR)) == 0) {
		if (ensure_runtime_dir(FXS_RUN_DIR) < 0)
			return -1;
	}
	fd = open(path, O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC | extra_flags, 0600);
	if (fd < 0)
		return -1;
	if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode)) {
		close(fd);
		errno = EINVAL;
		return -1;
	}
	(void)fchmod(fd, 0600);
	return fd;
}

static bool valid_ipv4(const char *s)
{
	struct in_addr a;
	return s && s[0] && inet_pton(AF_INET, s, &a) == 1;
}

static bool valid_ifname(const char *s)
{
	size_t n;
	if (!s || !s[0])
		return false;
	n = strlen(s);
	if (n >= 16)
		return false;
	if (!((s[0] >= 'a' && s[0] <= 'z') || (s[0] >= 'A' && s[0] <= 'Z')))
		return false;
	for (size_t i = 0; i < n; i++) {
		char c = s[i];
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		      (c >= '0' && c <= '9') || c == '-' || c == '_'))
			return false;
	}
	return true;
}

/* dBm0 -> v90m_cfg.tx_level RMS (0 dBm0 = 15770 on V.90 Table 1 scale) */
static int level_rms(int dbm0)
{
	int32_t v = 15770;
	if (dbm0 > FXS_DBM0_MAX)
		dbm0 = FXS_DBM0_MAX;
	if (dbm0 < FXS_DBM0_MIN)
		dbm0 = FXS_DBM0_MIN;
	for (; dbm0 < 0; dbm0++)
		v = (v * 29205 + 16384) >> 15;
	return (int)v;
}

static const char *end_name(v90m_end e)
{
	switch (e) {
	case V90M_END_NONE:           return "none";
	case V90M_END_FAILED:         return "startup_failed";
	case V90M_END_LOST:           return "carrier_lost";
	case V90M_END_CLEARDOWN_FAR:  return "cleardown_far";
	case V90M_END_CLEARDOWN_OURS: return "cleardown_ours";
	case V90M_END_NO_ANSWER_TONE: return "no_answer_tone";
	case V90M_END_NO_JM:          return "no_jm";
	case V90M_END_NO_COMMON:      return "no_common_mod";
	case V90M_END_RETRAIN_FAILED: return "retrain_failed";
	case V90M_END_X2_FAILED:      return "x2_failed";
	case V90M_END_K56_FAILED:     return "k56_failed";
	case V90M_END_HST_FAILED:     return "hst_failed";
	default:                      return "unknown";
	}
}

static const char *ec_proto_name(int p)
{
	switch (p) {
	case V90M_EC_PROTO_LAPM:  return "LAPM";
	case V90M_EC_PROTO_MNP:   return "MNP";
	case V90M_EC_PROTO_ASYNC: return "ASYNC";
	default:                  return "none";
	}
}

static const char *ec_comp_name(int alg)
{
	switch (alg) {
	case V90M_EC_COMP_V44:    return "V.44";
	case V90M_EC_COMP_V42BIS: return "V.42bis";
	default:                  return "none";
	}
}

static double goertzel(const int16_t *s, int n, double freq)
{
	double omega = 2.0 * M_PI * freq / (double)SAMPLE_RATE;
	double coeff = 2.0 * cos(omega);
	double q0, q1 = 0.0, q2 = 0.0;

	for (int i = 0; i < n; i++) {
		q0 = coeff * q1 - q2 + (double)s[i];
		q2 = q1;
		q1 = q0;
	}
	return q1 * q1 + q2 * q2 - coeff * q1 * q2;
}

static char decode_dtmf(const int16_t *s, int n)
{
	static const double row_f[4] = { 697.0, 770.0, 852.0, 941.0 };
	static const double col_f[4] = { 1209.0, 1336.0, 1477.0, 1633.0 };
	static const char map[4][4] = {
		{ '1', '2', '3', 'A' },
		{ '4', '5', '6', 'B' },
		{ '7', '8', '9', 'C' },
		{ '*', '0', '#', 'D' },
	};
	double energy = 0.0;
	double rp[4], cp[4];
	int r_best = 0, c_best = 0;
	double r_max = 0.0, r_2nd = 0.0, c_max = 0.0, c_2nd = 0.0;

	for (int i = 0; i < n; i++)
		energy += (double)s[i] * (double)s[i];
	if (energy < (double)n * 220.0 * 220.0)
		return 0;

	for (int i = 0; i < 4; i++) {
		rp[i] = goertzel(s, n, row_f[i]);
		if (rp[i] > r_max) { r_2nd = r_max; r_max = rp[i]; r_best = i; }
		else if (rp[i] > r_2nd) { r_2nd = rp[i]; }

		cp[i] = goertzel(s, n, col_f[i]);
		if (cp[i] > c_max) { c_2nd = c_max; c_max = cp[i]; c_best = i; }
		else if (cp[i] > c_2nd) { c_2nd = cp[i]; }
	}

	if (r_max < r_2nd * 5.0 || c_max < c_2nd * 5.0)
		return 0;
	if (r_max > c_max * 10.0 || c_max > r_max * 10.0)
		return 0;
	if ((r_max + c_max) < energy * (double)n * 0.14)
		return 0;

	return map[r_best][c_best];
}

static int read_full(int fd, void *buf, size_t len)
{
	uint8_t *p = (uint8_t *)buf;
	size_t off = 0;

	while (off < len) {
		ssize_t r = read(fd, p + off, len - off);
		if (r < 0) {
			if (errno == EINTR) {
				if (g_stop)
					return -1;
				continue;
			}
			return -1;
		}
		if (r == 0)
			return -1;
		off += (size_t)r;
	}
	return 0;
}

static int write_full(int fd, const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	size_t off = 0;

	while (off < len) {
		ssize_t w = write(fd, p + off, len - off);
		if (w < 0) {
			if (errno == EINTR) {
				if (g_stop)
					return -1;
				continue;
			}
			return -1;
		}
		if (w == 0)
			return -1;
		off += (size_t)w;
	}
	return 0;
}

/* Spawn pppd in notty mode connected via a clean Unix stream socketpair */
static int spawn_pppd(struct call_ctx *ctx)
{
	int sv[2];
	char ip_pair[96];
	pid_t pid;

	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) < 0) {
		LOG("[CALL #%d] socketpair failed: %s", ctx->call_id, strerror(errno));
		return -1;
	}
	if (fcntl(sv[0], F_SETFL, O_NONBLOCK) < 0) {
		close(sv[0]);
		close(sv[1]);
		return -1;
	}

	snprintf(ip_pair, sizeof(ip_pair), "%s:%s", ctx->opt->local_ip, ctx->opt->remote_ip);

	bool use_pppd_log = false;
	if (ctx->opt->pppd_log && ctx->opt->pppd_log[0]) {
		int lfd = open_secure_file(ctx->opt->pppd_log, O_APPEND);
		if (lfd >= 0) {
			close(lfd);
			use_pppd_log = true;
		} else {
			LOG("[CALL #%d] WARN: refusing unsafe pppd log path %s: %s",
			    ctx->call_id, ctx->opt->pppd_log, strerror(errno));
		}
	}

	pid = fork();
	if (pid < 0) {
		LOG("[CALL #%d] fork failed: %s", ctx->call_id, strerror(errno));
		close(sv[0]);
		close(sv[1]);
		return -1;
	}
	if (pid == 0) {
		/* Child: restore default scheduling & signals, wire sv[1] to stdin/stdout, exec pppd */
		struct sched_param sp = { .sched_priority = 0 };
		sched_setscheduler(0, SCHED_OTHER, &sp);
		signal(SIGINT, SIG_DFL);
		signal(SIGTERM, SIG_DFL);
		signal(SIGPIPE, SIG_DFL);

		close(sv[0]);
		if (dup2(sv[1], STDIN_FILENO) < 0 || dup2(sv[1], STDOUT_FILENO) < 0)
			_exit(126);
		if (sv[1] > STDERR_FILENO)
			close(sv[1]);

		const char *argv[40];
		int i = 0;
		argv[i++] = "pppd";
		argv[i++] = "notty";
		argv[i++] = "nodetach";
		argv[i++] = "local";
		argv[i++] = "noauth";
		argv[i++] = "nocrtscts";
		argv[i++] = "asyncmap";
		argv[i++] = "0";
		argv[i++] = "novj";
		argv[i++] = "novjccomp";
		argv[i++] = "nodefaultroute";
		argv[i++] = "proxyarp";
		argv[i++] = "lcp-echo-interval";
		argv[i++] = "15";
		argv[i++] = "lcp-echo-failure";
		argv[i++] = "4";
		argv[i++] = "mtu";
		argv[i++] = "1500";
		argv[i++] = "mru";
		argv[i++] = "1500";
		if (ctx->opt->ppp_ifname && ctx->opt->ppp_ifname[0]) {
			argv[i++] = "ifname";
			argv[i++] = ctx->opt->ppp_ifname;
		}
		argv[i++] = ip_pair;
		if (ctx->opt->dns_ip && ctx->opt->dns_ip[0]) {
			argv[i++] = "ms-dns";
			argv[i++] = ctx->opt->dns_ip;
		}
		if (use_pppd_log) {
			argv[i++] = "logfile";
			argv[i++] = ctx->opt->pppd_log;
		}
		if (ctx->opt->verbose)
			argv[i++] = "debug";
		argv[i++] = NULL;

		execvp("pppd", (char *const *)argv);
		_exit(127);
	}

	close(sv[1]);
	ctx->pty_master = sv[0];
	ctx->pppd_pid = pid;
	LOG("[CALL #%d] Spawned pppd (pid=%d, mode=notty, %s, dns=%s)",
	    ctx->call_id, (int)pid, ip_pair,
	    ctx->opt->dns_ip ? ctx->opt->dns_ip : "none");
	return 0;
}

static void stop_pppd(struct call_ctx *ctx)
{
	if (ctx->pty_master >= 0) {
		close(ctx->pty_master);
		ctx->pty_master = -1;
	}
	if (ctx->pppd_pid > 0) {
		int status = 0;
		pid_t r = waitpid(ctx->pppd_pid, &status, WNOHANG);
		if (r == 0) {
			kill(ctx->pppd_pid, SIGTERM);
			for (int i = 0; i < 50; i++) {
				usleep(20000);
				r = waitpid(ctx->pppd_pid, &status, WNOHANG);
				if (r != 0)
					break;
			}
			if (r == 0) {
				kill(ctx->pppd_pid, SIGKILL);
				waitpid(ctx->pppd_pid, &status, 0);
			}
		}
		LOG("[CALL #%d] pppd (pid=%d) stopped (wstatus=0x%x)",
		    ctx->call_id, (int)ctx->pppd_pid, status);
		ctx->pppd_pid = -1;
	}
}

static int cb_getbit(void *u)
{
	struct call_ctx *ctx = (struct call_ctx *)u;
	return ctx->ec_on ? v90m_ec_tx_bit(ctx->ec) : 1;
}

static void cb_putbit(void *u, int bit)
{
	struct call_ctx *ctx = (struct call_ctx *)u;
	if (ctx->ec_on)
		v90m_ec_rx_bit(ctx->ec, bit);
}

static void cb_event(void *u, v90m_event ev)
{
	struct call_ctx *ctx = (struct call_ctx *)u;
	v90m_state st;
	v90m_stats sx;
	v90m_diag dg;
	v90m_negotiation ng;

	v90m_get_state(ctx->modem, &st);
	v90m_get_stats(ctx->modem, &sx);
	v90m_get_diag(ctx->modem, &dg);
	v90m_get_negotiation(ctx->modem, &ng);

	switch (ev) {
	case V90M_EV_NEGOTIATION:
		if (dg.phase != ctx->last_phase ||
		    ng.trying != ctx->last_trying ||
		    ng.basis != ctx->last_basis ||
		    ng.cm_modes != ctx->last_cm_modes) {
			LOG("[CALL #%d] NEG phase=%s trying=%s basis=%s v8=%d cm=0x%x/pcm=0x%x jm=0x%x/pcm=0x%x",
			    ctx->call_id,
			    v90m_phase_name(dg.phase),
			    v90m_conn_name(ng.trying),
			    v90m_basis_name(ng.basis),
			    st.used_v8,
			    ng.cm_modes, ng.cm_pcm,
			    ng.jm_modes, ng.jm_pcm);
			ctx->last_phase = dg.phase;
			ctx->last_trying = ng.trying;
			ctx->last_basis = ng.basis;
			ctx->last_cm_modes = ng.cm_modes;
		}
		break;
	case V90M_EV_CONNECTED: {
		v90m_ec_cfg ecc;
		v90m_ec_cfg_default(&ecc, 0);
		ecc.detect = !st.odp_bypass;
		ecc.fallback = 1;
		ecc.mnp.enable = 1;
		v90m_ec_reset(ctx->ec, &ecc);
		v90m_ec_set_rates(ctx->ec, st.tx_bps, st.rx_bps);
		ctx->ec_on = 1;
		ctx->connected = 1;
		LOG("[CALL #%d] CONNECT %d/%d %s (v8=%d odp_bypass=%d snr=%.1fdB rtd=%d echo_delay=%d)",
		    ctx->call_id,
		    st.tx_bps, st.rx_bps,
		    v90m_conn_name(st.modulation),
		    st.used_v8, st.odp_bypass,
		    sx.snr_db10 >= 0 ? sx.snr_db10 / 10.0 : -1.0,
		    sx.rtd, sx.echo_delay);
		break;
	}
	case V90M_EV_RATES:
		if (ctx->ec_on)
			v90m_ec_set_rates(ctx->ec, st.tx_bps, st.rx_bps);
		LOG("[CALL #%d] RATES %d/%d %s (snr=%.1fdB)",
		    ctx->call_id, st.tx_bps, st.rx_bps,
		    v90m_conn_name(st.modulation),
		    sx.snr_db10 >= 0 ? sx.snr_db10 / 10.0 : -1.0);
		break;
	case V90M_EV_DATA_STOPPED:
		if (ctx->ec_on)
			v90m_ec_line_stopped(ctx->ec);
		LOG("[CALL #%d] DATA STOPPED (%s)",
		    ctx->call_id, st.retraining ? "retrain" : "rate_reneg");
		break;
	case V90M_EV_DATA_MOVING:
		if (ctx->ec_on)
			v90m_ec_line_restored(ctx->ec);
		LOG("[CALL #%d] DATA MOVING %d/%d",
		    ctx->call_id, st.tx_bps, st.rx_bps);
		break;
	case V90M_EV_ENDED:
		LOG("[CALL #%d] MODEM ENDED: %s (phase=%s selected=%s err=%s)",
		    ctx->call_id, end_name(st.end),
		    v90m_phase_name(dg.phase),
		    v90m_conn_name(dg.selected),
		    v90m_err_name(dg.error));
		break;
	default:
		break;
	}
}

static void flush_to_pty(struct call_ctx *ctx)
{
	while (ctx->pty_master >= 0 && ctx->to_pty_len > 0) {
		ssize_t w = write(ctx->pty_master, ctx->to_pty, ctx->to_pty_len);
		if (w > 0) {
			ctx->bytes_to_pty += (uint64_t)w;
			if ((size_t)w < ctx->to_pty_len)
				memmove(ctx->to_pty, ctx->to_pty + w, ctx->to_pty_len - (size_t)w);
			ctx->to_pty_len -= (size_t)w;
		} else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
			break;
		} else {
			/* PTY closed by pppd */
			close(ctx->pty_master);
			ctx->pty_master = -1;
			break;
		}
	}
}

/* Phase 1: Dial tone + DTMF collection on off-hook. Returns 1 to answer, 0 if caller hung up. */
static int wait_dialing(int fd, const struct opts *opt, int call_id, char *dialed, size_t dialed_sz)
{
	int16_t buf[DTMF_BLOCK_SAMPLES];
	int16_t mon_buf[DTMF_BLOCK_SAMPLES];
	int st = FXS_ST_ACTIVE;
	int tone = opt->dial_tone;
	int off = FXS_TONE_OFF;
	char last_dtmf = 0, stable_dtmf = 0;
	int dtmf_hits = 0;
	size_t dlen = 0;
	int elapsed_ms = 0;
	int silent_after_dtmf_ms = 0;
	int hook_zero_cnt = 0;
	bool tone_playing = (tone != FXS_TONE_OFF);
	double ph1 = 0.0, ph2 = 0.0;
	double f1 = (tone == FXS_TONE_US_DIAL) ? 350.0 :
		    (tone == FXS_TONE_JP_DIAL) ? 400.0 : 450.0;
	double f2 = (tone == FXS_TONE_US_DIAL) ? 440.0 : 0.0;
	struct fxs_mon_status mst;

	memset(&mst, 0, sizeof(mst));
	mst.call_id = call_id;
	mst.snr_db10 = -1;
	mst.alaw = opt->alaw;
	snprintf(mst.state, sizeof(mst.state), "dialing");
	fxs_mon_set_data_mute(0);
	fxs_mon_set_status(&mst);

	dialed[0] = '\0';
	ioctl(fd, FXS_IOC_SET_STATE, &st);
	ioctl(fd, FXS_IOC_SET_TONE, &tone);
	LOG("[CALL #%d] Line OFF-HOOK (dial tone=%d), listening for DTMF...", call_id, tone);

	while (!g_stop) {
		char d;
		int hook = 1;

		if (read_full(fd, buf, sizeof(buf)) < 0)
			return 0;
		elapsed_ms += 20;

		/* Feed live monitor with dial tone + caller DTMF audio */
		for (int i = 0; i < DTMF_BLOCK_SAMPLES; i++) {
			int32_t s = buf[i];
			if (tone_playing) {
				double dt = sin(ph1);
				ph1 += 2.0 * M_PI * f1 / (double)SAMPLE_RATE;
				if (f2 > 0.0) {
					dt = 0.5 * (dt + sin(ph2));
					ph2 += 2.0 * M_PI * f2 / (double)SAMPLE_RATE;
				}
				s += (int32_t)(dt * 4200.0);
			}
			if (s > 32767) s = 32767;
			if (s < -32768) s = -32768;
			mon_buf[i] = (int16_t)s;
		}
		fxs_mon_push_mono(mon_buf, DTMF_BLOCK_SAMPLES);

		if (elapsed_ms % 100 == 0) {
			if (ioctl(fd, FXS_IOC_GET_HOOK, &hook) == 0 && !hook) {
				if (++hook_zero_cnt >= 2) {
					ioctl(fd, FXS_IOC_SET_TONE, &off);
					LOG("[CALL #%d] Caller hung up while dialing", call_id);
					return 0;
				}
			} else {
				hook_zero_cnt = 0;
			}
		}

		d = decode_dtmf(buf, DTMF_BLOCK_SAMPLES);
		if (d && d == last_dtmf) {
			if (++dtmf_hits == 2 && d != stable_dtmf) {
				stable_dtmf = d;
				if (tone_playing) {
					ioctl(fd, FXS_IOC_SET_TONE, &off);
					tone_playing = false;
				}
				if (dlen + 1 < dialed_sz) {
					dialed[dlen++] = d;
					dialed[dlen] = '\0';
				}
				snprintf(mst.dialed, sizeof(mst.dialed), "%s", dialed);
				fxs_mon_set_status(&mst);
				silent_after_dtmf_ms = 0;
				if (opt->verbose)
					LOG("[CALL #%d] DTMF '%c' (dialed=\"%s\")", call_id, d, dialed);
			}
		} else {
			last_dtmf = d;
			dtmf_hits = d ? 1 : 0;
			if (!d)
				stable_dtmf = 0;
		}

		if (dlen > 0) {
			if (d) {
				silent_after_dtmf_ms = 0;
			} else {
				silent_after_dtmf_ms += 20;
				int target = (dialed[dlen - 1] == '#') ? 300 : opt->post_dtmf_ms;
				if (silent_after_dtmf_ms >= target)
					break;
			}
			if (elapsed_ms >= 15000)
				break;
		} else {
			if (elapsed_ms >= opt->wait_no_dtmf_ms)
				break;
		}
	}

	ioctl(fd, FXS_IOC_SET_TONE, &off);
	return g_stop ? 0 : 1;
}

static void handle_call(const struct opts *opt, int call_id)
{
	int fd;
	char dialed[64];
	int16_t silence[BLOCK_SAMPLES * 2];
	int16_t rx[BLOCK_SAMPLES], tx[BLOCK_SAMPLES];
	uint8_t rec_tx[BLOCK_SAMPLES];
	FILE *rec_fp = NULL;
	int rec_blocks = 0;
	struct call_ctx ctx;
	v90m_cfg mcfg;
	v90m_ec_cfg ecc;
	int err = 0;
	int blocks = 0;
	int conn_blocks = 0;
	int hook_zero_cnt = 0;
	int off = FXS_TONE_OFF;
	int st_standby = FXS_ST_STANDBY;
	int st_busy = FXS_TONE_BUSY;
	struct sched_param sp = { .sched_priority = 50 };
	struct fxs_mon_status mon_st;

	fd = open(FXS_DEV, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		LOG("[CALL #%d] open(%s) failed: %s", call_id, FXS_DEV, strerror(errno));
		return;
	}

	if (!wait_dialing(fd, opt, call_id, dialed, sizeof(dialed))) {
		ioctl(fd, FXS_IOC_SET_TONE, &off);
		ioctl(fd, FXS_IOC_SET_STATE, &st_standby);
		close(fd);
		memset(&mon_st, 0, sizeof(mon_st));
		snprintf(mon_st.state, sizeof(mon_st.state), "standby");
		mon_st.snr_db10 = -1;
		fxs_mon_set_data_mute(0);
		fxs_mon_set_status(&mon_st);
		return;
	}

	memset(&mon_st, 0, sizeof(mon_st));
	mon_st.call_id = call_id;
	mon_st.snr_db10 = -1;
	mon_st.alaw = opt->alaw;
	snprintf(mon_st.state, sizeof(mon_st.state), "training");
	snprintf(mon_st.dialed, sizeof(mon_st.dialed), "%s", dialed[0] ? dialed : "<blind>");
	fxs_mon_set_status(&mon_st);

	LOG("[CALL #%d] Dialed \"%s\" -> answering with libv90modem %s (%s%s, %d dBm0)",
	    call_id, dialed[0] ? dialed : "<blind>", v90m_version(),
	    opt->alaw ? "A-law" : "u-law",
	    opt->v34_only ? " V.34-max" : (opt->v92 ? " V.92/V.90/V.34" : " V.90/V.34"),
	    opt->dbm0);

	/* Reopen /dev/fxs0 so kernel rx_fifo & tx_fifo start freshly aligned at 0 */
	close(fd);
	fd = open(FXS_DEV, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		LOG("[CALL #%d] reopen(%s) failed: %s", call_id, FXS_DEV, strerror(errno));
		return;
	}
	ioctl(fd, FXS_IOC_SET_TONE, &off);

	/* Pre-prime TX FIFO with 20 ms silence cushion (zero TX underrun) */
	memset(silence, 0, sizeof(silence));
	if (write_full(fd, silence, sizeof(silence)) < 0) {
		close(fd);
		return;
	}

	/* Real-time priority for jitter-free 10 ms DSP cadence */
	(void)sched_setscheduler(0, SCHED_FIFO, &sp);

	memset(&ctx, 0, sizeof(ctx));
	ctx.opt = opt;
	ctx.pty_master = -1;
	ctx.pppd_pid = -1;
	ctx.ec_last_state = -1;
	ctx.call_id = call_id;

	v90m_ec_cfg_default(&ecc, 0);
	ecc.fallback = 1;
	ecc.mnp.enable = 1;
	ctx.ec = v90m_ec_create(&ecc, &err);
	if (!ctx.ec) {
		LOG("[CALL #%d] v90m_ec_create failed: %d", call_id, err);
		goto cleanup_fd;
	}

	v90m_cfg_default(&mcfg);
	mcfg.role = V90M_ROLE_ANSWER;
	mcfg.modulations = V90M_MOD_V21 | V90M_MOD_V22 | V90M_MOD_V32BIS | V90M_MOD_V34;
	if (!opt->v34_only) {
		mcfg.modulations |= V90M_MOD_V90;
		if (opt->v92)
			mcfg.modulations |= V90M_MOD_V92;
	}
	if (opt->x2)
		mcfg.modulations |= V90M_MOD_X2;
	if (opt->k56)
		mcfg.modulations |= V90M_MOD_K56;

	mcfg.options = V90M_OPT_NEG_EVENTS;
	if (opt->no_qc)
		mcfg.options |= V90M_OPT_NO_QC;

	mcfg.alaw = opt->alaw;
	mcfg.codec_linear_rx = 1; /* Le9641 16-bit linear ADC: zero G.711 RX quantizer noise */
	mcfg.tx_level = level_rms(opt->dbm0);
	mcfg.max_tx_code = opt->max_tx_code;
	mcfg.max_down_bps = opt->max_down;
	mcfg.max_up_bps = opt->max_up;
	mcfg.echo_delay = opt->echo_delay;
	mcfg.getbit = cb_getbit;
	mcfg.putbit = cb_putbit;
	mcfg.on_event = cb_event;
	mcfg.user = &ctx;

	ctx.modem = v90m_create(&mcfg, &err);
	if (!ctx.modem) {
		LOG("[CALL #%d] v90m_create failed: %d", call_id, err);
		goto cleanup_modem;
	}

	if (opt->rec_path && opt->rec_path[0]) {
		int rfd = open_secure_file(opt->rec_path, O_TRUNC);
		if (rfd >= 0) {
			rec_fp = fdopen(rfd, "wb");
			if (!rec_fp)
				close(rfd);
		} else {
			LOG("[CALL #%d] WARN: failed to open recording %s safely: %s",
			    call_id, opt->rec_path, strerror(errno));
		}
		if (rec_fp) {
			fwrite("V90DLIN1", 1, 8, rec_fp);
			LOG("[CALL #%d] Recording V90DLIN1 to %s (max %ds)",
			    call_id, opt->rec_path, MAX_REC_BLOCKS / 100);
		}
	}

	while (!g_stop) {
		v90m_state mst;

		if (read_full(fd, rx, sizeof(rx)) < 0)
			break;

		v90m_process_linear(ctx.modem, rx, tx, BLOCK_SAMPLES);

		if (write_full(fd, tx, sizeof(tx)) < 0)
			break;

		/* Lock-free push of live mixed RX+TX audio to HTTP monitor */
		fxs_mon_push_duplex(rx, tx, BLOCK_SAMPLES);

		if (rec_fp && rec_blocks < MAX_REC_BLOCKS) {
			for (int i = 0; i < BLOCK_SAMPLES; i++)
				rec_tx[i] = v90m_g711_encode(opt->alaw, tx[i]);
			fwrite(rx, sizeof(int16_t), BLOCK_SAMPLES, rec_fp);
			fwrite(rec_tx, 1, BLOCK_SAMPLES, rec_fp);
			rec_blocks++;
			if (rec_blocks % 100 == 0)
				fflush(rec_fp);
		}

		blocks++;
		if (ctx.connected) {
			conn_blocks++;
			if (conn_blocks == 60) /* 600 ms after CONNECT -> ATM1 speaker auto-mute */
				fxs_mon_set_data_mute(1);
		}

		if (ctx.ec_on) {
			int est;
			v90m_ec_tick(ctx.ec, 10);
			est = v90m_ec_state(ctx.ec);

			if (est != ctx.ec_last_state) {
				v90m_ec_status ecs;
				v90m_ec_get_status(ctx.ec, &ecs);
				if (est == V90M_EC_CONNECTED) {
					LOG("[CALL #%d] EC UP: %s comp=%s(tx=%d rx=%d) k=%d/%d n401=%d/%d",
					    call_id, ec_proto_name(ecs.protocol),
					    ec_comp_name(ecs.comp_alg),
					    ecs.comp_tx, ecs.comp_rx,
					    ecs.k_tx, ecs.k_rx, ecs.n401_tx, ecs.n401_rx);
				} else if (est == V90M_EC_ASYNC) {
					LOG("[CALL #%d] EC UP: ASYNC (no error control)", call_id);
				} else if (est == V90M_EC_DISCONNECTED) {
					LOG("[CALL #%d] EC DISCONNECTED (reason=%d)", call_id, ecs.reason);
				}
				ctx.ec_last_state = est;
			}

			if ((est == V90M_EC_CONNECTED || est == V90M_EC_ASYNC) && !ctx.clearing) {
				if (!ctx.data_started) {
					ctx.data_started = 1;
					if (opt->mode_echo) {
						char banner[256];
						v90m_state st;
						v90m_get_state(ctx.modem, &st);
						snprintf(banner, sizeof(banner),
							 "\r\n=== PT1500-H10 Native FXS 56k Server (%s %d/%d) ===\r\n"
							 "Echo test active. Type text (Ctrl-] to disconnect):\r\n",
							 v90m_conn_name(st.modulation), st.tx_bps, st.rx_bps);
						v90m_ec_write(ctx.ec, (const uint8_t *)banner, strlen(banner));
					} else {
						if (spawn_pppd(&ctx) < 0) {
							ctx.clearing = 1;
							v90m_ec_release(ctx.ec);
						}
					}
				}

				if (opt->mode_echo) {
					uint8_t buf[256];
					size_t spc = v90m_ec_write_space(ctx.ec);
					if (spc > sizeof(buf))
						spc = sizeof(buf);
					if (spc > 0) {
						size_t n = v90m_ec_read(ctx.ec, buf, spc);
						if (n > 0) {
							ctx.bytes_to_pty += n;
							ctx.bytes_from_pty += n;
							v90m_ec_write(ctx.ec, buf, n);
							for (size_t i = 0; i < n; i++) {
								if (buf[i] == 0x1d) { /* Ctrl-] */
									ctx.clearing = 1;
									v90m_ec_release(ctx.ec);
								}
							}
						}
					}
				} else {
					/* Modem RX -> PTY */
					flush_to_pty(&ctx);
					if (ctx.pty_master >= 0 && ctx.to_pty_len < sizeof(ctx.to_pty)) {
						size_t room = sizeof(ctx.to_pty) - ctx.to_pty_len;
						size_t n = v90m_ec_read(ctx.ec, ctx.to_pty + ctx.to_pty_len, room);
						if (n > 0) {
							ctx.to_pty_len += n;
							flush_to_pty(&ctx);
						}
					}

					/* PTY -> Modem TX */
					if (ctx.pty_master >= 0) {
						size_t spc = v90m_ec_write_space(ctx.ec);
						if (spc > 0) {
							uint8_t pbuf[512];
							if (spc > sizeof(pbuf))
								spc = sizeof(pbuf);
							ssize_t r = read(ctx.pty_master, pbuf, spc);
							if (r > 0) {
								ctx.bytes_from_pty += (uint64_t)r;
								v90m_ec_write(ctx.ec, pbuf, (size_t)r);
							} else if (r == 0 || (r < 0 && errno != EAGAIN &&
									      errno != EWOULDBLOCK && errno != EINTR)) {
								LOG("[CALL #%d] PTY EOF/closed; initiating cleardown", call_id);
								close(ctx.pty_master);
								ctx.pty_master = -1;
								ctx.clearing = 1;
								v90m_ec_release(ctx.ec);
							}
						}
					}
				}
			} else if (est == V90M_EC_DISCONNECTED && !ctx.clearing) {
				ctx.clearing = 1;
				if (v90m_cleardown(ctx.modem) != V90M_OK)
					break;
			}
		}

		if (ctx.clearing) {
			ctx.clear_blocks++;
			if (ctx.clear_blocks == 50) {
				if (v90m_cleardown(ctx.modem) != V90M_OK)
					break;
			} else if (ctx.clear_blocks >= 250) {
				break;
			}
		}

		v90m_get_state(ctx.modem, &mst);
		if (mst.end != V90M_END_NONE)
			break;

		/* Every 100 ms: lock-free hook check & pppd liveness check */
		if (blocks % 10 == 0) {
			int hook = 1;
			if (ioctl(fd, FXS_IOC_GET_HOOK, &hook) == 0 && !hook) {
				if (++hook_zero_cnt >= 2) {
					LOG("[CALL #%d] Line ON-HOOK; ending call", call_id);
					break;
				}
			} else {
				hook_zero_cnt = 0;
			}

			if (ctx.pppd_pid > 0) {
				int wstatus = 0;
				pid_t wr = waitpid(ctx.pppd_pid, &wstatus, WNOHANG);
				if (wr == ctx.pppd_pid) {
					LOG("[CALL #%d] pppd exited (wstatus=0x%x)", call_id, wstatus);
					ctx.pppd_pid = -1;
					if (!ctx.clearing) {
						ctx.clearing = 1;
						if (ctx.ec_on)
							v90m_ec_release(ctx.ec);
						else if (v90m_cleardown(ctx.modem) != V90M_OK)
							break;
					}
				}
			}
		}

		/* Update HTTP status JSON every 500 ms */
		if (blocks % 50 == 0) {
			v90m_stats sx;
			v90m_diag dg;
			v90m_ec_status ecs;
			v90m_get_stats(ctx.modem, &sx);
			v90m_get_diag(ctx.modem, &dg);
			v90m_ec_get_status(ctx.ec, &ecs);
			snprintf(mon_st.state, sizeof(mon_st.state), "%s",
				 ctx.connected ? "connected" : v90m_phase_name(dg.phase));
			snprintf(mon_st.modulation, sizeof(mon_st.modulation), "%s",
				 v90m_conn_name(ctx.connected ? sx.modulation : dg.selected));
			if (ctx.ec_on && (ecs.state == V90M_EC_CONNECTED || ecs.state == V90M_EC_ASYNC)) {
				snprintf(mon_st.ec, sizeof(mon_st.ec), "%s / %s",
					 ec_proto_name(ecs.protocol), ec_comp_name(ecs.comp_alg));
			} else {
				mon_st.ec[0] = '\0';
			}
			mon_st.tx_bps = sx.tx_bps;
			mon_st.rx_bps = sx.rx_bps;
			mon_st.snr_db10 = sx.snr_db10;
			mon_st.rtd = sx.rtd;
			mon_st.echo_delay = sx.echo_delay;
			mon_st.pty_rx = ctx.bytes_to_pty;
			mon_st.pty_tx = ctx.bytes_from_pty;
			fxs_mon_set_status(&mon_st);
		}

		/* Verbose 5-second live telemetry while connected */
		if (opt->verbose && ctx.connected && blocks % 500 == 0) {
			v90m_stats sx;
			v90m_ec_status ecs;
			v90m_get_stats(ctx.modem, &sx);
			v90m_ec_get_status(ctx.ec, &ecs);
			LOG("[CALL #%d] STATS %s %d/%d snr=%.1fdB rx_f=%lu(bad=%lu) tx_i=%lu(retx=%lu) to_pty=%llu from_pty=%llu",
			    call_id, v90m_conn_name(sx.modulation), sx.tx_bps, sx.rx_bps,
			    sx.snr_db10 >= 0 ? sx.snr_db10 / 10.0 : -1.0,
			    ecs.rx_frames, ecs.rx_frames_bad, ecs.tx_i, ecs.tx_i_retx,
			    (unsigned long long)ctx.bytes_to_pty,
			    (unsigned long long)ctx.bytes_from_pty);
		}
	}

	/* Print final call summary */
	{
		v90m_stats sx;
		v90m_diag dg;
		v90m_ec_status ecs;
		v90m_get_stats(ctx.modem, &sx);
		v90m_get_diag(ctx.modem, &dg);
		v90m_ec_get_status(ctx.ec, &ecs);
		LOG("[CALL #%d] SUMMARY dur=%.1fs mod=%s %d/%d snr=%.1fdB rtd=%d echo=%d retrains=%u reneg=%u phase=%s err=%s rx_f=%lu(bad=%lu) pty_rx=%llu pty_tx=%llu",
		    call_id, blocks / 100.0,
		    v90m_conn_name(sx.modulation), sx.tx_bps, sx.rx_bps,
		    sx.snr_db10 >= 0 ? sx.snr_db10 / 10.0 : -1.0,
		    sx.rtd, sx.echo_delay, sx.retrains, sx.renegotiations,
		    v90m_phase_name(dg.phase), v90m_err_name(dg.error),
		    ecs.rx_frames, ecs.rx_frames_bad,
		    (unsigned long long)ctx.bytes_to_pty,
		    (unsigned long long)ctx.bytes_from_pty);
	}

cleanup_modem:
	stop_pppd(&ctx);
	if (rec_fp) {
		fclose(rec_fp);
		LOG("[CALL #%d] Saved %.1fs recording to %s", call_id, rec_blocks / 100.0, opt->rec_path);
	}
	v90m_destroy(ctx.modem);
	v90m_ec_destroy(ctx.ec);

	/* Drop back to normal scheduling while waiting for on-hook */
	sp.sched_priority = 0;
	(void)sched_setscheduler(0, SCHED_OTHER, &sp);

cleanup_fd:
	/* Wait for caller modem to go ON-HOOK before re-arming (play busy tone after 2s) */
	ioctl(fd, FXS_IOC_SET_TONE, &off);
	{
		int hook = 0, waited_ms = 0;
		bool busy_on = false;
		while (!g_stop && ioctl(fd, FXS_IOC_GET_HOOK, &hook) == 0 && hook) {
			if (!busy_on && waited_ms >= 2000) {
				ioctl(fd, FXS_IOC_SET_TONE, &st_busy);
				busy_on = true;
			}
			usleep(50000);
			waited_ms += 50;
		}
	}
	ioctl(fd, FXS_IOC_SET_TONE, &off);
	ioctl(fd, FXS_IOC_SET_STATE, &st_standby);
	close(fd);
	memset(&mon_st, 0, sizeof(mon_st));
	snprintf(mon_st.state, sizeof(mon_st.state), "standby");
	mon_st.snr_db10 = -1;
	fxs_mon_set_data_mute(0);
	fxs_mon_set_status(&mon_st);
	LOG("[CALL #%d] Returned to STANDBY (ready for next call)", call_id);
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s [options]\n"
		"  -d <us_dial|dial|jp_dial|off>  Dial tone (default: us_dial = 350+440 Hz)\n"
		"  -p <600r|cn|raw>               Le9641 AC impedance profile (default: 600r)\n"
		"  -a                             A-law codec law (default: u-law)\n"
		"  --no-v92                       Disable V.92 (V.90 / V.34 max)\n"
		"  --no-qc                        Disable V.92 Quick Connect\n"
		"  --v34-only                     Disable V.90 & V.92 (V.34 max)\n"
		"  -x                             Offer USR x2 56k\n"
		"  -k                             Offer K56flex 56k\n"
		"  -l <dBm0>                      TX level outside PCM modes (default: -12)\n"
		"  -D <bps>                       Max downstream bps (default: 56000)\n"
		"  -U <bps>                       Max upstream bps (default: 48000 V.92 / 33600 V.90)\n"
		"  -E <samples>                   Echo delay (-1 = auto, default: -1)\n"
		"  -m <ppp|echo>                  Data mode: ppp (default) or echo banner test\n"
		"  -L <ip>                        Local PPP IP (default: 192.168.1.250)\n"
		"  -R <ip>                        Remote client PPP IP (default: 192.168.1.251)\n"
		"  -N <ip>                        MS-DNS IP pushed to client (default: 192.168.1.1)\n"
		"  -W <ms>                        Blind-dial wait with no DTMF (default: 2500)\n"
		"  -T <ms>                        Post-DTMF silence before answer (default: 700)\n"
		"  -w <file>                      Save V90DLIN1 call recording (e.g. /var/run/rtl9617c-fxs/last_call.raw)\n"
		"  -P <file>                      pppd log file path (default: " FXS_DEFAULT_PPPD_LOG ")\n"
		"  -I <ifname>                    PPP interface name (default: " FXS_DEFAULT_PPP_IFNAME ")\n"
		"  -H <port>                      Built-in HTTP live audio monitor port (default: 8056, 0=off)\n"
		"  -B <addr>                      HTTP monitor bind IPv4 address (default: 127.0.0.1)\n"
		"  -v                             Verbose handshake & 5s link stats\n",
		prog);
}

int main(int argc, char **argv)
{
	struct opts opt = {
		.dial_tone       = FXS_TONE_US_DIAL,
		.ac_profile      = FXS_AC_600R,
		.alaw            = 0,
		.v92             = 1,
		.no_qc           = 0,
		.v34_only        = 0,
		.x2              = 0,
		.k56             = 0,
		.dbm0            = -12,
		.max_tx_code     = 0,
		.max_down        = 56000,
		.max_up          = 0,
		.echo_delay      = -1,
		.wait_no_dtmf_ms = 2500,
		.post_dtmf_ms    = 700,
		.mode_echo       = 0,
		.verbose         = 0,
		.http_port       = 8056,
		.http_bind       = "127.0.0.1",
		.local_ip        = "192.168.1.250",
		.remote_ip       = "192.168.1.251",
		.dns_ip          = "192.168.1.1",
		.ppp_ifname      = FXS_DEFAULT_PPP_IFNAME,
		.rec_path        = NULL,
		.pppd_log        = FXS_DEFAULT_PPPD_LOG,
	};
	int call_id = 0;

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-d") && i + 1 < argc) {
			const char *t = argv[++i];
			if (!strcmp(t, "us_dial") || !strcmp(t, "us")) opt.dial_tone = FXS_TONE_US_DIAL;
			else if (!strcmp(t, "dial") || !strcmp(t, "cn")) opt.dial_tone = FXS_TONE_DIAL;
			else if (!strcmp(t, "jp_dial") || !strcmp(t, "jp")) opt.dial_tone = FXS_TONE_JP_DIAL;
			else if (!strcmp(t, "off")) opt.dial_tone = FXS_TONE_OFF;
			else { fprintf(stderr, "Unknown dial tone: %s\n", t); return 2; }
		} else if (!strcmp(argv[i], "-p") && i + 1 < argc) {
			const char *p = argv[++i];
			if (!strcmp(p, "600r")) opt.ac_profile = FXS_AC_600R;
			else if (!strcmp(p, "cn")) opt.ac_profile = FXS_AC_CN;
			else if (!strcmp(p, "raw")) opt.ac_profile = FXS_AC_RAW;
			else { fprintf(stderr, "Unknown AC profile: %s\n", p); return 2; }
		} else if (!strcmp(argv[i], "-a")) {
			opt.alaw = 1;
		} else if (!strcmp(argv[i], "--no-v92")) {
			opt.v92 = 0;
		} else if (!strcmp(argv[i], "--no-qc")) {
			opt.no_qc = 1;
		} else if (!strcmp(argv[i], "--v34-only")) {
			opt.v34_only = 1;
			opt.v92 = 0;
		} else if (!strcmp(argv[i], "-x")) {
			opt.x2 = 1;
		} else if (!strcmp(argv[i], "-k")) {
			opt.k56 = 1;
		} else if (!strcmp(argv[i], "-l") && i + 1 < argc) {
			long v = strtol(argv[++i], NULL, 10);
			if (v < FXS_DBM0_MIN) v = FXS_DBM0_MIN;
			if (v > FXS_DBM0_MAX) v = FXS_DBM0_MAX;
			opt.dbm0 = (int)v;
		} else if (!strcmp(argv[i], "-D") && i + 1 < argc) {
			opt.max_down = atoi(argv[++i]);
		} else if (!strcmp(argv[i], "-U") && i + 1 < argc) {
			opt.max_up = atoi(argv[++i]);
		} else if (!strcmp(argv[i], "-E") && i + 1 < argc) {
			opt.echo_delay = atoi(argv[++i]);
		} else if (!strcmp(argv[i], "-m") && i + 1 < argc) {
			const char *m = argv[++i];
			if (!strcmp(m, "ppp")) opt.mode_echo = 0;
			else if (!strcmp(m, "echo")) opt.mode_echo = 1;
			else { fprintf(stderr, "Unknown mode: %s\n", m); return 2; }
		} else if (!strcmp(argv[i], "-L") && i + 1 < argc) {
			opt.local_ip = argv[++i];
			if (!valid_ipv4(opt.local_ip)) { fprintf(stderr, "Invalid local IP: %s\n", opt.local_ip); return 2; }
		} else if (!strcmp(argv[i], "-R") && i + 1 < argc) {
			opt.remote_ip = argv[++i];
			if (!valid_ipv4(opt.remote_ip)) { fprintf(stderr, "Invalid remote IP: %s\n", opt.remote_ip); return 2; }
		} else if (!strcmp(argv[i], "-N") && i + 1 < argc) {
			opt.dns_ip = argv[++i];
			if (opt.dns_ip[0] && !valid_ipv4(opt.dns_ip)) { fprintf(stderr, "Invalid DNS IP: %s\n", opt.dns_ip); return 2; }
		} else if (!strcmp(argv[i], "-I") && i + 1 < argc) {
			opt.ppp_ifname = argv[++i];
			if (!valid_ifname(opt.ppp_ifname)) { fprintf(stderr, "Invalid PPP ifname: %s\n", opt.ppp_ifname); return 2; }
		} else if (!strcmp(argv[i], "-P") && i + 1 < argc) {
			opt.pppd_log = argv[++i];
		} else if (!strcmp(argv[i], "-W") && i + 1 < argc) {
			opt.wait_no_dtmf_ms = atoi(argv[++i]);
		} else if (!strcmp(argv[i], "-T") && i + 1 < argc) {
			opt.post_dtmf_ms = atoi(argv[++i]);
		} else if (!strcmp(argv[i], "-w") && i + 1 < argc) {
			opt.rec_path = argv[++i];
		} else if (!strcmp(argv[i], "-H") && i + 1 < argc) {
			long p = strtol(argv[++i], NULL, 10);
			if (p < 0 || p > 65535) { fprintf(stderr, "Invalid HTTP port: %ld\n", p); return 2; }
			opt.http_port = (int)p;
		} else if (!strcmp(argv[i], "-B") && i + 1 < argc) {
			opt.http_bind = argv[++i];
			if (!valid_ipv4(opt.http_bind)) { fprintf(stderr, "Invalid HTTP bind address: %s\n", opt.http_bind); return 2; }
		} else if (!strcmp(argv[i], "-v")) {
			opt.verbose = 1;
		} else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
			usage(argv[0]);
			return 0;
		} else {
			fprintf(stderr, "Unknown option: %s\n", argv[i]);
			usage(argv[0]);
			return 2;
		}
	}

	if (opt.max_up == 0)
		opt.max_up = (!opt.v34_only && opt.v92) ? 48000 : 33600;

	(void)ensure_runtime_dir(FXS_RUN_DIR);

	int lock_fd = open(FXS_LOCK_PATH, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (lock_fd < 0 || flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
		LOG("ERR: cannot acquire exclusive FXS lock %s (another daemon active?): %s",
		    FXS_LOCK_PATH, strerror(errno));
		if (lock_fd >= 0)
			close(lock_fd);
		return 1;
	}

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);
	signal(SIGPIPE, SIG_IGN);

	/* Take manual control of FXS state machine and put line in STANDBY */
	if (sysfs_write_str("auto_mode", "0") < 0)
		LOG("WARN: could not set %s/auto_mode=0", FXS_SYS_DIR);
	sysfs_write_str("ac_profile",
			opt.ac_profile == FXS_AC_CN ? "cn" :
			opt.ac_profile == FXS_AC_RAW ? "raw" : "600r");
	sysfs_write_str("tone", "off");
	sysfs_write_str("state", "standby");

	if (opt.http_port > 0) {
		if (fxs_mon_start(opt.http_port, opt.http_bind, opt.rec_path, opt.alaw) == 0)
			LOG("Live Web Audio monitor ready at http://%s:%d/ (and /stream.wav, /last.wav)",
			    opt.http_bind, opt.http_port);
		else
			LOG("WARN: failed to start HTTP monitor on %s:%d: %s",
			    opt.http_bind, opt.http_port, strerror(errno));
	}

	LOG("fxs-v90d ready (libv90modem %s, mode=%s, %s, %s, ip=%s:%s, dns=%s)",
	    v90m_version(),
	    opt.mode_echo ? "echo" : "ppp",
	    opt.alaw ? "A-law" : "u-law",
	    opt.v34_only ? "V.34" : (opt.v92 ? "V.92+V.90+V.34" : "V.90+V.34"),
	    opt.local_ip, opt.remote_ip, opt.dns_ip);

	while (!g_stop) {
		int hook = sysfs_read_hook();
		if (hook == 1) {
			handle_call(&opt, ++call_id);
		} else {
			/* Reap any straggler children and sleep 50 ms */
			while (waitpid(-1, NULL, WNOHANG) > 0)
				;
			usleep(50000);
		}
	}

	LOG("Shutting down; restoring FXS standby + auto_mode=1");
	fxs_mon_stop();
	sysfs_write_str("tone", "off");
	sysfs_write_str("state", "standby");
	sysfs_write_str("auto_mode", "1");
	(void)flock(lock_fd, LOCK_UN);
	close(lock_fd);
	return 0;
}
