// SPDX-License-Identifier: GPL-2.0-only
/*
 * Built-in lightweight HTTP / Web Audio / WAV real-time modem speaker monitor
 * for fxs-v90d (PT1500-H10).
 *
 * Completely decoupled from the SCHED_FIFO DSP loop via a lock-free ring buffer:
 *   GET /             - Live HTML5 Web Audio monitor + oscilloscope + last-call player
 *   GET /stream.pcm   - Real-time 8 kHz S16_LE mono PCM (?mode=m1|m2)
 *   GET /stream.wav   - Real-time 8 kHz S16_LE mono WAV stream (VLC / ffplay)
 *   GET /last.wav     - Converts latest V90DLIN1 recording into playable WAV
 *   GET /status.json  - Live JSON modem & PPP telemetry
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "mon_http.h"
#include "v90modem.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define MON_RING_SIZE        16384u  /* 2.048 s @ 8 kHz (power of 2) */
#define MON_RING_MASK        (MON_RING_SIZE - 1u)
#define MON_MAX_CLIENTS      8
#define MON_MAX_REC_BLOCKS   1000000u /* ~160 MB WAV cap, prevents 32-bit size overflow */
#define MON_SOCK_TIMEOUT_SEC 5

enum mon_slot_state {
	MON_SLOT_FREE = 0,
	MON_SLOT_RUNNING = 1,
	MON_SLOT_DONE = 2,
};

struct mon_client_slot {
	enum mon_slot_state state;
	int fd;
	pthread_t tid;
};

static int16_t          g_ring[MON_RING_SIZE];
static uint32_t         g_wp = 0;
static int              g_data_mute = 0;
static int              g_running = 0;
static int              g_srv_fd = -1;
static pthread_t        g_srv_tid;
static int              g_srv_started = 0;
static char             g_rec_path[256] = "";
static int              g_alaw = 0;

static pthread_mutex_t        g_cli_lock = PTHREAD_MUTEX_INITIALIZER;
static struct mon_client_slot g_clients[MON_MAX_CLIENTS];

static pthread_mutex_t  g_st_lock = PTHREAD_MUTEX_INITIALIZER;
static struct fxs_mon_status g_status;

static inline int16_t sat16(int32_t v)
{
	if (v > 32767) return 32767;
	if (v < -32768) return -32768;
	return (int16_t)v;
}

void fxs_mon_push_mono(const int16_t *pcm, size_t n)
{
	uint32_t wp = __atomic_load_n(&g_wp, __ATOMIC_RELAXED);
	for (size_t i = 0; i < n; i++) {
		g_ring[wp & MON_RING_MASK] = pcm[i];
		wp++;
	}
	__atomic_store_n(&g_wp, wp, __ATOMIC_RELEASE);
}

void fxs_mon_push_duplex(const int16_t *rx, const int16_t *tx, size_t n)
{
	uint32_t wp = __atomic_load_n(&g_wp, __ATOMIC_RELAXED);
	for (size_t i = 0; i < n; i++) {
		/* Authentic 2-wire hybrid mix (TX + RX) with gentle +3 dB boost */
		int32_t mix = (((int32_t)rx[i] + (int32_t)tx[i]) * 3) >> 2;
		g_ring[wp & MON_RING_MASK] = sat16(mix);
		wp++;
	}
	__atomic_store_n(&g_wp, wp, __ATOMIC_RELEASE);
}

void fxs_mon_set_data_mute(int muted)
{
	__atomic_store_n(&g_data_mute, muted ? 1 : 0, __ATOMIC_RELEASE);
}

void fxs_mon_set_status(const struct fxs_mon_status *st)
{
	pthread_mutex_lock(&g_st_lock);
	g_status = *st;
	pthread_mutex_unlock(&g_st_lock);
}

static int send_all(int fd, const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	size_t off = 0;
	while (off < len) {
		ssize_t w = send(fd, p + off, len - off, MSG_NOSIGNAL);
		if (w < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (w == 0)
			return -1;
		off += (size_t)w;
	}
	return 0;
}

static void build_wav_header(uint8_t hdr[44], uint32_t data_bytes)
{
	uint32_t riff_sz = (data_bytes == 0xFFFFFFFFu) ? 0xFFFFFFFFu : (data_bytes + 36u);
	uint32_t sr = 8000u;
	uint32_t br = 16000u;
	uint16_t ch = 1u, bits = 16u, align = 2u, fmt = 1u;

	memcpy(hdr + 0, "RIFF", 4);
	memcpy(hdr + 4, &riff_sz, 4);
	memcpy(hdr + 8, "WAVEfmt ", 8);
	uint32_t fmt_sz = 16u;
	memcpy(hdr + 16, &fmt_sz, 4);
	memcpy(hdr + 20, &fmt, 2);
	memcpy(hdr + 22, &ch, 2);
	memcpy(hdr + 24, &sr, 4);
	memcpy(hdr + 28, &br, 4);
	memcpy(hdr + 32, &align, 2);
	memcpy(hdr + 34, &bits, 2);
	memcpy(hdr + 36, "data", 4);
	memcpy(hdr + 40, &data_bytes, 4);
}

static const char INDEX_HTML[] =
"<!DOCTYPE html><html lang='zh-CN'><head><meta charset='utf-8'>"
"<meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>PT1500-H10 56k 拨号实时监听台</title>"
"<style>"
"*{box-sizing:border-box}body{margin:0;padding:20px;background:#0d1117;color:#e6edf3;"
"font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',Roboto,sans-serif;display:flex;"
"justify-content:center}.card{width:100%;max-width:680px;background:#161b22;border:1px solid #30363d;"
"border-radius:14px;padding:22px;box-shadow:0 8px 32px rgba(0,0,0,.4)}"
"h1{margin:0 0 6px;font-size:20px;display:flex;align-items:center;gap:10px}"
".badge{font-size:12px;padding:3px 9px;border-radius:999px;background:#21262d;color:#8b949e;font-weight:600}"
".badge.live{background:#1f6feb;color:#fff}.badge.conn{background:#238636;color:#fff}"
".sub{color:#8b949e;font-size:13px;margin:0 0 18px}"
".grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(135px,1fr));gap:10px;margin-bottom:16px}"
".stat{background:#0d1117;border:1px solid #30363d;border-radius:10px;padding:10px 12px}"
".stat .k{font-size:11px;color:#8b949e;text-transform:uppercase}.stat .v{font-size:15px;font-weight:600;margin-top:4px}"
"canvas{width:100%;height:110px;background:#090d12;border:1px solid #30363d;border-radius:10px;display:block;margin-bottom:16px}"
".row{display:flex;flex-wrap:wrap;gap:10px;align-items:center;margin-bottom:14px}"
"button{border:none;border-radius:9px;padding:10px 18px;font-size:14px;font-weight:600;cursor:pointer;"
"background:#238636;color:#fff;transition:.15s}button:hover{filter:brightness(1.1)}"
"button.stop{background:#da3633}button.sec{background:#21262d;color:#c9d1d9;border:1px solid #30363d}"
"select,input[type=range]{background:#0d1117;color:#e6edf3;border:1px solid #30363d;border-radius:8px;padding:8px 10px;font-size:13px}"
".lbl{font-size:13px;color:#8b949e;display:flex;align-items:center;gap:6px}"
".rec{border-top:1px solid #30363d;padding-top:14px;margin-top:8px}"
"audio{width:100%;margin-top:8px;height:36px}"
"</style></head><body><div class='card'>"
"<h1>📞 PT1500-H10 56k 拨号监听台 <span id='stBadge' class='badge'>STANDBY</span></h1>"
"<p class='sub'>原生 Le9641 16-bit 线路实时混音监听（拨号音 + DTMF + V.8/V.90/V.92 经典握手声）</p>"
"<div class='grid'>"
"<div class='stat'><div class='k'>当前拨号</div><div class='v' id='vDial'>-</div></div>"
"<div class='stat'><div class='k'>协议 / 速率</div><div class='v' id='vRate'>-</div></div>"
"<div class='stat'><div class='k'>信噪比 SNR</div><div class='v' id='vSnr'>-</div></div>"
"<div class='stat'><div class='k'>纠错 / 压缩</div><div class='v' id='vEc'>-</div></div>"
"</div>"
"<canvas id='scope' width='640' height='110'></canvas>"
"<div class='row'>"
"<button id='btnToggle'>🔊 开启实时监听</button>"
"<label class='lbl'>喇叭模式:<select id='selMode'>"
"<option value='m1' selected>ATM1 (握手完自动静音)</option>"
"<option value='m2'>ATM2 (全程常开)</option>"
"</select></label>"
"<label class='lbl'>音量:<input id='vol' type='range' min='0' max='2' step='0.05' value='1.0'></label>"
"</div>"
"<div class='rec'>"
"<div class='row' style='margin-bottom:6px;justify-content:space-between'>"
"<span style='font-size:13px;color:#8b949e'>上一通呼叫录音回放 (/last.wav)</span>"
"<button class='sec' id='btnReloadRec' style='padding:5px 12px;font-size:12px'>🔄 刷新最新录音</button>"
"</div>"
"<audio id='recAudio' controls preload='none' src='/last.wav'></audio>"
"</div></div>"
"<script>"
"let running=false,abortCtrl=null,ac=null,gainNode=null,nextTime=0;"
"const btn=document.getElementById('btnToggle'),sel=document.getElementById('selMode'),vol=document.getElementById('vol');"
"const cvs=document.getElementById('scope'),ctx=cvs.getContext('2d');"
"let wave=new Float32Array(320);"
"function drawScope(){"
"  ctx.fillStyle='#090d12';ctx.fillRect(0,0,cvs.width,cvs.height);"
"  ctx.strokeStyle='#1f6feb';ctx.lineWidth=1.5;ctx.beginPath();"
"  for(let i=0;i<wave.length;i++){"
"    const x=i/(wave.length-1)*cvs.width,y=(0.5-wave[i]*0.45)*cvs.height;"
"    i===0?ctx.moveTo(x,y):ctx.lineTo(x,y);"
"  }ctx.stroke();"
"  if(running)requestAnimationFrame(drawScope);"
"}"
"vol.oninput=()=>{if(gainNode)gainNode.gain.value=parseFloat(vol.value);};"
"sel.onchange=()=>{if(running){stopAudio();startAudio();}};"
"function stopAudio(){"
"  running=false;if(abortCtrl){abortCtrl.abort();abortCtrl=null;}"
"  if(ac){ac.close().catch(()=>{});ac=null;gainNode=null;}"
"  btn.textContent='🔊 开启实时监听';btn.classList.remove('stop');"
"  wave.fill(0);drawScope();"
"}"
"async function startAudio(){"
"  const AC=window.AudioContext||window.webkitAudioContext;"
"  ac=new AC();await ac.resume();"
"  gainNode=ac.createGain();gainNode.gain.value=parseFloat(vol.value);gainNode.connect(ac.destination);"
"  nextTime=ac.currentTime+0.06;running=true;"
"  btn.textContent='🔇 停止监听';btn.classList.add('stop');drawScope();"
"  abortCtrl=new AbortController();"
"  try{"
"    const res=await fetch('/stream.pcm?mode='+sel.value+'&t='+Date.now(),{signal:abortCtrl.signal});"
"    const reader=res.body.getReader();let leftover=new Uint8Array(0);"
"    while(running){"
"      const {value,done}=await reader.read();if(done)break;"
"      let buf=new Uint8Array(leftover.length+value.length);"
"      buf.set(leftover,0);buf.set(value,leftover.length);"
"      const usable=buf.length-(buf.length%2);"
"      leftover=buf.slice(usable);"
"      const ns=usable/2;if(ns<=0)continue;"
"      const dv=new DataView(buf.buffer,buf.byteOffset,usable);"
"      const ab=ac.createBuffer(1,ns,8000);const ch=ab.getChannelData(0);"
"      for(let i=0;i<ns;i++){const s=dv.getInt16(i*2,true)/32768.0;ch[i]=s;if(i<wave.length)wave[i]=s;}"
"      const src=ac.createBufferSource();src.buffer=ab;src.connect(gainNode);"
"      const now=ac.currentTime;"
"      if(nextTime<now+0.02||nextTime>now+0.30)nextTime=now+0.05;"
"      src.start(nextTime);nextTime+=ab.duration;"
"    }"
"  }catch(e){}finally{if(running)stopAudio();}"
"}"
"btn.onclick=()=>running?stopAudio():startAudio();"
"document.getElementById('btnReloadRec').onclick=()=>{const a=document.getElementById('recAudio');a.src='/last.wav?t='+Date.now();a.play().catch(()=>{});};"
"async function pollStatus(){"
"  try{"
"    const r=await fetch('/status.json');const s=await r.json();"
"    const b=document.getElementById('stBadge');b.textContent=(s.state||'standby').toUpperCase();"
"    b.className='badge'+(s.state==='connected'?' conn':(s.state!=='standby'?' live':''));"
"    document.getElementById('vDial').textContent=s.dialed||'-';"
"    document.getElementById('vRate').textContent=s.tx_bps?(s.modulation+' '+s.tx_bps+'/'+s.rx_bps):(s.modulation||'-');"
"    document.getElementById('vSnr').textContent=s.snr_db10>=0?(s.snr_db10/10).toFixed(1)+' dB':'-';"
"    document.getElementById('vEc').textContent=s.ec||'-';"
"  }catch(e){}"
"}"
"drawScope();pollStatus();setInterval(pollStatus,500);"
"</script></body></html>";

static void json_escape(char *dst, size_t dst_sz, const char *src)
{
	size_t o = 0;

	if (!dst || dst_sz == 0)
		return;
	if (!src) {
		dst[0] = '\0';
		return;
	}
	for (size_t i = 0; src[i] != '\0'; i++) {
		unsigned char c = (unsigned char)src[i];
		const char *esc = NULL;
		char ubuf[7];

		if (c == '"')
			esc = "\\\"";
		else if (c == '\\')
			esc = "\\\\";
		else if (c == '\b')
			esc = "\\b";
		else if (c == '\f')
			esc = "\\f";
		else if (c == '\n')
			esc = "\\n";
		else if (c == '\r')
			esc = "\\r";
		else if (c == '\t')
			esc = "\\t";
		else if (c < 0x20u) {
			snprintf(ubuf, sizeof(ubuf), "\\u%04x", (unsigned int)c);
			esc = ubuf;
		}

		if (esc) {
			size_t elen = strlen(esc);
			if (o + elen >= dst_sz)
				break;
			memcpy(dst + o, esc, elen);
			o += elen;
		} else {
			if (o + 1 >= dst_sz)
				break;
			dst[o++] = (char)c;
		}
	}
	dst[o] = '\0';
}

static int parse_authority(const char *s, char *host_out, size_t host_cap,
			   int *has_port_out, uint16_t *port_out)
{
	if (!s || !s[0] || !host_out || host_cap < 2)
		return -1;
	*has_port_out = 0;
	*port_out = 0;

	const char *rest = NULL;
	if (s[0] == '[') {
		const char *rb = strchr(s, ']');
		if (!rb || rb == s + 1)
			return -1;
		size_t inner_len = (size_t)(rb - (s + 1));
		char inner[64];
		if (inner_len == 0 || inner_len >= sizeof(inner))
			return -1;
		memcpy(inner, s + 1, inner_len);
		inner[inner_len] = '\0';
		struct in6_addr in6;
		if (inet_pton(AF_INET6, inner, &in6) != 1)
			return -1;
		size_t full_len = inner_len + 2;
		if (full_len >= host_cap)
			return -1;
		memcpy(host_out, s, full_len);
		host_out[full_len] = '\0';
		rest = rb + 1;
	} else {
		const char *colon = strchr(s, ':');
		size_t hlen = colon ? (size_t)(colon - s) : strlen(s);
		if (hlen == 0 || hlen >= host_cap)
			return -1;
		if (s[0] == '.' || s[0] == '-' || s[hlen - 1] == '.' || s[hlen - 1] == '-')
			return -1;
		for (size_t i = 0; i < hlen; i++) {
			unsigned char c = (unsigned char)s[i];
			int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
				 (c >= '0' && c <= '9') || c == '.' || c == '-';
			if (!ok)
				return -1;
			if (c == '.' && i > 0 && s[i - 1] == '.')
				return -1;
		}
		memcpy(host_out, s, hlen);
		host_out[hlen] = '\0';
		rest = colon ? colon : (s + hlen);
	}

	if (*rest == '\0')
		return 0;
	if (*rest != ':')
		return -1;
	rest++;
	if (*rest == '\0')
		return -1;

	unsigned long pval = 0;
	size_t digits = 0;
	while (*rest) {
		if (*rest < '0' || *rest > '9' || digits >= 5)
			return -1;
		pval = pval * 10ul + (unsigned long)(*rest - '0');
		digits++;
		rest++;
	}
	if (pval == 0 || pval > 65535ul)
		return -1;
	*has_port_out = 1;
	*port_out = (uint16_t)pval;
	return 0;
}

static int is_allowed_host(const char *host, const char *local_ip)
{
	if (!host || !host[0])
		return 0;
	if (local_ip && local_ip[0] && strcasecmp(host, local_ip) == 0)
		return 1;
	if (strcasecmp(host, "localhost") == 0 ||
	    strcmp(host, "127.0.0.1") == 0 ||
	    strcmp(host, "[::1]") == 0)
		return 1;

	char hn[128];
	if (gethostname(hn, sizeof(hn)) == 0) {
		hn[sizeof(hn) - 1] = '\0';
		if (hn[0] && strcasecmp(hn, "localhost") != 0) {
			if (strcasecmp(host, hn) == 0)
				return 1;
			char fqdn[160];
			if (snprintf(fqdn, sizeof(fqdn), "%s.lan", hn) < (int)sizeof(fqdn) &&
			    strcasecmp(host, fqdn) == 0)
				return 1;
			if (snprintf(fqdn, sizeof(fqdn), "%s.local", hn) < (int)sizeof(fqdn) &&
			    strcasecmp(host, fqdn) == 0)
				return 1;
		}
	}
	return 0;
}

/*
 * Validate HTTP Host against local interface IP / localhost / router hostname
 * (mitigating DNS rebinding against /stream.pcm and /last.wav) and emit a
 * canonicalized same-host Access-Control-Allow-Origin header only when Origin
 * parses strictly and matches Host. Never emits wildcard '*'.
 */
int fxs_mon_validate_request_cors(const char *req, const char *local_ip,
				  uint16_t local_port, char *cors_out,
				  size_t cors_sz)
{
	char host_val[128] = "", origin_val[160] = "";
	int host_count = 0, origin_count = 0, origin_bad = 0;
	const char *p = req;

	if (cors_out && cors_sz > 0)
		cors_out[0] = '\0';
	if (!req)
		return -1;

	/* Skip request line */
	const char *first_eol = strstr(p, "\r\n");
	if (!first_eol)
		return -1;
	p = first_eol + 2;

	while (*p) {
		const char *eol = strstr(p, "\r\n");
		size_t llen = eol ? (size_t)(eol - p) : strlen(p);
		if (llen == 0)
			break;
		if (llen > 5 && strncasecmp(p, "Host:", 5) == 0) {
			const char *v = p + 5;
			size_t vl = llen - 5;
			host_count++;
			if (host_count > 1)
				return -1;
			while (vl > 0 && (*v == ' ' || *v == '\t')) { v++; vl--; }
			while (vl > 0 && (v[vl - 1] == ' ' || v[vl - 1] == '\t')) vl--;
			if (vl == 0 || vl >= sizeof(host_val))
				return -1;
			memcpy(host_val, v, vl);
			host_val[vl] = '\0';
		} else if (llen > 7 && strncasecmp(p, "Origin:", 7) == 0) {
			const char *v = p + 7;
			size_t vl = llen - 7;
			origin_count++;
			if (origin_count > 1) {
				origin_bad = 1;
			} else {
				while (vl > 0 && (*v == ' ' || *v == '\t')) { v++; vl--; }
				while (vl > 0 && (v[vl - 1] == ' ' || v[vl - 1] == '\t')) vl--;
				if (vl == 0 || vl >= sizeof(origin_val)) {
					origin_bad = 1;
				} else {
					memcpy(origin_val, v, vl);
					origin_val[vl] = '\0';
				}
			}
		}
		if (!eol)
			break;
		p = eol + 2;
	}

	if (host_count != 1)
		return -1;

	char host_buf[128];
	int host_has_port = 0;
	uint16_t host_port = 0;
	if (parse_authority(host_val, host_buf, sizeof(host_buf),
			    &host_has_port, &host_port) != 0)
		return -1;
	if (host_has_port && local_port != 0 && host_port != local_port)
		return -1;
	if (!is_allowed_host(host_buf, local_ip))
		return -1;

	if (origin_count == 1 && !origin_bad && cors_out && cors_sz > 0) {
		const char *scheme = NULL;
		const char *auth = NULL;
		if (strncmp(origin_val, "http://", 7) == 0) {
			scheme = "http";
			auth = origin_val + 7;
		} else if (strncmp(origin_val, "https://", 8) == 0) {
			scheme = "https";
			auth = origin_val + 8;
		}
		if (scheme && auth) {
			char orig_host[128];
			int orig_has_port = 0;
			uint16_t orig_port = 0;
			if (parse_authority(auth, orig_host, sizeof(orig_host),
					    &orig_has_port, &orig_port) == 0 &&
			    strcasecmp(orig_host, host_buf) == 0) {
				int n;
				if (orig_has_port) {
					n = snprintf(cors_out, cors_sz,
						     "Access-Control-Allow-Origin: %s://%s:%u\r\nVary: Origin\r\n",
						     scheme, orig_host, (unsigned)orig_port);
				} else {
					n = snprintf(cors_out, cors_sz,
						     "Access-Control-Allow-Origin: %s://%s\r\nVary: Origin\r\n",
						     scheme, orig_host);
				}
				if (n <= 0 || (size_t)n >= cors_sz)
					cors_out[0] = '\0';
			}
		}
	}
	return 0;
}

static void handle_status_json(int fd, const char *cors_hdr)
{
	struct fxs_mon_status st;
	char esc_state[192], esc_dialed[384], esc_mod[192], esc_ec[288];
	char body[1536], resp[512];

	pthread_mutex_lock(&g_st_lock);
	st = g_status;
	pthread_mutex_unlock(&g_st_lock);

	st.state[sizeof(st.state) - 1] = '\0';
	st.dialed[sizeof(st.dialed) - 1] = '\0';
	st.modulation[sizeof(st.modulation) - 1] = '\0';
	st.ec[sizeof(st.ec) - 1] = '\0';

	json_escape(esc_state, sizeof(esc_state), st.state);
	json_escape(esc_dialed, sizeof(esc_dialed), st.dialed);
	json_escape(esc_mod, sizeof(esc_mod), st.modulation);
	json_escape(esc_ec, sizeof(esc_ec), st.ec);

	int blen = snprintf(body, sizeof(body),
		"{\"call_id\":%d,\"state\":\"%s\",\"dialed\":\"%s\","
		"\"modulation\":\"%s\",\"ec\":\"%s\","
		"\"tx_bps\":%d,\"rx_bps\":%d,\"snr_db10\":%d,"
		"\"rtd\":%d,\"echo_delay\":%d,"
		"\"pty_rx\":%llu,\"pty_tx\":%llu}",
		st.call_id, esc_state, esc_dialed,
		esc_mod, esc_ec,
		st.tx_bps, st.rx_bps, st.snr_db10,
		st.rtd, st.echo_delay,
		(unsigned long long)st.pty_rx,
		(unsigned long long)st.pty_tx);
	if (blen < 0 || (size_t)blen >= sizeof(body)) {
		const char *err = "HTTP/1.1 500 Internal Server Error\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
		send_all(fd, err, strlen(err));
		return;
	}

	int hlen = snprintf(resp, sizeof(resp),
		"HTTP/1.1 200 OK\r\n"
		"Content-Type: application/json\r\n"
		"Cache-Control: no-store\r\n"
		"%s"
		"Content-Length: %d\r\n"
		"Connection: close\r\n\r\n",
		cors_hdr ? cors_hdr : "", blen);
	if (hlen < 0 || (size_t)hlen >= sizeof(resp))
		return;

	if (send_all(fd, resp, (size_t)hlen) == 0)
		send_all(fd, body, (size_t)blen);
}

static void handle_last_wav(int fd, const char *cors_hdr)
{
	int rfd;
	FILE *fp;
	uint8_t magic[8];
	struct stat st;
	uint8_t hdr[44];
	char resp[512];
	int16_t rx[80], mix[80];
	uint8_t tx_g711[80];

	if (!g_rec_path[0]) {
		const char *nf = "HTTP/1.1 404 Not Found\r\nContent-Length: 16\r\nConnection: close\r\n\r\nNo recording yet";
		send_all(fd, nf, strlen(nf));
		return;
	}

	rfd = open(g_rec_path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (rfd < 0) {
		const char *nf = "HTTP/1.1 404 Not Found\r\nContent-Length: 16\r\nConnection: close\r\n\r\nNo recording yet";
		send_all(fd, nf, strlen(nf));
		return;
	}
	if (fstat(rfd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size < 248) {
		close(rfd);
		const char *nf = "HTTP/1.1 404 Not Found\r\nContent-Length: 16\r\nConnection: close\r\n\r\nNo recording yet";
		send_all(fd, nf, strlen(nf));
		return;
	}

	fp = fdopen(rfd, "rb");
	if (!fp) {
		close(rfd);
		const char *nf = "HTTP/1.1 500 Error\r\nContent-Length: 14\r\nConnection: close\r\n\r\nInternal error";
		send_all(fd, nf, strlen(nf));
		return;
	}
	if (fread(magic, 1, 8, fp) != 8 || memcmp(magic, "V90DLIN1", 8) != 0) {
		fclose(fp);
		const char *nf = "HTTP/1.1 500 Error\r\nContent-Length: 14\r\nConnection: close\r\n\r\nInvalid format";
		send_all(fd, nf, strlen(nf));
		return;
	}

	uint64_t blocks64 = ((uint64_t)st.st_size - 8ULL) / 240ULL;
	if (blocks64 > MON_MAX_REC_BLOCKS)
		blocks64 = MON_MAX_REC_BLOCKS;
	uint64_t data_bytes64 = blocks64 * 160ULL;
	uint32_t data_bytes = (uint32_t)data_bytes64;
	build_wav_header(hdr, data_bytes);

	int hlen = snprintf(resp, sizeof(resp),
		"HTTP/1.1 200 OK\r\n"
		"Content-Type: audio/wav\r\n"
		"Cache-Control: no-store\r\n"
		"%s"
		"Content-Length: %llu\r\n"
		"Connection: close\r\n\r\n",
		cors_hdr ? cors_hdr : "",
		(unsigned long long)(data_bytes64 + 44ULL));
	if (hlen < 0 || (size_t)hlen >= sizeof(resp) ||
	    send_all(fd, resp, (size_t)hlen) < 0 ||
	    send_all(fd, hdr, sizeof(hdr)) < 0) {
		fclose(fp);
		return;
	}

	for (uint64_t b = 0; b < blocks64; b++) {
		if (!__atomic_load_n(&g_running, __ATOMIC_ACQUIRE))
			break;
		if (fread(rx, sizeof(int16_t), 80, fp) != 80 ||
		    fread(tx_g711, 1, 80, fp) != 80)
			break;
		for (int i = 0; i < 80; i++) {
			int16_t txs = v90m_g711_decode(g_alaw, tx_g711[i]);
			int32_t m = (((int32_t)rx[i] + (int32_t)txs) * 3) >> 2;
			mix[i] = sat16(m);
		}
		if (send_all(fd, mix, sizeof(mix)) < 0)
			break;
	}
	fclose(fp);
}

static void handle_stream(int fd, int wav, int mode_m1, const char *cors_hdr)
{
	char resp[512];
	int one = 1;
	uint32_t rp;
	int16_t out[160];
	int fade = 1600; /* 200 ms fade-out counter in M1 mode */

	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

	int hlen = snprintf(resp, sizeof(resp),
		"HTTP/1.1 200 OK\r\n"
		"Content-Type: %s\r\n"
		"Cache-Control: no-store\r\n"
		"%s"
		"Connection: close\r\n\r\n",
		wav ? "audio/wav" : "application/octet-stream",
		cors_hdr ? cors_hdr : "");
	if (hlen < 0 || (size_t)hlen >= sizeof(resp) ||
	    send_all(fd, resp, (size_t)hlen) < 0)
		return;

	if (wav) {
		uint8_t hdr[44];
		build_wav_header(hdr, 0xFFFFFFFFu);
		if (send_all(fd, hdr, sizeof(hdr)) < 0)
			return;
	}

	rp = __atomic_load_n(&g_wp, __ATOMIC_ACQUIRE);

	while (__atomic_load_n(&g_running, __ATOMIC_ACQUIRE)) {
		uint32_t wp = __atomic_load_n(&g_wp, __ATOMIC_ACQUIRE);
		uint32_t avail = wp - rp;
		int muted = mode_m1 ? __atomic_load_n(&g_data_mute, __ATOMIC_ACQUIRE) : 0;

		if (!muted)
			fade = 1600;

		if (avail > 8000u) {
			/* Stay real-time if TCP stalled */
			rp = wp - 160u;
			avail = 160u;
		}

		if (avail >= 160u) {
			for (int i = 0; i < 160; i++) {
				int16_t s = g_ring[rp & MON_RING_MASK];
				rp++;
				if (muted) {
					if (fade > 0) {
						s = (int16_t)(((int32_t)s * fade) / 1600);
						fade--;
					} else {
						s = 0;
					}
				}
				out[i] = s;
			}
			if (send_all(fd, out, sizeof(out)) < 0)
				break;
		} else {
			/* Idle/standby: stream 20 ms of silence to keep browser AudioContext locked */
			usleep(20000);
			if (!__atomic_load_n(&g_running, __ATOMIC_ACQUIRE))
				break;
			wp = __atomic_load_n(&g_wp, __ATOMIC_ACQUIRE);
			if (wp - rp < 160u) {
				memset(out, 0, sizeof(out));
				if (send_all(fd, out, sizeof(out)) < 0)
					break;
			}
		}
	}
}

static void *client_thread(void *arg)
{
	struct mon_client_slot *slot = (struct mon_client_slot *)arg;
	int fd = slot->fd;

	char req[4096];
	struct timeval tv = { .tv_sec = MON_SOCK_TIMEOUT_SEC, .tv_usec = 0 };
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	size_t total = 0;
	int hdr_complete = 0;
	while (total < sizeof(req) - 1) {
		ssize_t n = recv(fd, req + total, sizeof(req) - 1 - total, 0);
		if (n <= 0)
			break;
		total += (size_t)n;
		req[total] = '\0';
		if (strstr(req, "\r\n\r\n") != NULL) {
			hdr_complete = 1;
			break;
		}
	}
	if (total == 0)
		goto done;
	if (!hdr_complete) {
		const char *too_big = "HTTP/1.1 431 Request Header Fields Too Large\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
		send_all(fd, too_big, strlen(too_big));
		goto done;
	}

	char method[16] = "", path[256] = "";
	if (sscanf(req, "%15s %255s", method, path) != 2 || strcmp(method, "GET") != 0) {
		const char *bad = "HTTP/1.1 405 Method Not Allowed\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
		send_all(fd, bad, strlen(bad));
		goto done;
	}

	char local_ip[INET_ADDRSTRLEN] = "";
	uint16_t local_port = 0;
	struct sockaddr_in lsa;
	socklen_t lsa_len = sizeof(lsa);
	if (getsockname(fd, (struct sockaddr *)&lsa, &lsa_len) == 0 && lsa.sin_family == AF_INET) {
		inet_ntop(AF_INET, &lsa.sin_addr, local_ip, sizeof(local_ip));
		local_port = ntohs(lsa.sin_port);
	}

	char cors_hdr[224];
	if (fxs_mon_validate_request_cors(req, local_ip, local_port,
					  cors_hdr, sizeof(cors_hdr)) != 0) {
		const char *forb = "HTTP/1.1 403 Forbidden\r\nContent-Length: 9\r\nConnection: close\r\n\r\nForbidden";
		send_all(fd, forb, strlen(forb));
		goto done;
	}

	int mode_m1 = (strstr(path, "mode=m2") == NULL);

	if (strcmp(path, "/") == 0 || strncmp(path, "/?", 2) == 0 || strcmp(path, "/index.html") == 0) {
		char hdr[256];
		size_t blen = sizeof(INDEX_HTML) - 1;
		int hlen = snprintf(hdr, sizeof(hdr),
			"HTTP/1.1 200 OK\r\n"
			"Content-Type: text/html; charset=utf-8\r\n"
			"Cache-Control: no-store\r\n"
			"Content-Length: %zu\r\n"
			"Connection: close\r\n\r\n", blen);
		if (hlen > 0 && (size_t)hlen < sizeof(hdr) &&
		    send_all(fd, hdr, (size_t)hlen) == 0)
			send_all(fd, INDEX_HTML, blen);
	} else if (strncmp(path, "/status.json", 12) == 0) {
		handle_status_json(fd, cors_hdr);
	} else if (strncmp(path, "/last.wav", 9) == 0) {
		handle_last_wav(fd, cors_hdr);
	} else if (strncmp(path, "/stream.pcm", 11) == 0) {
		handle_stream(fd, 0, mode_m1, cors_hdr);
	} else if (strncmp(path, "/stream.wav", 11) == 0) {
		handle_stream(fd, 1, mode_m1, cors_hdr);
	} else {
		const char *nf = "HTTP/1.1 404 Not Found\r\nContent-Length: 9\r\nConnection: close\r\n\r\nNot Found";
		send_all(fd, nf, strlen(nf));
	}

done:
	pthread_mutex_lock(&g_cli_lock);
	slot->fd = -1;
	slot->state = MON_SLOT_DONE;
	pthread_mutex_unlock(&g_cli_lock);
	close(fd);
	return NULL;
}

static void reap_done_clients(void)
{
	for (int i = 0; i < MON_MAX_CLIENTS; i++) {
		pthread_t tid;
		int should_join = 0;

		pthread_mutex_lock(&g_cli_lock);
		if (g_clients[i].state == MON_SLOT_DONE) {
			tid = g_clients[i].tid;
			g_clients[i].state = MON_SLOT_FREE;
			g_clients[i].fd = -1;
			should_join = 1;
		}
		pthread_mutex_unlock(&g_cli_lock);

		if (should_join)
			pthread_join(tid, NULL);
	}
}

static void *server_thread(void *arg)
{
	(void)arg;
	while (__atomic_load_n(&g_running, __ATOMIC_ACQUIRE)) {
		int cfd = accept4(g_srv_fd, NULL, NULL, SOCK_CLOEXEC);
		if (cfd < 0) {
			if (errno == EINTR)
				continue;
			if (!__atomic_load_n(&g_running, __ATOMIC_ACQUIRE))
				break;
			usleep(50000);
			continue;
		}

		reap_done_clients();

		int slot_idx = -1;
		pthread_mutex_lock(&g_cli_lock);
		for (int i = 0; i < MON_MAX_CLIENTS; i++) {
			if (g_clients[i].state == MON_SLOT_FREE) {
				slot_idx = i;
				g_clients[i].state = MON_SLOT_RUNNING;
				g_clients[i].fd = cfd;
				break;
			}
		}
		pthread_mutex_unlock(&g_cli_lock);

		if (slot_idx < 0) {
			close(cfd);
			continue;
		}

		pthread_attr_t attr;
		pthread_attr_init(&attr);
		pthread_attr_setstacksize(&attr, 128 * 1024);
		if (pthread_create(&g_clients[slot_idx].tid, &attr, client_thread, &g_clients[slot_idx]) != 0) {
			pthread_mutex_lock(&g_cli_lock);
			g_clients[slot_idx].state = MON_SLOT_FREE;
			g_clients[slot_idx].fd = -1;
			pthread_mutex_unlock(&g_cli_lock);
			close(cfd);
		}
		pthread_attr_destroy(&attr);
	}
	return NULL;
}

int fxs_mon_start(int port, const char *bind_addr, const char *rec_path, int alaw)
{
	struct sockaddr_in addr;
	const char *ip = (bind_addr && bind_addr[0]) ? bind_addr : "127.0.0.1";
	int one = 1;

	if (port <= 0 || port > 65535)
		return 0;

	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons((uint16_t)port);
	if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1) {
		errno = EINVAL;
		return -1;
	}

	pthread_mutex_lock(&g_st_lock);
	memset(&g_status, 0, sizeof(g_status));
	snprintf(g_status.state, sizeof(g_status.state), "standby");
	g_status.snr_db10 = -1;
	pthread_mutex_unlock(&g_st_lock);

	pthread_mutex_lock(&g_cli_lock);
	for (int i = 0; i < MON_MAX_CLIENTS; i++) {
		g_clients[i].state = MON_SLOT_FREE;
		g_clients[i].fd = -1;
	}
	pthread_mutex_unlock(&g_cli_lock);

	g_alaw = alaw;
	if (rec_path && rec_path[0])
		snprintf(g_rec_path, sizeof(g_rec_path), "%s", rec_path);
	else
		g_rec_path[0] = '\0';

	g_srv_fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (g_srv_fd < 0)
		return -1;
	setsockopt(g_srv_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

	if (bind(g_srv_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
	    listen(g_srv_fd, 8) < 0) {
		close(g_srv_fd);
		g_srv_fd = -1;
		return -1;
	}

	__atomic_store_n(&g_running, 1, __ATOMIC_RELEASE);
	if (pthread_create(&g_srv_tid, NULL, server_thread, NULL) != 0) {
		__atomic_store_n(&g_running, 0, __ATOMIC_RELEASE);
		close(g_srv_fd);
		g_srv_fd = -1;
		return -1;
	}
	g_srv_started = 1;
	return 0;
}

void fxs_mon_stop(void)
{
	__atomic_store_n(&g_running, 0, __ATOMIC_RELEASE);
	if (g_srv_fd >= 0) {
		shutdown(g_srv_fd, SHUT_RDWR);
		close(g_srv_fd);
		g_srv_fd = -1;
	}
	if (g_srv_started) {
		pthread_join(g_srv_tid, NULL);
		g_srv_started = 0;
	}

	/* Wake any blocked client sockets, then join all active/finished client threads */
	pthread_mutex_lock(&g_cli_lock);
	for (int i = 0; i < MON_MAX_CLIENTS; i++) {
		if (g_clients[i].state == MON_SLOT_RUNNING && g_clients[i].fd >= 0)
			shutdown(g_clients[i].fd, SHUT_RDWR);
	}
	pthread_mutex_unlock(&g_cli_lock);

	for (int i = 0; i < MON_MAX_CLIENTS; i++) {
		pthread_t tid;
		int need_join = 0;

		pthread_mutex_lock(&g_cli_lock);
		if (g_clients[i].state != MON_SLOT_FREE) {
			tid = g_clients[i].tid;
			need_join = 1;
		}
		pthread_mutex_unlock(&g_cli_lock);

		if (need_join) {
			pthread_join(tid, NULL);
			pthread_mutex_lock(&g_cli_lock);
			g_clients[i].state = MON_SLOT_FREE;
			g_clients[i].fd = -1;
			pthread_mutex_unlock(&g_cli_lock);
		}
	}
}
