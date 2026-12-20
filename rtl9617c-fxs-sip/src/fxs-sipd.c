// SPDX-License-Identifier: GPL-2.0-only
/* Single-line SIP/UDP adapter for the shared FXS voice engine. */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <unistd.h>

#include "fxs_media.h"
#include "ua.h"

const char *const daemon_name = "fxs-sipd";
static struct ua phone;
static struct fxs_media line;
static int sock;
static unsigned sent, received, rejected;
static bool strict_port = true;
static bool verbose, symmetric, random_failed;
static int profile = FXS_AC_CN, dial_tone = FXS_TONE_DIAL;
static char cid_format[5] = "sdmf";
static char ifname[32];
static const char *status_path = FXS_RUN_DIR "/sip_status.json";

static bool token(const char *v, const char *extra)
{
	const char *chars = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-_";
	for (; *v; v++)
		if (!strchr(chars, *v) && !strchr(extra, *v))
			return false;
	return true;
}

static bool configure(struct account *c, const char *key, const char *v)
{
#define STRING(k, dest, extra) if (!strcmp(key, k)) { \
	if (strlen(v) >= sizeof(dest) || ((extra) && !token(v, extra))) return false; \
	strcpy(dest, v); return true; \
}
	STRING("local_ip", c->local_ip, "")
	STRING("bind_ifname", ifname, ":")
	STRING("server", c->server, "")
	STRING("backup_server", c->backup_server, "")
	STRING("user_agent", c->user_agent, "/+ ()")
	if (!strcmp(key, "cid_format") && strcmp(v, "sdmf") && strcmp(v, "mdmf") && strcmp(v, "off"))
		return false;
	STRING("cid_format", cid_format, "")
	if (!strcmp(key, "immediate") && v[strspn(v, "0123456789*|, ")])
		return false;
	STRING("immediate", c->immediate, "|, ")
	STRING("outbound_proxy", c->proxy, "")
	STRING("domain", c->domain, "")
	STRING("username", c->user, "+")
	STRING("auth_username", c->auth, "+@")
	STRING("password", c->password, NULL)
#undef STRING
	if (!strcmp(key, "codec")) {
		c->pcma = !strcmp(v, "pcma");
		return c->pcma || !strcmp(v, "pcmu");
	}
	if (!strcmp(key, "ac_profile")) {
		if (!strcmp(v, "600r")) profile = FXS_AC_600R;
		else if (!strcmp(v, "cn")) profile = FXS_AC_CN;
		else if (!strcmp(v, "raw")) profile = FXS_AC_RAW;
		else return false;
		return true;
	}
	if (!strcmp(key, "dial_tone")) {
		if (!strcmp(v, "off")) dial_tone = FXS_TONE_OFF;
		else if (!strcmp(v, "dial")) dial_tone = FXS_TONE_DIAL;
		else if (!strcmp(v, "us_dial")) dial_tone = FXS_TONE_US_DIAL;
		else if (!strcmp(v, "jp_dial")) dial_tone = FXS_TONE_JP_DIAL;
		else return false;
		return true;
	}
	if (!*v || v[strspn(v, "0123456789")])
		return false;
	long n = strtol(v, NULL, 10);
#define NUMBER(k, dest, lo, hi) if (!strcmp(key, k)) { \
	if (n < lo || n > hi) return false; \
	dest = n; return true; \
}
	NUMBER("local_port", c->local_port, 1, 65535)
	NUMBER("backup_server_port", c->backup_port, 1, 65535)
	NUMBER("strict_port", strict_port, 0, 1)
	NUMBER("p_preferred_identity", c->preferred_identity, 0, 1)
	if (n == 0 || n >= 96) {
		NUMBER("telephone_event_pt", c->event_pt, 0, 127)
	}
	NUMBER("server_port", c->server_port, 1, 65535)
	NUMBER("outbound_proxy_port", c->proxy_port, 1, 65535)
	NUMBER("rtp_port", c->rtp_port, 1024, 65535)
	NUMBER("expires", c->expires, 60, 86400)
	NUMBER("digit_timeout", c->digit_timeout, 1, 15)
	NUMBER("max_digits", c->max_digits, 1, SIP_DIGITS)
	NUMBER("keepalive", c->keepalive, 0, 3600)
	NUMBER("symmetric_rtp", symmetric, 0, 1)
	NUMBER("verbose", verbose, 0, 1)
#undef NUMBER
	return false;
}

static bool load_config(const char *path, struct account *c)
{
	FILE *file = fopen(path, "r");
	if (!file)
		return false;
	*c = (struct account){ .local_port = 5060, .server_port = 5060, .backup_port = 5060, .proxy_port = 5060,
		.rtp_port = 9000, .expires = 3600, .digit_timeout = 4, .max_digits = 11,
		.keepalive = 180, .pcma = true };
	char buf[512];
	unsigned num = 0;
	while (fgets(buf, sizeof(buf), file)) {
		num++;
		if (*buf == '#' || *buf == '\n')
			continue;
		char *eq = strchr(buf, '=');
		buf[strcspn(buf, "\n")] = 0;
		if (!eq || strchr(buf, '\r') || strlen(buf) == sizeof(buf) - 1)
			goto invalid;
		*eq = 0;
		if (!configure(c, buf, eq + 1))
			goto invalid;
	}
	if (ferror(file))
		goto invalid;
	fclose(file);
	if (!c->domain[0])
		strcpy(c->domain, c->server);
	if (!c->auth[0])
		strcpy(c->auth, c->user);
	return c->server[0] && c->user[0] && c->local_port != c->rtp_port &&
	       sip_valid_ipv4(c->local_ip) && strcmp(c->local_ip, "0.0.0.0");
invalid:
	LOGE("Invalid config at line %u", num);
	fclose(file);
	return false;
}

static void random_hex(char *out)
{
	unsigned char bytes[12];
	ssize_t n;
	do {
		n = getrandom(bytes, sizeof(bytes), 0);
	} while (n < 0 && errno == EINTR);
	if (n != (ssize_t)sizeof(bytes)) {
		LOGE("getrandom failed");
		random_failed = true;
		g_stop = 1;
		*out = 0;
		return;
	}
	for (size_t i = 0; i < sizeof(bytes); i++)
		sprintf(out + 2 * i, "%02x", bytes[i]);
}

static bool allow_media(const char *ip)
{
	struct in_addr addr;
	return inet_pton(AF_INET, ip, &addr) == 1 && is_valid_rtp_peer_ip(&line, &addr);
}

/* Keep DNS off the hook/transaction clock. The resolver publishes complete
 * snapshots. Failed lookups are retried while the daemon stays alive. */
#define PEERS_PER_HOST 8
struct candidates {
	struct sip_peer address[2 * PEERS_PER_HOST];
	unsigned count;
};

static struct candidates known, pending;
static pthread_mutex_t resolver_lock = PTHREAD_MUTEX_INITIALIZER;
static bool resolving, ready;
static int64_t resolve_at;
static bool started;

static void resolve_host(struct candidates *list, const char *host, uint16_t port)
{
	if (!host[0])
		return;
	struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_DGRAM };
	struct addrinfo *res = NULL;
	if (getaddrinfo(host, NULL, &hints, &res)) {
		LOGW("Cannot resolve %s, will retry", host);
		return;
	}
	unsigned limit = list->count + PEERS_PER_HOST;
	for (struct addrinfo *a = res; a && list->count < limit; a = a->ai_next) {
		uint32_t ip = ((const struct sockaddr_in *)a->ai_addr)->sin_addr.s_addr;
		if (!ip || (ntohl(ip) >> 24) >= 224)
			continue;
		bool duplicate = false;
		for (unsigned i = 0; i < list->count; i++)
			if (list->address[i].ip == ip && list->address[i].port == port)
				duplicate = true;
		if (!duplicate)
			list->address[list->count++] = (struct sip_peer){ ip, port };
	}
	freeaddrinfo(res);
}

static void *resolver(void *arg)
{
	const struct account *c = arg;
	struct candidates list = {0};
	if (c->proxy[0])
		resolve_host(&list, c->proxy, c->proxy_port);
	else
		resolve_host(&list, c->server, c->server_port);
	resolve_host(&list, c->backup_server, c->backup_port);
	pthread_mutex_lock(&resolver_lock);
	pending = list;
	ready = true;
	resolving = false;
	pthread_mutex_unlock(&resolver_lock);
	return NULL;
}

static void select_peer(int64_t now)
{
	unsigned i;
	for (i = 0; i < known.count; i++)
		if (known.address[i].ip == phone.peer.ip && known.address[i].port == phone.peer.port)
			break;
	if (i == known.count)
		i = 0;
	else if (phone.switch_peer)
		i = (i + 1) % known.count;
	if (phone.switch_peer && phone.failures == 1)
		resolve_at = now;
	phone.switch_peer = false;
	struct sip_peer next = known.address[i];
	if (next.ip == phone.peer.ip && next.port == phone.peer.port)
		return;

	phone.peer = next;
	phone.have_auth = phone.challenged = false;
	phone.service_routes[0] = 0;
	phone.expires = 0;
	/* Try the first alternate promptly. Back off after repeated failures
	 * even when both servers return immediate 5xx responses. */
	if (phone.failures <= 1)
		phone.refresh = now;
	char ip[INET_ADDRSTRLEN];
	inet_ntop(AF_INET, &next.ip, ip, sizeof(ip));
	LOGI("SIP next hop %s:%u", ip, (unsigned)next.port);
	if (!started) {
		started = true;
		ua_start(&phone);
	}
}

static void update_peers(int64_t now)
{
	pthread_mutex_lock(&resolver_lock);
	if (ready) {
		ready = false;
		if (pending.count)
			known = pending;
		resolve_at = now + (pending.count ? 300000 : 30000);
	}
	if (!resolving && now >= resolve_at) {
		pthread_t thread;
		resolving = true;
		if (!pthread_create(&thread, NULL, resolver, &phone.cfg))
			pthread_detach(thread);
		else {
			resolving = false;
			resolve_at = now + 5000;
		}
	}
	pthread_mutex_unlock(&resolver_lock);
	if (known.count && !phone.reg.deadline)
		select_peer(now);
}

static bool trusted(struct sip_peer from)
{
	if (!from.port)
		return false;
	for (unsigned i = 0; i < known.count; i++)
		if (from.ip == known.address[i].ip &&
		    (!strict_port || from.port == known.address[i].port))
			return true;
	/* An outstanding transaction can outlive the DNS entry. */
	const struct sip_peer pinned[] = { phone.call.peer, phone.reg.peer, phone.end.peer };
	const bool valid[] = { phone.call.id[0] != 0, phone.reg.deadline != 0, phone.end.deadline != 0 };
	for (unsigned i = 0; i < sizeof(pinned) / sizeof(pinned[0]); i++)
		if (valid[i] && from.ip == pinned[i].ip && from.port == pinned[i].port)
			return true;
	return false;
}

/* Correlate requests and responses without logging URIs, auth or bodies. */
static void log_packet(const char *direction, const char *packet)
{
	if (!verbose)
		return;
	char method[16];
	unsigned seq;
	if (sip_cseq(packet, &seq, method, sizeof(method)) ||
	    method[strspn(method, "ABCDEFGHIJKLMNOPQRSTUVWXYZ-")]) {
		LOGI("%s SIP (invalid CSeq)", direction);
		return;
	}
	int code = sip_status_code(packet);
	if (code > 0)
		LOGI("%s SIP %d (%s CSeq=%u)", direction, code, method, seq);
	else
		LOGI("%s %s CSeq=%u", direction, method, seq);
}

static void send_packet(const char *packet, struct sip_peer peer)
{
	if (random_failed || !peer.ip)
		return;
	struct sockaddr_in addr = { .sin_family = AF_INET, .sin_addr.s_addr = peer.ip,
				    .sin_port = htons(peer.port) };
	if (sendto(sock, packet, strlen(packet), 0, (struct sockaddr *)&addr, sizeof(addr)) < 0)
		LOGW("SIP send failed: %s", strerror(errno));
	else
		sent++;
	log_packet("TX", packet);
}

static void write_status(void)
{
	const struct account *c = &phone.cfg;
	static const char *const states[] = { "idle", "dialing", "calling", "ringing", "active", "busy" };
	char tmp[512];
	if (snprintf(tmp, sizeof(tmp), "%s.tmp", status_path) >= (int)sizeof(tmp))
		return;
	int fd = open(tmp, O_CREAT | O_TRUNC | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0)
		return;
	FILE *f = fdopen(fd, "w");
	if (!f) {
		close(fd);
		return;
	}
	bool registered = phone.now < phone.expires;
	char active[INET_ADDRSTRLEN] = "";
	if (phone.peer.ip)
		inet_ntop(AF_INET, &phone.peer.ip, active, sizeof(active));
	fprintf(f, "{\n \"active_ip\":\"%s\",\"active_port\":%u,\"sip_bad_src\":%u,\n",
		active, (unsigned)phone.peer.port, rejected);
	fprintf(f, " \"registered\":%s,\"reg_state\":\"%s\",\"call_state\":\"%s\",\n",
		registered ? "true" : "false", registered ? "registered" :
		!started ? "resolving" : phone.reg.deadline ? "registering" : "unregistered", states[phone.state]);
	fprintf(f, " \"local_ip\":\"%s\",\"local_port\":%u,\"server\":\"%s\",\"server_port\":%u,\n"
		" \"username\":\"%s\",\"domain\":\"%s\",\"last_dialed\":\"%s\",\"caller_id\":",
		c->local_ip, (unsigned)c->local_port, c->server, (unsigned)c->server_port,
		c->user, c->domain, phone.last_dialed);
	json_escape(f, phone.caller);
	fprintf(f, ",\n \"sip_tx\":%u,\"sip_rx\":%u,\"reg_count\":%u,\"calls_total\":%u,\"last_error\":%d,\n",
		sent, received, phone.registrations, phone.calls, phone.error);
	pthread_mutex_lock(&line.audio_lock);
	fprintf(f, " \"peer_ip\":\"%s\",\"peer_port\":%u,\"codec\":\"%s\","
		"\"rtp_tx\":%llu,\"rtp_rx\":%llu,\"rtp_drops\":%llu,\"rtp_bad_src\":%llu\n}\n",
		line.peer_ip, (unsigned)line.peer_port, line.rtp_codec == G711_PCMA ? "PCMA" : "PCMU",
		(unsigned long long)line.rtp_tx, (unsigned long long)line.rtp_rx,
		(unsigned long long)line.rtp_drops, (unsigned long long)line.rtp_bad_src);
	pthread_mutex_unlock(&line.audio_lock);
	bool ok = !ferror(f);
	if (fclose(f) || !ok || rename(tmp, status_path))
		unlink(tmp);
}

static void sync_line(void)
{
	static enum line_state state = IDLE;
	static bool offhook, progress;
	static struct sdp_media current;
	static bool streaming;
	const struct sdp_media *m = &phone.call.media;
	bool early = phone.state == CALLING && phone.call.early && !phone.call.cancelling;
	bool ringback = phone.state == CALLING && phone.call.ringback && !early && !phone.call.cancelling;
	bool active = (phone.state == ACTIVE && (m->send || m->receive)) || (early && m->receive);
	if (state == phone.state && offhook == phone.offhook && progress == ringback &&
	    active == streaming && (!active || !memcmp(&current, m, sizeof(current))))
		return;
	if (streaming && !active)
		media_stop_rtp(&line);
	if (state != RINGING && phone.state == RINGING)
		fxs_ring_caller(&line, cid_format, phone.caller);
	else if (state == RINGING && phone.state != RINGING)
		fxs_set_ring(&line, false);
	if (offhook != phone.offhook)
		dtmf_queue_clear(&line);
	fxs_audio_want(&line, phone.offhook, phone.state == DIALING);
	int tone = FXS_TONE_OFF;
	if (phone.state == DIALING)
		tone = dial_tone;
	else if (phone.state == BUSY || (phone.call.cancelling && phone.offhook))
		tone = FXS_TONE_BUSY;
	else if (ringback)
		tone = FXS_TONE_RINGBACK;
	fxs_set_tone(&line, tone);
	if (active) {
		bool pcma = m->pcma && (phone.cfg.pcma || !m->pcmu);
		media_configure_rtp(&line, m->ip, m->port, pcma ? G711_PCMA : G711_PCMU,
				    !early && m->send, m->receive, m->ptime_ms,
				    phone.cfg.event_pt ? m->event_pt : 0);
		current = *m;
	}
	streaming = active;
	state = phone.state;
	offhook = phone.offhook;
	progress = ringback;
}

static void run(void)
{
	int64_t next_hook = 0, next_status = 0;
	enum line_state published = IDLE;
	int last_hook = -1, stable = 0;
	phone.now = now_mono_ms();
	while (!g_stop) {
		int64_t now = now_mono_ms();
		phone.now = now;
		update_peers(now);
		if (started)
			ua_tick(&phone, now);
		if (now >= next_hook) {
			int hook = sysfs_read_hook(&line);
			stable = hook == last_hook ? stable + (stable < 4) : 1;
			last_hook = hook;
			if (started && hook >= 0 && stable >= 4)
				ua_hook(&phone, hook == 1);
			char digit;
			while ((digit = dtmf_queue_pop(&line)))
				ua_digit(&phone, digit);
			next_hook = now + 20;
		}
		sync_line();
		if (now >= next_status || published != phone.state) {
			write_status();
			published = phone.state;
			next_status = now + 1000;
		}
		struct pollfd pfd = { .fd = sock, .events = POLLIN };
		if (poll(&pfd, 1, (int)(next_hook - now)) <= 0)
			continue;
		char packet[SIP_PACKET];
		struct sockaddr_in addr;
		socklen_t size = sizeof(addr);
		ssize_t n = recvfrom(sock, packet, sizeof(packet), MSG_DONTWAIT | MSG_TRUNC,
				     (struct sockaddr *)&addr, &size);
		if (n <= 0 || (size_t)n >= sizeof(packet) || memchr(packet, 0, (size_t)n))
			continue;
		phone.source = (struct sip_peer){ addr.sin_addr.s_addr, ntohs(addr.sin_port) };
		if (!started || !trusted(phone.source)) {
			rejected++;
			continue;
		}
		packet[n] = 0;
		received++;
		log_packet("RX", packet);
		ua_receive(&phone, packet);
	}
	ua_shutdown(&phone);
}

int main(int argc, char **argv)
{
	const char *config = NULL, *lock = FXS_LOCK_PATH;
	const char *dev = FXS_DEFAULT_DEV, *sys = FXS_DEFAULT_SYS;
	int opt;
	while ((opt = getopt(argc, argv, "C:D:S:J:K:h")) != -1) {
		switch (opt) {
		case 'C': config = optarg; break;
		case 'D': dev = optarg; break;
		case 'S': sys = optarg; break;
		case 'J': status_path = optarg; break;
		case 'K': lock = optarg; break;
		default:
			fprintf(stderr, "Usage: %s -C config [-D device] [-S sysfs] [-J status] [-K lock]\n", argv[0]);
			return opt == 'h' ? 0 : 2;
		}
	}
	struct account *c = &phone.cfg;
	if (!config || !load_config(config, c)) {
		LOGE("Check configuration, local IP, server and username");
		return 2;
	}
	int fd = fxs_lock(lock);
	if (fd < 0) {
		LOGE("Cannot acquire FXS line lock: %s", strerror(errno));
		return 1;
	}
	sock = bind_udp(c->local_ip, c->local_port, ifname);
	if (sock < 0) {
		LOGE("Cannot bind SIP socket");
		return 1;
	}
	if (fxs_media_start(&line, dev, sys, c->local_ip, c->rtp_port, ifname, symmetric,
			    c->pcma ? G711_PCMA : G711_PCMU, profile))
		return 1;
	phone.send = send_packet;
	phone.random_hex = random_hex;
	phone.allow_media = allow_media;
	LOGI("SIP listening on %s:%u", c->local_ip, (unsigned)c->local_port);
	run();
	fxs_media_stop(&line);
	unlink(status_path);
	close(sock);
	close(fd);
	return 0;
}
