// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal SIP (RFC 3261) + SDP (RFC 4566) helpers for fxs-sipd:
 * MD5 Digest authentication (RFC 2617/7616, MD5 only), header lookup
 * with compact forms, dialog route-set extraction, and G.711 SDP
 * offer/answer parsing. Pure C11, no heap allocation.
 */
#ifndef FXS_SIP_SIP_H
#define FXS_SIP_SIP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SIP_IP_MAX      64
#define SIP_URI_MAX     256
#define SIP_HDR_MAX     512

/* ---- MD5 / Digest ---------------------------------------------------- */

void sip_md5_hex(const void *data, size_t len, char out[33]);

struct sip_challenge {
	char realm[128];
	char nonce[128];
	char qop[64];		/* "" if absent, else e.g. "auth" */
	char opaque[128];
	char algorithm[32];	/* "" or "MD5" */
	bool stale, has_opaque;
};

/* Parse a WWW-Authenticate / Proxy-Authenticate header value.
 * Returns 0 on success (Digest + MD5/absent algorithm), -1 otherwise. */
int sip_parse_challenge(const char *value, struct sip_challenge *out);

/* Build an Authorization / Proxy-Authorization header *value* (without
 * the header name). nc is the nonce-count (1 for first use). cnonce must
 * be non-empty when the challenge carries qop. Returns length or -1. */
int sip_build_auth_value(char *buf, size_t len, const char *username,
			 const char *password, const char *method,
			 const char *uri, const struct sip_challenge *chal,
			 const char *cnonce, unsigned int nc);

/* ---- Message parsing ------------------------------------------------- */

/* Status code of a response, or -1 if msg is not a response. */
int sip_status_code(const char *msg);

/* Request method + Request-URI. Returns 0 on success. */
int sip_request_line(const char *msg, char *method, size_t method_len,
		     char *uri, size_t uri_len);

/* First header with the given (long) name, case-insensitive, compact
 * forms recognised. Value is trimmed, unfolding not supported.
 * Returns 0 on success, -1 if absent, -2 if too long. */
int sip_header_get(const char *msg, const char *name, char *out, size_t out_len);

/* Extract ;tag= value from a From/To header value. 0 on success. */
int sip_header_tag(const char *value, char *out, size_t out_len);

/* Extract the URI inside <...> of a Contact/From/To value, or the bare
 * URI if there are no angle brackets. 0 on success. */
int sip_header_uri(const char *value, char *out, size_t out_len);

/* User part of a sip:/sips:/tel: URI ("+8621..." etc). 0 on success. */
int sip_uri_user(const char *uri, char *out, size_t out_len);

/* Presentation number for an INVITE from a trusted signalling peer. */
void sip_caller_id(const char *msg, const char *from_uri, char *out, size_t size);

/* Build a dialog route set from all Record-Route headers.
 * reverse=true for a UAC reading a response (RFC 3261 12.1.2),
 * reverse=false for a UAS reading a request (12.1.1).
 * Output is zero or more "Route: <...>\r\n" lines. Returns length. */
int sip_route_set(const char *msg, char *out, size_t out_len, bool reverse);

/* CSeq number + method. Returns 0 on success. */
int sip_cseq(const char *msg, unsigned int *num, char *method, size_t method_len);

/* ---- SDP -------------------------------------------------------------- */

#define SDP_EXTRA_MAX 512
#define SDP_SIZE 1400
struct sdp_media {
	/* Rejected media lines, kept in offer order around the audio stream. */
	char before[SDP_EXTRA_MAX], after[SDP_EXTRA_MAX];
	bool send, receive; /* local perspective */
	int event_pt; /* zero for in-band DTMF */
	char     ip[SIP_IP_MAX];
	uint16_t port;
	bool     pcma;
	bool     pcmu;
	int      ptime_ms;		/* 0 if absent */
};

/* Parse the first audio m= section of an SDP body. 0 on success. */
int sdp_parse_audio(const char *body, struct sdp_media *out);

/* Pass NULL for an offer. An answer selects one offered G.711 codec. */
int sdp_build_audio(char *buf, size_t len, const char *local_ip,
		    uint16_t rtp_port, bool pcma, uint32_t id,
		    const struct sdp_media *offer, int event_pt);

bool sip_valid_ipv4(const char *s);
int sip_param(const char *value, const char *key, char *out, size_t size);
int sip_copy_headers(const char *msg, const char *name, char *buf, size_t size);
const char *sip_body(const char *msg, size_t *length);
bool sip_standard_dial_tone(const char *body);
int sip_service_routes(const char *msg, char *out, size_t size);
int sip_binding_expires(const char *msg, const char *contact, int fallback);
#endif
