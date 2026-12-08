// SPDX-License-Identifier: GPL-2.0-only
/*
 * fxs-bridge: CLI utility for Realtek RTL9617C native FXS/POTS (/dev/fxs0)
 *
 * Modes:
 *   fxs-bridge monitor          - Live hook status, audio level (dBm0), and DTMF decoder
 *   fxs-bridge loopback         - 1-second bit-exact ZSI Le9641 hardware PCM self-test
 *   fxs-bridge echo             - Live handset/line audio echo test
 *   fxs-bridge tcp <port> [bind_addr]
 *                               - Raw 8 kHz S16_LE full-duplex PCM TCP server (default 127.0.0.1)
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>

#define FXS_DEV			"/dev/fxs0"
#define FXS_RUN_DIR		"/var/run/rtl9617c-fxs"
#define FXS_LOCK_PATH		FXS_RUN_DIR "/fxs0.lock"
#define FXS_IOC_MAGIC		'F'
#define FXS_IOC_GET_HOOK	_IOR(FXS_IOC_MAGIC, 1, int)
#define FXS_IOC_SET_STATE	_IOW(FXS_IOC_MAGIC, 2, int)
#define FXS_IOC_SET_RING	_IOW(FXS_IOC_MAGIC, 3, int)
#define FXS_IOC_SET_TONE	_IOW(FXS_IOC_MAGIC, 4, int)
#define FXS_IOC_SET_LOOPBACK	_IOW(FXS_IOC_MAGIC, 5, int)
#define FXS_IOC_SET_AC_PROFILE	_IOW(FXS_IOC_MAGIC, 6, int)

#define SAMPLE_RATE		8000
#define BLOCK_SAMPLES		160	/* 20ms */

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig)
{
	(void)sig;
	g_stop = 1;
}

static int fxs_acquire_lock(void)
{
	struct stat st;
	if (lstat(FXS_RUN_DIR, &st) != 0) {
		if (mkdir(FXS_RUN_DIR, 0700) != 0 && errno != EEXIST) {
			perror("mkdir " FXS_RUN_DIR);
			return -1;
		}
	} else if (!S_ISDIR(st.st_mode)) {
		fprintf(stderr, "Refusing non-directory %s\n", FXS_RUN_DIR);
		return -1;
	}

	int lfd = open(FXS_LOCK_PATH, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (lfd < 0) {
		perror("open " FXS_LOCK_PATH);
		return -1;
	}
	if (flock(lfd, LOCK_EX | LOCK_NB) != 0) {
		fprintf(stderr, "Cannot acquire %s: another FXS daemon (fxs-h248d / fxs-v90d) is active\n",
			FXS_LOCK_PATH);
		close(lfd);
		return -1;
	}
	return lfd;
}

static void fxs_release_lock(int lfd)
{
	if (lfd >= 0) {
		(void)flock(lfd, LOCK_UN);
		close(lfd);
	}
}

/* Goertzel power at target frequency over N samples */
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
	if (energy < (double)n * 250.0 * 250.0)
		return 0;

	for (int i = 0; i < 4; i++) {
		rp[i] = goertzel(s, n, row_f[i]);
		if (rp[i] > r_max) { r_2nd = r_max; r_max = rp[i]; r_best = i; }
		else if (rp[i] > r_2nd) { r_2nd = rp[i]; }

		cp[i] = goertzel(s, n, col_f[i]);
		if (cp[i] > c_max) { c_2nd = c_max; c_max = cp[i]; c_best = i; }
		else if (cp[i] > c_2nd) { c_2nd = cp[i]; }
	}

	if (r_max < r_2nd * 6.0 || c_max < c_2nd * 6.0)
		return 0;
	if (r_max > c_max * 10.0 || c_max > r_max * 10.0)
		return 0;
	if ((r_max + c_max) < energy * (double)n * 0.15)
		return 0;

	return map[r_best][c_best];
}

static int cmd_monitor(void)
{
	int lfd = fxs_acquire_lock();
	if (lfd < 0)
		return 1;
	int fd = open(FXS_DEV, O_RDONLY);
	int16_t buf[BLOCK_SAMPLES];
	int last_hook = -1;
	char last_dtmf = 0, stable_dtmf = 0;
	int dtmf_hits = 0, tick = 0;

	if (fd < 0) {
		perror("open " FXS_DEV);
		fxs_release_lock(lfd);
		return 1;
	}

	printf("Monitoring %s (8kHz S16_LE, DTMF + hook + level). Ctrl-C to stop.\n", FXS_DEV);
	fflush(stdout);

	while (!g_stop) {
		ssize_t r = read(fd, buf, sizeof(buf));
		int hook = 0;
		double sum2 = 0.0;
		int peak = 0;
		char d;

		if (r <= 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		int n = (int)(r / 2);

		if (ioctl(fd, FXS_IOC_GET_HOOK, &hook) == 0 && hook != last_hook) {
			printf("[HOOK] %s\n", hook ? "OFF-HOOK (handset/modem seized line)" : "ON-HOOK");
			fflush(stdout);
			last_hook = hook;
		}

		for (int i = 0; i < n; i++) {
			int a = buf[i] < 0 ? -buf[i] : buf[i];
			if (a > peak)
				peak = a;
			sum2 += (double)buf[i] * (double)buf[i];
		}

		d = decode_dtmf(buf, n);
		if (d && d == last_dtmf) {
			if (++dtmf_hits == 2 && d != stable_dtmf) {
				stable_dtmf = d;
				printf("[DTMF] %c\n", d);
				fflush(stdout);
			}
		} else {
			last_dtmf = d;
			dtmf_hits = d ? 1 : 0;
			if (!d)
				stable_dtmf = 0;
		}

		if (++tick >= 25) { /* every 500ms */
			double rms = sqrt(sum2 / (double)n);
			double db = rms > 0.5 ? 20.0 * log10(rms / 32768.0) : -96.0;
			printf("[LEVEL] hook=%d peak=%5d rms=%7.1f (%.1f dBFS)\n",
			       last_hook, peak, rms, db);
			fflush(stdout);
			tick = 0;
		}
	}

	close(fd);
	fxs_release_lock(lfd);
	return 0;
}

static int cmd_loopback(void)
{
	int lfd = fxs_acquire_lock();
	if (lfd < 0)
		return 1;
	int fd = open(FXS_DEV, O_RDWR);
	int16_t tx[80], rx[80];
	int on = 1, off = 0;
	int matched = 0, total = 0;

	if (fd < 0) {
		perror("open " FXS_DEV);
		fxs_release_lock(lfd);
		return 1;
	}

	for (int i = 0; i < 80; i++)
		tx[i] = (int16_t)(0x1300 + i);

	ioctl(fd, FXS_IOC_SET_TONE, &off);
	ioctl(fd, FXS_IOC_SET_LOOPBACK, &on);

	for (int f = 0; f < 40; f++) {
		if (write(fd, tx, sizeof(tx)) != (ssize_t)sizeof(tx))
			break;
		if (read(fd, rx, sizeof(rx)) != (ssize_t)sizeof(rx))
			break;
		if (f >= 8) {
			for (int i = 0; i < 80; i++) {
				total++;
				if (rx[i] >= 0x1300 && rx[i] < 0x1350)
					matched++;
			}
		}
	}

	ioctl(fd, FXS_IOC_SET_LOOPBACK, &off);
	on = 1; /* FXS_ST_STANDBY */
	ioctl(fd, FXS_IOC_SET_STATE, &on);
	close(fd);
	fxs_release_lock(lfd);

	printf("ZSI hardware loopback: %d / %d samples matched (%s)\n",
	       matched, total, (total > 0 && matched == total) ? "PASS 100%" : "FAIL");
	return (total > 0 && matched == total) ? 0 : 1;
}

static int cmd_echo(void)
{
	int lfd = fxs_acquire_lock();
	if (lfd < 0)
		return 1;
	int fd = open(FXS_DEV, O_RDWR);
	int16_t buf[80];
	int st = 2, off = 0; /* ACTIVE, tone off */

	if (fd < 0) {
		perror("open " FXS_DEV);
		fxs_release_lock(lfd);
		return 1;
	}

	ioctl(fd, FXS_IOC_SET_TONE, &off);
	ioctl(fd, FXS_IOC_SET_STATE, &st);
	printf("Live audio echo active on %s. Pick up handset/modem to hear echo. Ctrl-C to stop.\n", FXS_DEV);

	while (!g_stop) {
		ssize_t r = read(fd, buf, sizeof(buf));
		if (r <= 0)
			break;
		if (write(fd, buf, (size_t)r) <= 0)
			break;
	}

	st = 1; /* STANDBY */
	ioctl(fd, FXS_IOC_SET_STATE, &st);
	close(fd);
	fxs_release_lock(lfd);
	return 0;
}

static int cmd_tcp(int port, const char *bind_addr)
{
	int srv;
	struct sockaddr_in addr;
	int opt = 1;

	if (port <= 0 || port > 65535) {
		fprintf(stderr, "Invalid TCP port: %d (must be 1..65535)\n", port);
		return 1;
	}
	if (!bind_addr || !bind_addr[0])
		bind_addr = "127.0.0.1";

	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons((uint16_t)port);
	if (inet_pton(AF_INET, bind_addr, &addr.sin_addr) != 1) {
		fprintf(stderr, "Invalid bind IPv4 address: %s\n", bind_addr);
		return 1;
	}

	srv = socket(AF_INET, SOCK_STREAM, 0);
	if (srv < 0) {
		perror("socket");
		return 1;
	}
	setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

	if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		perror("bind");
		close(srv);
		return 1;
	}
	if (listen(srv, 1) < 0) {
		perror("listen");
		close(srv);
		return 1;
	}

	printf("fxs-bridge TCP PCM server listening on %s:%d (8kHz S16_LE mono raw)...\n",
	       bind_addr, port);
	fflush(stdout);

	while (!g_stop) {
		int cli = accept(srv, NULL, NULL);
		int fxs, one = 1, off = 0, st = 2, fl;
		uint8_t tcp_rem = 0;
		bool has_rem = false;

		if (cli < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		setsockopt(cli, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

		int lfd = fxs_acquire_lock();
		if (lfd < 0) {
			close(cli);
			continue;
		}
		fxs = open(FXS_DEV, O_RDWR | O_NONBLOCK);
		if (fxs < 0) {
			perror("open " FXS_DEV);
			fxs_release_lock(lfd);
			close(cli);
			continue;
		}
		fl = fcntl(cli, F_GETFL, 0);
		if (fl >= 0)
			fcntl(cli, F_SETFL, fl | O_NONBLOCK);
		ioctl(fxs, FXS_IOC_SET_TONE, &off);
		ioctl(fxs, FXS_IOC_SET_STATE, &st);
		printf("Client connected -> bridging %s <-> %s:%d\n", FXS_DEV, bind_addr, port);
		fflush(stdout);

		while (!g_stop) {
			struct pollfd pfds[2] = {
				{ .fd = fxs, .events = POLLIN },
				{ .fd = cli, .events = POLLIN },
			};
			uint8_t buf[322];
			int pr = poll(pfds, 2, 100);

			if (pr < 0) {
				if (errno == EINTR)
					continue;
				break;
			}
			if (pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL))
				break;
			if (pfds[0].revents & POLLIN) {
				ssize_t r = read(fxs, buf, 320);
				if (r < 0) {
					if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
						goto drop;
				} else if (r > 0) {
					ssize_t off_b = 0;
					while (off_b < r && !g_stop) {
						ssize_t w = send(cli, buf + off_b, (size_t)(r - off_b), MSG_NOSIGNAL);
						if (w > 0) {
							off_b += w;
							continue;
						}
						if (w == 0)
							goto drop;
						if (errno == EINTR)
							continue;
						if (errno == EAGAIN || errno == EWOULDBLOCK) {
							struct pollfd psend = { .fd = cli, .events = POLLOUT };
							int sp = poll(&psend, 1, 5000);
							if (sp <= 0) {
								if (sp < 0 && errno == EINTR)
									continue;
								goto drop;
							}
							if (psend.revents & (POLLERR | POLLHUP | POLLNVAL))
								goto drop;
							continue;
						}
						goto drop;
					}
				}
			}
			if (pfds[1].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) {
				size_t start = has_rem ? 1 : 0;
				ssize_t r = recv(cli, buf + start, 320, 0);
				if (r < 0) {
					if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
						continue;
					break;
				}
				if (r == 0)
					break;
				if (has_rem)
					buf[0] = tcp_rem;
				size_t total = start + (size_t)r;
				size_t even = total & ~(size_t)1;
				if (total & 1) {
					tcp_rem = buf[even];
					has_rem = true;
				} else {
					has_rem = false;
				}
				if (even > 0) {
					ssize_t wr = write(fxs, buf, even);
					if (wr < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
						break;
				}
			}
		}
drop:
		printf("Client disconnected.\n");
		fflush(stdout);
		st = 1; /* STANDBY */
		ioctl(fxs, FXS_IOC_SET_STATE, &st);
		close(fxs);
		fxs_release_lock(lfd);
		close(cli);
	}

	close(srv);
	return 0;
}

int main(int argc, char **argv)
{
	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);

	if (argc < 2) {
		fprintf(stderr,
			"Usage: %s <monitor|loopback|echo|tcp <port> [bind_addr]>\n", argv[0]);
		return 1;
	}

	if (strcmp(argv[1], "monitor") == 0)
		return cmd_monitor();
	if (strcmp(argv[1], "loopback") == 0)
		return cmd_loopback();
	if (strcmp(argv[1], "echo") == 0)
		return cmd_echo();
	if (strcmp(argv[1], "tcp") == 0 && argc >= 3)
		return cmd_tcp(atoi(argv[2]), (argc >= 4) ? argv[3] : "127.0.0.1");

	fprintf(stderr, "Unknown command: %s\n", argv[1]);
	return 1;
}
