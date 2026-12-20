// SPDX-License-Identifier: GPL-2.0-only
/*
 * Host unit tests for rtl9617c-fxs-h248 (G.711, Goertzel DTMF, RFC 3525 MEGACO).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/dtmf.h"
#include "../src/g711.h"
#include "../src/megaco.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static int g_tests_run = 0;

#define CHECK(cond) do { \
	g_tests_run++; \
	if (!(cond)) { \
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
		exit(1); \
	} \
} while (0)

static void test_g711(void)
{
	/* Silence & symmetry */
	uint8_t a0 = g711_alaw_encode(0);
	int16_t ad0 = g711_alaw_decode(a0);
	CHECK(abs(ad0) <= 16);

	uint8_t u0 = g711_ulaw_encode(0);
	int16_t ud0 = g711_ulaw_decode(u0);
	CHECK(abs(ud0) <= 8);

	/* Round-trip accuracy across dynamic range */
	static const int16_t samples[] = {
		-32000, -16000, -8000, -2000, -500, -100, 0,
		100, 500, 2000, 8000, 16000, 32000
	};
	for (size_t i = 0; i < sizeof(samples) / sizeof(samples[0]); i++) {
		int16_t s = samples[i];
		int16_t da = g711_alaw_decode(g711_alaw_encode(s));
		int16_t du = g711_ulaw_decode(g711_ulaw_encode(s));
		int tol = abs(s) / 12 + 32;
		CHECK(abs(da - s) <= tol);
		CHECK(abs(du - s) <= tol);
	}

	/* All 256 A-law & u-law codewords round-trip deterministically */
	for (int c = 0; c < 256; c++) {
		int16_t a_pcm = g711_alaw_decode((uint8_t)c);
		uint8_t a_re = g711_alaw_encode(a_pcm);
		CHECK(abs(g711_alaw_decode(a_re) - a_pcm) <= 32);

		int16_t u_pcm = g711_ulaw_decode((uint8_t)c);
		uint8_t u_re = g711_ulaw_encode(u_pcm);
		CHECK(abs(g711_ulaw_decode(u_re) - u_pcm) <= 32);
	}

	/* Bulk helper consistency */
	int16_t pcm_in[160], pcm_out[160];
	uint8_t enc[160];
	for (int i = 0; i < 160; i++)
		pcm_in[i] = (int16_t)(12000.0 * sin(2.0 * M_PI * 1000.0 * i / 8000.0));
	g711_encode_buf(G711_PCMA, pcm_in, enc, 160);
	g711_decode_buf(G711_PCMA, enc, pcm_out, 160);
	for (int i = 0; i < 160; i++)
		CHECK(abs(pcm_out[i] - pcm_in[i]) <= 600);
}

static void synth_dtmf(int16_t *buf, size_t n, double f1, double f2, double amp)
{
	for (size_t i = 0; i < n; i++) {
		double s = amp * 0.5 * (sin(2.0 * M_PI * f1 * i / 8000.0) +
					sin(2.0 * M_PI * f2 * i / 8000.0));
		buf[i] = (int16_t)s;
	}
}

static void test_dtmf(void)
{
	static const double rows[4] = { 697.0, 770.0, 852.0, 941.0 };
	static const double cols[4] = { 1209.0, 1336.0, 1477.0, 1633.0 };
	static const char map[4][4] = {
		{ '1', '2', '3', 'A' },
		{ '4', '5', '6', 'B' },
		{ '7', '8', '9', 'C' },
		{ '*', '0', '#', 'D' },
	};

	int16_t frame[DTMF_FRAME_SAMPLES];
	int16_t silence[DTMF_FRAME_SAMPLES];
	memset(silence, 0, sizeof(silence));

	struct dtmf_detector det;
	dtmf_reset(&det);

	/* Verify all 16 DTMF digits + debounce latch & release */
	for (int r = 0; r < 4; r++) {
		for (int c = 0; c < 4; c++) {
			synth_dtmf(frame, DTMF_FRAME_SAMPLES, rows[r], cols[c], 14000.0);
			CHECK(dtmf_detect_frame(frame, DTMF_FRAME_SAMPLES) == map[r][c]);

			/* 1st frame: debouncing -> 0 */
			CHECK(dtmf_feed(&det, frame, DTMF_FRAME_SAMPLES) == 0);
			/* 2nd frame: fires digit once */
			CHECK(dtmf_feed(&det, frame, DTMF_FRAME_SAMPLES) == map[r][c]);
			/* 3rd frame while still held: suppressed */
			CHECK(dtmf_feed(&det, frame, DTMF_FRAME_SAMPLES) == 0);
			/* 2 frames of silence release latch */
			CHECK(dtmf_feed(&det, silence, DTMF_FRAME_SAMPLES) == 0);
			CHECK(dtmf_feed(&det, silence, DTMF_FRAME_SAMPLES) == 0);
		}
	}

	/* Verify repeated digit "11" works after 40ms gap */
	synth_dtmf(frame, DTMF_FRAME_SAMPLES, rows[0], cols[0], 12000.0);
	CHECK(dtmf_feed(&det, frame, DTMF_FRAME_SAMPLES) == 0);
	CHECK(dtmf_feed(&det, frame, DTMF_FRAME_SAMPLES) == '1');
	CHECK(dtmf_feed(&det, silence, DTMF_FRAME_SAMPLES) == 0);
	CHECK(dtmf_feed(&det, silence, DTMF_FRAME_SAMPLES) == 0);
	CHECK(dtmf_feed(&det, frame, DTMF_FRAME_SAMPLES) == 0);
	CHECK(dtmf_feed(&det, frame, DTMF_FRAME_SAMPLES) == '1');

	/* Reject silence, dial tone (450 Hz), single DTMF tone, and harsh square wave */
	CHECK(dtmf_detect_frame(silence, DTMF_FRAME_SAMPLES) == 0);
	for (size_t i = 0; i < DTMF_FRAME_SAMPLES; i++)
		frame[i] = (int16_t)(12000.0 * sin(2.0 * M_PI * 450.0 * i / 8000.0));
	CHECK(dtmf_detect_frame(frame, DTMF_FRAME_SAMPLES) == 0);

	for (size_t i = 0; i < DTMF_FRAME_SAMPLES; i++)
		frame[i] = (int16_t)(12000.0 * sin(2.0 * M_PI * 697.0 * i / 8000.0));
	CHECK(dtmf_detect_frame(frame, DTMF_FRAME_SAMPLES) == 0);

	/* Speech-like multi-frequency broadband signal must not false-trigger */
	for (size_t i = 0; i < DTMF_FRAME_SAMPLES; i++) {
		double t = (double)i / 8000.0;
		frame[i] = (int16_t)(4000.0 * (sin(2 * M_PI * 300 * t) +
					       sin(2 * M_PI * 697 * t) +
					       sin(2 * M_PI * 1050 * t) +
					       sin(2 * M_PI * 1209 * t) +
					       sin(2 * M_PI * 1900 * t)));
	}
	CHECK(dtmf_detect_frame(frame, DTMF_FRAME_SAMPLES) == 0);
}

static void test_megaco_parse_and_format(void)
{
	struct megaco_msg m;

	/* 1. Carrier real-world Modify with DM, Events, and dial tone */
	const char *carrier_mf =
		"!/2 [10.0.0.4]:2944\n"
		"T=46553953{C=-{MF=USER0010100{DM=DM633233683877{(0x.|1[3-9]xxxxxxxxx)},"
		"E=46246242{dd/ce{DM=DM633233683877},al/on,al/fl},SG{cg/dt}}}}\n";
	CHECK(megaco_parse(carrier_mf, strlen(carrier_mf), &m) == 0);
	CHECK(m.version == 2);
	CHECK(m.tx_type == MEGACO_TX_REQUEST);
	CHECK(m.tx_id == 46553953);
	CHECK(m.num_cmds == 1);
	CHECK(m.cmds[0].type == MEGACO_CMD_MODIFY);
	CHECK(strcmp(m.cmds[0].term, "USER0010100") == 0);
	CHECK(m.cmds[0].has_events && m.cmds[0].events_req_id == 46246242);
	CHECK((m.cmds[0].events_mask & MEGACO_EVT_DD_CE) != 0);
	CHECK((m.cmds[0].events_mask & MEGACO_EVT_AL_ON) != 0);
	CHECK((m.cmds[0].events_mask & MEGACO_EVT_AL_FL) != 0);
	CHECK(m.cmds[0].has_signals && !m.cmds[0].signals_empty);
	CHECK((m.cmds[0].signals_mask & MEGACO_SIG_DIAL) != 0);

	/* 2. Inbound Context Add with BOTH L and R single-line space-separated SDP */
	const char *inbound_add =
		"!/2 [10.0.0.4]:2944\n"
		"T=46554000{C=${A=USER0010100,A=${M{ST=1{O{MO=SR,tdmc/ec=on},"
		"L{ v=0 c=IN IP4 $ m=audio $ RTP/AVP 8 4 0 18 a=ptime:20 },"
		"R{v=0 c=IN IP4 10.0.0.4 m=audio 35026 RTP/AVP 8 18 0 96 97 a=ptime:20}}}}}}\n";
	CHECK(megaco_parse(inbound_add, strlen(inbound_add), &m) == 0);
	CHECK(m.num_cmds == 2);
	CHECK(m.cmds[0].ctx_kind == MEGACO_CTX_CHOOSE);
	CHECK(m.cmds[0].type == MEGACO_CMD_ADD && strcmp(m.cmds[0].term, "USER0010100") == 0);
	CHECK(m.cmds[1].type == MEGACO_CMD_ADD && strcmp(m.cmds[1].term, "$") == 0);
	CHECK(m.cmds[1].has_remote_sdp);
	CHECK(strcmp(m.cmds[1].remote_sdp.ip, "10.0.0.4") == 0);
	CHECK(m.cmds[1].remote_sdp.port == 35026);
	CHECK(m.cmds[1].remote_sdp.has_pcma && m.cmds[1].remote_sdp.has_pcmu);
	CHECK(m.cmds[1].remote_sdp.preferred == G711_PCMA);

	/* 3. Outbound MF=RTP/0 with multi-line CRLF SDP and PCMU preference */
	const char *mf_rtp =
		"MEGACO/2 [10.0.0.4]:2944\r\n"
		"Transaction=46553956{Context=7{Modify=RTP/0{Media{Stream=1{LocalControl{Mode=SendReceive},"
		"Remote{\r\nv=0\r\nc=IN IP4 10.20.30.40\r\nm=audio 27750 RTP/AVP 0 8\r\na=ptime:20\r\n}}}}}}\r\n";
	CHECK(megaco_parse(mf_rtp, strlen(mf_rtp), &m) == 0);
	CHECK(m.tx_type == MEGACO_TX_REQUEST && m.tx_id == 46553956);
	CHECK(m.num_cmds == 1);
	CHECK(m.cmds[0].ctx_kind == MEGACO_CTX_SPECIFIC && m.cmds[0].ctx_id == 7);
	CHECK(m.cmds[0].type == MEGACO_CMD_MODIFY && strcmp(m.cmds[0].term, "RTP/0") == 0);
	CHECK(m.cmds[0].has_remote_sdp);
	CHECK(strcmp(m.cmds[0].remote_sdp.ip, "10.20.30.40") == 0);
	CHECK(m.cmds[0].remote_sdp.port == 27750);
	CHECK(m.cmds[0].remote_sdp.preferred == G711_PCMU);

	/* 4. Incoming ring + caller ID + empty SG{} */
	const char *ring_cmd =
		"!/2 [10.0.0.4]:2944 T=500{C=5{MF=USER0010100{E=99{al/of},SG{andisp{dcli=\"13800138000\"},al/ri}}}}";
	CHECK(megaco_parse(ring_cmd, strlen(ring_cmd), &m) == 0);
	CHECK(m.cmds[0].has_signals && (m.cmds[0].signals_mask & MEGACO_SIG_RING));
	CHECK(strcmp(m.cmds[0].caller_id, "13800138000") == 0);

	const char *stop_sg = "!/2 [10.0.0.4]:2944 T=501{C=5{MF=USER0010100{SG{}}}}";
	CHECK(megaco_parse(stop_sg, strlen(stop_sg), &m) == 0);
	CHECK(m.cmds[0].has_signals && m.cmds[0].signals_empty);

	/* 5. Subtract wildcard + AuditValue + Reply with ER=500 + HandOff AD= */
	const char *sub_cmd = "!/2 [10.0.0.4]:2944 T=502{C=5{O-S=*{}}}";
	CHECK(megaco_parse(sub_cmd, strlen(sub_cmd), &m) == 0);
	CHECK(m.cmds[0].type == MEGACO_CMD_SUBTRACT && strcmp(m.cmds[0].term, "*") == 0);

	const char *av_cmd = "!/2 [10.0.0.4]:2944 T=503{C=-{AV=ROOT{}}}";
	CHECK(megaco_parse(av_cmd, strlen(av_cmd), &m) == 0);
	CHECK(m.cmds[0].type == MEGACO_CMD_AUDIT_VALUE && strcmp(m.cmds[0].term, "ROOT") == 0);

	const char *err_rep = "!/2 [10.0.0.4]:2944 P=1{C=-{SC=ROOT{ER=500{\"Internal Gateway Error\"}}}}";
	CHECK(megaco_parse(err_rep, strlen(err_rep), &m) == 0);
	CHECK(m.tx_type == MEGACO_TX_REPLY && m.error_code == 500);

	const char *ho_cmd = "!/2 [10.0.0.4]:2944 T=504{C=-{SC=ROOT{SV{MT=HO,AD=[10.1.2.3]:2945}}}}";
	CHECK(megaco_parse(ho_cmd, strlen(ho_cmd), &m) == 0);
	CHECK(m.cmds[0].has_sc && strcmp(m.cmds[0].sc_method, "HO") == 0);
	CHECK(strcmp(m.cmds[0].sc_handoff_ip, "10.1.2.3") == 0 && m.cmds[0].sc_handoff_port == 2945);

	/* 6. Multi-message UDP datagram splitting */
	const char *concat =
		"!/2 [10.0.0.4]:2944 P=1{C=-{SC=ROOT}}\n"
		"!/2 [10.0.0.4]:2944 T=700{C=-{MF=USER0010100{E=1234{al/of}}}} K{1}\n";
	struct megaco_slice slices[MEGACO_MAX_MSGS];
	size_t ns = megaco_split_messages(concat, strlen(concat), slices, MEGACO_MAX_MSGS);
	CHECK(ns == 2);
	CHECK(megaco_parse(slices[0].ptr, slices[0].len, &m) == 0 && m.tx_type == MEGACO_TX_REPLY);
	CHECK(megaco_parse(slices[1].ptr, slices[1].len, &m) == 0 && m.tx_type == MEGACO_TX_REQUEST && m.has_ack && m.ack_tx_id == 1);

	/* 7. Formatters produce valid round-trippable MEGACO */
	char buf[1024];
	int n = megaco_fmt_reply_add(buf, sizeof(buf), 2, "<10.0.0.1>:2944", 46553954, 5,
				     "USER0010100", "RTP/0", "10.0.0.1", 9000, G711_PCMA);
	CHECK(n > 0);
	CHECK(strstr(buf, "ST=1") == NULL); /* Carrier requirement: L-only, no ST=1 */
	CHECK(strstr(buf, "O{") == NULL);   /* Carrier requirement: no LocalControl wrapper */
	CHECK(strstr(buf, "A=RTP/0{M{L{") != NULL);
	CHECK(strstr(buf, "c=IN IP4 10.0.0.1\r\n") != NULL);
	CHECK(strstr(buf, "m=audio 9000 RTP/AVP 8\r\n") != NULL);
	CHECK(megaco_parse(buf, (size_t)n, &m) == 0 && m.tx_type == MEGACO_TX_REPLY && m.num_cmds == 2);
	CHECK(m.cmds[1].has_local_sdp && strcmp(m.cmds[1].local_sdp.ip, "10.0.0.1") == 0 && m.cmds[1].local_sdp.port == 9000);

	n = megaco_fmt_sc_root(buf, sizeof(buf), 1, 2, "<10.0.0.1>:2944", 1, true);
	CHECK(n > 0 && strstr(buf, "!/1 <10.0.0.1>:2944") != NULL && strstr(buf, "V=2,") != NULL);

	n = megaco_fmt_notify_digits(buf, sizeof(buf), 2, "<10.0.0.1>:2944", 2, 0,
				     "USER0010100", 46246242, "13900000000", true);
	CHECK(n > 0 && strstr(buf, "dd/ce{ ds=\"13900000000\", Meth=UM}") != NULL);

	/* 8. Malformed / truncated / garbage inputs fail safely without crashing */
	static const char *bad[] = {
		"", "garbage", "!/9 [1.1.1.1] T=1{}", "!/2 [1.1.1.1] T=1{C=-{MF=U{",
		"!/2 [1.1.1.1] T=999999999999999999{}", "!/2 ", "MEGACO/2 [1.1.1.1] {{{{{{",
	};
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
		CHECK(megaco_parse(bad[i], strlen(bad[i]), &m) != 0);

	/* 9. IPv4 validator */
	CHECK(megaco_valid_ipv4("10.0.0.1"));
	CHECK(megaco_valid_ipv4("192.168.1.1"));
	CHECK(!megaco_valid_ipv4("999.1.1.1"));
	CHECK(!megaco_valid_ipv4("10.0.0.1;rm -rf /"));
	CHECK(!megaco_valid_ipv4(""));

	/* 10. Regression tests: SignalList SL=1{...}, overlong quoted param before caller ID,
	 *     deeply nested recursion DoS guard, multi-transaction header, keepalive & multi-reply */
	const char *sl_ring =
		"!/2 [10.0.0.4]:2944 T=600{C=5{MF=USER0010100{SG{SL=1{andisp{dcli=\"13912345678\"},al/ri}}}}}";
	CHECK(megaco_parse(sl_ring, strlen(sl_ring), &m) == 0);
	CHECK(m.cmds[0].has_signals && !m.cmds[0].signals_empty);
	CHECK((m.cmds[0].signals_mask & MEGACO_SIG_RING) != 0);
	CHECK(strcmp(m.cmds[0].caller_id, "13912345678") == 0);

	const char *long_quote =
		"!/2 [10.0.0.4]:2944 T=601{C=5{MF=USER0010100{SG{andisp{meta=\"1234567890123456789012345678901234567890\",dcli=\"13800138000\"}}}}}";
	CHECK(megaco_parse(long_quote, strlen(long_quote), &m) == 0);
	CHECK((m.cmds[0].signals_mask & MEGACO_SIG_RING) != 0);
	CHECK(strcmp(m.cmds[0].caller_id, "13800138000") == 0);

	/* Deeply nested M{M{...}} and SL{SL{...}} must terminate boundedly without stack overflow */
	char deep_buf[2048];
	size_t dp = (size_t)snprintf(deep_buf, sizeof(deep_buf),
				     "!/2 [10.0.0.4]:2944 T=602{C=5{MF=RTP/0{");
	for (int i = 0; i < 120; i++)
		dp += (size_t)snprintf(deep_buf + dp, sizeof(deep_buf) - dp, "M{");
	for (int i = 0; i < 120; i++)
		dp += (size_t)snprintf(deep_buf + dp, sizeof(deep_buf) - dp, "}");
	dp += (size_t)snprintf(deep_buf + dp, sizeof(deep_buf) - dp, "}}}");
	CHECK(megaco_parse(deep_buf, dp, &m) == 0);

	/* Multiple transactions sharing one MEGACO header must NOT overwrite each other */
	const char *multi_tx =
		"!/2 [10.0.0.4]:2944 P=1{C=-{SC=ROOT}} T=200{C=-{MF=USER0010100{E=7{al/of}}}} K{1}";
	struct megaco_msg txs[MEGACO_MAX_MSGS];
	size_t ntx = megaco_parse_all(multi_tx, strlen(multi_tx), txs, MEGACO_MAX_MSGS);
	CHECK(ntx == 2);
	CHECK(txs[0].tx_type == MEGACO_TX_REPLY && txs[0].tx_id == 1 && txs[0].num_cmds == 1);
	CHECK(txs[0].cmds[0].type == MEGACO_CMD_SERVICE_CHANGE);
	CHECK(txs[1].tx_type == MEGACO_TX_REQUEST && txs[1].tx_id == 200 && txs[1].num_cmds == 1);
	CHECK(txs[1].cmds[0].type == MEGACO_CMD_MODIFY && (txs[1].cmds[0].events_mask & MEGACO_EVT_AL_OF));
	CHECK(txs[1].has_ack && txs[1].ack_tx_id == 1);

	/* Lightweight keepalive (AV=ROOT) & multi-command Modify reply */
	n = megaco_fmt_keepalive(buf, sizeof(buf), 2, "<10.0.0.1>:2944", 77);
	CHECK(n > 0 && strstr(buf, "AV=ROOT{}") != NULL && strstr(buf, "901") == NULL);

	struct megaco_cmd mf2[2];
	memset(mf2, 0, sizeof(mf2));
	mf2[0].type = MEGACO_CMD_MODIFY;
	snprintf(mf2[0].term, sizeof(mf2[0].term), "USER0010100");
	mf2[1].type = MEGACO_CMD_MODIFY;
	snprintf(mf2[1].term, sizeof(mf2[1].term), "RTP/0");
	n = megaco_fmt_reply_cmds(buf, sizeof(buf), 2, "<10.0.0.1>:2944", 88,
				  MEGACO_CTX_SPECIFIC, 5, mf2, 2);
	CHECK(n > 0 && strstr(buf, "P=88{C=5{MF=USER0010100,MF=RTP/0}}") != NULL);

	/* 11. Multi-context & mixed Subtract+Modify / Add+Modify replies */
	struct megaco_reply_entry mixed[3];
	memset(mixed, 0, sizeof(mixed));
	mixed[0].ctx_kind = MEGACO_CTX_SPECIFIC;
	mixed[0].ctx_id = 1;
	mixed[0].type = MEGACO_CMD_SUBTRACT;
	snprintf(mixed[0].term, sizeof(mixed[0].term), "USER0010100");
	mixed[1].ctx_kind = MEGACO_CTX_SPECIFIC;
	mixed[1].ctx_id = 1;
	mixed[1].type = MEGACO_CMD_SUBTRACT;
	snprintf(mixed[1].term, sizeof(mixed[1].term), "RTP/0");
	mixed[2].ctx_kind = MEGACO_CTX_NULL;
	mixed[2].type = MEGACO_CMD_MODIFY;
	snprintf(mixed[2].term, sizeof(mixed[2].term), "USER0010100");
	n = megaco_fmt_reply_entries(buf, sizeof(buf), 2, "<10.0.0.1>:2944", 99, mixed, 3);
	CHECK(n > 0 && strstr(buf, "P=99{C=1{S=USER0010100,S=RTP/0},C=-{MF=USER0010100}}") != NULL);

	struct megaco_reply_entry add_mf[3];
	memset(add_mf, 0, sizeof(add_mf));
	add_mf[0].ctx_kind = MEGACO_CTX_SPECIFIC;
	add_mf[0].ctx_id = 7;
	add_mf[0].type = MEGACO_CMD_ADD;
	snprintf(add_mf[0].term, sizeof(add_mf[0].term), "USER0010100");
	add_mf[1].ctx_kind = MEGACO_CTX_SPECIFIC;
	add_mf[1].ctx_id = 7;
	add_mf[1].type = MEGACO_CMD_ADD;
	snprintf(add_mf[1].term, sizeof(add_mf[1].term), "RTP/0");
	add_mf[1].has_local_sdp = true;
	snprintf(add_mf[1].sdp_ip, sizeof(add_mf[1].sdp_ip), "10.0.0.1");
	add_mf[1].sdp_port = 50000;
	add_mf[1].sdp_codec = G711_PCMA;
	add_mf[2].ctx_kind = MEGACO_CTX_NULL;
	add_mf[2].type = MEGACO_CMD_MODIFY;
	snprintf(add_mf[2].term, sizeof(add_mf[2].term), "USER0010100");
	n = megaco_fmt_reply_entries(buf, sizeof(buf), 2, "<10.0.0.1>:2944", 100, add_mf, 3);
	CHECK(n > 0 && strstr(buf, "P=100{C=7{A=USER0010100,A=RTP/0{M{L{\r\n") != NULL);
	CHECK(strstr(buf, "}}},C=-{MF=USER0010100}}") != NULL);

	/* 12. ITU-T H.248.23 andisp/dwa{ddb=<hex>} Bellcore/ETSI SDMF & MDMF Caller ID */
	/* ZTE AGCF SDMF: 04 13 + "12202044" + "13800138000" + trailing checksum 0E */
	const char *ddb_sdmf =
		"!/2 [10.0.0.4]:2944 T=800{C=5{MF=USER0010100{SG{andisp/dwa{ddb=0413313232303230343431333830303133383030300E}}}}}";
	CHECK(megaco_parse(ddb_sdmf, strlen(ddb_sdmf), &m) == 0);
	CHECK((m.cmds[0].signals_mask & MEGACO_SIG_RING) != 0);
	CHECK(strcmp(m.cmds[0].caller_id, "13800138000") == 0);

	/* SDMF where trailing checksum byte is ASCII '5' (0x35): mlen must exclude checksum */
	const char *ddb_sdmf_chk_digit =
		"!/2 [10.0.0.4]:2944 T=801{C=5{MF=USER0010100{SG{SL=1{al/ri,andisp/dwa{ddb=040f31323230323034343032313130303035}}}}}}";
	CHECK(megaco_parse(ddb_sdmf_chk_digit, strlen(ddb_sdmf_chk_digit), &m) == 0);
	CHECK((m.cmds[0].signals_mask & MEGACO_SIG_RING) != 0);
	CHECK(strcmp(m.cmds[0].caller_id, "0211000") == 0);

	/* MDMF (0x80): TLV 0x01 datetime (8B) + TLV 0x02 CLDN "02155550123" (11B) + checksum */
	const char *ddb_mdmf =
		"!/2 [10.0.0.4]:2944 T=802{C=5{MF=USER0010100{SG{andisp/dwa{ddb=\"801701083132323032303434020b3032313535353530313233aa\"}}}}}";
	CHECK(megaco_parse(ddb_mdmf, strlen(ddb_mdmf), &m) == 0);
	CHECK((m.cmds[0].signals_mask & MEGACO_SIG_RING) != 0);
	CHECK(strcmp(m.cmds[0].caller_id, "02155550123") == 0);

	/* Private/unavailable SDMF ('P' = 0x50) inside quotes must NOT leak hex digits as caller_id */
	const char *ddb_priv =
		"!/2 [10.0.0.4]:2944 T=803{C=5{MF=USER0010100{SG{andisp/dwa{ddb=\"0409313232303230343450\"}}}}}";
	CHECK(megaco_parse(ddb_priv, strlen(ddb_priv), &m) == 0);
	CHECK((m.cmds[0].signals_mask & MEGACO_SIG_RING) != 0);
	CHECK(m.cmds[0].caller_id[0] == '\0');

	/* Truncated / malformed ddb= must fail safely with empty caller_id */
	const char *ddb_bad =
		"!/2 [10.0.0.4]:2944 T=804{C=5{MF=USER0010100{SG{andisp/dwa{ddb=0413ZZZZ}}}}}";
	CHECK(megaco_parse(ddb_bad, strlen(ddb_bad), &m) == 0);
	CHECK((m.cmds[0].signals_mask & MEGACO_SIG_RING) != 0);
	CHECK(m.cmds[0].caller_id[0] == '\0');

	/* Busy tone cg/bt signal parsing */
	const char *busy_cmd =
		"!/2 [10.0.0.4]:2944 T=805{C=5{MF=USER0010100{SG{cg/bt}}}}";
	CHECK(megaco_parse(busy_cmd, strlen(busy_cmd), &m) == 0);
	CHECK(m.cmds[0].has_signals && (m.cmds[0].signals_mask & MEGACO_SIG_BUSY) != 0);
}

int main(void)
{
	test_g711();
	test_dtmf();
	test_megaco_parse_and_format();
	printf("ALL %d H.248 UNIT ASSERTIONS PASSED\n", g_tests_run);
	return 0;
}
