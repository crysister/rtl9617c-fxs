// SPDX-License-Identifier: GPL-2.0-only
/*
 * RFC 3525 H.248.1 / MEGACO text protocol parser and formatter.
 * Pure C11, bounded stack structs, zero dynamic heap allocation.
 */
#ifndef FXS_H248_MEGACO_H
#define FXS_H248_MEGACO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "g711.h"

#define MEGACO_MAX_MSGS      4
#define MEGACO_MAX_CMDS      8
#define MEGACO_MAX_PARSE_DEPTH 8
#define MEGACO_TERM_MAX      48
#define MEGACO_IP_MAX        20
#define MEGACO_CID_MAX       32
#define MEGACO_MID_MAX       64

enum megaco_tx_type {
	MEGACO_TX_NONE = 0,
	MEGACO_TX_REQUEST,  /* T / Transaction */
	MEGACO_TX_REPLY,    /* P / Reply */
	MEGACO_TX_PENDING,  /* PN / Pending */
	MEGACO_TX_ACK,      /* K / TransactionResponseAck */
};

enum megaco_ctx_kind {
	MEGACO_CTX_NULL = 0,     /* C=- */
	MEGACO_CTX_ALL,          /* C=* */
	MEGACO_CTX_CHOOSE,       /* C=$ */
	MEGACO_CTX_SPECIFIC,     /* C=<numeric> */
};

enum megaco_cmd_type {
	MEGACO_CMD_UNKNOWN = 0,
	MEGACO_CMD_ADD,
	MEGACO_CMD_MODIFY,
	MEGACO_CMD_MOVE,
	MEGACO_CMD_SUBTRACT,
	MEGACO_CMD_AUDIT_VALUE,
	MEGACO_CMD_AUDIT_CAP,
	MEGACO_CMD_NOTIFY,
	MEGACO_CMD_SERVICE_CHANGE,
};

/* Armed event bitmask from E=<req_id>{...} */
#define MEGACO_EVT_AL_OF  (1u << 0)
#define MEGACO_EVT_AL_ON  (1u << 1)
#define MEGACO_EVT_AL_FL  (1u << 2)
#define MEGACO_EVT_DD_CE  (1u << 3)
#define MEGACO_EVT_G_SC   (1u << 4)

/* Signals bitmask from SG{...} */
#define MEGACO_SIG_RING      (1u << 0)
#define MEGACO_SIG_DIAL      (1u << 1)
#define MEGACO_SIG_RINGBACK  (1u << 2)
#define MEGACO_SIG_BUSY      (1u << 3)

struct megaco_sdp {
	bool            valid;
	char            ip[MEGACO_IP_MAX];
	uint16_t        port;
	bool            has_pcma;
	bool            has_pcmu;
	enum g711_codec preferred;
};

struct megaco_cmd {
	enum megaco_ctx_kind ctx_kind;
	uint32_t             ctx_id;
	enum megaco_cmd_type type;
	char                 term[MEGACO_TERM_MAX];

	bool                 has_events;
	uint32_t             events_req_id;
	uint32_t             events_mask;

	bool                 has_signals;
	bool                 signals_empty;
	uint32_t             signals_mask;
	char                 caller_id[MEGACO_CID_MAX];

	bool                 has_remote_sdp;
	struct megaco_sdp    remote_sdp;

	bool                 has_local_sdp;
	struct megaco_sdp    local_sdp;

	bool                 has_sc;
	char                 sc_method[16];
	char                 sc_reason[16];
	char                 sc_handoff_ip[MEGACO_IP_MAX];
	uint16_t             sc_handoff_port;
};

struct megaco_msg {
	int                  version;
	char                 mid[MEGACO_MID_MAX];
	enum megaco_tx_type  tx_type;
	uint32_t             tx_id;
	int                  error_code; /* Non-zero if ER=<code> found in Reply */
	bool                 has_ack;
	uint32_t             ack_tx_id;
	size_t               num_cmds;
	struct megaco_cmd    cmds[MEGACO_MAX_CMDS];
};

struct megaco_slice {
	const char *ptr;
	size_t      len;
};

/* Split a UDP payload that may contain multiple concatenated MEGACO messages. */
size_t megaco_split_messages(const char *buf, size_t len,
			     struct megaco_slice *out, size_t max_out);

/* Parse a single MEGACO text message slice into `out` (first transaction). Returns 0 on success, <0 on invalid input. */
int megaco_parse(const char *buf, size_t len, struct megaco_msg *out);

/* Parse all transactions sharing one MEGACO header (e.g. P=1{...} T=2{...}) into `out[0..max_out-1]`.
 * Returns number of transactions parsed (0 on invalid/truncated input). */
size_t megaco_parse_all(const char *buf, size_t len,
			struct megaco_msg *out, size_t max_out);

/* Parse an SDP block (text inside L{...} or R{...}). Returns 0 if c= and m=audio are valid. */
int megaco_parse_sdp(const char *buf, size_t len, struct megaco_sdp *out);

/* Validate strict dotted-quad IPv4 string. */
bool megaco_valid_ipv4(const char *s);

/* Format RFC 3525 17-char centisecond timestamp: YYYYMMDDTHHmmsscc. */
void megaco_format_ts(char out[20]);

/* Message formatters: return byte length (>0) on success, <0 on buffer overflow. */
int megaco_fmt_sc_root(char *buf, size_t cap, int hdr_ver, int req_ver,
		       const char *mid, uint32_t tid, bool with_ts);

int megaco_fmt_sc_term(char *buf, size_t cap, int ver, const char *mid,
		       uint32_t tid, const char *term, uint32_t ack_tid);

/* Lightweight RFC 3525 keepalive (AuditValue on ROOT; does not wipe SBC event subscriptions). */
int megaco_fmt_keepalive(char *buf, size_t cap, int ver, const char *mid,
			 uint32_t tid);

int megaco_fmt_notify_hook(char *buf, size_t cap, int ver, const char *mid,
			   uint32_t tid, uint32_t ctx_id, const char *term,
			   uint32_t req_id, const char *evt_name, bool with_ts);

int megaco_fmt_notify_digits(char *buf, size_t cap, int ver, const char *mid,
			     uint32_t tid, uint32_t ctx_id, const char *term,
			     uint32_t req_id, const char *digits, bool with_ts);

int megaco_fmt_reply_simple(char *buf, size_t cap, int ver, const char *mid,
			    uint32_t tid, enum megaco_ctx_kind ctx_kind, uint32_t ctx_id,
			    const char *cmd_tok, const char *term);

/* Format a Reply covering one or more commands in the same context (e.g. multi-Modify). */
int megaco_fmt_reply_cmds(char *buf, size_t cap, int ver, const char *mid,
			  uint32_t tid, enum megaco_ctx_kind ctx_kind, uint32_t ctx_id,
			  const struct megaco_cmd *cmds, size_t num_cmds);

/* Per-command reply descriptor for RFC 3525 multi-context / mixed-command transactions */
struct megaco_reply_entry {
	enum megaco_ctx_kind ctx_kind;
	uint32_t             ctx_id;
	enum megaco_cmd_type type;
	char                 term[MEGACO_TERM_MAX];
	bool                 has_local_sdp;
	char                 sdp_ip[MEGACO_IP_MAX];
	uint16_t             sdp_port;
	enum g711_codec      sdp_codec;
};

int megaco_fmt_reply_entries(char *buf, size_t cap, int ver, const char *mid,
			     uint32_t tid, const struct megaco_reply_entry *entries,
			     size_t num_entries);

int megaco_fmt_reply_add(char *buf, size_t cap, int ver, const char *mid,
			 uint32_t tid, uint32_t ctx_id, const char *phys_term,
			 const char *rtp_term, const char *local_ip, uint16_t rtp_port,
			 enum g711_codec codec);

int megaco_fmt_reply_subtract(char *buf, size_t cap, int ver, const char *mid,
			      uint32_t tid, uint32_t ctx_id,
			      const char *term1, const char *term2);

int megaco_fmt_ack(char *buf, size_t cap, int ver, const char *mid, uint32_t tid);

#endif /* FXS_H248_MEGACO_H */
