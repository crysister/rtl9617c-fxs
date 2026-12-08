// SPDX-License-Identifier: GPL-2.0-only
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "mon_http.h"
#include "v90modem.h"

int16_t v90m_g711_decode(int alaw, uint8_t code)
{
	(void)alaw;
	return (int16_t)code;
}

static int g_checks = 0;
#define CHECK(cond) do { \
	g_checks++; \
	if (!(cond)) { \
		fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #cond); \
		return 1; \
	} \
} while (0)

int main(void)
{
	char cors[256];

	/* 1. Valid same-host HTTP & HTTPS origins against local IP */
	CHECK(fxs_mon_validate_request_cors(
		"GET /status.json HTTP/1.1\r\nHost: 192.168.1.1:8056\r\nOrigin: http://192.168.1.1\r\n\r\n",
		"192.168.1.1", 8056, cors, sizeof(cors)) == 0);
	CHECK(strcmp(cors, "Access-Control-Allow-Origin: http://192.168.1.1\r\nVary: Origin\r\n") == 0);

	CHECK(fxs_mon_validate_request_cors(
		"GET /status.json HTTP/1.1\r\nHost: 192.168.1.1:8056\r\nOrigin: https://192.168.1.1:443\r\n\r\n",
		"192.168.1.1", 8056, cors, sizeof(cors)) == 0);
	CHECK(strcmp(cors, "Access-Control-Allow-Origin: https://192.168.1.1:443\r\nVary: Origin\r\n") == 0);

	CHECK(fxs_mon_validate_request_cors(
		"GET /status.json HTTP/1.1\r\nHost: 127.0.0.1:8056\r\n\r\n",
		"127.0.0.1", 8056, cors, sizeof(cors)) == 0);
	CHECK(cors[0] == '\0');

	/* 2. DNS rebinding defense: reject foreign Host domains (evil.com, 127.0.0.1.evil.com) */
	CHECK(fxs_mon_validate_request_cors(
		"GET /stream.pcm HTTP/1.1\r\nHost: evil.com:8056\r\nOrigin: http://evil.com\r\n\r\n",
		"192.168.1.1", 8056, cors, sizeof(cors)) != 0);
	CHECK(cors[0] == '\0');

	CHECK(fxs_mon_validate_request_cors(
		"GET /stream.pcm HTTP/1.1\r\nHost: 127.0.0.1.evil.com:8056\r\nOrigin: http://127.0.0.1.evil.com\r\n\r\n",
		"127.0.0.1", 8056, cors, sizeof(cors)) != 0);

	/* 3. Duplicate Host header or missing Host or wrong port rejected */
	CHECK(fxs_mon_validate_request_cors(
		"GET /status.json HTTP/1.1\r\nHost: evil.com:8056\r\nHost: 127.0.0.1:8056\r\n\r\n",
		"127.0.0.1", 8056, cors, sizeof(cors)) != 0);
	CHECK(fxs_mon_validate_request_cors(
		"GET /status.json HTTP/1.1\r\n\r\n",
		"127.0.0.1", 8056, cors, sizeof(cors)) != 0);
	CHECK(fxs_mon_validate_request_cors(
		"GET /status.json HTTP/1.1\r\nHost: 127.0.0.1:9999\r\n\r\n",
		"127.0.0.1", 8056, cors, sizeof(cors)) != 0);

	/* 4. Malformed Origin reflection attempts blocked (comma, trailing after ], bad port, cross-site) */
	CHECK(fxs_mon_validate_request_cors(
		"GET /status.json HTTP/1.1\r\nHost: [::1]:8056\r\nOrigin: http://[::1]evil.com\r\n\r\n",
		"127.0.0.1", 8056, cors, sizeof(cors)) == 0);
	CHECK(cors[0] == '\0');

	CHECK(fxs_mon_validate_request_cors(
		"GET /status.json HTTP/1.1\r\nHost: 192.168.1.1:8056\r\nOrigin: http://192.168.1.1:80,https://evil.com\r\n\r\n",
		"192.168.1.1", 8056, cors, sizeof(cors)) == 0);
	CHECK(cors[0] == '\0');

	CHECK(fxs_mon_validate_request_cors(
		"GET /status.json HTTP/1.1\r\nHost: 192.168.1.1:8056\r\nOrigin: http://192.168.1.1:99999\r\n\r\n",
		"192.168.1.1", 8056, cors, sizeof(cors)) == 0);
	CHECK(cors[0] == '\0');

	CHECK(fxs_mon_validate_request_cors(
		"GET /status.json HTTP/1.1\r\nHost: 192.168.1.1:8056\r\nOrigin: http://evil.example\r\n\r\n",
		"192.168.1.1", 8056, cors, sizeof(cors)) == 0);
	CHECK(cors[0] == '\0');

	/* 5. Duplicate Origin headers rejected for CORS */
	CHECK(fxs_mon_validate_request_cors(
		"GET /status.json HTTP/1.1\r\nHost: 127.0.0.1:8056\r\nOrigin: http://127.0.0.1\r\nOrigin: http://evil.com\r\n\r\n",
		"127.0.0.1", 8056, cors, sizeof(cors)) == 0);
	CHECK(cors[0] == '\0');

	printf("ALL %d V90D MON_HTTP SECURITY ASSERTIONS PASSED\n", g_checks);
	return 0;
}
