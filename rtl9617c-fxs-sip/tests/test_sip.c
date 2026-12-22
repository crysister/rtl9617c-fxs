// SPDX-License-Identifier: GPL-2.0-only
/* Host unit tests for sip.c. */
#include <stdio.h>
#include <string.h>

#include "ua.h"

static int failures;

#define CHECK(cond) do { \
	if (!(cond)) { \
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
		failures++; \
	} \
} while (0)

static void test_md5_digest(void)
{
	char hex[33];
	sip_md5_hex("abc", 3, hex);
	CHECK(strcmp(hex, "900150983cd24fb0d6963f7d28e17f72") == 0);
	sip_md5_hex("", 0, hex);
	CHECK(strcmp(hex, "d41d8cd98f00b204e9800998ecf8427e") == 0);

	/* RFC 2617 section 3.5 worked example */
	struct sip_challenge chal;
	CHECK(sip_parse_challenge(
		"Digest realm=\"testrealm@host.com\", qop=\"auth,auth-int\", "
		"nonce=\"dcd98b7102dd2f0e8b11d0f600bfb0c093\", "
		"opaque=\"5ccc069c403ebaf9f0171e9517f40e41\"",
		&chal) == 0);
	CHECK(strcmp(chal.qop, "auth") == 0);
	char auth[1024];
	CHECK(sip_build_auth_value(auth, sizeof(auth), "Mufasa",
				   "Circle Of Life", "GET", "/dir/index.html",
				   &chal, "0a4f113b", 1) > 0);
	CHECK(strstr(auth, "response=\"6629fae49393a05397450978507c4ef1\"") != NULL);
	CHECK(strstr(auth, "nc=00000001") != NULL);
	CHECK(strstr(auth, "opaque=\"5ccc069c403ebaf9f0171e9517f40e41\"") != NULL);

	/* No-qop challenge, stale flag, unsupported algorithm */
	CHECK(sip_parse_challenge(
		"Digest realm=\"ims.example\", nonce=\"abc123\", stale=true",
		&chal) == 0);
	CHECK(chal.stale && chal.qop[0] == '\0');
	CHECK(sip_build_auth_value(auth, sizeof(auth), "u", "p", "REGISTER",
				   "sip:ims.example", &chal, "", 1) > 0);
	CHECK(strstr(auth, "qop=") == NULL);
	CHECK(sip_parse_challenge(
		"Digest realm=\"x\", nonce=\"y\", algorithm=SHA-256",
		&chal) != 0);
	CHECK(sip_parse_challenge("Basic realm=\"x\"", &chal) != 0);
}

static const char *invite_msg =
	"INVITE sip:+862112345678@ims.example SIP/2.0\r\n"
	"Via: SIP/2.0/UDP 10.0.0.2:5060;branch=z9hG4bKabc\r\n"
	"Record-Route: <sip:10.0.0.1;lr>, <sip:10.0.0.254;lr>\r\n"
	"f: \"Caller\" <sip:+8613900000000@ims.example>;tag=ftag1\r\n"
	"t: <sip:+862112345678@ims.example>\r\n"
	"i: callid-1@10.0.0.2\r\n"
	"CSeq: 7 INVITE\r\n"
	"m: <sip:+8613900000000@10.0.0.2:5060>\r\n"
	"c: application/sdp\r\n"
	"l: 138\r\n"
	"\r\n"
	"v=0\r\n"
	"o=- 1 1 IN IP4 10.0.0.2\r\n"
	"s=-\r\n"
	"c=IN IP4 10.0.0.2\r\n"
	"t=0 0\r\n"
	"m=audio 4000 RTP/AVP 8 0 101\r\n"
	"a=rtpmap:101 telephone-event/8000\r\n"
	"a=ptime:20\r\n";

static void test_headers(void)
{
	char method[32], uri[SIP_URI_MAX], val[SIP_HDR_MAX];
	CHECK(sip_status_code(invite_msg) == -1);
	CHECK(sip_request_line(invite_msg, method, sizeof(method),
			       uri, sizeof(uri)) == 0);
	CHECK(strcmp(method, "INVITE") == 0);
	CHECK(strcmp(uri, "sip:+862112345678@ims.example") == 0);

	CHECK(sip_header_get(invite_msg, "from", val, sizeof(val)) == 0);
	char tag[64], u[SIP_URI_MAX], user[128];
	CHECK(sip_header_tag(val, tag, sizeof(tag)) == 0);
	CHECK(strcmp(tag, "ftag1") == 0);
	CHECK(sip_header_uri(val, u, sizeof(u)) == 0);
	CHECK(sip_uri_user(u, user, sizeof(user)) == 0);
	CHECK(strcmp(user, "+8613900000000") == 0);

	CHECK(sip_header_get(invite_msg, "call-id", val, sizeof(val)) == 0);
	CHECK(strcmp(val, "callid-1@10.0.0.2") == 0);
	CHECK(sip_header_get(invite_msg, "x-absent", val, sizeof(val)) != 0);

	unsigned int cseq = 0;
	CHECK(sip_cseq(invite_msg, &cseq, method, sizeof(method)) == 0);
	CHECK(cseq == 7 && strcmp(method, "INVITE") == 0);

	char routes[1024];
	CHECK(sip_route_set(invite_msg, routes, sizeof(routes), true) > 0);
	/* reversed: last Record-Route becomes first Route */
	CHECK(strncmp(routes, "Route: <sip:10.0.0.254;lr>\r\n",
		      strlen("Route: <sip:10.0.0.254;lr>\r\n")) == 0);
	CHECK(strstr(routes, "Route: <sip:10.0.0.1;lr>\r\n") != NULL);

	const char *resp =
		"SIP/2.0 401 Unauthorized\r\n"
		"WWW-Authenticate: Digest realm=\"ims.example\", nonce=\"n1\"\r\n"
		"Content-Length: 0\r\n\r\n";
	CHECK(sip_status_code(resp) == 401);
	CHECK(sip_header_get(resp, "www-authenticate", val, sizeof(val)) == 0);
}

static void test_sdp(void)
{
	size_t len;
	const char *body = sip_body(invite_msg, &len);
	CHECK(body != NULL && *body);
	struct sdp_media m;
	CHECK(sdp_parse_audio(body, &m) == 0);
	CHECK(strcmp(m.ip, "10.0.0.2") == 0);
	CHECK(m.port == 4000);
	CHECK(m.pcma && m.pcmu);
	CHECK(m.ptime_ms == 20);

	char sdp[1024];
	CHECK(sdp_build_audio(sdp, sizeof(sdp), "192.168.1.2", 9000,
			      true, 42, NULL, 0) > 0);
	CHECK(strstr(sdp, "m=audio 9000 RTP/AVP 8 0") != NULL);
	CHECK(sdp_parse_audio(sdp, &m) == 0);
	CHECK(m.pcma && m.pcmu);

	/* media-level c= overrides session-level; G.729-only rejected */
	const char *g729 =
		"v=0\r\no=- 1 1 IN IP4 10.0.0.1\r\ns=-\r\n"
		"c=IN IP4 10.0.0.1\r\nt=0 0\r\n"
		"m=audio 5000 RTP/AVP 18\r\n"
		"c=IN IP4 10.0.0.9\r\n"
		"a=rtpmap:18 G729/8000\r\n";
	CHECK(sdp_parse_audio(g729, &m) != 0);

	CHECK(sip_valid_ipv4("10.1.2.3"));
	CHECK(!sip_valid_ipv4("10.1.2.256"));
	CHECK(!sip_valid_ipv4("ims.example"));
	CHECK(!sip_valid_ipv4("10.1.2"));
}


static struct ua u;
static char previous[SIP_PACKET], last[SIP_PACKET];
static unsigned count;

static void capture(const char *s, struct sip_peer peer)
{
	(void)peer;
	strcpy(previous, last);
	strcpy(last, s);
	count++;
}

static void serial(char *dest)
{
	static unsigned id;
	sprintf(dest, "test%u", ++id);
}

static bool allowed(const char *ip)
{
	return !strcmp(ip, "10.0.0.2");
}

static void setup(void)
{
	memset(&u, 0, sizeof(u));
	u.send = capture;
	u.random_hex = serial;
	u.allow_media = allowed;
	u.cfg = (struct account){
		.local_ip = "10.0.0.1", .local_port = 5060,
		.user = "+862112345678", .auth = "user", .password = "secret",
		.domain = "ims.example", .expires = 300, .rtp_port = 9000,
		.pcma = true, .digit_timeout = 4, .max_digits = 10
	};
	count = 0;
	ua_start(&u);
}

static const char audio[] = "v=0\r\nc=IN IP4 10.0.0.2\r\nm=audio 6000 RTP/AVP 0\r\n";

static void send_response(const char *packet, int code, const char *headers,
			  const char *body, const char *contact)
{
	char via[256], from[256], to[256], id[256], cseq[128], msg[SIP_PACKET];
	CHECK(!sip_header_get(packet, "via", via, sizeof(via)));
	CHECK(!sip_header_get(packet, "from", from, sizeof(from)));
	CHECK(!sip_header_get(packet, "to", to, sizeof(to)));
	CHECK(!sip_header_get(packet, "call-id", id, sizeof(id)));
	CHECK(!sip_header_get(packet, "cseq", cseq, sizeof(cseq)));
	snprintf(msg, sizeof(msg), "SIP/2.0 %d Status\r\nVia: %s\r\nFrom: %s\r\n"
		"To: %s;tag=callee\r\nCall-ID: %s\r\nCSeq: %s\r\n%s%s"
		"Content-Type: application/sdp\r\n"
		"Content-Length: %zu\r\n\r\n%s", code, via, from, to, id, cseq, headers,
		contact, strlen(body), body);
	ua_receive(&u, msg);
}

static void respond(const char *packet, int code, const char *headers, const char *body)
{
	send_response(packet, code, headers, body,
		      "Contact: <sip:callee@10.0.0.2>\r\n");
}

static void respond_no_contact(const char *packet, int code, const char *headers,
			       const char *body)
{
	send_response(packet, code, headers, body, "");
}

static void test_outgoing(void)
{
	setup();
	CHECK(strstr(last, "REGISTER sip:ims.example ") == last);
	ua_tick(&u, 500);
	CHECK(count == 2 && !strcmp(previous, last));
	respond(last, 401, "WWW-Authenticate: Digest realm=\"ims.example\", nonce=\"abc\", qop=\"auth\"\r\n", "");
	CHECK(strstr(last, "Authorization: Digest ") && !strstr(last, "secret"));
	CHECK(strstr(last, "CSeq: 2 REGISTER"));
	respond(previous, 200, "", "");
	CHECK(!u.registrations);
	respond(last, 200, "Expires: 10\r\n", "");
	CHECK(u.registrations == 1 && u.refresh == 8500);
	ua_hook(&u, true);
	ua_digit(&u, '1');
	ua_digit(&u, '2');
	ua_digit(&u, '#');
	CHECK(strstr(last, "INVITE sip:12@ims.example ") == last);
	respond(last, 407, "Proxy-Authenticate: Digest realm=\"ims.example\", nonce=\"xyz\"\r\n", "");
	CHECK(strstr(previous, "ACK ") == previous);
	CHECK(strstr(last, "Proxy-Authorization: Digest ") && strstr(last, "CSeq: 2 INVITE"));
	respond(last, 180, "", "");
	CHECK(u.state == CALLING && u.call.provisional);
	ua_tick(&u, 8500);
	CHECK(strstr(last, "REGISTER ") == last);
	CHECK(u.invite.deadline && u.reg.deadline);
	respond(u.invite.packet, 200, "Record-Route: <sip:10.0.0.2;lr>\r\n", audio);
	CHECK(u.state == ACTIVE && u.call.media.pcmu && !u.call.media.pcma);
	CHECK(strstr(last, "ACK sip:callee@10.0.0.2 ") == last);
	CHECK(strstr(last, "Route: <sip:10.0.0.2;lr>"));
	respond(u.reg.packet, 200, "", "");
	CHECK(u.registrations == 2 && u.state == ACTIVE);
	ua_hook(&u, false);
	CHECK(u.state == IDLE && strstr(last, "BYE sip:callee@10.0.0.2 ") == last);
	ua_shutdown(&u);
	CHECK(strstr(last, "Expires: 0\r\n"));
}

static void test_outgoing_missing_contact(void)
{
	/* 1. Direct B2BUA (e.g. EasyNVR): 200 OK omits Contact and Record-Route. */
	setup();
	respond(last, 200, "Expires: 300\r\n", "");
	CHECK(u.registrations == 1);
	ua_hook(&u, true);
	ua_digit(&u, '1');
	ua_digit(&u, '2');
	ua_digit(&u, '#');
	CHECK(u.state == CALLING && strstr(last, "INVITE sip:12@ims.example ") == last);
	respond_no_contact(u.invite.packet, 180, "", "");
	CHECK(u.state == CALLING && u.call.provisional);
	respond_no_contact(u.invite.packet, 200, "", audio);
	CHECK(u.state == ACTIVE && u.call.media.pcmu && u.error == 0);
	CHECK(strstr(last, "ACK sip:12@ims.example ") == last);
	CHECK(!strstr(last, "Route:"));
	ua_hook(&u, false);
	CHECK(u.state == IDLE && strstr(last, "BYE sip:12@ims.example ") == last);
	CHECK(!strstr(last, "Route:"));

	/* 2. B2BUA behind proxy/SBC: omit Contact, preserve Record-Route (reversed). */
	ua_hook(&u, true);
	ua_digit(&u, '3');
	ua_digit(&u, '4');
	ua_digit(&u, '#');
	CHECK(u.state == CALLING && strstr(last, "INVITE sip:34@ims.example ") == last);
	respond_no_contact(u.invite.packet, 200,
			   "Record-Route: <sip:10.0.0.8;lr>\r\n"
			   "Record-Route: <sip:10.0.0.9;lr>\r\n", audio);
	CHECK(u.state == ACTIVE && u.call.media.pcmu && u.error == 0);
	CHECK(strstr(last, "ACK sip:34@ims.example ") == last);
	CHECK(strstr(last, "Route: <sip:10.0.0.9;lr>\r\nRoute: <sip:10.0.0.8;lr>\r\n"));
	ua_hook(&u, false);
	CHECK(u.state == IDLE && strstr(last, "BYE sip:34@ims.example ") == last);
	CHECK(strstr(last, "Route: <sip:10.0.0.9;lr>\r\nRoute: <sip:10.0.0.8;lr>\r\n"));

	/* 3. Oversized Contact (>= SIP_HDR_MAX, rc == -2) must fail closed with 488. */
	char big_contact[SIP_HDR_MAX + 64];
	char pad[SIP_HDR_MAX];
	memset(pad, 'a', sizeof(pad) - 1);
	pad[sizeof(pad) - 1] = '\0';
	snprintf(big_contact, sizeof(big_contact), "Contact: <sip:%s@10.0.0.2>\r\n", pad);
	ua_hook(&u, true);
	ua_digit(&u, '5');
	ua_digit(&u, '6');
	ua_digit(&u, '#');
	CHECK(u.state == CALLING && strstr(last, "INVITE sip:56@ims.example ") == last);
	send_response(u.invite.packet, 200, "Record-Route: <sip:10.0.0.9;lr>\r\n",
		      audio, big_contact);
	CHECK(u.state == BUSY && u.error == 488);
	CHECK(strstr(previous, "ACK sip:56@ims.example ") == previous);
	CHECK(strstr(last, "BYE sip:56@ims.example ") == last);
	CHECK(!strstr(last, "Route:"));
	ua_hook(&u, false);
	CHECK(u.state == IDLE);

	/* 4. Present but malformed/non-sip Contact must still fail closed with 488. */
	ua_hook(&u, true);
	ua_digit(&u, '7');
	ua_digit(&u, '8');
	ua_digit(&u, '#');
	CHECK(u.state == CALLING && strstr(last, "INVITE sip:78@ims.example ") == last);
	send_response(u.invite.packet, 200, "", audio, "Contact: <tel:12345>\r\n");
	CHECK(u.state == BUSY && u.error == 488);
	CHECK(strstr(previous, "ACK sip:78@ims.example ") == previous);
	CHECK(strstr(last, "BYE sip:78@ims.example ") == last);
	ua_hook(&u, false);
	CHECK(u.state == IDLE);

	/* 5. Missing Contact with overflowing Record-Route (>8 hops) fails closed cleanly. */
	ua_hook(&u, true);
	ua_digit(&u, '9');
	ua_digit(&u, '0');
	ua_digit(&u, '#');
	CHECK(u.state == CALLING && strstr(last, "INVITE sip:90@ims.example ") == last);
	respond_no_contact(u.invite.packet, 200,
			   "Record-Route: <sip:10.0.0.1;lr>\r\n"
			   "Record-Route: <sip:10.0.0.2;lr>\r\n"
			   "Record-Route: <sip:10.0.0.3;lr>\r\n"
			   "Record-Route: <sip:10.0.0.4;lr>\r\n"
			   "Record-Route: <sip:10.0.0.5;lr>\r\n"
			   "Record-Route: <sip:10.0.0.6;lr>\r\n"
			   "Record-Route: <sip:10.0.0.7;lr>\r\n"
			   "Record-Route: <sip:10.0.0.8;lr>\r\n"
			   "Record-Route: <sip:10.0.0.9;lr>\r\n", audio);
	CHECK(u.state == BUSY && u.error == 488);
	CHECK(strstr(previous, "ACK sip:90@ims.example ") == previous);
	CHECK(strstr(last, "BYE sip:90@ims.example ") == last);
	CHECK(!strstr(last, "Route:"));
	ua_hook(&u, false);
	CHECK(u.state == IDLE);
}

static void test_cancel(void)
{
	setup();
	ua_hook(&u, true);
	ua_digit(&u, '3');
	ua_tick(&u, 4000);
	CHECK(u.state == CALLING);
	ua_hook(&u, false);
	CHECK(u.call.cancelling && !u.end.deadline);
	respond(u.invite.packet, 180, "", "");
	CHECK(strstr(last, "CANCEL ") == last && strstr(last, u.invite.branch));
	CHECK(!strstr(last, "tag=callee"));
	respond(last, 200, "", "");
	CHECK(!u.end.deadline && u.state == CALLING);
	respond(u.invite.packet, 200, "", audio);
	CHECK(u.state == IDLE && strstr(previous, "ACK ") == previous && strstr(last, "BYE ") == last);
	respond(u.invite.packet, 200, "", audio);
	CHECK(u.state == IDLE && strstr(last, "ACK ") == last);
	ua_hook(&u, true);
	ua_digit(&u, '5');
	ua_digit(&u, '#');
	respond(u.invite.packet, 180, "", "");
	ua_hook(&u, false);
	respond(u.invite.packet, 487, "", "");
	CHECK(u.state == IDLE && strstr(last, "ACK ") == last);
	unsigned before = count;
	respond(u.invite.packet, 487, "", "");
	CHECK(count == before + 1 && !strcmp(last, previous));
}

static void remote(const char *method, unsigned seq, const char *tag)
{
	char msg[1600];
	snprintf(msg, sizeof(msg),
		"%s sip:+862112345678@ims.example SIP/2.0\r\n"
		"Via: SIP/2.0/UDP 10.0.0.2:5060;branch=z9hG4bKabc\r\n"
		"From: <sip:+8613900000000@ims.example>;tag=ftag1\r\n"
		"To: <sip:+862112345678@ims.example>%s%s\r\n"
		"Call-ID: callid-1@10.0.0.2\r\nCSeq: %u %s\r\nContent-Length: 0\r\n\r\n",
		method, *tag ? ";tag=" : "", tag, seq, method);
	ua_receive(&u, msg);
}

static void test_caller_id(void)
{
	static const char asserted[] =
		"P-Asserted-Identity: <tel:02155550123;phone-context=+86>,"
		"<sip:+862155550123@ims.example>\r\n";
	char msg[SIP_PACKET], number[64];
	const char *from = strstr(invite_msg, "f: ");
	const char *to = strstr(invite_msg, "t: <sip:");
	CHECK(from && to);
	if (!from || !to)
		return;
	snprintf(msg, sizeof(msg), "%.*sFrom: <tel:55551000;phone-context=+86>;tag=ftag1\r\n"
		 "%sP-Called-Party-ID: <sip:3000@ims.example>\r\n%s",
		 (int)(from - invite_msg), invite_msg, asserted, to);
	setup();
	ua_receive(&u, msg);
	CHECK(u.state == RINGING && !strcmp(u.caller, "02155550123"));
	CHECK(!strcmp(u.call.remote, "tel:55551000;phone-context=+86"));
	ua_receive(&u, msg);
	CHECK(u.calls == 1 && !strcmp(u.caller, "02155550123"));
	remote("CANCEL", 7, "");
	CHECK(u.state == IDLE && !*u.caller);

	const char *fallback = "sip:1002@ims.example";
	sip_caller_id("INVITE x SIP/2.0\r\nPrivacy: none\r\n"
		      "P-Asserted-Identity: <sip:2001@ims.example>\r\n"
		      "P-Asserted-Identity: <tel:(010)5555-0123;ext=57>\r\n\r\n",
		      fallback, number, sizeof(number));
	CHECK(!strcmp(number, "01055550123"));
	sip_caller_id("INVITE x SIP/2.0\r\nP-Asserted-Identity: "
		      "\"Caller\" <sip:+12025550123;user=phone@ims.example>\r\n\r\n",
		      fallback, number, sizeof(number));
	CHECK(!strcmp(number, "+12025550123"));
	sip_caller_id("INVITE x SIP/2.0\r\nP-Asserted-Identity: <sip:agent42@ims.example>\r\n\r\n",
		      fallback, number, sizeof(number));
	CHECK(!strcmp(number, "1002"));
	sip_caller_id("INVITE x SIP/2.0\r\n\r\n", "tel:010-55550123;phone-context=+86",
		      number, sizeof(number));
	CHECK(!strcmp(number, "01055550123"));
	sip_caller_id("INVITE x SIP/2.0\r\n\r\n", "sip:192.0.2.10", number, sizeof(number));
	CHECK(!number[0]);
	sip_caller_id("INVITE x SIP/2.0\r\n\r\n", fallback, number, 4);
	CHECK(!number[0]);
	snprintf(msg, sizeof(msg), "INVITE x SIP/2.0\r\n%s\r\n", asserted);
	sip_caller_id(msg, "sip:Anonymous@anonymous.invalid", number, sizeof(number));
	CHECK(!number[0]);
	sip_caller_id(msg, "sip:55550123@anonymous.invalid", number, sizeof(number));
	CHECK(!number[0]);
	snprintf(msg, sizeof(msg), "INVITE x SIP/2.0\r\n%sPrivacy: none\r\n"
		 "privacy: header;id\r\n\r\n", asserted);
	sip_caller_id(msg, fallback, number, sizeof(number));
	CHECK(!number[0]);
}

static void test_incoming(void)
{
	setup();
	ua_receive(&u, invite_msg);
	CHECK(u.state == RINGING && strstr(last, "180 Ringing"));
	ua_receive(&u, invite_msg);
	CHECK(u.calls == 1 && !strcmp(last, previous));
	remote("CANCEL", 6, "");
	CHECK(u.state == RINGING && strstr(last, "481 "));
	remote("CANCEL", 7, "");
	CHECK(u.state == IDLE && strstr(previous, "200 OK") && strstr(last, "487 "));
	ua_receive(&u, invite_msg);
	CHECK(u.state == IDLE && strstr(last, "487 "));
	setup();
	ua_receive(&u, invite_msg);
	ua_hook(&u, true);
	CHECK(u.state == ACTIVE && strstr(last, "m=audio 9000 RTP/AVP 8\r\n"));
	CHECK(!strcmp(u.caller, "+8613900000000"));
	CHECK(strstr(last, "Via: SIP/2.0/UDP ") && strstr(last, "Record-Route: "));
	remote("ACK", 7, "wrong");
	CHECK(u.answer.deadline);
	remote("ACK", 7, u.call.local_tag);
	CHECK(!u.answer.deadline);
	remote("BYE", 8, "wrong");
	CHECK(u.state == ACTIVE && strstr(last, "481 "));
	remote("BYE", 8, u.call.local_tag);
	CHECK(u.state == BUSY && strstr(last, "200 OK"));
	CHECK(!*u.caller);
	ua_hook(&u, false);
	CHECK(u.state == IDLE);
	setup();
	char bad[2048];
	strcpy(bad, invite_msg);
	char *ip = strstr(bad, "c=IN IP4 10.0.0.2");
	if (ip)
		ip[strlen("c=IN IP4 10.0.0.")] = '1';
	ua_receive(&u, bad);
	CHECK(u.state == IDLE && strstr(last, "488 "));
	CHECK(!sip_body("OPTIONS x SIP/2.0\r\nl: 10\r\n\r\n", &(size_t){0}));
	struct sdp_media m;
	CHECK(sdp_parse_audio("c=IN IP4 10.0.0.2\r\nm=audio 4000 RTP/SAVP 8\r\n", &m));
	CHECK(sdp_parse_audio("c=IN IP4 10.0.0.2\r\nm=audio 4000 RTP/AVP 111\r\na=rtpmap:111 PCMA/8000\r\n", &m));
	CHECK(!sdp_parse_audio("c=IN IP4 10.0.0.2\r\nm=audio 4000 RTP/AVP 8\r\na=sendonly\r\n", &m));
	CHECK(!m.send && m.receive);
}

static void test_ims(void)
{
	struct sip_challenge ch;
	char auth[1024];
	CHECK(!sip_parse_challenge("Digest realm=\"ims\", nonce=\"abc\", opaque=\"\"", &ch));
	CHECK(sip_build_auth_value(auth, sizeof(auth), "u", "p", "REGISTER",
				   "sip:ims", &ch, "", 1) > 0);
	CHECK(strstr(auth, "opaque=\"\""));
	size_t len;
	CHECK(sip_body("SIP/2.0 200 OK\r\nl: 0\r\n\r\n\r\n", &len) && !len);
	CHECK(!sip_body("SIP/2.0 200 OK\r\nl: 0\r\nContent-Length: 0\r\n\r\n", &len));
	setup();
	respond(last, 200, "Contact: <sip:other@10.0.0.2>;expires=2\r\n"
		"Contact: <sip:+862112345678@10.0.0.1:5060>;expires=120\r\n"
		"Service-Route: <sip:a;lr>, <sip:b;lr>\r\n", "");
	CHECK(u.expires == 120000 && u.refresh == 96000);
	strcpy(u.cfg.user_agent, "TestPhone/2.0");
	strcpy(u.cfg.immediate, "201|209|220");
	u.cfg.max_digits = 12;
	u.cfg.event_pt = 103;
	ua_hook(&u, true);
	ua_digit(&u, '2');
	ua_digit(&u, '0');
	CHECK(u.state == DIALING);
	ua_digit(&u, '9');
	CHECK(u.state == CALLING && strstr(last, "INVITE sip:209@ims.example"));
	CHECK(strstr(last, "User-Agent: TestPhone/2.0\r\n"));
	CHECK(strstr(last, "Route: <sip:a;lr>\r\nRoute: <sip:b;lr>"));
	CHECK(strstr(last, "a=rtpmap:103 telephone-event/8000"));
	respond(u.invite.packet, 100, "", "");
	CHECK(!u.call.ringback && !u.call.early);
	respond(u.invite.packet, 180, "", "");
	CHECK(u.call.ringback);
	respond(u.invite.packet, 183, "Require: 100rel\r\nRSeq: 13\r\n", audio);
	CHECK(u.call.early && u.call.media.port == 6000);
	CHECK(strstr(last, "PRACK sip:callee@10.0.0.2 ") && strstr(last, "RAck: 13 1 INVITE"));
	respond(u.invite.packet, 183, "Require: 100rel\r\nRSeq: 13\r\n", audio);
	CHECK(!strcmp(last, previous));
	respond(u.prack.packet, 200, "", "");
	CHECK(!u.prack.deadline);
	respond(u.invite.packet, 200, "", "");
	CHECK(u.state == ACTIVE && strstr(last, "CSeq: 1 ACK"));
	ua_hook(&u, false);
	CHECK(strstr(last, "CSeq: 3 BYE"));

	setup();
	respond(last, 503, "", "");
	CHECK(u.switch_peer && !u.reg.deadline && u.refresh > u.now);
	setup();
	ua_tick(&u, 32000);
	CHECK(u.switch_peer && !u.reg.deadline);
}

static void test_renegotiation(void)
{
	setup();
	char buf[2048];
	strcpy(buf, invite_msg);
	char *to = strstr(buf, "t: <sip:");
	CHECK(to);
	if (!to)
		return;
	memcpy(to + 8, "0210000000000", 13);
	ua_receive(&u, buf);
	CHECK(u.state == RINGING);
	ua_hook(&u, true);
	remote("ACK", 7, u.call.local_tag);
	remote("UPDATE", 8, "wrong");
	CHECK(strstr(last, "481 "));
	remote("UPDATE", 8, u.call.local_tag);
	CHECK(strstr(last, "200 OK") && !u.answer.deadline);
	remote("INVITE", 9, u.call.local_tag);
	CHECK(strstr(last, "200 OK") && u.answer.deadline && u.state == ACTIVE);
	remote("ACK", 9, u.call.local_tag);
	CHECK(!u.answer.deadline);
	char saved_tag[80];
	strcpy(saved_tag, u.call.local_tag);
	remote("BYE", 10, saved_tag);
	CHECK(u.state == BUSY);
	remote("BYE", 10, saved_tag);
	CHECK(strstr(last, "200 OK"));
	ua_tick(&u, 32001);
	remote("BYE", 10, saved_tag);
	CHECK(strstr(last, "481 "));
}

static void profile_notify(const char *user, const char *headers, const char *xml)
{
	char request[2048];
	int n = snprintf(request, sizeof(request),
		"NOTIFY sip:%s@10.0.0.1:5060 SIP/2.0\r\n"
		"Via: SIP/2.0/UDP 10.0.0.2:5060;branch=z9hG4bKprofile\r\n"
		"Record-Route: <sip:10.0.0.2:5060;transport=udp;lr>\r\n"
		"Call-ID: profile@ims.example\r\nFrom: <%s>;tag=profile1\r\n"
		"To: <%s>\r\nCSeq: 1 NOTIFY\r\nContact: <sip:profile@10.0.0.2:5060>\r\n"
		"%sContent-Length: %zu\r\n\r\n%s",
		user, u.aor, u.aor, headers, strlen(xml), xml);
	CHECK(n > 0 && (size_t)n < sizeof(request));
	unsigned before = count;
	ua_receive(&u, request);
	CHECK(count == before + 1);
	CHECK(strstr(last, "CSeq: 1 NOTIFY\r\n"));
}

static void test_profile_notify(void)
{
	const char *xml = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\r\n"
		"<simservs><dial-tone-management><dial-tone-pattern>"
		"standard-dial-tone</dial-tone-pattern></dial-tone-management></simservs>";
	const char *headers = "Event: ua-profile\r\nSubscription-State: active\r\n"
		"Content-Type: application/simservs+xml\r\n";
	setup();
	respond(last, 200, "Expires: 300\r\n", "");
	profile_notify(u.cfg.user, headers, xml);
	CHECK(strstr(last, "SIP/2.0 200 OK\r\n") == last);
	CHECK(strstr(last, "To: <sip:+862112345678@ims.example>;tag="));
	CHECK(strstr(last, "Call-ID: profile@ims.example\r\n"));
	CHECK(strstr(last, "Record-Route: <sip:10.0.0.2:5060;transport=udp;lr>\r\n"));
	CHECK(strstr(last, "Content-Length: 0\r\n\r\n"));
	char allow[128];
	CHECK(!sip_header_get(last, "Allow", allow, sizeof(allow)) && strstr(allow, "NOTIFY"));
	CHECK(u.state == IDLE && u.registrations == 1 && u.expires == 300000);
	profile_notify(u.cfg.user, headers, xml);
	CHECK(!strcmp(last, previous));

	ua_receive(&u, invite_msg);
	profile_notify(u.cfg.user, headers, xml);
	CHECK(u.state == RINGING && strstr(last, "200 OK"));
	ua_hook(&u, true);
	int64_t deadline = u.answer.deadline;
	ua_tick(&u, 31000);
	profile_notify(u.cfg.user, "o: ua-profile;id=1\r\nSubscription-State: active;expires=60\r\n"
		       "c: application/simservs+xml; charset=utf-8\r\n",
		       "<simservs xmlns='http://uri.etsi.org/ngn/params/xml/simservs/xcap'>\n"
		       "<dial-tone-management><dial-tone-pattern> standard-dial-tone\n"
		       "</dial-tone-pattern></dial-tone-management></simservs>");
	CHECK(strstr(last, "200 OK") && u.state == ACTIVE && u.answer.deadline == deadline);
	CHECK(u.error == 0 && u.refresh == 240000 && u.call.media.port == 4000);
	profile_notify("2002", headers, xml);
	CHECK(strstr(last, "404 Not Found"));
	profile_notify(u.cfg.user, "Event: ua-profile-other\r\nSubscription-State: active\r\n", xml);
	CHECK(strstr(last, "489 Bad Event"));
	profile_notify(u.cfg.user, "Subscription-State: active\r\n", xml);
	CHECK(strstr(last, "400 Bad Request"));
	profile_notify(u.cfg.user, "Event: ua-profile\r\nSubscription-State: active\r\n"
		       "Content-Type: text/plain\r\n", xml);
	CHECK(strstr(last, "415 Unsupported Media Type"));
	profile_notify(u.cfg.user, headers, "<simservs><!--standard-dial-tone--></simservs>");
	CHECK(strstr(last, "488 Not Acceptable Here"));
	CHECK(u.state == ACTIVE && u.answer.deadline == deadline);
}

static void test_multimedia(void)
{
	const char *offer = "v=0\r\nc=IN IP4 10.0.0.2\r\n"
		"m=video 8000 RTP/AVP 99\r\nc=IN IP4 10.0.0.3\r\n"
		"m=audio 4000 RTP/AVP 8 108\r\na=rtpmap:8 PCMA/8000/1\r\n"
		"a=rtpmap:108 telephone-event/8000\r\na=ptime:30\r\n"
		"m=image 0 udptl t38\r\nc=IN IP4 10.0.0.4\r\na=inactive\r\n";
	struct sdp_media m;
	CHECK(!sdp_parse_audio(offer, &m));
	CHECK(m.send && m.receive && m.pcma && m.event_pt == 108 && m.ptime_ms == 30);
	CHECK(!strcmp(m.ip, "10.0.0.2"));
	char buf[SDP_SIZE];
	CHECK(sdp_build_audio(buf, sizeof(buf), "10.0.0.1", 4000, true, 1, &m, 97) > 0);
	CHECK(strstr(buf, "m=video 0 RTP/AVP 99\r\nm=audio 4000 RTP/AVP 8 108\r\n"));
	CHECK(strstr(buf, "a=sendrecv\r\nm=image 0 udptl t38\r\n"));
	CHECK(!sdp_parse_audio("c=IN IP4 10.0.0.2\r\nm=audio 4000 RTP/AVP 0\r\n"
			       "a=rtpmap:0 PCMU/8000/1\r\na=ptime:10\r\na=recvonly\r\n", &m));
	CHECK(m.send && !m.receive && m.pcmu && m.ptime_ms == 10);
}

int main(void)
{
	test_md5_digest();
	test_headers();
	test_sdp();
	test_outgoing();
	test_outgoing_missing_contact();
	test_cancel();
	test_incoming();
	test_caller_id();
	test_ims();
	test_renegotiation();
	test_profile_notify();
	test_multimedia();
	if (failures) {
		fprintf(stderr, "%d check(s) failed\n", failures);
		return 1;
	}
	printf("test_sip: all checks passed\n");
	return 0;
}
