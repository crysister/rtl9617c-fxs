// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal SIP/SDP helpers for fxs-sipd. See sip.h.
 */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sip.h"

/* ================= MD5 (RFC 1321) ===================================== */

struct md5_ctx {
	uint32_t a, b, c, d;
	uint64_t len;
	uint8_t  buf[64];
	size_t   buflen;
};

static const uint32_t md5_k[64] = {
	0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee,
	0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
	0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be,
	0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
	0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa,
	0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
	0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed,
	0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
	0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c,
	0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
	0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05,
	0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
	0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039,
	0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
	0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1,
	0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391,
};

static const int md5_s[64] = {
	7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
	5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20,
	4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
	6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21,
};

static uint32_t rol32(uint32_t x, int n)
{
	return (x << n) | (x >> (32 - n));
}

static void md5_block(struct md5_ctx *ctx, const uint8_t *p)
{
	uint32_t w[16];
	for (int i = 0; i < 16; i++)
		w[i] = (uint32_t)p[i * 4] | ((uint32_t)p[i * 4 + 1] << 8) |
		       ((uint32_t)p[i * 4 + 2] << 16) | ((uint32_t)p[i * 4 + 3] << 24);

	uint32_t a = ctx->a, b = ctx->b, c = ctx->c, d = ctx->d;
	for (int i = 0; i < 64; i++) {
		uint32_t f;
		int g;
		if (i < 16)      { f = (b & c) | (~b & d);          g = i; }
		else if (i < 32) { f = (d & b) | (~d & c);          g = (5 * i + 1) % 16; }
		else if (i < 48) { f = b ^ c ^ d;                   g = (3 * i + 5) % 16; }
		else             { f = c ^ (b | ~d);                g = (7 * i) % 16; }
		uint32_t tmp = d;
		d = c;
		c = b;
		b = b + rol32(a + f + md5_k[i] + w[g], md5_s[i]);
		a = tmp;
	}
	ctx->a += a;
	ctx->b += b;
	ctx->c += c;
	ctx->d += d;
}

static void md5_init(struct md5_ctx *ctx)
{
	ctx->a = 0x67452301;
	ctx->b = 0xefcdab89;
	ctx->c = 0x98badcfe;
	ctx->d = 0x10325476;
	ctx->len = 0;
	ctx->buflen = 0;
}

static void md5_update(struct md5_ctx *ctx, const uint8_t *data, size_t len)
{
	ctx->len += len;
	while (len > 0) {
		size_t take = 64 - ctx->buflen;
		if (take > len)
			take = len;
		memcpy(ctx->buf + ctx->buflen, data, take);
		ctx->buflen += take;
		data += take;
		len -= take;
		if (ctx->buflen == 64) {
			md5_block(ctx, ctx->buf);
			ctx->buflen = 0;
		}
	}
}

static void md5_final(struct md5_ctx *ctx, uint8_t digest[16])
{
	uint64_t bits = ctx->len * 8;
	uint8_t pad = 0x80;
	md5_update(ctx, &pad, 1);
	uint8_t zero = 0;
	while (ctx->buflen != 56)
		md5_update(ctx, &zero, 1);
	uint8_t lenbuf[8];
	for (int i = 0; i < 8; i++)
		lenbuf[i] = (uint8_t)(bits >> (8 * i));
	/* feed length without counting it */
	for (int i = 0; i < 8; i++) {
		ctx->buf[ctx->buflen++] = lenbuf[i];
		if (ctx->buflen == 64) {
			md5_block(ctx, ctx->buf);
			ctx->buflen = 0;
		}
	}
	uint32_t v[4] = { ctx->a, ctx->b, ctx->c, ctx->d };
	for (int i = 0; i < 4; i++)
		for (int j = 0; j < 4; j++)
			digest[i * 4 + j] = (uint8_t)(v[i] >> (8 * j));
}

void sip_md5_hex(const void *data, size_t len, char out[33])
{
	struct md5_ctx ctx;
	uint8_t digest[16];
	md5_init(&ctx);
	md5_update(&ctx, (const uint8_t *)data, len);
	md5_final(&ctx, digest);
	static const char hexd[] = "0123456789abcdef";
	for (int i = 0; i < 16; i++) {
		out[i * 2] = hexd[digest[i] >> 4];
		out[i * 2 + 1] = hexd[digest[i] & 0x0f];
	}
	out[32] = '\0';
}

/* MD5 of "a:b:c..." style colon-joined parts, hex out. */
static void md5_hex_parts(char out[33], const char *const *parts, size_t n)
{
	struct md5_ctx ctx;
	uint8_t digest[16];
	md5_init(&ctx);
	for (size_t i = 0; i < n; i++) {
		if (i > 0)
			md5_update(&ctx, (const uint8_t *)":", 1);
		md5_update(&ctx, (const uint8_t *)parts[i], strlen(parts[i]));
	}
	md5_final(&ctx, digest);
	static const char hexd[] = "0123456789abcdef";
	for (int i = 0; i < 16; i++) {
		out[i * 2] = hexd[digest[i] >> 4];
		out[i * 2 + 1] = hexd[digest[i] & 0x0f];
	}
	out[32] = '\0';
}

/* ================= Digest challenge ==================================== */

/* Walk each challenge parameter once. Only accept values that can
 * also be emitted verbatim inside a quoted-string. */
int sip_parse_challenge(const char *value, struct sip_challenge *out)
{
	memset(out, 0, sizeof(*out));
	if (strncasecmp(value, "Digest ", 7))
		return -1;
	const char *p = value + 7;
	while (*p) {
		p += strspn(p, " \t,");
		if (!*p)
			break;
		const char *key = p;
		p += strcspn(p, " \t,=");
		size_t n = (size_t)(p - key);
		p += strspn(p, " \t");
		if (!n || *p != '=')
			return -1;
		p++;
		p += strspn(p, " \t");
		bool quoted = *p == '"';
		if (quoted)
			p++;
		const char *v = p;
		p += strcspn(p, quoted ? "\"\\\r\n" : ", \t\"\\\r\n");
		size_t len = (size_t)(p - v);
		if (quoted && *p++ != '"')
			return -1;
		p += strspn(p, " \t");
		if (*p && *p != ',')
			return -1;
#define KEY(k) (n == sizeof(k) - 1 && !strncasecmp(key, k, n))
#define FIELD(k, f) if (KEY(k)) { \
	if (!len || len >= sizeof(out->f) || out->f[0]) return -1; \
	memcpy(out->f, v, len); \
}
		FIELD("realm", realm)
		else FIELD("nonce", nonce)
		else FIELD("qop", qop)
		else if (KEY("opaque")) {
			if (out->has_opaque || len >= sizeof(out->opaque) || (!len && !quoted))
				return -1;
			out->has_opaque = true;
			memcpy(out->opaque, v, len);
		}
		else FIELD("algorithm", algorithm)
		else if (KEY("stale"))
			out->stale = len == 4 && !strncasecmp(v, "true", 4);
#undef FIELD
#undef KEY
	}
	if (!out->realm[0] || !out->nonce[0] ||
	    (out->algorithm[0] && strcasecmp(out->algorithm, "MD5")))
		return -1;
	if (out->qop[0]) {
		bool auth = false;
		for (p = out->qop; *p;) {
			p += strspn(p, ", \t");
			size_t n = strcspn(p, ", \t");
			if (n == 4 && !strncasecmp(p, "auth", n))
				auth = true;
			p += n;
		}
		if (!auth)
			return -1;
		strcpy(out->qop, "auth");
	}
	return 0;
}

int sip_build_auth_value(char *buf, size_t len, const char *username,
			 const char *password, const char *method,
			 const char *uri, const struct sip_challenge *chal,
			 const char *cnonce, unsigned int nc)
{
	char ha1[33], ha2[33], resp[33];
	const char *p1[] = { username, chal->realm, password };
	md5_hex_parts(ha1, p1, 3);
	const char *p2[] = { method, uri };
	md5_hex_parts(ha2, p2, 2);

	char nc_str[16];
	snprintf(nc_str, sizeof(nc_str), "%08x", nc);
	if (chal->qop[0]) {
		if (!cnonce || !cnonce[0])
			return -1;
		const char *p3[] = { ha1, chal->nonce, nc_str, cnonce, chal->qop, ha2 };
		md5_hex_parts(resp, p3, 6);
	} else {
		const char *p3[] = { ha1, chal->nonce, ha2 };
		md5_hex_parts(resp, p3, 3);
	}

	int r;
	if (chal->qop[0]) {
		r = snprintf(buf, len,
			"Digest username=\"%s\", realm=\"%s\", nonce=\"%s\", "
			"uri=\"%s\", response=\"%s\", algorithm=MD5, "
			"qop=%s, nc=%s, cnonce=\"%s\"",
			username, chal->realm, chal->nonce, uri, resp,
			chal->qop, nc_str, cnonce);
	} else {
		r = snprintf(buf, len,
			"Digest username=\"%s\", realm=\"%s\", nonce=\"%s\", "
			"uri=\"%s\", response=\"%s\", algorithm=MD5",
			username, chal->realm, chal->nonce, uri, resp);
	}
	if (r < 0 || (size_t)r >= len)
		return -1;
	if (chal->has_opaque || chal->opaque[0]) {
		int r2 = snprintf(buf + r, len - (size_t)r, ", opaque=\"%s\"",
				  chal->opaque);
		if (r2 < 0 || (size_t)(r + r2) >= len)
			return -1;
		r += r2;
	}
	return r;
}

/* ================= Header parsing ====================================== */

static const struct { const char *name; char compact; } compact_forms[] = {
	{ "call-id", 'i' }, { "contact", 'm' }, { "content-encoding", 'e' },
	{ "content-length", 'l' }, { "content-type", 'c' }, { "from", 'f' },
	{ "subject", 's' }, { "supported", 'k' }, { "to", 't' },
	{ "via", 'v' }, { "event", 'o' }, { "refer-to", 'r' },
};

static bool header_name_match(const char *line, size_t name_len, const char *want)
{
	if (strlen(want) == name_len && strncasecmp(line, want, name_len) == 0)
		return true;
	if (name_len == 1) {
		for (size_t i = 0; i < sizeof(compact_forms) / sizeof(compact_forms[0]); i++)
			if (strcasecmp(compact_forms[i].name, want) == 0 &&
			    tolower((unsigned char)line[0]) == compact_forms[i].compact)
				return true;
	}
	return false;
}

/* Iterate header lines; cb returns true to stop. Line is not NUL-terminated
 * at value end; value pointer + length are given. */
typedef bool (*hdr_cb)(void *arg, const char *name, size_t name_len,
		       const char *value, size_t value_len);

static void for_each_header(const char *msg, hdr_cb cb, void *arg)
{
	const char *p = strstr(msg, "\r\n");
	if (!p) {
		p = strchr(msg, '\n');
		if (!p)
			return;
		p += 1;
	} else {
		p += 2;
	}
	while (*p && *p != '\r' && *p != '\n') {
		const char *eol = strchr(p, '\n');
		size_t line_len = eol ? (size_t)(eol - p) : strlen(p);
		while (line_len > 0 && (p[line_len - 1] == '\r' || p[line_len - 1] == '\n'))
			line_len--;
		const char *colon = memchr(p, ':', line_len);
		if (colon) {
			size_t name_len = (size_t)(colon - p);
			while (name_len > 0 && (p[name_len - 1] == ' ' || p[name_len - 1] == '\t'))
				name_len--;
			const char *v = colon + 1;
			size_t vlen = line_len - (size_t)(v - p);
			while (vlen > 0 && (*v == ' ' || *v == '\t')) {
				v++;
				vlen--;
			}
			while (vlen > 0 && (v[vlen - 1] == ' ' || v[vlen - 1] == '\t'))
				vlen--;
			if (cb(arg, p, name_len, v, vlen))
				return;
		}
		if (!eol)
			return;
		p = eol + 1;
	}
}

struct get_arg {
	const char *want;
	char *out;
	size_t out_len;
	int result;
};

static bool get_cb(void *argp, const char *name, size_t name_len,
		   const char *value, size_t value_len)
{
	struct get_arg *arg = argp;
	if (!header_name_match(name, name_len, arg->want))
		return false;
	if (value_len >= arg->out_len) {
		arg->result = -2;
		return true;
	}
	size_t n = value_len;
	memcpy(arg->out, value, n);
	arg->out[n] = '\0';
	arg->result = 0;
	return true;
}

int sip_header_get(const char *msg, const char *name, char *out, size_t out_len)
{
	if (out_len == 0)
		return -1;
	out[0] = '\0';
	struct get_arg arg = { .want = name, .out = out, .out_len = out_len, .result = -1 };
	for_each_header(msg, get_cb, &arg);
	return arg.result;
}

int sip_status_code(const char *msg)
{
	if (strncmp(msg, "SIP/2.0 ", 8) != 0)
		return -1;
	if (msg[8] < '1' || msg[8] > '6' ||
	    !isdigit((unsigned char)msg[9]) || !isdigit((unsigned char)msg[10]) ||
	    msg[11] != ' ')
		return -1;
	return 100 * (msg[8] - '0') + 10 * (msg[9] - '0') + msg[10] - '0';
}

int sip_request_line(const char *msg, char *method, size_t method_len,
		     char *uri, size_t uri_len)
{
	if (strncmp(msg, "SIP/2.0", 7) == 0)
		return -1;
	const char *sp1 = strchr(msg, ' ');
	if (!sp1)
		return -1;
	const char *sp2 = strchr(sp1 + 1, ' ');
	if (!sp2 || strncmp(sp2 + 1, "SIP/2.0\r\n", 9) != 0 ||
	    strcspn(msg, "\r\n") != (size_t)(sp2 - msg) + 8)
		return -1;
	size_t mlen = (size_t)(sp1 - msg);
	size_t ulen = (size_t)(sp2 - (sp1 + 1));
	if (mlen == 0 || mlen >= method_len || ulen == 0 || ulen >= uri_len)
		return -1;
	memcpy(method, msg, mlen);
	method[mlen] = '\0';
	memcpy(uri, sp1 + 1, ulen);
	uri[ulen] = '\0';
	return 0;
}

/* UDP datagrams are received whole and NUL checked by the caller. */
const char *sip_body(const char *msg, size_t *length)
{
	const char *body = strstr(msg, "\r\n\r\n");
	if (!body)
		return NULL;
	for (const char *p = msg; p < body; p++) {
		if (*p == '\r' && p[1] == '\n') {
			p++;
		} else if ((unsigned char)*p < 32 && *p != '\t') {
			return NULL;
		}
	}
	body += 4;
	char len[16];
	int rc = sip_header_get(msg, "Content-Length", len, sizeof(len));
	*length = strlen(body);
	if (rc == -1)
		return body;
	char lengths[48];
	if (sip_copy_headers(msg, "Content-Length", lengths, sizeof(lengths)) < 0 ||
	    strchr(lengths, '\n') != lengths + strlen(lengths) - 1)
		return NULL;
	if (rc || !len[0] || len[strspn(len, "0123456789")] ||
	    strtoul(len, NULL, 10) > *length)
		return NULL;
	/* RFC 3261 18.3: discard only the extra bytes in a UDP datagram. */
	*length = (size_t)strtoul(len, NULL, 10);
	return body;
}

/* Recognize only the standard dial-tone profile. The body is already
 * bounded by Content-Length. Never expand entities or process a DTD. */
bool sip_standard_dial_tone(const char *body)
{
	static const char *const path[] = { "simservs", "dial-tone-management", "dial-tone-pattern" };
	const char *ws = " \t\r\n";
	const char *p = body;
	if (!strncmp(p, "\xef\xbb\xbf", 3))
		p += 3;
	p += strspn(p, ws);
	if (!strncmp(p, "<?xml", 5) && strspn(p + 5, ws)) {
		p = strstr(p + 5, "?>");
		if (!p)
			return false;
		p += 2;
	}
	size_t depth = 0;
	for (; depth < sizeof(path) / sizeof(path[0]); depth++) {
		p += strspn(p, ws);
		size_t n = strlen(path[depth]);
		if (*p != '<' || strncmp(p + 1, path[depth], n))
			return false;
		p += 1 + n;
		size_t space = strspn(p, ws);
		p += space;
		/* The root may declare the default simservs namespace. */
		if (!depth && space && !strncmp(p, "xmlns", 5)) {
			p += 5;
			p += strspn(p, ws);
			if (*p != '=')
				return false;
			p++;
			p += strspn(p, ws);
			if (*p != '"' && *p != '\'')
				return false;
			char quote = *p++;
			p += strcspn(p, "\"'<");
			if (*p != quote)
				return false;
			p++;
			p += strspn(p, ws);
		}
		if (*p != '>')
			return false;
		p++;
	}
	p += strspn(p, ws);
	static const char tone[] = "standard-dial-tone";
	if (strncmp(p, tone, sizeof(tone) - 1))
		return false;
	p += sizeof(tone) - 1;
	while (depth) {
		const char *name = path[--depth];
		p += strspn(p, ws);
		if (strncmp(p, "</", 2) || strncmp(p + 2, name, strlen(name)))
			return false;
		p += 2 + strlen(name);
		p += strspn(p, ws);
		if (*p != '>')
			return false;
		p++;
	}
	return !p[strspn(p, ws)];
}

int sip_param(const char *value, const char *key, char *out, size_t size)
{
	const char *p = strchr(value, '>');
	if (!p)
		p = value;
	size_t k = strlen(key);
	while ((p = strchr(p, ';'))) {
		p++;
		p += strspn(p, " \t");
		if (strncasecmp(p, key, k) || p[k] != '=')
			continue;
		p += k + 1;
		size_t n = strcspn(p, "; \t,>");
		if (!n || n >= size)
			return -1;
		memcpy(out, p, n);
		out[n] = 0;
		return 0;
	}
	return -1;
}

int sip_header_tag(const char *value, char *out, size_t size)
{
	return sip_param(value, "tag", out, size);
}

struct copies {
	const char *header;
	char *buf;
	size_t size;
	int used;
};

static bool copy_cb(void *data, const char *key, size_t k, const char *val, size_t len)
{
	struct copies *c = data;
	if (!header_name_match(key, k, c->header))
		return false;
	size_t left = c->size - (size_t)c->used;
	int n = snprintf(c->buf + c->used, left, "%s: %.*s\r\n", c->header, (int)len, val);
	if (n < 0 || (size_t)n >= left) {
		c->used = -1;
		return true;
	}
	c->used += n;
	return false;
}

int sip_copy_headers(const char *msg, const char *name, char *buf, size_t size)
{
	struct copies c = { name, buf, size, 0 };
	if (!size)
		return -1;
	buf[0] = 0;
	for_each_header(msg, copy_cb, &c);
	return c.used;
}

int sip_header_uri(const char *value, char *out, size_t out_len)
{
	const char *lt = strchr(value, '<');
	const char *gt = lt ? strchr(lt, '>') : NULL;
	const char *start;
	size_t n;
	if (lt && gt && gt > lt + 1) {
		start = lt + 1;
		n = (size_t)(gt - start);
	} else {
		start = value;
		while (*start == ' ' || *start == '\t')
			start++;
		n = 0;
		while (start[n] && start[n] != ';' && start[n] != ' ' &&
		       start[n] != '\t' && start[n] != ',')
			n++;
	}
	if (n == 0 || n >= out_len)
		return -1;
	memcpy(out, start, n);
	out[n] = '\0';
	return 0;
}

int sip_uri_user(const char *uri, char *out, size_t out_len)
{
	const char *p = strchr(uri, ':');
	if (!p)
		return -1;
	p++;
	const char *at = strchr(p, '@');
	const char *end;
	if (at) {
		end = at;
	} else {
		end = p;
		while (*end && *end != ';' && *end != '?' && *end != '>')
			end++;
	}
	size_t n = (size_t)(end - p);
	if (n == 0 || n >= out_len)
		return -1;
	memcpy(out, p, n);
	out[n] = '\0';
	return 0;
}

struct route_arg {
	const char *header;
	char entries[8][SIP_HDR_MAX];
	int count;
	bool overflow;
};

static bool route_cb(void *argp, const char *name, size_t name_len,
		     const char *value, size_t value_len)
{
	struct route_arg *arg = argp;
	if (!header_name_match(name, name_len, arg->header))
		return false;
	/* A Record-Route header may carry several comma-separated URIs;
	 * split on commas that are outside <...>. */
	size_t i = 0;
	while (i < value_len) {
		if (arg->count == 8) {
			arg->overflow = true;
			return true;
		}
		size_t start = i;
		bool in_angle = false;
		while (i < value_len) {
			if (value[i] == '<')
				in_angle = true;
			else if (value[i] == '>')
				in_angle = false;
			else if (value[i] == ',' && !in_angle)
				break;
			i++;
		}
		size_t s = start, e = i;
		while (s < e && (value[s] == ' ' || value[s] == '\t'))
			s++;
		while (e > s && (value[e - 1] == ' ' || value[e - 1] == '\t'))
			e--;
		if (e > s && e - s < SIP_HDR_MAX) {
			memcpy(arg->entries[arg->count], value + s, e - s);
			arg->entries[arg->count][e - s] = '\0';
			arg->count++;
		} else {
			arg->overflow = true;
			return true;
		}
		i++;	/* skip comma */
	}
	return false;
}

static bool private_cb(void *arg, const char *name, size_t n, const char *val, size_t len)
{
	/* Fail closed on combined, repeated or unknown privacy requests. */
	if (header_name_match(name, n, "Privacy") &&
	    (len != 4 || strncasecmp(val, "none", 4))) {
		*(bool *)arg = true;
		return true;
	}
	return false;
}

static bool anonymous_uri(const char *uri)
{
	const char *user = strchr(uri, ':');
	if (!user)
		return false;
	user++;
	size_t n = strcspn(user, "@;?");
	const char *at = strchr(user, '@');
	if (at && strcspn(at + 1, ":;?") == 17 && !strncasecmp(at + 1, "anonymous.invalid", 17))
		return true;
	return (n == 9 && !strncasecmp(user, "anonymous", n)) ||
	       (n == 7 && !strncasecmp(user, "private", n)) ||
	       (n == 10 && !strncasecmp(user, "restricted", n));
}

/* Drop visual separators and URI parameters, never extract digits from a
 * display name, a host, or an arbitrary alphanumeric SIP account. */
static bool phone_number(const char *uri, char *out, size_t size)
{
	bool tel = !strncasecmp(uri, "tel:", 4);
	if (!tel && strncasecmp(uri, "sip:", 4) && strncasecmp(uri, "sips:", 5))
		return false;
	const char *p = strchr(uri, ':') + 1;
	const char *at = strchr(p, '@');
	if (tel ? at != NULL : (!at || !at[1]))
		return false;
	size_t n = 0;
	if (*p == '+' && size > 1)
		out[n++] = *p++;
	size_t start = n;
	for (; *p && *p != '@' && *p != ';' && *p != '?'; p++) {
		if (strchr("().-", *p))
			continue;
		if (*p < '0' || *p > '9' || n + 1 >= size)
			return false;
		out[n++] = *p;
	}
	if (n == start)
		return false;
	out[n] = 0;
	return true;
}

void sip_caller_id(const char *msg, const char *from_uri, char *out, size_t size)
{
	struct route_arg list = { .header = "P-Asserted-Identity" };
	bool hidden = false;
	char uri[SIP_HDR_MAX];
	if (!size)
		return;
	*out = 0;
	for_each_header(msg, private_cb, &hidden);
	if (hidden || anonymous_uri(from_uri))
		return;
	/* IMS can supply both the local tel: number and a global sip: URI. */
	for_each_header(msg, route_cb, &list);
	if (list.overflow)
		return;
	char selected[SIP_HDR_MAX] = "", number[SIP_HDR_MAX];
	bool have_tel = false;
	for (int i = 0; i < list.count; i++) {
		if (sip_header_uri(list.entries[i], uri, sizeof(uri)))
			continue;
		if (anonymous_uri(uri))
			return;
		bool tel = !strncasecmp(uri, "tel:", 4);
		if (have_tel || (*selected && !tel) || !phone_number(uri, number, sizeof(number)))
			continue;
		strcpy(selected, number);
		have_tel = tel;
	}
	if (!*selected && !phone_number(from_uri, selected, sizeof(selected)))
		return;
	if (strlen(selected) < size)
		strcpy(out, selected);
}

static int routes(const char *msg, const char *name, char *out, size_t out_len, bool reverse)
{
	struct route_arg arg;
	memset(&arg, 0, sizeof(arg));
	arg.header = name;
	for_each_header(msg, route_cb, &arg);
	if (arg.overflow) {
		if (out_len > 0)
			out[0] = '\0';
		return -1;
	}
	size_t used = 0;
	if (out_len > 0)
		out[0] = '\0';
	for (int idx = 0; idx < arg.count; idx++) {
		int i = reverse ? (arg.count - 1 - idx) : idx;
		int r = snprintf(out + used, out_len - used, "Route: %s\r\n",
				 arg.entries[i]);
		if (r < 0 || (size_t)r >= out_len - used) {
			if (out_len > 0)
				out[0] = '\0';
			return -1;
		}
		used += (size_t)r;
	}
	return (int)used;
}

int sip_route_set(const char *msg, char *out, size_t size, bool reverse)
{
	return routes(msg, "Record-Route", out, size, reverse);
}

int sip_service_routes(const char *msg, char *out, size_t size)
{
	return routes(msg, "Service-Route", out, size, false);
}

static int expiry(const char *s, int limit)
{
	if (!*s || s[strspn(s, "0123456789")])
		return -1;
	long n = strtol(s, NULL, 10);
	return n > limit ? limit : (int)n;
}

int sip_binding_expires(const char *msg, const char *contact, int fallback)
{
	char val[24];
	struct route_arg list = { .header = "Contact" };
	for_each_header(msg, route_cb, &list);
	if (list.overflow)
		return -1;
	/* Contact may be repeated, comma separated or carry URI parameters. */
	for (int i = 0; i < list.count; i++) {
		char uri[SIP_URI_MAX];
		if (sip_header_uri(list.entries[i], uri, sizeof(uri)))
			continue;
		uri[strcspn(uri, ";?")] = 0;
		if (strcmp(uri, contact))
			continue;
		if (!sip_param(list.entries[i], "expires", val, sizeof(val)))
			return expiry(val, fallback);
		break;
	}
	if (!sip_header_get(msg, "Expires", val, sizeof(val)))
		return expiry(val, fallback);
	return fallback;
}

int sip_cseq(const char *msg, unsigned int *num, char *method, size_t method_len)
{
	char val[128];
	if (sip_header_get(msg, "cseq", val, sizeof(val)) != 0)
		return -1;
	char *end = NULL;
	unsigned long n = strtoul(val, &end, 10);
	if (!isdigit((unsigned char)*val) || n > 2147483647UL || (*end != ' ' && *end != '\t'))
		return -1;
	while (*end == ' ' || *end == '\t')
		end++;
	if (num)
		*num = (unsigned int)n;
	if (method) {
		if (!*end || strlen(end) >= method_len)
			return -1;
		strcpy(method, end);
	}
	return 0;
}

/* ================= SDP ================================================= */

/* This endpoint accepts one G.711 stream. RFC 3264 requires one answer
 * per offered m= line, including fax, video and disabled streams. */
static bool reject_stream(char *out, const char *line)
{
	const char *port = strchr(line, ' ');
	if (!port || port == line + 2)
		return false;
	const char *profile = strchr(port + 1, ' ');
	if (!profile || !strchr(profile + 1, ' '))
		return false;
	size_t used = strlen(out);
	int n = snprintf(out + used, SDP_EXTRA_MAX - used, "%.*s 0%s\r\n",
			 (int)(port - line), line, profile);
	return n > 0 && (size_t)n < SDP_EXTRA_MAX - used;
}

int sdp_parse_audio(const char *body, struct sdp_media *out)
{
	memset(out, 0, sizeof(*out));
	if (!body)
		return -1;

	enum { SESSION, AUDIO, OTHER } section = SESSION;
	bool payload[128] = {0};
	bool send = true, receive = true;
	while (*body) {
		char line[512];
		size_t n = strcspn(body, "\r\n");
		if (n >= sizeof(line))
			return -1;
		memcpy(line, body, n);
		line[n] = 0;
		body += n;
		body += strspn(body, "\r\n");
		if (!strncmp(line, "m=", 2)) {
			if (out->port || strncmp(line, "m=audio ", 8) ||
			    !strncmp(line + 8, "0 ", 2)) {
				if (!reject_stream(out->port ? out->after : out->before, line))
					return -1;
				section = OTHER;
				continue;
			}
			section = AUDIO;
			char *p;
			unsigned long port = strtoul(line + 8, &p, 10);
			if (!port || port > 65535 || strncmp(p, " RTP/AVP ", 9))
				return -1;
			out->port = (uint16_t)port;
			p += 9;
			while (*p) {
				p += strspn(p, " \t");
				if (!*p)
					break;
				if (!isdigit((unsigned char)*p))
					return -1;
				unsigned long pt = strtoul(p, &p, 10);
				if (pt > 127 || (*p && *p != ' ' && *p != '\t'))
					return -1;
				payload[pt] = true;
			}
			out->pcma = payload[8];
			out->pcmu = payload[0];
		} else if (section == OTHER) {
			continue;
		} else if (!strncmp(line, "c=", 2)) {
			if (strncmp(line, "c=IN IP4 ", 9) || !sip_valid_ipv4(line + 9))
				return -1;
			strcpy(out->ip, line + 9);
		} else if (!strncmp(line, "a=ptime:", 8)) {
			if (strcmp(line + 8, "10") && strcmp(line + 8, "20") &&
			    strcmp(line + 8, "30") && strcmp(line + 8, "40"))
				return -1;
			out->ptime_ms = atoi(line + 8);
		} else if (!strcmp(line, "a=inactive") || !strcmp(line, "a=sendonly") ||
			   !strcmp(line, "a=recvonly") || !strcmp(line, "a=sendrecv")) {
			send = !strcmp(line, "a=recvonly") || !strcmp(line, "a=sendrecv");
			receive = !strcmp(line, "a=sendonly") || !strcmp(line, "a=sendrecv");
		} else if (section == AUDIO && !strncmp(line, "a=rtpmap:", 9)) {
			char *p;
			unsigned long pt = strtoul(line + 9, &p, 10);
			if (pt > 127 || !payload[pt] || *p != ' ')
				continue;
			p += strspn(p, " \t");
			if (pt == 8 && strcasecmp(p, "PCMA/8000") && strcasecmp(p, "PCMA/8000/1"))
				out->pcma = false;
			if (pt == 0 && strcasecmp(p, "PCMU/8000") && strcasecmp(p, "PCMU/8000/1"))
				out->pcmu = false;
			if (pt >= 96 && !strcasecmp(p, "telephone-event/8000"))
				out->event_pt = (int)pt;
		}
	}
	out->send = send;
	out->receive = receive;
	if (!strcmp(out->ip, "0.0.0.0"))
		out->send = out->receive = false;
	return out->ip[0] && (out->pcma || out->pcmu) ? 0 : -1;
}

int sdp_build_audio(char *buf, size_t len, const char *ip,
		    uint16_t port, bool pcma, uint32_t id,
		    const struct sdp_media *offer, int event_pt)
{
	if (offer) {
		pcma = offer->pcma && (pcma || !offer->pcmu);
		if (event_pt)
			event_pt = offer->event_pt;
	}
	const char *pts = offer ? (pcma ? "8" : "0") : (pcma ? "8 0" : "0 8");
	const char *direction = "sendrecv";
	if (offer && !offer->send)
		direction = offer->receive ? "recvonly" : "inactive";
	else if (offer && !offer->receive)
		direction = "sendonly";
	char event[8] = "", params[96] = "";
	if (event_pt >= 96 && event_pt <= 127) {
		snprintf(event, sizeof(event), " %d", event_pt);
		snprintf(params, sizeof(params), "a=rtpmap:%d telephone-event/8000\r\na=fmtp:%d 0-15\r\n",
			 event_pt, event_pt);
	}
	int r = snprintf(buf, len,
		"v=0\r\no=- %u %u IN IP4 %s\r\ns=fxs-sipd\r\n"
		"c=IN IP4 %s\r\nt=0 0\r\n%sm=audio %u RTP/AVP %s%s\r\n"
		"%s%s%sa=ptime:20\r\na=%s\r\n%s",
		id, id, ip, ip, offer ? offer->before : "", (unsigned)port, pts, event,
		!offer || pcma ? "a=rtpmap:8 PCMA/8000\r\n" : "",
		!offer || !pcma ? "a=rtpmap:0 PCMU/8000\r\n" : "",
		params, direction, offer ? offer->after : "");
	return r < 0 || (size_t)r >= len ? -1 : r;
}

bool sip_valid_ipv4(const char *s)
{
	if (!s || !s[0])
		return false;
	int parts = 0;
	const char *p = s;
	while (*p) {
		if (!isdigit((unsigned char)*p) || (*p == '0' && isdigit((unsigned char)p[1])))
			return false;
		int val = 0, digits = 0;
		while (isdigit((unsigned char)*p)) {
			val = val * 10 + (*p - '0');
			if (val > 255 || ++digits > 3)
				return false;
			p++;
		}
		parts++;
		if (*p == '.') {
			p++;
			if (!*p)
				return false;
		} else if (*p != '\0') {
			return false;
		}
	}
	return parts == 4;
}
