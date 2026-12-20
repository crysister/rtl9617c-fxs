// SPDX-License-Identifier: GPL-2.0-only
/*
 * RFC 3525 H.248.1 / MEGACO text protocol parser and formatter.
 *
 * Clean-room C11 implementation supporting both RFC 3525 short-form and
 * long-form keywords, carrier FXS profiles (multi-line CRLF L-only SDP in
 * Add replies, centisecond timestamps, piggybacked K{} acks), and bounded
 * zero-heap parsing resilient against malformed or truncated datagrams.
 */
#include "megaco.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static bool is_ws(char c)
{
	return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static bool is_tok_char(char c)
{
	unsigned char uc = (unsigned char)c;
	return isalnum(uc) || c == '/' || c == '_' || c == '-' || c == '*' ||
	       c == '$' || c == '.' || c == ':' || c == '[' || c == ']' || c == '@';
}

static bool tok_ieq(const char *s, size_t len, const char *lit)
{
	size_t n = strlen(lit);
	if (len != n)
		return false;
	for (size_t i = 0; i < n; i++) {
		if (tolower((unsigned char)s[i]) != tolower((unsigned char)lit[i]))
			return false;
	}
	return true;
}

static bool starts_with_icase(const char *s, size_t len, const char *pfx)
{
	size_t n = strlen(pfx);
	if (len < n)
		return false;
	for (size_t i = 0; i < n; i++) {
		if (tolower((unsigned char)s[i]) != tolower((unsigned char)pfx[i]))
			return false;
	}
	return true;
}

static size_t skip_ws(const char *buf, size_t len, size_t pos)
{
	while (pos < len && is_ws(buf[pos]))
		pos++;
	return pos;
}

/* Given pos pointing at '{', find matching '}' respecting quoted strings.
 * Returns index of matching '}' or len if unmatched. */
static size_t find_matching_brace(const char *buf, size_t len, size_t pos)
{
	if (pos >= len || buf[pos] != '{')
		return len;
	int depth = 0;
	bool in_quote = false;
	for (size_t i = pos; i < len; i++) {
		char c = buf[i];
		if (c == '"' && (i == pos || buf[i - 1] != '\\')) {
			in_quote = !in_quote;
			continue;
		}
		if (in_quote)
			continue;
		if (c == '{') {
			depth++;
		} else if (c == '}') {
			depth--;
			if (depth == 0)
				return i;
		}
	}
	return len;
}

static bool parse_u32(const char *s, size_t len, uint32_t *out)
{
	if (len == 0 || len > 10)
		return false;
	uint64_t acc = 0;
	for (size_t i = 0; i < len; i++) {
		if (s[i] < '0' || s[i] > '9')
			return false;
		acc = acc * 10 + (uint64_t)(s[i] - '0');
		if (acc > UINT32_MAX)
			return false;
	}
	*out = (uint32_t)acc;
	return true;
}

bool megaco_valid_ipv4(const char *s)
{
	struct in_addr a;
	if (!s || !s[0])
		return false;
	return inet_pton(AF_INET, s, &a) == 1;
}

void megaco_format_ts(char out[20])
{
	struct timespec ts;
	struct tm tm_buf;

	if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
		memset(&ts, 0, sizeof(ts));
	}
	if (!localtime_r(&ts.tv_sec, &tm_buf)) {
		memset(&tm_buf, 0, sizeof(tm_buf));
	}
	long cs = ts.tv_nsec / 10000000L;
	if (cs < 0 || cs > 99)
		cs = 0;
	unsigned yr = (unsigned)((tm_buf.tm_year + 1900) % 10000);
	unsigned mo = (unsigned)((tm_buf.tm_mon + 1) % 100);
	unsigned md = (unsigned)(tm_buf.tm_mday % 100);
	unsigned hr = (unsigned)(tm_buf.tm_hour % 100);
	unsigned mi = (unsigned)(tm_buf.tm_min % 100);
	unsigned sc = (unsigned)(tm_buf.tm_sec % 100);
	snprintf(out, 20, "%04u%02u%02uT%02u%02u%02u%02u",
		 yr, mo, md, hr, mi, sc, (unsigned)cs);
}

size_t megaco_split_messages(const char *buf, size_t len,
			     struct megaco_slice *out, size_t max_out)
{
	if (!buf || len == 0 || !out || max_out == 0)
		return 0;

	size_t count = 0;
	size_t start = 0;
	bool have_start = false;
	int depth = 0;
	bool in_quote = false;

	for (size_t i = 0; i < len; i++) {
		char c = buf[i];
		if (c == '"' && (i == 0 || buf[i - 1] != '\\')) {
			in_quote = !in_quote;
			continue;
		}
		if (in_quote)
			continue;
		if (c == '{') {
			depth++;
			continue;
		}
		if (c == '}') {
			if (depth > 0)
				depth--;
			continue;
		}
		if (depth == 0) {
			bool is_hdr = false;
			if (c == '!' && i + 2 < len && buf[i + 1] == '/' &&
			    isdigit((unsigned char)buf[i + 2])) {
				is_hdr = true;
			} else if ((c == 'M' || c == 'm') &&
				   starts_with_icase(buf + i, len - i, "MEGACO/") &&
				   i + 7 < len && isdigit((unsigned char)buf[i + 7])) {
				is_hdr = true;
			}
			if (is_hdr) {
				if (have_start && count < max_out) {
					out[count].ptr = buf + start;
					out[count].len = i - start;
					count++;
				}
				start = i;
				have_start = true;
			}
		}
	}

	if (have_start && count < max_out && start < len) {
		out[count].ptr = buf + start;
		out[count].len = len - start;
		count++;
	} else if (!have_start && count < max_out) {
		out[count].ptr = buf;
		out[count].len = len;
		count++;
	}
	return count;
}

int megaco_parse_sdp(const char *buf, size_t len, struct megaco_sdp *out)
{
	if (!buf || !out)
		return -1;
	memset(out, 0, sizeof(*out));
	out->preferred = G711_PCMA;

	bool have_ip = false;
	bool have_port = false;

	/* Scan both multi-line (CRLF/LF) and single-line space-separated SDP */
	for (size_t i = 0; i < len; i++) {
		bool at_boundary = (i == 0 || is_ws(buf[i - 1]));
		if (!at_boundary)
			continue;

		if (!have_ip && starts_with_icase(buf + i, len - i, "c=IN IP4 ")) {
			const char *p = buf + i + 9;
			size_t rem = len - (i + 9);
			while (rem > 0 && is_ws(*p)) {
				p++;
				rem--;
			}
			size_t iplen = 0;
			while (iplen < rem && (isdigit((unsigned char)p[iplen]) || p[iplen] == '.'))
				iplen++;
			if (iplen > 0 && iplen < sizeof(out->ip)) {
				char tmp[MEGACO_IP_MAX];
				memcpy(tmp, p, iplen);
				tmp[iplen] = '\0';
				if (megaco_valid_ipv4(tmp)) {
					memcpy(out->ip, tmp, iplen + 1);
					have_ip = true;
				}
			}
		} else if (!have_port && starts_with_icase(buf + i, len - i, "m=audio ")) {
			const char *p = buf + i + 8;
			size_t rem = len - (i + 8);
			while (rem > 0 && is_ws(*p)) {
				p++;
				rem--;
			}
			size_t plen = 0;
			while (plen < rem && isdigit((unsigned char)p[plen]))
				plen++;
			uint32_t port_val = 0;
			if (parse_u32(p, plen, &port_val) && port_val <= 65535) {
				out->port = (uint16_t)port_val;
				have_port = true;
			}
			p += plen;
			rem -= plen;
			while (rem > 0 && (buf[(size_t)(p - buf)] == ' ' || buf[(size_t)(p - buf)] == '\t')) {
				p++;
				rem--;
			}
			/* Skip transport token (e.g. RTP/AVP) */
			while (rem > 0 && !is_ws(*p)) {
				p++;
				rem--;
			}
			bool first_codec_set = false;
			while (rem > 0) {
				if (*p == '\r' || *p == '\n')
					break;
				while (rem > 0 && (*p == ' ' || *p == '\t')) {
					p++;
					rem--;
				}
				if (rem == 0 || *p == '\r' || *p == '\n')
					break;
				size_t tlen = 0;
				while (tlen < rem && !is_ws(p[tlen]))
					tlen++;
				/* Stop if next SDP attribute begins on same line (e.g. "a=ptime:20") */
				if (tlen >= 2 && p[1] == '=')
					break;
				uint32_t pt = 0;
				if (parse_u32(p, tlen, &pt)) {
					if (pt == 8) {
						out->has_pcma = true;
						if (!first_codec_set) {
							out->preferred = G711_PCMA;
							first_codec_set = true;
						}
					} else if (pt == 0) {
						out->has_pcmu = true;
						if (!first_codec_set) {
							out->preferred = G711_PCMU;
							first_codec_set = true;
						}
					}
				}
				p += tlen;
				rem -= tlen;
			}
		}
	}

	if (have_ip && have_port) {
		out->valid = true;
		return 0;
	}
	return -1;
}

static void parse_events_body(const char *buf, size_t len, struct megaco_cmd *cmd)
{
	size_t pos = 0;
	while (pos < len) {
		pos = skip_ws(buf, len, pos);
		if (pos >= len)
			break;
		if (buf[pos] == ',') {
			pos++;
			continue;
		}
		if (buf[pos] == '{') {
			size_t end = find_matching_brace(buf, len, pos);
			pos = (end < len) ? end + 1 : len;
			continue;
		}
		size_t start = pos;
		while (pos < len && is_tok_char(buf[pos]))
			pos++;
		size_t tlen = pos - start;
		if (tlen == 0) {
			pos++;
			continue;
		}
		const char *tok = buf + start;
		if (tok_ieq(tok, tlen, "al/of")) {
			cmd->events_mask |= MEGACO_EVT_AL_OF;
		} else if (tok_ieq(tok, tlen, "al/on")) {
			cmd->events_mask |= MEGACO_EVT_AL_ON;
		} else if (tok_ieq(tok, tlen, "al/fl")) {
			cmd->events_mask |= MEGACO_EVT_AL_FL;
		} else if (tok_ieq(tok, tlen, "al/*")) {
			cmd->events_mask |= MEGACO_EVT_AL_OF | MEGACO_EVT_AL_ON | MEGACO_EVT_AL_FL;
		} else if (tok_ieq(tok, tlen, "dd/ce") || tok_ieq(tok, tlen, "dd/*") ||
			   tok_ieq(tok, tlen, "dd/std") || tok_ieq(tok, tlen, "dd/ltd")) {
			cmd->events_mask |= MEGACO_EVT_DD_CE;
		} else if (tok_ieq(tok, tlen, "g/sc")) {
			cmd->events_mask |= MEGACO_EVT_G_SC;
		} else if (tok_ieq(tok, tlen, "*")) {
			cmd->events_mask |= MEGACO_EVT_AL_OF | MEGACO_EVT_AL_ON | MEGACO_EVT_DD_CE;
		}
		/* Skip any parameter block attached to the event (e.g. dd/ce{DM=...}) */
		pos = skip_ws(buf, len, pos);
		if (pos < len && buf[pos] == '{') {
			size_t end = find_matching_brace(buf, len, pos);
			pos = (end < len) ? end + 1 : len;
		}
	}
}

static int hex_nibble(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

/* Decode ITU-T H.248.23 andisp/dwa{ddb=<hex>} Bellcore/ETSI SDMF (0x04) or
 * MDMF (0x80) payload into ASCII caller digits.
 * Returns true if a ddb= parameter was found (even when private/absent, so
 * the caller does not fall back to scraping hex digits from quoted ddb). */
static bool extract_cid_from_ddb(const char *buf, size_t len, char out[MEGACO_CID_MAX])
{
	for (size_t i = 0; i + 4 <= len; i++) {
		if (!starts_with_icase(buf + i, len - i, "ddb"))
			continue;
		if (i > 0 && (isalnum((unsigned char)buf[i - 1]) || buf[i - 1] == '_'))
			continue;

		size_t p = skip_ws(buf, len, i + 3);
		if (p >= len || buf[p] != '=')
			continue;
		p = skip_ws(buf, len, p + 1);

		bool quoted = (p < len && buf[p] == '"');
		if (quoted)
			p++;
		if (p + 2 <= len && buf[p] == '0' && (buf[p + 1] == 'x' || buf[p + 1] == 'X'))
			p += 2;

		uint8_t raw[128];
		size_t nraw = 0;
		bool hex_ok = true;
		while (p < len) {
			if (quoted && buf[p] == '"')
				break;
			if (!quoted && (is_ws(buf[p]) || buf[p] == ',' || buf[p] == '}'))
				break;
			if (quoted && is_ws(buf[p])) {
				p++;
				continue;
			}
			int hi = hex_nibble(buf[p]);
			if (hi < 0 || p + 1 >= len) {
				hex_ok = false;
				break;
			}
			int lo = hex_nibble(buf[p + 1]);
			if (lo < 0) {
				hex_ok = false;
				break;
			}
			if (nraw < sizeof(raw))
				raw[nraw++] = (uint8_t)((hi << 4) | lo);
			p += 2;
		}
		if (!hex_ok || nraw < 4)
			return true;

		uint8_t mtype = raw[0];
		uint8_t mlen = raw[1];
		const uint8_t *num = NULL;
		size_t num_len = 0;

		if (mtype == 0x04 && mlen >= 9 && (size_t)2 + mlen <= nraw) {
			/* SDMF: 0x04 <len> <MMDDhhmm(8)> <digits...> [checksum] */
			bool ts_ok = true;
			for (size_t k = 2; k < 10; k++) {
				if (raw[k] < '0' || raw[k] > '9') {
					ts_ok = false;
					break;
				}
			}
			if (ts_ok) {
				num = raw + 10;
				num_len = (size_t)mlen - 8;
			}
		} else if (mtype == 0x80 && mlen >= 3 && (size_t)2 + mlen <= nraw) {
			/* MDMF: 0x80 <len> { <ptype> <plen> <val...> }... [checksum] */
			size_t body_end = (size_t)2 + mlen;
			size_t off = 2;
			while (off + 2 <= body_end) {
				uint8_t ptype = raw[off];
				uint8_t plen = raw[off + 1];
				off += 2;
				if (plen > body_end - off)
					break;
				if (ptype == 0x02) {
					num = raw + off;
					num_len = plen;
					break;
				}
				off += plen;
			}
		}

		if (num && num_len >= 1 && num_len <= 20 && num_len < MEGACO_CID_MAX) {
			size_t dcnt = 0;
			bool valid = true;
			for (size_t k = 0; k < num_len; k++) {
				if (num[k] >= '0' && num[k] <= '9') {
					dcnt++;
				} else if (k == 0 && num[k] == '+') {
					/* optional leading '+' */
				} else {
					valid = false;
					break;
				}
			}
			if (valid && dcnt >= 1) {
				memcpy(out, num, num_len);
				out[num_len] = '\0';
			}
		}
		return true;
	}
	return false;
}

static void extract_caller_id(const char *buf, size_t len, char out[MEGACO_CID_MAX])
{
	if (extract_cid_from_ddb(buf, len, out))
		return;

	/* Best-effort extraction of ASCII digits inside quoted string (e.g. dcli="13800138000" or dpar=...) */
	for (size_t i = 0; i < len; i++) {
		if (buf[i] == '"') {
			size_t j = i + 1;
			size_t n = 0;
			size_t total_digits = 0;
			char tmp[MEGACO_CID_MAX];
			while (j < len && buf[j] != '"') {
				if (isdigit((unsigned char)buf[j]) || buf[j] == '+') {
					total_digits++;
					if (n + 1 < sizeof(tmp))
						tmp[n++] = buf[j];
				}
				j++;
			}
			tmp[n] = '\0';
			if (total_digits >= 3 && total_digits <= 20 && n == total_digits) {
				memcpy(out, tmp, n + 1);
				return;
			}
			/* Always advance past the real closing quote so quotes stay paired */
			i = j;
		}
	}
}

static void parse_signals_body_depth(const char *buf, size_t len,
				     struct megaco_cmd *cmd, unsigned int depth)
{
	if (depth >= MEGACO_MAX_PARSE_DEPTH)
		return;

	size_t pos = skip_ws(buf, len, 0);
	if (pos >= len) {
		if (depth == 0)
			cmd->signals_empty = true;
		return;
	}

	while (pos < len) {
		pos = skip_ws(buf, len, pos);
		if (pos >= len)
			break;
		if (buf[pos] == ',') {
			pos++;
			continue;
		}
		if (buf[pos] == '{') {
			size_t end = find_matching_brace(buf, len, pos);
			pos = (end < len) ? end + 1 : len;
			continue;
		}
		size_t start = pos;
		while (pos < len && is_tok_char(buf[pos]))
			pos++;
		size_t tlen = pos - start;
		if (tlen == 0) {
			pos++;
			continue;
		}
		const char *tok = buf + start;
		pos = skip_ws(buf, len, pos);
		/* Handle SignalList ID syntax: SL=1{andisp{...}, al/ri} */
		if (pos < len && buf[pos] == '=') {
			pos = skip_ws(buf, len, pos + 1);
			while (pos < len && is_tok_char(buf[pos]))
				pos++;
			pos = skip_ws(buf, len, pos);
		}
		const char *sub_ptr = NULL;
		size_t sub_len = 0;
		if (pos < len && buf[pos] == '{') {
			size_t end = find_matching_brace(buf, len, pos);
			if (end < len) {
				sub_ptr = buf + pos + 1;
				sub_len = end - (pos + 1);
				pos = end + 1;
			} else {
				pos = len;
			}
		}

		if (tok_ieq(tok, tlen, "andisp") || tok_ieq(tok, tlen, "andisp/dwa") ||
		    tok_ieq(tok, tlen, "andisp/data") || tok_ieq(tok, tlen, "al/ri") ||
		    tok_ieq(tok, tlen, "xal/ri") || tok_ieq(tok, tlen, "ri")) {
			cmd->signals_mask |= MEGACO_SIG_RING;
			if (sub_ptr && sub_len > 0 && !cmd->caller_id[0])
				extract_caller_id(sub_ptr, sub_len, cmd->caller_id);
		} else if (tok_ieq(tok, tlen, "cg/dt")) {
			cmd->signals_mask |= MEGACO_SIG_DIAL;
		} else if (tok_ieq(tok, tlen, "cg/rb") || tok_ieq(tok, tlen, "cg/rt")) {
			cmd->signals_mask |= MEGACO_SIG_RINGBACK;
		} else if (tok_ieq(tok, tlen, "cg/bt") || tok_ieq(tok, tlen, "cg/ct") ||
			   tok_ieq(tok, tlen, "cg/cw")) {
			cmd->signals_mask |= MEGACO_SIG_BUSY;
		} else if (tok_ieq(tok, tlen, "SL") || tok_ieq(tok, tlen, "SignalList")) {
			/* Signal list: SL=1{andisp{...}, al/ri} */
			if (sub_ptr && sub_len > 0)
				parse_signals_body_depth(sub_ptr, sub_len, cmd, depth + 1);
		}
	}
}

static void parse_signals_body(const char *buf, size_t len, struct megaco_cmd *cmd)
{
	parse_signals_body_depth(buf, len, cmd, 0);
}

static void parse_media_body_depth(const char *buf, size_t len,
				   struct megaco_cmd *cmd, unsigned int depth)
{
	if (depth >= MEGACO_MAX_PARSE_DEPTH)
		return;

	size_t pos = 0;
	while (pos < len) {
		pos = skip_ws(buf, len, pos);
		if (pos >= len)
			break;
		if (buf[pos] == ',') {
			pos++;
			continue;
		}
		size_t start = pos;
		while (pos < len && is_tok_char(buf[pos]))
			pos++;
		size_t tlen = pos - start;
		if (tlen == 0) {
			pos++;
			continue;
		}
		const char *tok = buf + start;
		pos = skip_ws(buf, len, pos);
		if (pos < len && buf[pos] == '=') {
			pos = skip_ws(buf, len, pos + 1);
			while (pos < len && is_tok_char(buf[pos]))
				pos++;
			pos = skip_ws(buf, len, pos);
		}
		if (pos < len && buf[pos] == '{') {
			size_t end = find_matching_brace(buf, len, pos);
			if (end >= len)
				break;
			const char *sub = buf + pos + 1;
			size_t slen = end - (pos + 1);
			pos = end + 1;

			if (tok_ieq(tok, tlen, "R") || tok_ieq(tok, tlen, "Remote")) {
				if (megaco_parse_sdp(sub, slen, &cmd->remote_sdp) == 0)
					cmd->has_remote_sdp = true;
			} else if (tok_ieq(tok, tlen, "L") || tok_ieq(tok, tlen, "Local")) {
				if (megaco_parse_sdp(sub, slen, &cmd->local_sdp) == 0)
					cmd->has_local_sdp = true;
			} else if (tok_ieq(tok, tlen, "ST") || tok_ieq(tok, tlen, "Stream") ||
				   tok_ieq(tok, tlen, "M") || tok_ieq(tok, tlen, "Media")) {
				parse_media_body_depth(sub, slen, cmd, depth + 1);
			}
		}
	}
}

static void parse_media_body(const char *buf, size_t len, struct megaco_cmd *cmd)
{
	parse_media_body_depth(buf, len, cmd, 0);
}

static void parse_sc_body(const char *buf, size_t len, struct megaco_cmd *cmd)
{
	cmd->has_sc = true;
	size_t pos = 0;
	while (pos < len) {
		pos = skip_ws(buf, len, pos);
		if (pos >= len)
			break;
		if (buf[pos] == ',') {
			pos++;
			continue;
		}
		size_t start = pos;
		while (pos < len && is_tok_char(buf[pos]))
			pos++;
		size_t tlen = pos - start;
		if (tlen == 0) {
			pos++;
			continue;
		}
		const char *tok = buf + start;
		pos = skip_ws(buf, len, pos);
		if (pos < len && buf[pos] == '=') {
			pos = skip_ws(buf, len, pos + 1);
			if (pos < len && buf[pos] == '"') {
				size_t qs = pos + 1;
				size_t qe = qs;
				while (qe < len && buf[qe] != '"')
					qe++;
				if (tok_ieq(tok, tlen, "RE") || tok_ieq(tok, tlen, "Reason")) {
					size_t n = qe - qs;
					if (n >= sizeof(cmd->sc_reason))
						n = sizeof(cmd->sc_reason) - 1;
					memcpy(cmd->sc_reason, buf + qs, n);
					cmd->sc_reason[n] = '\0';
				}
				pos = (qe < len) ? qe + 1 : len;
			} else {
				size_t vs = pos;
				while (pos < len && is_tok_char(buf[pos]))
					pos++;
				size_t vlen = pos - vs;
				if (tok_ieq(tok, tlen, "MT") || tok_ieq(tok, tlen, "Method")) {
					size_t n = vlen < sizeof(cmd->sc_method) - 1 ? vlen : sizeof(cmd->sc_method) - 1;
					memcpy(cmd->sc_method, buf + vs, n);
					cmd->sc_method[n] = '\0';
				} else if (tok_ieq(tok, tlen, "AD") || tok_ieq(tok, tlen, "ServiceChangeAddress")) {
					/* Parse [ip]:port or ip:port */
					const char *vp = buf + vs;
					if (vlen > 0 && vp[0] == '[') {
						vp++;
						vlen--;
					}
					size_t iplen = 0;
					while (iplen < vlen && (isdigit((unsigned char)vp[iplen]) || vp[iplen] == '.'))
						iplen++;
					if (iplen > 0 && iplen < sizeof(cmd->sc_handoff_ip)) {
						char tmp[MEGACO_IP_MAX];
						memcpy(tmp, vp, iplen);
						tmp[iplen] = '\0';
						if (megaco_valid_ipv4(tmp)) {
							memcpy(cmd->sc_handoff_ip, tmp, iplen + 1);
							size_t rem_i = iplen;
							if (rem_i < vlen && vp[rem_i] == ']')
								rem_i++;
							if (rem_i < vlen && vp[rem_i] == ':') {
								rem_i++;
								uint32_t pv = 0;
								if (parse_u32(vp + rem_i, vlen - rem_i, &pv) &&
								    pv >= 1 && pv <= 65535)
									cmd->sc_handoff_port = (uint16_t)pv;
							}
						}
					}
				}
			}
		} else if (pos < len && buf[pos] == '{') {
			size_t end = find_matching_brace(buf, len, pos);
			pos = (end < len) ? end + 1 : len;
		}
	}
}

static void parse_cmd_body(const char *buf, size_t len, struct megaco_cmd *cmd)
{
	size_t pos = 0;
	while (pos < len) {
		pos = skip_ws(buf, len, pos);
		if (pos >= len)
			break;
		if (buf[pos] == ',') {
			pos++;
			continue;
		}
		size_t start = pos;
		while (pos < len && is_tok_char(buf[pos]))
			pos++;
		size_t tlen = pos - start;
		if (tlen == 0) {
			pos++;
			continue;
		}
		const char *tok = buf + start;
		pos = skip_ws(buf, len, pos);

		bool has_eq_val = false;
		uint32_t eq_u32 = 0;
		if (pos < len && buf[pos] == '=') {
			pos = skip_ws(buf, len, pos + 1);
			size_t vs = pos;
			while (pos < len && is_tok_char(buf[pos]))
				pos++;
			has_eq_val = parse_u32(buf + vs, pos - vs, &eq_u32);
			pos = skip_ws(buf, len, pos);
		}

		const char *sub = NULL;
		size_t slen = 0;
		if (pos < len && buf[pos] == '{') {
			size_t end = find_matching_brace(buf, len, pos);
			if (end >= len)
				break;
			sub = buf + pos + 1;
			slen = end - (pos + 1);
			pos = end + 1;
		}

		if (tok_ieq(tok, tlen, "E") || tok_ieq(tok, tlen, "Events")) {
			cmd->has_events = true;
			if (has_eq_val)
				cmd->events_req_id = eq_u32;
			if (sub)
				parse_events_body(sub, slen, cmd);
		} else if (tok_ieq(tok, tlen, "SG") || tok_ieq(tok, tlen, "Signals")) {
			cmd->has_signals = true;
			if (sub)
				parse_signals_body(sub, slen, cmd);
			else
				cmd->signals_empty = true;
		} else if (tok_ieq(tok, tlen, "M") || tok_ieq(tok, tlen, "Media")) {
			if (sub)
				parse_media_body(sub, slen, cmd);
		} else if (tok_ieq(tok, tlen, "SV") || tok_ieq(tok, tlen, "Services")) {
			if (sub)
				parse_sc_body(sub, slen, cmd);
		}
	}
}

static void scan_error_code(const char *sub, size_t slen, struct megaco_msg *msg)
{
	if (msg->error_code != 0 || slen < 4)
		return;
	for (size_t i = 0; i + 3 < slen; i++) {
		if ((sub[i] == 'E' || sub[i] == 'e') &&
		    (sub[i + 1] == 'R' || sub[i + 1] == 'r') &&
		    sub[i + 2] == '=' &&
		    (i == 0 || !isalnum((unsigned char)sub[i - 1]))) {
			size_t j = i + 3;
			size_t ds = j;
			while (j < slen && isdigit((unsigned char)sub[j]))
				j++;
			uint32_t ec = 0;
			if (parse_u32(sub + ds, j - ds, &ec)) {
				msg->error_code = (int)ec;
				return;
			}
		}
	}
}

static enum megaco_cmd_type parse_cmd_token(const char *tok, size_t len)
{
	/* Strip optional RFC 3525 O- / W- / O-W- command prefixes */
	while (len > 2 && tok[1] == '-' &&
	       (tok[0] == 'O' || tok[0] == 'o' || tok[0] == 'W' || tok[0] == 'w')) {
		tok += 2;
		len -= 2;
	}

	if (tok_ieq(tok, len, "A") || tok_ieq(tok, len, "Add"))
		return MEGACO_CMD_ADD;
	if (tok_ieq(tok, len, "MF") || tok_ieq(tok, len, "Modify"))
		return MEGACO_CMD_MODIFY;
	if (tok_ieq(tok, len, "MV") || tok_ieq(tok, len, "Move"))
		return MEGACO_CMD_MOVE;
	if (tok_ieq(tok, len, "S") || tok_ieq(tok, len, "Subtract"))
		return MEGACO_CMD_SUBTRACT;
	if (tok_ieq(tok, len, "AV") || tok_ieq(tok, len, "AuditValue"))
		return MEGACO_CMD_AUDIT_VALUE;
	if (tok_ieq(tok, len, "AC") || tok_ieq(tok, len, "AuditCapabilities"))
		return MEGACO_CMD_AUDIT_CAP;
	if (tok_ieq(tok, len, "N") || tok_ieq(tok, len, "Notify"))
		return MEGACO_CMD_NOTIFY;
	if (tok_ieq(tok, len, "SC") || tok_ieq(tok, len, "ServiceChange"))
		return MEGACO_CMD_SERVICE_CHANGE;
	return MEGACO_CMD_UNKNOWN;
}

static void parse_context_body(const char *buf, size_t len,
			       enum megaco_ctx_kind ctx_kind, uint32_t ctx_id,
			       struct megaco_msg *msg)
{
	size_t pos = 0;
	while (pos < len) {
		pos = skip_ws(buf, len, pos);
		if (pos >= len)
			break;
		if (buf[pos] == ',') {
			pos++;
			continue;
		}
		size_t start = pos;
		while (pos < len && is_tok_char(buf[pos]))
			pos++;
		size_t tlen = pos - start;
		if (tlen == 0) {
			pos++;
			continue;
		}
		const char *tok = buf + start;
		pos = skip_ws(buf, len, pos);

		/* Check for ER=<code> inside Reply contexts */
		if ((tok_ieq(tok, tlen, "ER") || tok_ieq(tok, tlen, "Error")) &&
		    pos < len && buf[pos] == '=') {
			pos = skip_ws(buf, len, pos + 1);
			size_t vs = pos;
			while (pos < len && isdigit((unsigned char)buf[pos]))
				pos++;
			uint32_t ec = 0;
			if (parse_u32(buf + vs, pos - vs, &ec) && msg->error_code == 0)
				msg->error_code = (int)ec;
			if (pos < len && buf[pos] == '{') {
				size_t end = find_matching_brace(buf, len, pos);
				pos = (end < len) ? end + 1 : len;
			}
			continue;
		}

		enum megaco_cmd_type ctype = parse_cmd_token(tok, tlen);
		if (ctype == MEGACO_CMD_UNKNOWN) {
			/* Skip unknown descriptor/field inside context */
			if (pos < len && buf[pos] == '=') {
				pos = skip_ws(buf, len, pos + 1);
				while (pos < len && is_tok_char(buf[pos]))
					pos++;
				pos = skip_ws(buf, len, pos);
			}
			if (pos < len && buf[pos] == '{') {
				size_t end = find_matching_brace(buf, len, pos);
				pos = (end < len) ? end + 1 : len;
			}
			continue;
		}

		char term[MEGACO_TERM_MAX] = { 0 };
		if (pos < len && buf[pos] == '=') {
			pos = skip_ws(buf, len, pos + 1);
			size_t ts = pos;
			while (pos < len && is_tok_char(buf[pos]))
				pos++;
			size_t term_len = pos - ts;
			if (term_len >= sizeof(term))
				term_len = sizeof(term) - 1;
			memcpy(term, buf + ts, term_len);
			term[term_len] = '\0';
			pos = skip_ws(buf, len, pos);
		}

		const char *sub = NULL;
		size_t slen = 0;
		if (pos < len && buf[pos] == '{') {
			size_t end = find_matching_brace(buf, len, pos);
			if (end >= len)
				break;
			sub = buf + pos + 1;
			slen = end - (pos + 1);
			pos = end + 1;
		}

		if (msg->num_cmds < MEGACO_MAX_CMDS) {
			struct megaco_cmd *c = &msg->cmds[msg->num_cmds++];
			memset(c, 0, sizeof(*c));
			c->ctx_kind = ctx_kind;
			c->ctx_id = ctx_id;
			c->type = ctype;
			memcpy(c->term, term, sizeof(c->term));
			if (sub) {
				parse_cmd_body(sub, slen, c);
				scan_error_code(sub, slen, msg);
			}
		}
	}
}

static void parse_tx_body(const char *buf, size_t len, struct megaco_msg *msg)
{
	size_t pos = 0;
	while (pos < len) {
		pos = skip_ws(buf, len, pos);
		if (pos >= len)
			break;
		if (buf[pos] == ',') {
			pos++;
			continue;
		}
		size_t start = pos;
		while (pos < len && is_tok_char(buf[pos]))
			pos++;
		size_t tlen = pos - start;
		if (tlen == 0) {
			pos++;
			continue;
		}
		const char *tok = buf + start;
		pos = skip_ws(buf, len, pos);

		if ((tok_ieq(tok, tlen, "ER") || tok_ieq(tok, tlen, "Error")) &&
		    pos < len && buf[pos] == '=') {
			pos = skip_ws(buf, len, pos + 1);
			size_t vs = pos;
			while (pos < len && isdigit((unsigned char)buf[pos]))
				pos++;
			uint32_t ec = 0;
			if (parse_u32(buf + vs, pos - vs, &ec) && msg->error_code == 0)
				msg->error_code = (int)ec;
			if (pos < len && buf[pos] == '{') {
				size_t end = find_matching_brace(buf, len, pos);
				pos = (end < len) ? end + 1 : len;
			}
			continue;
		}

		if ((tok_ieq(tok, tlen, "C") || tok_ieq(tok, tlen, "Context")) &&
		    pos < len && buf[pos] == '=') {
			pos = skip_ws(buf, len, pos + 1);
			size_t cs = pos;
			while (pos < len && is_tok_char(buf[pos]))
				pos++;
			size_t clen = pos - cs;
			enum megaco_ctx_kind kind = MEGACO_CTX_NULL;
			uint32_t cid = 0;
			if (clen == 1 && buf[cs] == '-') {
				kind = MEGACO_CTX_NULL;
			} else if (clen == 1 && buf[cs] == '*') {
				kind = MEGACO_CTX_ALL;
			} else if (clen == 1 && buf[cs] == '$') {
				kind = MEGACO_CTX_CHOOSE;
			} else if (parse_u32(buf + cs, clen, &cid)) {
				kind = MEGACO_CTX_SPECIFIC;
			}
			pos = skip_ws(buf, len, pos);
			if (pos < len && buf[pos] == '{') {
				size_t end = find_matching_brace(buf, len, pos);
				if (end >= len)
					break;
				parse_context_body(buf + pos + 1, end - (pos + 1), kind, cid, msg);
				pos = end + 1;
			}
			continue;
		}

		if (pos < len && buf[pos] == '{') {
			size_t end = find_matching_brace(buf, len, pos);
			pos = (end < len) ? end + 1 : len;
		}
	}
}

size_t megaco_parse_all(const char *buf, size_t len,
			struct megaco_msg *out, size_t max_out)
{
	if (!buf || len == 0 || !out || max_out == 0)
		return 0;

	size_t pos = skip_ws(buf, len, 0);
	if (pos >= len)
		return 0;

	/* Header: !/<ver> <mid> or MEGACO/<ver> <mid> */
	if (pos + 2 < len && buf[pos] == '!' && buf[pos + 1] == '/') {
		pos += 2;
	} else if (starts_with_icase(buf + pos, len - pos, "MEGACO/")) {
		pos += 7;
	} else {
		return 0;
	}

	size_t vs = pos;
	while (pos < len && isdigit((unsigned char)buf[pos]))
		pos++;
	uint32_t ver = 0;
	if (!parse_u32(buf + vs, pos - vs, &ver) || ver < 1 || ver > 3)
		return 0;

	pos = skip_ws(buf, len, pos);
	/* Parse MID (e.g. [10.0.0.1]:2944, <10.0.0.1>:2944, domain.com:2944) */
	size_t ms = pos;
	while (pos < len && !is_ws(buf[pos]) && buf[pos] != '{')
		pos++;
	size_t mlen = pos - ms;
	if (mlen == 0)
		return 0;
	char mid[MEGACO_MID_MAX];
	if (mlen >= sizeof(mid))
		mlen = sizeof(mid) - 1;
	memcpy(mid, buf + ms, mlen);
	mid[mlen] = '\0';

	size_t count = 0;
	bool pending_ack = false;
	uint32_t pending_ack_id = 0;

	/* Parse top-level transactions (T=, P=, PN=, K{}) without overwriting earlier ones */
	while (pos < len) {
		pos = skip_ws(buf, len, pos);
		if (pos >= len)
			break;
		size_t ts = pos;
		while (pos < len && isalpha((unsigned char)buf[pos]))
			pos++;
		size_t tlen = pos - ts;
		if (tlen == 0) {
			pos++;
			continue;
		}
		const char *tok = buf + ts;
		pos = skip_ws(buf, len, pos);

		if (tok_ieq(tok, tlen, "K") || tok_ieq(tok, tlen, "TransactionResponseAck")) {
			if (pos < len && buf[pos] == '{') {
				size_t end = find_matching_brace(buf, len, pos);
				if (end < len) {
					size_t p2 = skip_ws(buf, end, pos + 1);
					size_t ns = p2;
					while (p2 < end && isdigit((unsigned char)buf[p2]))
						p2++;
					uint32_t aid = 0;
					if (parse_u32(buf + ns, p2 - ns, &aid)) {
						if (count > 0) {
							out[count - 1].has_ack = true;
							out[count - 1].ack_tx_id = aid;
						} else {
							pending_ack = true;
							pending_ack_id = aid;
						}
					}
					pos = end + 1;
					continue;
				}
			}
			break;
		}

		enum megaco_tx_type tx_t = MEGACO_TX_NONE;
		if (tok_ieq(tok, tlen, "T") || tok_ieq(tok, tlen, "Transaction"))
			tx_t = MEGACO_TX_REQUEST;
		else if (tok_ieq(tok, tlen, "P") || tok_ieq(tok, tlen, "Reply"))
			tx_t = MEGACO_TX_REPLY;
		else if (tok_ieq(tok, tlen, "PN") || tok_ieq(tok, tlen, "Pending"))
			tx_t = MEGACO_TX_PENDING;

		if (tx_t == MEGACO_TX_NONE) {
			if (pos < len && buf[pos] == '{') {
				size_t end = find_matching_brace(buf, len, pos);
				pos = (end < len) ? end + 1 : len;
			}
			continue;
		}

		if (pos >= len || buf[pos] != '=')
			continue;
		pos = skip_ws(buf, len, pos + 1);
		size_t ids = pos;
		while (pos < len && isdigit((unsigned char)buf[pos]))
			pos++;
		uint32_t tid = 0;
		if (!parse_u32(buf + ids, pos - ids, &tid))
			continue;

		pos = skip_ws(buf, len, pos);
		if (pos >= len || buf[pos] != '{')
			continue;
		size_t end = find_matching_brace(buf, len, pos);
		if (end >= len)
			return 0; /* Truncated/unterminated transaction */

		if (count < max_out) {
			struct megaco_msg *m = &out[count++];
			memset(m, 0, sizeof(*m));
			m->version = (int)ver;
			memcpy(m->mid, mid, mlen + 1);
			m->tx_type = tx_t;
			m->tx_id = tid;
			if (pending_ack) {
				m->has_ack = true;
				m->ack_tx_id = pending_ack_id;
				pending_ack = false;
			}
			parse_tx_body(buf + pos + 1, end - (pos + 1), m);
		}
		pos = end + 1;
	}

	if (count == 0 && pending_ack) {
		struct megaco_msg *m = &out[count++];
		memset(m, 0, sizeof(*m));
		m->version = (int)ver;
		memcpy(m->mid, mid, mlen + 1);
		m->tx_type = MEGACO_TX_ACK;
		m->has_ack = true;
		m->ack_tx_id = pending_ack_id;
	}

	return count;
}

int megaco_parse(const char *buf, size_t len, struct megaco_msg *out)
{
	if (!out)
		return -1;
	memset(out, 0, sizeof(*out));
	return (megaco_parse_all(buf, len, out, 1) >= 1) ? 0 : -1;
}

static int check_sn(int r, size_t cap)
{
	return (r > 0 && (size_t)r < cap) ? r : -1;
}

int megaco_fmt_sc_root(char *buf, size_t cap, int hdr_ver, int req_ver,
		       const char *mid, uint32_t tid, bool with_ts)
{
	int r;
	if (with_ts) {
		char ts[20];
		megaco_format_ts(ts);
		r = snprintf(buf, cap,
			     "!/%d %s\nT=%u{C=-{SC=ROOT{SV{MT=RS,RE=\"901\",V=%d,%s}}}}\n",
			     hdr_ver, mid, tid, req_ver, ts);
	} else {
		r = snprintf(buf, cap,
			     "!/%d %s\nT=%u{C=-{SC=ROOT{SV{MT=RS,RE=\"901\",V=%d}}}}\n",
			     hdr_ver, mid, tid, req_ver);
	}
	return check_sn(r, cap);
}

int megaco_fmt_sc_term(char *buf, size_t cap, int ver, const char *mid,
		       uint32_t tid, const char *term, uint32_t ack_tid)
{
	int r;
	if (ack_tid > 0) {
		r = snprintf(buf, cap,
			     "!/%d %s\nT=%u{C=-{SC=%s{SV{MT=RS,RE=\"901\"}}}}\nK{%u}\n",
			     ver, mid, tid, term, ack_tid);
	} else {
		r = snprintf(buf, cap,
			     "!/%d %s\nT=%u{C=-{SC=%s{SV{MT=RS,RE=\"901\"}}}}\n",
			     ver, mid, tid, term);
	}
	return check_sn(r, cap);
}

int megaco_fmt_keepalive(char *buf, size_t cap, int ver, const char *mid,
			 uint32_t tid)
{
	int r = snprintf(buf, cap, "!/%d %s\nT=%u{C=-{AV=ROOT{}}}\n",
			 ver, mid, tid);
	return check_sn(r, cap);
}

int megaco_fmt_notify_hook(char *buf, size_t cap, int ver, const char *mid,
			   uint32_t tid, uint32_t ctx_id, const char *term,
			   uint32_t req_id, const char *evt_name, bool with_ts)
{
	char ctx_s[16];
	if (ctx_id > 0)
		snprintf(ctx_s, sizeof(ctx_s), "%u", ctx_id);
	else
		snprintf(ctx_s, sizeof(ctx_s), "-");

	int r;
	if (with_ts) {
		char ts[20];
		megaco_format_ts(ts);
		r = snprintf(buf, cap,
			     "!/%d %s\nT=%u{C=%s{N=%s{OE=%u{%s:%s}}}}\n",
			     ver, mid, tid, ctx_s, term, req_id, ts, evt_name);
	} else {
		r = snprintf(buf, cap,
			     "!/%d %s\nT=%u{C=%s{N=%s{OE=%u{%s}}}}\n",
			     ver, mid, tid, ctx_s, term, req_id, evt_name);
	}
	return check_sn(r, cap);
}

int megaco_fmt_notify_digits(char *buf, size_t cap, int ver, const char *mid,
			     uint32_t tid, uint32_t ctx_id, const char *term,
			     uint32_t req_id, const char *digits, bool with_ts)
{
	char ctx_s[16];
	if (ctx_id > 0)
		snprintf(ctx_s, sizeof(ctx_s), "%u", ctx_id);
	else
		snprintf(ctx_s, sizeof(ctx_s), "-");

	int r;
	if (with_ts) {
		char ts[20];
		megaco_format_ts(ts);
		r = snprintf(buf, cap,
			     "!/%d %s\nT=%u{C=%s{N=%s{OE=%u{%s:dd/ce{ ds=\"%s\", Meth=UM}}}}}\n",
			     ver, mid, tid, ctx_s, term, req_id, ts, digits);
	} else {
		r = snprintf(buf, cap,
			     "!/%d %s\nT=%u{C=%s{N=%s{OE=%u{dd/ce{ ds=\"%s\", Meth=UM}}}}}\n",
			     ver, mid, tid, ctx_s, term, req_id, digits);
	}
	return check_sn(r, cap);
}

int megaco_fmt_reply_simple(char *buf, size_t cap, int ver, const char *mid,
			    uint32_t tid, enum megaco_ctx_kind ctx_kind, uint32_t ctx_id,
			    const char *cmd_tok, const char *term)
{
	char ctx_s[16];
	if (ctx_kind == MEGACO_CTX_SPECIFIC && ctx_id > 0)
		snprintf(ctx_s, sizeof(ctx_s), "%u", ctx_id);
	else if (ctx_kind == MEGACO_CTX_ALL)
		snprintf(ctx_s, sizeof(ctx_s), "*");
	else
		snprintf(ctx_s, sizeof(ctx_s), "-");

	int r = snprintf(buf, cap, "!/%d %s\nP=%u{C=%s{%s=%s}}\n",
			 ver, mid, tid, ctx_s, cmd_tok, term);
	return check_sn(r, cap);
}

static const char *cmd_type_to_tok(enum megaco_cmd_type t)
{
	switch (t) {
	case MEGACO_CMD_ADD:            return "A";
	case MEGACO_CMD_MODIFY:         return "MF";
	case MEGACO_CMD_MOVE:           return "MV";
	case MEGACO_CMD_SUBTRACT:       return "S";
	case MEGACO_CMD_AUDIT_VALUE:    return "AV";
	case MEGACO_CMD_AUDIT_CAP:      return "AC";
	case MEGACO_CMD_NOTIFY:         return "N";
	case MEGACO_CMD_SERVICE_CHANGE: return "SC";
	default:                        return "MF";
	}
}

int megaco_fmt_reply_cmds(char *buf, size_t cap, int ver, const char *mid,
			  uint32_t tid, enum megaco_ctx_kind ctx_kind, uint32_t ctx_id,
			  const struct megaco_cmd *cmds, size_t num_cmds)
{
	if (!cmds || num_cmds == 0)
		return -1;
	if (num_cmds == 1)
		return megaco_fmt_reply_simple(buf, cap, ver, mid, tid,
					       ctx_kind, ctx_id,
					       cmd_type_to_tok(cmds[0].type),
					       cmds[0].term);

	char ctx_s[16];
	if (ctx_kind == MEGACO_CTX_SPECIFIC && ctx_id > 0)
		snprintf(ctx_s, sizeof(ctx_s), "%u", ctx_id);
	else if (ctx_kind == MEGACO_CTX_ALL)
		snprintf(ctx_s, sizeof(ctx_s), "*");
	else
		snprintf(ctx_s, sizeof(ctx_s), "-");

	int off = snprintf(buf, cap, "!/%d %s\nP=%u{C=%s{", ver, mid, tid, ctx_s);
	if (off <= 0 || (size_t)off >= cap)
		return -1;
	size_t pos = (size_t)off;

	for (size_t i = 0; i < num_cmds; i++) {
		int r = snprintf(buf + pos, cap - pos, "%s%s=%s",
				 (i > 0) ? "," : "",
				 cmd_type_to_tok(cmds[i].type),
				 cmds[i].term);
		if (r <= 0 || (size_t)r >= cap - pos)
			return -1;
		pos += (size_t)r;
	}

	int tail = snprintf(buf + pos, cap - pos, "}}\n");
	if (tail <= 0 || (size_t)tail >= cap - pos)
		return -1;
	pos += (size_t)tail;
	return (int)pos;
}

static void fmt_ctx_str(char ctx_s[16], enum megaco_ctx_kind ctx_kind, uint32_t ctx_id)
{
	if (ctx_kind == MEGACO_CTX_SPECIFIC && ctx_id > 0)
		snprintf(ctx_s, 16, "%u", ctx_id);
	else if (ctx_kind == MEGACO_CTX_ALL)
		snprintf(ctx_s, 16, "*");
	else
		snprintf(ctx_s, 16, "-");
}

int megaco_fmt_reply_entries(char *buf, size_t cap, int ver, const char *mid,
			     uint32_t tid, const struct megaco_reply_entry *entries,
			     size_t num_entries)
{
	if (!entries || num_entries == 0)
		return -1;

	int off = snprintf(buf, cap, "!/%d %s\nP=%u{", ver, mid, tid);
	if (off <= 0 || (size_t)off >= cap)
		return -1;
	size_t pos = (size_t)off;

	bool ctx_open = false;
	enum megaco_ctx_kind cur_kind = MEGACO_CTX_NULL;
	uint32_t cur_id = 0;

	for (size_t i = 0; i < num_entries; i++) {
		const struct megaco_reply_entry *e = &entries[i];
		bool same_ctx = ctx_open &&
				e->ctx_kind == cur_kind &&
				(e->ctx_kind != MEGACO_CTX_SPECIFIC || e->ctx_id == cur_id);

		if (!same_ctx) {
			char ctx_s[16];
			fmt_ctx_str(ctx_s, e->ctx_kind, e->ctx_id);
			int r = snprintf(buf + pos, cap - pos, "%sC=%s{",
					 ctx_open ? "}," : "", ctx_s);
			if (r <= 0 || (size_t)r >= cap - pos)
				return -1;
			pos += (size_t)r;
			ctx_open = true;
			cur_kind = e->ctx_kind;
			cur_id = e->ctx_id;
		} else {
			int r = snprintf(buf + pos, cap - pos, ",");
			if (r <= 0 || (size_t)r >= cap - pos)
				return -1;
			pos += (size_t)r;
		}

		int r;
		if (e->has_local_sdp) {
			int pt = (e->sdp_codec == G711_PCMU) ? 0 : 8;
			r = snprintf(buf + pos, cap - pos,
				     "%s=%s{M{L{\r\n"
				     "v=0\r\n"
				     "c=IN IP4 %s\r\n"
				     "m=audio %u RTP/AVP %d\r\n"
				     "a=ptime:20\r\n"
				     "}}}",
				     cmd_type_to_tok(e->type), e->term,
				     e->sdp_ip, (unsigned)e->sdp_port, pt);
		} else {
			r = snprintf(buf + pos, cap - pos, "%s=%s",
				     cmd_type_to_tok(e->type), e->term);
		}
		if (r <= 0 || (size_t)r >= cap - pos)
			return -1;
		pos += (size_t)r;
	}

	int tail = snprintf(buf + pos, cap - pos, "}}\n");
	if (tail <= 0 || (size_t)tail >= cap - pos)
		return -1;
	pos += (size_t)tail;
	return (int)pos;
}

int megaco_fmt_reply_add(char *buf, size_t cap, int ver, const char *mid,
			 uint32_t tid, uint32_t ctx_id, const char *phys_term,
			 const char *rtp_term, const char *local_ip, uint16_t rtp_port,
			 enum g711_codec codec)
{
	int pt = (codec == G711_PCMU) ? 0 : 8;
	int r;

	if (phys_term && phys_term[0] && rtp_term && rtp_term[0]) {
		/* Carrier-interoperable L-only Media descriptor with RFC 4566 CRLF SDP */
		r = snprintf(buf, cap,
			     "!/%d %s\nP=%u{C=%u{A=%s,A=%s{M{L{\r\n"
			     "v=0\r\n"
			     "c=IN IP4 %s\r\n"
			     "m=audio %u RTP/AVP %d\r\n"
			     "a=ptime:20\r\n"
			     "}}}}}\n",
			     ver, mid, tid, ctx_id, phys_term, rtp_term,
			     local_ip, (unsigned)rtp_port, pt);
	} else if (rtp_term && rtp_term[0]) {
		r = snprintf(buf, cap,
			     "!/%d %s\nP=%u{C=%u{A=%s{M{L{\r\n"
			     "v=0\r\n"
			     "c=IN IP4 %s\r\n"
			     "m=audio %u RTP/AVP %d\r\n"
			     "a=ptime:20\r\n"
			     "}}}}}\n",
			     ver, mid, tid, ctx_id, rtp_term,
			     local_ip, (unsigned)rtp_port, pt);
	} else {
		r = snprintf(buf, cap,
			     "!/%d %s\nP=%u{C=%u{A=%s}}\n",
			     ver, mid, tid, ctx_id, phys_term ? phys_term : "");
	}
	return check_sn(r, cap);
}

int megaco_fmt_reply_subtract(char *buf, size_t cap, int ver, const char *mid,
			      uint32_t tid, uint32_t ctx_id,
			      const char *term1, const char *term2)
{
	int r;
	if (term2 && term2[0]) {
		r = snprintf(buf, cap, "!/%d %s\nP=%u{C=%u{S=%s{SA},S=%s{SA}}}\n",
			     ver, mid, tid, ctx_id, term1, term2);
	} else {
		r = snprintf(buf, cap, "!/%d %s\nP=%u{C=%u{S=%s{SA}}}\n",
			     ver, mid, tid, ctx_id, term1);
	}
	return check_sn(r, cap);
}

int megaco_fmt_ack(char *buf, size_t cap, int ver, const char *mid, uint32_t tid)
{
	int r = snprintf(buf, cap, "!/%d %s\nK{%u}\n", ver, mid, tid);
	return check_sn(r, cap);
}
