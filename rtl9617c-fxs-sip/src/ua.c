// SPDX-License-Identifier: GPL-2.0-only
/* SIP signalling only. The Linux adapter owns the sockets and FXS hardware. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ua.h"

struct message {
	char uri[SIP_URI_MAX], id[192], method[16], from[SIP_HDR_MAX], to[SIP_HDR_MAX];
	char from_tag[80], to_tag[80], branch[128];
	unsigned seq;
	int code;
	const char *raw, *body;
};

static bool parse(struct message *m, const char *raw)
{
	char via[SIP_HDR_MAX], method[16];
	m->raw = raw;
	m->body = strstr(raw, "\r\n\r\n");
	if (m->body)
		m->body += 4;
	if (!m->body || sip_header_get(raw, "Call-ID", m->id, sizeof(m->id)) || !m->id[0] ||
	    sip_header_get(raw, "Via", via, sizeof(via)) ||
	    sip_param(via, "branch", m->branch, sizeof(m->branch)) ||
	    sip_header_get(raw, "From", m->from, sizeof(m->from)) ||
	    sip_header_tag(m->from, m->from_tag, sizeof(m->from_tag)) ||
	    sip_header_get(raw, "To", m->to, sizeof(m->to)) || !m->to[0] ||
	    sip_cseq(raw, &m->seq, m->method, sizeof(m->method)))
		return false;
	(void)sip_header_tag(m->to, m->to_tag, sizeof(m->to_tag));
	m->code = sip_status_code(raw);
	return m->code > 0 ||
	       (!sip_request_line(raw, method, sizeof(method), m->uri, sizeof(m->uri)) &&
		!strcmp(method, m->method));
}

static void branch(struct ua *u, char *out)
{
	strcpy(out, "z9hG4bK");
	u->random_hex(out + 7);
}

static void transmit(struct ua *u, struct transaction *t, int timeout)
{
	u->send(t->packet, t->peer);
	t->interval = 500;
	t->retry = u->now + t->interval;
	t->deadline = u->now + timeout;
}

static void retry(struct ua *u, struct transaction *t)
{
	if (t->deadline && t->retry && u->now >= t->retry) {
		u->send(t->packet, t->peer);
		if (t->interval < 4000)
			t->interval *= 2;
		t->retry = u->now + t->interval;
	}
}

static bool matches(const struct transaction *t, const struct message *m)
{
	return t->deadline && t->seq == m->seq && !strcmp(t->branch, m->branch);
}

static int build_auth(struct ua *u, char *dst, size_t size, bool proxy,
		      const char *method, const char *uri, const struct sip_challenge *ch,
		      unsigned count)
{
	char value[1280], cnonce[32];
	u->random_hex(cnonce);
	if (sip_build_auth_value(value, sizeof(value), u->cfg.auth, u->cfg.password,
				 method, uri, ch, cnonce, count) < 0)
		return -1;
	int n = snprintf(dst, size, "%sAuthorization: %s\r\n", proxy ? "Proxy-" : "", value);
	return n < 0 || (size_t)n >= size ? -1 : 0;
}

static bool challenge(struct ua *u, const struct message *m, struct sip_challenge *ch)
{
	char val[1024];
	const char *name = m->code == 407 ? "Proxy-Authenticate" : "WWW-Authenticate";
	return (m->code == 401 || m->code == 407) && u->cfg.password[0] &&
	       !sip_header_get(m->raw, name, val, sizeof(val)) &&
	       !sip_parse_challenge(val, ch);
}

static int request(struct ua *u, struct transaction *t, const char *method,
		   const char *uri, const char *id, const char *from, const char *tag,
		   const char *to, const char *remote_tag, const char *extra, const char *body)
{
	bool initial = !strcmp(method, "INVITE") || !strcmp(method, "CANCEL") ||
		       (!strcmp(method, "ACK") && !strcmp(t->branch, u->invite.branch));
	const char *route = initial ? u->call.initial_routes :
			    !strcmp(method, "OPTIONS") ? u->service_routes : "";
	char identity[320] = "";
	if (u->cfg.preferred_identity && !strcmp(method, "INVITE"))
		snprintf(identity, sizeof(identity), "P-Preferred-Identity: <%s>\r\n", u->aor);
	int n = snprintf(t->packet, sizeof(t->packet),
		"%s %s SIP/2.0\r\nVia: SIP/2.0/UDP %s:%u;branch=%s;rport\r\n"
		"Max-Forwards: 70\r\nFrom: <%s>;tag=%s\r\nTo: <%s>%s%s\r\n"
		"Call-ID: %s\r\nCSeq: %u %s\r\nContact: <%s>\r\n"
		"User-Agent: %s\r\n%s%s%s%sContent-Length: %zu\r\n\r\n%s",
		method, uri, u->cfg.local_ip, (unsigned)u->cfg.local_port, t->branch,
		from, tag, to, *remote_tag ? ";tag=" : "", remote_tag, id, t->seq, method,
		u->contact, u->cfg.user_agent, route, identity, extra, *body ? "Content-Type: application/sdp\r\n" : "",
		strlen(body), body);
	return n > 0 && (size_t)n < sizeof(t->packet) ? 0 : -1;
}

static void reg_failed(struct ua *u, int code)
{
	u->reg.deadline = 0;
	u->switch_peer = code == 408 || (code >= 500 && code < 600);
	u->error = code;
	u->have_auth = false;
	if (u->failures < 6)
		u->failures++;
	u->refresh = u->now + (5000 << (u->failures - 1));
}

static void registration(struct ua *u, int expires)
{
	char uri[SIP_URI_MAX], extra[1536], auth[1400] = "";
	snprintf(uri, sizeof(uri), "sip:%s", u->cfg.domain);
	if (u->have_auth && build_auth(u, auth, sizeof(auth), u->proxy_auth,
				       "REGISTER", uri, &u->challenge, ++u->nonce_count)) {
		reg_failed(u, 401);
		return;
	}
	snprintf(extra, sizeof(extra), "Expires: %d\r\n%s", expires, auth);
	u->reg.peer = u->peer;
	branch(u, u->reg.branch);
	u->reg.seq++;
	if (request(u, &u->reg, "REGISTER", uri, u->reg_id, u->aor, u->reg_tag,
		    u->aor, "", extra, "")) {
		reg_failed(u, 500);
		return;
	}
	transmit(u, &u->reg, 32000);
}

static void reg_response(struct ua *u, const struct message *m)
{
	if (!matches(&u->reg, m) || strcmp(m->id, u->reg_id) ||
	    strcmp(m->from_tag, u->reg_tag) || m->code < 200)
		return;
	u->reg.deadline = 0;
	if (m->code < 300) {
		int secs = sip_binding_expires(m->raw, u->contact, u->cfg.expires);
		char routes[sizeof(u->service_routes)];
		if (secs <= 0 || sip_service_routes(m->raw, routes, sizeof(routes)) < 0) {
			reg_failed(u, 500);
			return;
		}
		strcpy(u->service_routes, routes);
		u->refresh = u->now + secs * 800;
		u->expires = u->now + secs * 1000;
		u->options = u->now + u->cfg.keepalive * 1000;
		u->error = 0;
		u->failures = 0;
		u->registrations++;
		return;
	}
	struct sip_challenge ch;
	if (!u->challenged && challenge(u, m, &ch)) {
		u->challenged = true;
		u->proxy_auth = m->code == 407;
		u->have_auth = true;
		u->challenge = ch;
		u->nonce_count = 0;
		registration(u, u->cfg.expires);
		return;
	}
	char val[24];
	if (m->code == 423 && !sip_header_get(m->raw, "Min-Expires", val, sizeof(val))) {
		long secs = strtol(val, NULL, 10);
		if (secs > u->cfg.expires && secs <= 86400) {
			u->cfg.expires = (int)secs;
			registration(u, u->cfg.expires);
			return;
		}
	}
	reg_failed(u, m->code);
}

static void finish(struct ua *u, int code)
{
	u->state = u->offhook ? BUSY : IDLE;
	u->invite.deadline = u->answer.deadline = u->prack.deadline = 0;
	memset(&u->call, 0, sizeof(u->call));
	u->caller[0] = 0;
	u->digits[0] = 0;
	if (code)
		u->error = code;
}

static void invite(struct ua *u, const char *auth)
{
	struct dialog *d = &u->call;
	char body[SDP_SIZE], extra[1500];
	snprintf(extra, sizeof(extra), "Supported: 100rel\r\n%s", auth);
	branch(u, u->invite.branch);
	u->invite.peer = d->peer;
	u->invite.seq = d->seq = ++d->local_seq;
	d->rseq = 0;
	d->early = d->ringback = false;
	u->prack.deadline = 0;
	if (sdp_build_audio(body, sizeof(body), u->cfg.local_ip, u->cfg.rtp_port,
			    u->cfg.pcma, (uint32_t)u->now, NULL, u->cfg.event_pt) < 0 ||
	    request(u, &u->invite, "INVITE", d->remote, d->id, d->local, d->local_tag,
		    d->remote, "", extra, body)) {
		finish(u, 500);
		return;
	}
	d->provisional = false;
	transmit(u, &u->invite, 32000);
}

static void dial(struct ua *u)
{
	struct dialog *d = &u->call;
	memset(d, 0, sizeof(*d));
	d->peer = u->peer;
	strcpy(d->initial_routes, u->service_routes);
	u->random_hex(d->id);
	u->random_hex(d->local_tag);
	strcpy(d->local, u->aor);
	snprintf(d->remote, sizeof(d->remote), "sip:%s@%s", u->digits, u->cfg.domain);
	strcpy(u->last_dialed, u->digits);
	u->state = CALLING;
	u->calls++;
	invite(u, "");
}

static void end_call(struct ua *u, bool cancel)
{
	struct dialog *d = &u->call;
	struct transaction *t = &u->end;
	if (cancel)
		strcpy(t->branch, u->invite.branch);
	else
		branch(u, t->branch);
	t->peer = d->peer;
	t->seq = cancel ? d->seq : ++d->local_seq;
	if (!request(u, t, cancel ? "CANCEL" : "BYE", cancel ? d->remote : d->target,
		     d->id, d->local, d->local_tag, d->remote,
		     cancel ? "" : d->remote_tag, cancel ? "" : d->routes, ""))
		transmit(u, t, 16000);
}

static bool media(struct ua *u, const struct message *m, struct sdp_media *out)
{
	char type[128];
	return !sip_header_get(m->raw, "Content-Type", type, sizeof(type)) &&
	       !strncasecmp(type, "application/sdp", 15) &&
	       (!type[15] || type[15] == ';') &&
	       !sdp_parse_audio(m->body, out) &&
	       (u->allow_media(out->ip) ||
		(!strcmp(out->ip, "0.0.0.0") && u->state == ACTIVE));
}

static bool target(const struct message *m, struct dialog *d, bool reverse,
		   bool allow_missing_contact)
{
	char h[SIP_HDR_MAX];
	int rc = sip_header_get(m->raw, "Contact", h, sizeof(h));
	if (rc == 0) {
		if (sip_header_uri(h, d->target, sizeof(d->target)) ||
		    strncasecmp(d->target, "sip:", 4) ||
		    strpbrk(d->target, " \t\r\n"))
			return false;
	} else if (rc == -1 && allow_missing_contact) {
		/*
		 * Some B2BUAs (e.g. EasyNVR) answer an outgoing INVITE with
		 * 200 OK + SDP but omit Contact. Fall back to the remote URI
		 * only when Contact is truly absent (-1, not malformed or
		 * oversized -2), while preserving any valid Record-Route set
		 * per RFC 3261 §12.1.2 (fail closed on overflow).
		 */
		if (strncasecmp(d->remote, "sip:", 4) ||
		    strpbrk(d->remote, " \t\r\n"))
			return false;
		strcpy(d->target, d->remote);
	} else {
		return false;
	}
	return sip_route_set(m->raw, d->routes, sizeof(d->routes), reverse) >= 0;
}

/* A reliable provisional response has its own sequence space (RFC 3262).
 * PRACK must not change the CSeq used by CANCEL or the final ACK. */
static void provisional(struct ua *u, const struct message *m)
{
	struct dialog *d = &u->call;
	bool first = !d->provisional;
	if (first) {
		d->provisional = true;
		u->invite.retry = 0;
		u->invite.deadline = u->now + 90000;
	}
	if (m->code > 100 && m->to_tag[0]) {
		char value[32];
		if (!sip_header_get(m->raw, "RSeq", value, sizeof(value))) {
			unsigned long n = strtoul(value, NULL, 10);
			if (!n || n > 2147483647UL || value[strspn(value, "0123456789")])
				return;
			if (n == d->rseq) {
				if (!strcmp(d->early_tag, m->to_tag))
					u->send(u->prack.packet, u->prack.peer);
				return;
			}
			if ((d->rseq && (n != d->rseq + 1 || strcmp(d->early_tag, m->to_tag))) ||
			    !target(m, d, true, false))
				return;
			char extra[1200];
			snprintf(extra, sizeof(extra), "%sRAck: %lu %u INVITE\r\n", d->routes, n, d->seq);
			struct transaction *t = &u->prack;
			t->peer = d->peer;
			t->seq = ++d->local_seq;
			branch(u, t->branch);
			if (request(u, t, "PRACK", d->target, d->id, d->local, d->local_tag,
				    d->remote, m->to_tag, extra, ""))
				return;
			d->rseq = (unsigned)n;
			strcpy(d->early_tag, m->to_tag);
			transmit(u, t, 32000);
		}
	}
	if (d->cancelling) {
		if (first) {
			end_call(u, true);
			u->invite.deadline = u->now + 32000;
		}
		return;
	}
	if (m->code == 180)
		d->ringback = true;
	struct sdp_media offer;
	if ((m->code == 183 || m->code == 180) && m->to_tag[0] && media(u, m, &offer)) {
		d->media = offer;
		d->early = true;
		strcpy(d->early_tag, m->to_tag);
	}
}

static void invite_response(struct ua *u, const struct message *m)
{
	struct dialog *d = &u->call;
	if (u->source.ip == u->ack.peer.ip && u->now < u->ack.deadline && matches(&u->ack, m) &&
	    !strcmp(m->id, u->ack_id) && !strcmp(m->to_tag, u->ack_tag) &&
	    m->code == u->ack_code) {
		u->send(u->ack.packet, u->ack.peer);
		return;
	}
	if (u->source.ip != d->peer.ip || u->state != CALLING || d->incoming || strcmp(m->id, d->id) || strcmp(m->from_tag, d->local_tag) ||
	    m->seq != u->invite.seq || strcmp(m->branch, u->invite.branch))
		return;
	if (m->code < 200) {
		provisional(u, m);
		return;
	}
	u->prack.deadline = 0;
	if (!m->to_tag[0])
		return;
	bool success = m->code < 300;
	bool routed = success && target(m, d, true, true);
	struct transaction ack = { .seq = d->seq };
	if (success)
		branch(u, ack.branch);
	else
		strcpy(ack.branch, u->invite.branch);
	if (!request(u, &ack, "ACK", routed ? d->target : d->remote, d->id,
		     d->local, d->local_tag, d->remote, m->to_tag,
		     routed ? d->routes : "", "")) {
		u->send(ack.packet, d->peer);
		u->ack.peer = d->peer;
		/* The response matches the original INVITE branch, while a
		 * successful ACK itself uses a new branch on the wire. */
		strcpy(u->ack.packet, ack.packet);
		strcpy(u->ack.branch, m->branch);
		strcpy(u->ack_id, m->id);
		strcpy(u->ack_tag, m->to_tag);
		u->ack_code = m->code;
		u->ack.seq = m->seq;
		u->ack.deadline = u->now + 32000;
	}
	if (d->cancelling)
		u->end.deadline = 0;
	if (!success) {
		struct sip_challenge ch;
		char auth[1400];
		if (!d->cancelling && !d->challenged && challenge(u, m, &ch) &&
		    !build_auth(u, auth, sizeof(auth), m->code == 407, "INVITE", d->remote, &ch, 1)) {
			d->challenged = true;
			invite(u, auth);
		} else {
			finish(u, d->cancelling ? 0 : m->code);
		}
		return;
	}
	strcpy(d->remote_tag, m->to_tag);
	bool previous = d->early && !*m->body && !strcmp(d->early_tag, m->to_tag);
	if (!routed || d->cancelling || (!previous && !media(u, m, &d->media))) {
		/* A 2xx can race CANCEL. It still establishes a dialog. */
		if (!routed) {
			strcpy(d->target, d->remote);
			d->routes[0] = 0;
		}
		end_call(u, false);
		finish(u, d->cancelling ? 0 : 488);
		return;
	}
	if (d->media.event_pt != u->cfg.event_pt)
		d->media.event_pt = 0;
	u->state = ACTIVE;
	u->invite.retry = 0;
	u->invite.deadline = 0;
	u->error = 0;
}

static bool reply(struct ua *u, const struct message *m, int code, const char *reason,
		  const char *tag, const char *body)
{
	char via[2048], rr[1024] = "", buf[SIP_PACKET];
	bool incoming = !strcmp(m->method, "INVITE");
	bool profile = !strcmp(m->method, "NOTIFY");
	if (sip_copy_headers(m->raw, "Via", via, sizeof(via)) <= 0 ||
	    ((incoming || (profile && code == 200)) &&
	     sip_copy_headers(m->raw, "Record-Route", rr, sizeof(rr)) < 0))
		return false;
	char temp[32];
	if (m->to_tag[0])
		tag = "";
	else if (!tag) {
		u->random_hex(temp);
		tag = temp;
	}
	int n = snprintf(buf, sizeof(buf),
		"SIP/2.0 %d %s\r\n%s%sFrom: %s\r\nTo: %s%s%s\r\nCall-ID: %s\r\n"
		"CSeq: %u %s\r\nContact: <%s>\r\nAllow: INVITE, ACK, BYE, CANCEL, OPTIONS, UPDATE, PRACK, NOTIFY\r\n"
		"%s%sContent-Length: %zu\r\n\r\n%s",
		code, reason, via, rr, m->from, m->to, *tag ? ";tag=" : "", tag, m->id,
		m->seq, m->method, u->contact,
		profile && code == 415 ? "Accept: application/simservs+xml\r\n" : "",
		*body ? "Content-Type: application/sdp\r\n" : "",
		strlen(body), body);
	if (n <= 0 || (size_t)n >= sizeof(buf))
		return false;
	struct sip_peer dest = m->raw == u->call.request ? u->call.peer : u->source;
	u->send(buf, dest);
	if (incoming && code == 200) {
		u->answer.peer = dest;
		u->call.answer_seq = m->seq;
		strcpy(u->answer.packet, buf);
		u->answer.deadline = u->now + 32000;
		u->answer.retry = u->now + 500;
		u->answer.interval = 500;
	} else if ((incoming && code >= 300) || (!strcmp(m->method, "BYE") && code == 200)) {
		strcpy(u->final.packet, buf);
		strcpy(u->final_id, m->id);
		strcpy(u->final_method, m->method);
		strcpy(u->final.branch, m->branch);
		u->final.seq = m->seq;
		u->final.deadline = u->now + 32000;
	}
	return true;
}

/* Match the registered Contact user or the exact public number. A local
 * presentation number in To need not be identical to the Request-URI. */
static bool ours(const char *uri, const char *account)
{
	char user[96];
	if (strncasecmp(uri, "sip:", 4) && strncasecmp(uri, "tel:", 4))
		return false;
	if (!sip_uri_user(uri, user, sizeof(user)))
		user[strcspn(user, ";")] = 0;
	else
		return false;
	if (!strcmp(user, account))
		return true;
	if (!strncmp(account, "+86", 3) && !account[3 + strspn(account + 3, "0123456789")])
		return (!strncmp(user, "0086", 4) && !strcmp(user + 4, account + 3)) ||
		       (user[0] == '0' && !strcmp(user + 1, account + 3)) ||
		       !strcmp(user, account + 3);
	return false;
}

static bool header_token(const char *value, const char *token)
{
	size_t n = strlen(token);
	if (strncasecmp(value, token, n))
		return false;
	value += n;
	value += strspn(value, " \t");
	return !*value || *value == ';';
}

/* Some IMS peers deliver a standalone profile immediately after REGISTER.
 * A standard tone is already supplied by the local FXS configuration. */
static void incoming_notify(struct ua *u, const struct message *m)
{
	char to[SIP_URI_MAX], event[SIP_HDR_MAX], state[SIP_HDR_MAX], type[SIP_HDR_MAX];
	if (!ours(m->uri, u->cfg.user) || sip_header_uri(m->to, to, sizeof(to)) ||
	    !ours(to, u->cfg.user)) {
		reply(u, m, 404, "Not Found", NULL, "");
		return;
	}
	if (sip_header_get(m->raw, "Event", event, sizeof(event)) || !event[0] ||
	    sip_header_get(m->raw, "Subscription-State", state, sizeof(state)) || !state[0]) {
		reply(u, m, 400, "Bad Request", NULL, "");
		return;
	}
	if (!header_token(event, "ua-profile")) {
		reply(u, m, 489, "Bad Event", NULL, "");
		return;
	}
	if (m->to_tag[0] || !header_token(state, "active")) {
		reply(u, m, 481, "Subscription Does Not Exist", NULL, "");
		return;
	}
	if (sip_header_get(m->raw, "Content-Type", type, sizeof(type)) ||
	    !header_token(type, "application/simservs+xml")) {
		reply(u, m, 415, "Unsupported Media Type", NULL, "");
		return;
	}
	if (!sip_standard_dial_tone(m->body)) {
		reply(u, m, 488, "Not Acceptable Here", NULL, "");
		return;
	}
	/* Rebuild the same response on UDP retransmission without evicting a
	 * cached BYE or INVITE response, or allocating another packet buffer. */
	if (u->now >= u->notify.deadline || u->notify.seq != m->seq ||
	    strcmp(u->notify.id, m->id) || strcmp(u->notify.branch, m->branch)) {
		strcpy(u->notify.id, m->id);
		strcpy(u->notify.branch, m->branch);
		u->notify.seq = m->seq;
		u->notify.deadline = u->now + 32000;
		u->random_hex(u->notify.tag);
	}
	reply(u, m, 200, "OK", u->notify.tag, "");
}

static void refresh_call(struct ua *u, const struct message *m)
{
	struct dialog *d = &u->call;
	bool reinvite = !strcmp(m->method, "INVITE");
	if (u->state != ACTIVE || strcmp(m->id, d->id) ||
	    strcmp(m->to_tag, d->local_tag) || strcmp(m->from_tag, d->remote_tag)) {
		reply(u, m, 481, "Call/Transaction Does Not Exist", NULL, "");
		return;
	}
	if (reinvite && m->seq == d->answer_seq && !strcmp(m->branch, d->branch)) {
		u->send(u->answer.packet, u->source);
		return;
	}
	if (m->seq <= d->remote_seq || u->answer.deadline) {
		reply(u, m, 491, "Request Pending", NULL, "");
		return;
	}
	char body[SDP_SIZE] = "", contact[SIP_HDR_MAX], uri[SIP_URI_MAX] = "";
	struct sdp_media offer = d->media;
	if ((*m->body && !media(u, m, &offer)) ||
	    (!sip_header_get(m->raw, "Contact", contact, sizeof(contact)) &&
	     (sip_header_uri(contact, uri, sizeof(uri)) || strncasecmp(uri, "sip:", 4))) ||
	    ((reinvite || *m->body) && sdp_build_audio(body, sizeof(body), u->cfg.local_ip,
		u->cfg.rtp_port, u->cfg.pcma, (uint32_t)u->now, &offer, u->cfg.event_pt) < 0)) {
		reply(u, m, 488, "Not Acceptable Here", NULL, "");
		return;
	}
	if (!reply(u, m, 200, "OK", NULL, body))
		return;
	d->remote_seq = m->seq;
	if (reinvite)
		strcpy(d->branch, m->branch);
	if (uri[0])
		strcpy(d->target, uri);
	d->media = offer;
}

static void incoming_invite(struct ua *u, const struct message *m)
{
	struct dialog *d = &u->call;
	if (!m->to_tag[0] && d->incoming && !strcmp(m->id, d->id) && !strcmp(m->from_tag, d->remote_tag) &&
	    m->seq == d->seq && !strcmp(m->branch, d->branch)) {
		if (u->state == ACTIVE)
			u->send(u->answer.packet, u->source);
		else
			reply(u, m, 180, "Ringing", d->local_tag, "");
		return;
	}
	if (m->to_tag[0]) {
		refresh_call(u, m);
		return;
	}
	if (u->state != IDLE || u->offhook) {
		reply(u, m, 486, "Busy Here", NULL, "");
		return;
	}
	if (sip_header_uri(m->to, d->local, sizeof(d->local)) ||
	    (!ours(m->uri, u->cfg.user) && !ours(d->local, u->cfg.user))) {
		reply(u, m, 404, "Not Found", NULL, "");
		return;
	}
	if (sip_header_uri(m->from, d->remote, sizeof(d->remote)) || !target(m, d, false, false) ||
	    !media(u, m, &d->media)) {
		reply(u, m, 488, "Not Acceptable Here", NULL, "");
		return;
	}
	u->random_hex(d->local_tag);
	if (!reply(u, m, 180, "Ringing", d->local_tag, ""))
		return;
	strcpy(d->remote_tag, m->from_tag);
	strcpy(d->id, m->id);
	strcpy(d->branch, m->branch);
	strcpy(d->request, m->raw);
	d->peer = u->source;
	d->remote_seq = d->seq = m->seq;
	d->incoming = true;
	d->timeout = u->now + 90000;
	sip_caller_id(m->raw, d->remote, u->caller, sizeof(u->caller));
	u->state = RINGING;
	u->calls++;
}

static void ringing_reply(struct ua *u, int code, const char *reason)
{
	struct message m = {0};
	struct dialog *d = &u->call;
	char sdp[SDP_SIZE] = "";
	if (parse(&m, d->request) &&
	    (code != 200 || sdp_build_audio(sdp, sizeof(sdp), u->cfg.local_ip, u->cfg.rtp_port,
					      u->cfg.pcma, (uint32_t)u->now, &d->media, u->cfg.event_pt) > 0) &&
	    reply(u, &m, code, reason, d->local_tag, sdp) && code == 200) {
		u->state = ACTIVE;
		u->error = 0;
		return;
	}
	finish(u, 0);
}

void ua_receive(struct ua *u, const char *msg)
{
	struct message m = {0};
	size_t len;
	const char *body = sip_body(msg, &len);
	if (!body || (size_t)(body - msg) + len >= SIP_PACKET)
		return;
	char bounded[SIP_PACKET];
	if (body[len]) {
		size_t used = (size_t)(body - msg) + len;
		memcpy(bounded, msg, used);
		bounded[used] = 0;
		msg = bounded;
	}
	if (!parse(&m, msg))
		return;
	struct dialog *d = &u->call;
	if (m.code > 0) {
		/* Alternate source ports may be allowed. Keep challenges bound
		 * to the IP of the outstanding client transaction. */
		if (!strcmp(m.method, "REGISTER") && u->source.ip != u->reg.peer.ip)
			return;
		if (!strcmp(m.method, "INVITE") && u->source.ip != u->invite.peer.ip &&
		    u->source.ip != u->ack.peer.ip)
			return;
		if (!strcmp(m.method, "REGISTER"))
			reg_response(u, &m);
		else if (!strcmp(m.method, "PRACK") && m.code >= 200 &&
			 !strcmp(m.id, d->id) && matches(&u->prack, &m))
			u->prack.deadline = 0;
		else if (!strcmp(m.method, "INVITE"))
			invite_response(u, &m);
		else if (m.code >= 200 && matches(&u->end, &m) &&
			 (!strcmp(m.method, "BYE") || !strcmp(m.method, "CANCEL"))) {
			char id[192], method[16];
			if (!sip_header_get(u->end.packet, "Call-ID", id, sizeof(id)) &&
			    !strcmp(id, m.id) && !sip_cseq(u->end.packet, NULL, method, sizeof(method)) &&
			    !strcmp(m.method, method))
				u->end.deadline = 0;
		}
		return;
	}
	bool same = d->id[0] && !strcmp(m.id, d->id) && !strcmp(m.from_tag, d->remote_tag);
	bool in_dialog = same && !strcmp(m.to_tag, d->local_tag) && u->state == ACTIVE;
	if (u->now < u->final.deadline && matches(&u->final, &m) &&
	    !strcmp(u->final_id, m.id) && !strcmp(m.method, u->final_method)) {
		u->send(u->final.packet, u->source);
	} else if (!strcmp(m.method, "INVITE")) {
		incoming_invite(u, &m);
	} else if (!strcmp(m.method, "ACK")) {
		if (in_dialog && u->answer.deadline && m.seq == d->answer_seq) {
			u->answer.deadline = 0;
			struct sdp_media answer;
			if (*m.body && media(u, &m, &answer))
				d->media = answer;
		}
	} else if (!strcmp(m.method, "UPDATE")) {
		refresh_call(u, &m);
	} else if (!strcmp(m.method, "CANCEL") && same && u->state == RINGING &&
		   m.seq == d->seq && !strcmp(m.branch, d->branch)) {
		reply(u, &m, 200, "OK", d->local_tag, "");
		ringing_reply(u, 487, "Request Terminated");
	} else if (!strcmp(m.method, "BYE") && in_dialog && (!d->remote_seq || m.seq > d->remote_seq)) {
		reply(u, &m, 200, "OK", NULL, "");
		finish(u, 0);
	} else if (!strcmp(m.method, "OPTIONS")) {
		reply(u, &m, 200, "OK", NULL, "");
	} else if (!strcmp(m.method, "NOTIFY")) {
		incoming_notify(u, &m);
	} else if (!strcmp(m.method, "BYE") || !strcmp(m.method, "CANCEL")) {
		reply(u, &m, 481, "Call/Transaction Does Not Exist", NULL, "");
	} else {
		reply(u, &m, 405, "Method Not Allowed", NULL, "");
	}
}

void ua_hook(struct ua *u, bool offhook)
{
	if (u->offhook == offhook)
		return;
	u->offhook = offhook;
	if (offhook) {
		if (u->state == RINGING)
			ringing_reply(u, 200, "OK");
		else if (u->state == IDLE) {
			u->state = DIALING;
			u->dial_timeout = u->now + 30000;
		}
		return;
	}
	if (u->state == CALLING) {
		if (!u->call.cancelling && u->call.provisional) {
			end_call(u, true);
			u->invite.deadline = u->now + 32000;
		}
		u->call.cancelling = true;
		return;
	}
	if (u->state == ACTIVE)
		end_call(u, false);
	finish(u, 0);
}

void ua_digit(struct ua *u, char digit)
{
	if (u->state != DIALING || !digit || !strchr("0123456789*#", digit))
		return;
	size_t n = strlen(u->digits);
	if (digit == '#') {
		if (n)
			dial(u);
		return;
	}
	if (n < SIP_DIGITS) {
		u->digits[n++] = digit;
		u->digits[n] = 0;
	}
	u->dial_timeout = u->now + 1000 * u->cfg.digit_timeout;
	for (const char *p = u->cfg.immediate; *p;) {
		size_t size = strcspn(p, "|, ");
		if (size == n && !memcmp(p, u->digits, n)) {
			dial(u);
			return;
		}
		p += size;
		p += strspn(p, "|, ");
	}
	if (n >= (size_t)u->cfg.max_digits)
		dial(u);
}

void ua_start(struct ua *u)
{
	if (!u->cfg.user_agent[0])
		strcpy(u->cfg.user_agent, "fxs-sipd/1.0");
	snprintf(u->aor, sizeof(u->aor), "sip:%s@%s", u->cfg.user, u->cfg.domain);
	snprintf(u->contact, sizeof(u->contact), "sip:%s@%s:%u", u->cfg.user,
		 u->cfg.local_ip, (unsigned)u->cfg.local_port);
	u->random_hex(u->reg_tag);
	u->random_hex(u->reg_id);
	registration(u, u->cfg.expires);
}

void ua_tick(struct ua *u, int64_t now)
{
	u->now = now;
	if (u->reg.deadline && now >= u->reg.deadline)
		reg_failed(u, 408);
	if (!u->reg.deadline && now >= u->refresh) {
		u->challenged = false;
		registration(u, u->cfg.expires);
	}
	if (u->cfg.keepalive && now < u->expires && now >= u->options) {
		struct transaction opt = { .seq = 1 };
		char id[32];
		u->random_hex(id);
		branch(u, opt.branch);
		if (!request(u, &opt, "OPTIONS", u->aor, id, u->aor, u->reg_tag,
			     u->aor, "", "", ""))
			u->send(opt.packet, u->peer);
		u->options = now + u->cfg.keepalive * 1000;
	}
	if (now >= u->end.deadline)
		u->end.deadline = 0;
	if (u->state == CALLING && now >= u->invite.deadline) {
		if (u->call.provisional && !u->call.cancelling) {
			end_call(u, true);
			u->call.cancelling = true;
			u->invite.deadline = now + 32000;
			u->error = 408;
		} else {
			finish(u, u->call.cancelling ? 0 : 408);
		}
	}
	if (u->answer.deadline && now >= u->answer.deadline) {
		end_call(u, false);
		finish(u, 408);
	}
	if (u->state == RINGING && now >= u->call.timeout)
		ringing_reply(u, 480, "Temporarily Unavailable");
	if (u->state == DIALING && now >= u->dial_timeout) {
		if (u->digits[0])
			dial(u);
		else
			finish(u, 0);
	}
	if (now >= u->prack.deadline)
		u->prack.deadline = 0;
	retry(u, &u->prack);
	retry(u, &u->reg);
	retry(u, &u->invite);
	retry(u, &u->end);
	retry(u, &u->answer);
}

void ua_shutdown(struct ua *u)
{
	if (u->state == RINGING)
		ringing_reply(u, 480, "Temporarily Unavailable");
	else
		ua_hook(u, false);
	if (u->now < u->expires)
		registration(u, 0);
}
