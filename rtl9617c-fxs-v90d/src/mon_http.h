// SPDX-License-Identifier: GPL-2.0-only
#ifndef FXS_MON_HTTP_H
#define FXS_MON_HTTP_H

#include <stdint.h>
#include <stddef.h>

struct fxs_mon_status {
	char state[32];      /* standby, dialing, training, connected */
	char dialed[64];
	char modulation[32];
	char ec[48];
	int  tx_bps;
	int  rx_bps;
	int  snr_db10;
	int  rtd;
	int  echo_delay;
	int  alaw;
	uint64_t pty_rx;
	uint64_t pty_tx;
	int  call_id;
};

/* Start lightweight HTTP live audio monitor server (default bind 127.0.0.1, port 0 disables) */
int  fxs_mon_start(int port, const char *bind_addr, const char *rec_path, int alaw);
void fxs_mon_stop(void);

/* Lock-free audio push from SCHED_FIFO DSP thread (never blocks) */
void fxs_mon_push_mono(const int16_t *pcm, size_t n);
void fxs_mon_push_duplex(const int16_t *rx, const int16_t *tx, size_t n);

/* Mark whether call is in post-CONNECT data mode (for ATM1 auto-mute) */
void fxs_mon_set_data_mute(int muted);

/* Update live status JSON snapshot */
void fxs_mon_set_status(const struct fxs_mon_status *st);

/* Validate HTTP Host (DNS-rebinding defense) and build safe same-host CORS header.
 * Returns 0 if Host is allowed, -1 if request should be rejected (403 Forbidden). */
int fxs_mon_validate_request_cors(const char *req, const char *local_ip,
				  uint16_t local_port, char *cors_out,
				  size_t cors_sz);

#endif /* FXS_MON_HTTP_H */
