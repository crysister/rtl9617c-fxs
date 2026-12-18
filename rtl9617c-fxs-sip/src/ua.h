// SPDX-License-Identifier: GPL-2.0-only
#ifndef FXS_SIP_UA_H
#define FXS_SIP_UA_H
#include "sip.h"

/* One account, one line, multiple trusted UDP peers. All time is
 * monotonic milliseconds supplied by the event loop. */
#define SIP_PACKET 8192
#define SIP_DIGITS 32

enum line_state { IDLE, DIALING, CALLING, RINGING, ACTIVE, BUSY };

struct sip_peer {
	uint32_t ip;
	uint16_t port;
};

struct account {
	char backup_server[128], user_agent[128], immediate[128];
	uint16_t backup_port;
	int event_pt;
	bool preferred_identity;
	char local_ip[16], server[128], proxy[128], domain[128];
	char user[64], auth[192], password[256];
	uint16_t local_port, server_port, proxy_port, rtp_port;
	int expires, keepalive, digit_timeout, max_digits;
	bool pcma;
};

struct transaction {
	struct sip_peer peer;
	char packet[SIP_PACKET];
	char branch[128];
	unsigned seq;
	int interval;
	int64_t retry, deadline;
};

struct dialog {
	struct sip_peer peer;
	char initial_routes[1024];
	bool ringback, early;
	char early_tag[80];
	unsigned rseq, local_seq, remote_seq, answer_seq;
	char id[192], local_tag[80], remote_tag[80];
	char local[SIP_URI_MAX], remote[SIP_URI_MAX], target[SIP_URI_MAX];
	char routes[1024];
	char request[SIP_PACKET];
	char branch[128];
	unsigned seq;
	bool incoming, challenged, provisional, cancelling;
	int64_t timeout;
	struct sdp_media media;
};

struct ua {
	struct account cfg;
	void (*send)(const char *packet, struct sip_peer dest);
	struct sip_peer peer, source;
	char service_routes[1024];
	bool switch_peer;
	void (*random_hex)(char *dest);
	bool (*allow_media)(const char *ip);
	int64_t now;
	char aor[SIP_URI_MAX], contact[128], reg_id[64], reg_tag[32];
	struct transaction reg, invite, end, answer, prack;
	struct sip_challenge challenge;
	unsigned nonce_count, failures;
	bool have_auth, proxy_auth, challenged;
	int64_t refresh, expires, options;
	int error;
	unsigned registrations, calls;
	struct dialog call;
	enum line_state state;
	bool offhook;
	char digits[SIP_DIGITS + 1], last_dialed[SIP_DIGITS + 1], caller[64];
	int64_t dial_timeout;
	/* Replay final responses to duplicate UDP requests without ringing twice. */
	struct transaction final;
	char final_id[192], final_method[16];
	/* INVITE retransmissions can outlive the dialog, including after CANCEL. */
	struct transaction ack;
	char ack_id[192], ack_tag[80];
	int ack_code;
	/* Keep the last profile response tag independent of call transactions. */
	struct {
		char id[192], branch[128], tag[32];
		unsigned seq;
		int64_t deadline;
	} notify;
};

void ua_start(struct ua *u);
void ua_tick(struct ua *u, int64_t now);
void ua_receive(struct ua *u, const char *msg);
void ua_hook(struct ua *u, bool offhook);
void ua_digit(struct ua *u, char digit);
void ua_shutdown(struct ua *u);
#endif
