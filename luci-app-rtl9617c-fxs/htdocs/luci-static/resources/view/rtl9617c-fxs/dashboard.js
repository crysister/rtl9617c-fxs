'use strict';
'require view';
'require rpc';
'require uci';
'require poll';
'require ui';

var callStatus = rpc.declare({
	object: 'luci.rtl9617c-fxs',
	method: 'status',
	expect: {}
});

var callSetHw = rpc.declare({
	object: 'luci.rtl9617c-fxs',
	method: 'set_hw',
	params: ['ac_profile', 'highpass', 'dial_tone', 'auto_mode', 'tone', 'ring', 'state'],
	expect: {},
	reject: true
});

var callSelftest = rpc.declare({
	object: 'luci.rtl9617c-fxs',
	method: 'selftest',
	expect: {},
	reject: true
});

var callV90dControl = rpc.declare({
	object: 'luci.rtl9617c-fxs',
	method: 'v90d_control',
	params: ['action'],
	expect: {},
	reject: true
});

var callH248Control = rpc.declare({
	object: 'luci.rtl9617c-fxs',
	method: 'h248_control',
	params: ['action'],
	expect: {},
	reject: true
});

var callSipSave = rpc.declare({
	object: 'luci.rtl9617c-fxs',
	method: 'sip_save',
	params: ['settings'],
	expect: {},
	reject: true
});

var callSipControl = rpc.declare({
	object: 'luci.rtl9617c-fxs',
	method: 'sip_control',
	params: ['action'],
	expect: {},
	reject: true
});

var callGetLog = rpc.declare({
	object: 'luci.rtl9617c-fxs',
	method: 'get_log',
	expect: {}
});

var callUciCommit = rpc.declare({
	object: 'uci',
	method: 'commit',
	params: ['config'],
	reject: true
});

return view.extend({
	handleSaveApply: null,
	handleSave: null,
	handleReset: null,

	load: function() {
		return Promise.all([
			callStatus(),
			uci.load('rtl9617c_fxs_v90d').catch(function() { return null; }),
			uci.load('rtl9617c_h248').catch(function() { return null; })
		]);
	},

	render: function(data) {
		var st = data[0] || {};
		var canWrite = L.hasViewPermission();
		var activeTab = (st.sip && st.sip.installed && st.sip.running) ? 'sip'
			: ((st.h248 && st.h248.installed && st.h248.running) ? 'h248'
			: ((st.v90d && st.v90d.installed && st.v90d.running) ? 'v90d' : 'hw'));

		if (!document.getElementById('rtlfxs-css')) {
			document.head.appendChild(E('link', {
				id: 'rtlfxs-css',
				rel: 'stylesheet',
				href: L.resource('rtl9617c-fxs/fxs.css') + '?v=20261208a'
			}));
		}

		/* Live Web Audio Monitor state */
		var audioState = {
			running: false,
			abortCtrl: null,
			ac: null,
			gain: null,
			nextTime: 0,
			wave: new Float32Array(320)
		};

		/* Header badges & dynamic chip description nodes */
		var badgeHw = E('span', { class: 'fx-pill' }, '-');
		var badgeHook = E('span', { class: 'fx-pill' }, '-');
		var badgePe = E('span', { class: 'fx-pill accent' }, _('PE0/PE1 100% Free'));
		var headerSub = E('p', { class: 'fx-sub' }, _('Native ARM64 SLIC management (Le9641/Le9643 ZSI & PEF31001 PCM) for analog handsets and VoIP telephony'));
		var hwDesc = E('p', { class: 'fx-desc' }, _('Native ARM64 SLIC driver (Microsemi Le9641/Le9643 ZSI or MaxLinear PEF31001 PCM). Exposes /dev/fxs0 (8 kHz S16_LE PCM + ioctl) and ALSA hw:0,0 for real-world VoIP/SIP (Asterisk, PJSIP, FreeSWITCH) or analog handsets without using MIPS PE0/PE1.'));
		var diagDesc = E('p', { class: 'fx-desc' }, _('Test physical RJ11 ringing, audio tones, and bit-exact hardware PCM loopback.'));
		var btnLoopback = E('button', {
			type: 'button',
			class: 'fx-btn primary',
			disabled: canWrite ? null : 'disabled',
			click: function() {
				diagOut.className = 'fx-log';
				diagOut.textContent = _('Running 1-second bit-exact hardware PCM loopback test...');
				callSelftest().then(function(r) {
					diagOut.textContent = (r && r.output) ? r.output : _('No output');
					return callStatus().then(updateUI);
				}).catch(function(err) {
					diagOut.textContent = String(err && err.message ? err.message : err);
				});
			}
		}, '⚡ ' + _('Hardware Loopback Self-Test'));

		/* KPI value nodes */
		var kpiChip = E('div', { class: 'v' }, '-');
		var kpiChipSub = E('div', { class: 'd' }, '-');
		var kpiState = E('div', { class: 'v' }, '-');
		var kpiStateSub = E('div', { class: 'd' }, '-');
		var kpiFrames = E('div', { class: 'v' }, '-');
		var kpiFramesSub = E('div', { class: 'd' }, '-');
		var kpiAlsa = E('div', { class: 'v' }, '-');
		var kpiAlsaSub = E('div', { class: 'd' }, '-');
		var kpiH248 = E('div', { class: 'v' }, '-');
		var kpiH248Sub = E('div', { class: 'd' }, '-');
		var kpiModem = E('div', { class: 'v' }, '-');
		var kpiModemSub = E('div', { class: 'd' }, '-');
		var kpiCardH248 = E('div', { class: 'fx-kpi fx-hidden' }, [E('div', { class: 'k' }, _('H.248 Voice')), kpiH248, kpiH248Sub]);
		var kpiSip = E('div', { class: 'v' }, '-');
		var kpiSipSub = E('div', { class: 'd' }, '-');
		var kpiCardSip = E('div', { class: 'fx-kpi fx-hidden' }, [E('div', { class: 'k' }, _('SIP Voice')), kpiSip, kpiSipSub]);
		var kpiCardV90 = E('div', { class: 'fx-kpi fx-hidden' }, [E('div', { class: 'k' }, _('56k Dial-Up')), kpiModem, kpiModemSub]);

		/* Hardware control inputs */
		var selHwAc = E('select', {}, [
			E('option', { value: '600r' }, _('600Ω Flat (Modem / Broadband)')),
			E('option', { value: 'cn' }, _('China PSTN (200+680||100nF Voice)')),
			E('option', { value: 'raw' }, _('Bypass AC Filters (Calibration)'))
		]);
		var selHwHpf = E('select', {}, [
			E('option', { value: '1' }, _('Enabled (200 Hz DC/Hum Rejection)')),
			E('option', { value: '0' }, _('Disabled'))
		]);
		var selHwDial = E('select', {}, [
			E('option', { value: 'dial' }, _('China PSTN (450 Hz)')),
			E('option', { value: 'us_dial' }, _('North America (350+440 Hz)')),
			E('option', { value: 'jp_dial' }, _('Japan NTT (400 Hz)')),
			E('option', { value: 'off' }, _('Silent'))
		]);
		var selHwAuto = E('select', {}, [
			E('option', { value: '1' }, _('Enabled (Auto Active + Dial Tone on Off-Hook)')),
			E('option', { value: '0' }, _('Manual / Application Controlled (VoIP / v90d)'))
		]);
		var selTestTone = E('select', {}, [
			E('option', { value: 'off' }, _('Off')),
			E('option', { value: 'dial' }, _('450 Hz Dial Tone (CN)')),
			E('option', { value: 'us_dial' }, _('350+440 Hz Dial Tone (US)')),
			E('option', { value: 'jp_dial' }, _('400 Hz Dial Tone (JP)')),
			E('option', { value: 'busy' }, _('Busy Tone')),
			E('option', { value: 'ringback' }, _('Ringback Tone')),
			E('option', { value: 'ced' }, _('2100 Hz V.25 Answer Tone')),
			E('option', { value: '1khz' }, _('1000 Hz Calibration Tone'))
		]);
		var diagOut = E('pre', { class: 'fx-log fx-hidden' }, '');

		/* H.248 / MEGACO form controls */
		var h248Cfg = (st.h248 && st.h248.config) ? st.h248.config : {};
		var chkH248En = E('input', { type: 'checkbox', checked: h248Cfg.enabled === '1' ? 'checked' : null });
		var chkH248Ts = E('input', { type: 'checkbox', checked: h248Cfg.use_timestamp !== '0' ? 'checked' : null });
		var chkH248Sym = E('input', { type: 'checkbox', checked: h248Cfg.symmetric_rtp === '1' ? 'checked' : null });
		var chkH248Ho = E('input', { type: 'checkbox', checked: h248Cfg.allow_handoff === '1' ? 'checked' : null });
		var chkH248Verb = E('input', { type: 'checkbox', checked: h248Cfg.verbose === '1' ? 'checked' : null });
		var inpH248Iface = E('input', { type: 'text', placeholder: 'voip', value: h248Cfg.interface || 'voip' });
		var inpH248LocalIp = E('input', { type: 'text', placeholder: _('Auto from voice interface'), value: h248Cfg.local_ip || '' });
		var inpH248LocalPort = E('input', { type: 'number', min: '1', max: '65535', value: h248Cfg.local_port || '2944' });
		var inpH248MgcIp = E('input', { type: 'text', placeholder: '10.x.x.x', value: h248Cfg.mgc_ip || '' });
		var inpH248MgcPort = E('input', { type: 'number', min: '1', max: '65535', value: h248Cfg.mgc_port || '2944' });
		var inpH248BakIp = E('input', { type: 'text', placeholder: _('Optional backup MGC IP'), value: h248Cfg.backup_mgc_ip || '' });
		var inpH248BakPort = E('input', { type: 'number', min: '1', max: '65535', value: h248Cfg.backup_mgc_port || '2944' });
		var selH248MidFmt = E('select', {}, [
			E('option', { value: 'angle' }, _('<ip>:port (Carrier Default)')),
			E('option', { value: 'bracket' }, _('[ip]:port (RFC 3525 Standard)'))
		]);
		var inpH248Mid = E('input', { type: 'text', placeholder: _('Leave blank to auto-generate'), value: h248Cfg.mid || '' });
		var inpH248Term = E('input', { type: 'text', value: h248Cfg.term_id || 'USER0010100' });
		var inpH248RtpPfx = E('input', { type: 'text', value: h248Cfg.rtp_prefix || 'RTP/' });
		var inpH248RtpPort = E('input', { type: 'number', min: '1024', max: '65535', value: h248Cfg.rtp_port || '9000' });
		var selH248Codec = E('select', {}, [
			E('option', { value: 'pcma' }, _('G.711 A-law (PCMA / PT=8, CN Default)')),
			E('option', { value: 'pcmu' }, _('G.711 μ-law (PCMU / PT=0)'))
		]);
		var selH248Ac = E('select', {}, [
			E('option', { value: 'cn' }, _('China PSTN (Recommended)')),
			E('option', { value: '600r' }, _('600Ω Flat')),
			E('option', { value: 'raw' }, _('Bypass'))
		]);
		var selH248Dial = E('select', {}, [
			E('option', { value: 'dial' }, _('China PSTN (450 Hz)')),
			E('option', { value: 'us_dial' }, _('North America (350+440 Hz)')),
			E('option', { value: 'jp_dial' }, _('Japan NTT (400 Hz)')),
			E('option', { value: 'off' }, _('No Dial Tone'))
		]);
		var selH248Cid = E('select', {}, [
			E('option', { value: 'mdmf' }, 'Bell 202 / MDMF'),
			E('option', { value: 'sdmf' }, 'Bell 202 / SDMF'),
			E('option', { value: 'off' }, _('Off'))
		]);
		var selH248Ver = E('select', {}, [
			E('option', { value: '2' }, _('H.248 v2 (Recommended)')),
			E('option', { value: '1' }, _('H.248 v1')),
			E('option', { value: '3' }, _('H.248 v3'))
		]);
		var inpH248DigTo = E('input', { type: 'number', min: '1', max: '15', value: h248Cfg.digit_timeout || '4' });
		var inpH248MaxDig = E('input', { type: 'number', min: '1', max: '32', value: h248Cfg.max_digits || '11' });
		var inpH248Ka = E('input', { type: 'number', min: '30', max: '3600', value: h248Cfg.keepalive || '180' });

		selH248MidFmt.value = h248Cfg.mid_format || 'angle';
		selH248Codec.value = h248Cfg.codec || 'pcma';
		selH248Ac.value = h248Cfg.ac_profile || 'cn';
		selH248Dial.value = h248Cfg.dial_tone || 'dial';
		selH248Cid.value = h248Cfg.cid_format || 'mdmf';
		selH248Ver.value = h248Cfg.proto_ver || '2';

		var h248RegPill = E('span', { class: 'fx-pill' }, '-');
		var h248CallPill = E('span', { class: 'fx-pill' }, '-');
		var h248LiveText = E('div', { class: 'fx-desc' }, '-');
		var h248StatsText = E('div', { class: 'fx-desc', style: 'font-family:var(--fx-mono);font-size:12px' }, '-');
		var h248LogPre = E('pre', { class: 'fx-log' }, _('Click Refresh to load H.248 voice logs...'));

		/* SIP / IMS form controls */
		var sipCfg = (st.sip && st.sip.config) ? st.sip.config : {};
		var chkSipEn = E('input', { type: 'checkbox', checked: sipCfg.enabled === '1' ? 'checked' : null });
		var chkSipSym = E('input', { type: 'checkbox', checked: sipCfg.symmetric_rtp === '1' ? 'checked' : null });
		var chkSipVerb = E('input', { type: 'checkbox', checked: sipCfg.verbose === '1' ? 'checked' : null });
		var inpSipIface = E('input', { type: 'text', placeholder: 'voip', value: sipCfg.interface || 'voip' });
		var inpSipLocalIp = E('input', { type: 'text', placeholder: _('Auto from voice interface'), value: sipCfg.local_ip || '' });
		var inpSipLocalPort = E('input', { type: 'number', min: '1', max: '65535', value: sipCfg.local_port || '5060' });
		var inpSipServer = E('input', { type: 'text', placeholder: _('Registrar host/IP, e.g. xx.ctcims.cn'), value: sipCfg.server || '' });
		var inpSipServerPort = E('input', { type: 'number', min: '1', max: '65535', value: sipCfg.server_port || '5060' });
		var inpSipBackup = E('input', { type: 'text', value: sipCfg.backup_server || '' });
		var inpSipBackupPort = E('input', { type: 'number', min: '1', max: '65535', value: sipCfg.backup_server_port || '5060' });
		var inpSipAgent = E('input', { type: 'text', value: sipCfg.user_agent || 'fxs-sipd/1.0', maxlength: '127' });
		var inpSipImmediate = E('input', { type: 'text', value: sipCfg.immediate || '' });
		var inpSipEvent = E('input', { type: 'text', value: sipCfg.telephone_event_pt || '0' });
		var chkSipStrict = E('input', { type: 'checkbox', checked: sipCfg.strict_port === '1' ? 'checked' : null });
		var chkSipPpi = E('input', { type: 'checkbox', checked: sipCfg.p_preferred_identity === '1' ? 'checked' : null });
		var inpSipProxy = E('input', { type: 'text', placeholder: _('Outbound proxy / BAC IP (optional)'), value: sipCfg.outbound_proxy || '' });
		var inpSipProxyPort = E('input', { type: 'number', min: '1', max: '65535', value: sipCfg.outbound_proxy_port || '5060' });
		var inpSipDomain = E('input', { type: 'text', placeholder: 'xx.ctcims.cn', value: sipCfg.domain || '' });
		var inpSipUser = E('input', { type: 'text', placeholder: '+8621xxxxxxxx', value: sipCfg.username || '' });
		var inpSipAuthUser = E('input', { type: 'text', placeholder: _('Defaults to username'), value: sipCfg.auth_username || '' });
		var inpSipPassword = E('input', { type: 'password', autocomplete: 'new-password', placeholder: sipCfg.password_set ? _('Unchanged if left blank') : _('VoIP auth password'), value: '' });
		var inpSipExpires = E('input', { type: 'number', min: '60', max: '86400', value: sipCfg.expires || '3600' });
		var inpSipRtpPort = E('input', { type: 'number', min: '1024', max: '65535', value: sipCfg.rtp_port || '9000' });
		var selSipCodec = E('select', {}, [
			E('option', { value: 'pcma' }, _('G.711 A-law (PCMA / PT=8, CN Default)')),
			E('option', { value: 'pcmu' }, _('G.711 μ-law (PCMU / PT=0)'))
		]);
		var selSipAc = E('select', {}, [
			E('option', { value: 'cn' }, _('China PSTN (Recommended)')),
			E('option', { value: '600r' }, _('600Ω Flat')),
			E('option', { value: 'raw' }, _('Bypass'))
		]);
		var selSipDial = E('select', {}, [
			E('option', { value: 'dial' }, _('China PSTN (450 Hz)')),
			E('option', { value: 'us_dial' }, _('North America (350+440 Hz)')),
			E('option', { value: 'jp_dial' }, _('Japan NTT (400 Hz)')),
			E('option', { value: 'off' }, _('No Dial Tone'))
		]);
		var inpSipDigTo = E('input', { type: 'number', min: '1', max: '15', value: sipCfg.digit_timeout || '4' });
		var inpSipMaxDig = E('input', { type: 'number', min: '1', max: '32', value: sipCfg.max_digits || '11' });
		var inpSipKa = E('input', { type: 'number', min: '0', max: '3600', value: sipCfg.keepalive || '180' });

		selSipCodec.value = sipCfg.codec || 'pcma';
		selSipAc.value = sipCfg.ac_profile || 'cn';
		selSipDial.value = sipCfg.dial_tone || 'dial';
		var selSipCid = E('select', {}, [
			E('option', { value: 'sdmf' }, 'Bell 202 / SDMF'),
			E('option', { value: 'mdmf' }, 'Bell 202 / MDMF'),
			E('option', { value: 'off' }, _('Off'))
		]);
		selSipCid.value = sipCfg.cid_format || 'sdmf';

		var sipRegPill = E('span', { class: 'fx-pill' }, '-');
		var sipCallPill = E('span', { class: 'fx-pill' }, '-');
		var sipLiveText = E('div', { class: 'fx-desc' }, '-');
		var sipStatsText = E('div', { class: 'fx-desc', style: 'font-family:var(--fx-mono);font-size:12px' }, '-');
		var sipLogPre = E('pre', { class: 'fx-log' }, _('Click Refresh to load SIP voice logs...'));

		/* V90D form controls */
		var v90Cfg = (st.v90d && st.v90d.config) ? st.v90d.config : {};
		var chkV90En = E('input', { type: 'checkbox', checked: v90Cfg.enabled === '1' ? 'checked' : null });
		var selV90Dial = E('select', {}, [
			E('option', { value: 'us_dial' }, _('North America (350+440 Hz, CX93010 Default)')),
			E('option', { value: 'dial' }, _('China PSTN (450 Hz)')),
			E('option', { value: 'jp_dial' }, _('Japan NTT (400 Hz)')),
			E('option', { value: 'off' }, _('No Dial Tone'))
		]);
		var selV90Mode = E('select', {}, [
			E('option', { value: 'v92' }, _('V.92 + V.90 + V.34 (Up to 56k/48k)')),
			E('option', { value: 'v90' }, _('V.90 + V.34 (Up to 56k/33.6k)')),
			E('option', { value: 'v34' }, _('V.34 Max (Up to 33.6k/33.6k)'))
		]);
		var selV90Law = E('select', {}, [
			E('option', { value: 'ulaw' }, _('μ-law (US / Conexant Default)')),
			E('option', { value: 'alaw' }, _('A-law (EU / CN)'))
		]);
		var selV90Ac = E('select', {}, [
			E('option', { value: '600r' }, _('600Ω Flat (Recommended)')),
			E('option', { value: 'cn' }, _('China PSTN')),
			E('option', { value: 'raw' }, _('Bypass'))
		]);
		var chkV90Qc = E('input', { type: 'checkbox', checked: v90Cfg.quick_connect !== '0' ? 'checked' : null });
		var inpV90Dbm = E('input', { type: 'number', min: '-24', max: '-6', value: v90Cfg.tx_dbm0 || '-12' });
		var inpV90Local = E('input', { type: 'text', value: v90Cfg.local_ip || '192.168.1.250' });
		var inpV90Remote = E('input', { type: 'text', value: v90Cfg.remote_ip || '192.168.1.251' });
		var inpV90Dns = E('input', { type: 'text', value: v90Cfg.dns_ip || '192.168.1.1' });
		var inpV90Port = E('input', { type: 'number', min: '0', max: '65535', value: v90Cfg.http_port || '8056' });
		var curHttpBind = v90Cfg.http_bind || '127.0.0.1';
		var selV90Bind = E('select', {}, [
			E('option', { value: '127.0.0.1' }, _('Loopback Only (127.0.0.1 — Secure Default)')),
			E('option', { value: '0.0.0.0' }, _('All Interfaces / LAN (0.0.0.0 — Trusted LAN Only)'))
		]);
		if (curHttpBind !== '127.0.0.1' && curHttpBind !== '0.0.0.0')
			selV90Bind.appendChild(E('option', { value: curHttpBind }, curHttpBind));
		var chkV90Fw = E('input', { type: 'checkbox', checked: v90Cfg.auto_firewall !== '0' ? 'checked' : null });
		var chkV90Rec = E('input', { type: 'checkbox', checked: v90Cfg.record !== '0' ? 'checked' : null });

		selV90Dial.value = v90Cfg.dial_tone || 'us_dial';
		selV90Mode.value = v90Cfg.modem_mode || 'v92';
		selV90Law.value = v90Cfg.law || 'ulaw';
		selV90Ac.value = v90Cfg.ac_profile || '600r';
		selV90Bind.value = curHttpBind;

		/* V90D live monitor widgets */
		var v90StatusPill = E('span', { class: 'fx-pill' }, '-');
		var v90LiveText = E('div', { class: 'fx-desc' }, '-');
		var v90MonHint = E('div', { class: 'fx-desc fx-hidden' }, '');
		var scopeCanvas = E('canvas', { class: 'fx-scope', width: '640', height: '100' });
		var btnAudioToggle = E('button', { type: 'button', class: 'fx-btn good' }, '🔊 ' + _('Start Live Audio Monitor'));
		var selAudioMode = E('select', {}, [
			E('option', { value: 'm1' }, _('ATM1 (Auto-Mute After Connect)')),
			E('option', { value: 'm2' }, _('ATM2 (Always On)'))
		]);
		var inpAudioVol = E('input', { type: 'range', min: '0', max: '2', step: '0.05', value: '1.0', style: 'width:110px' });
		var linkStandalone = E('a', { class: 'fx-btn', target: '_blank', rel: 'noopener' }, '↗ ' + _('Open Standalone Monitor'));
		var recPlayer = E('audio', { controls: 'controls', preload: 'none', style: 'width:100%;margin-top:8px;height:36px' });
		var btnRefreshRec = E('button', { type: 'button', class: 'fx-btn' }, '🔄 ' + _('Play Latest Recording'));
		var logPre = E('pre', { class: 'fx-log' }, _('Click Refresh to load dial-up logs...'));

		var activeHttpBind = curHttpBind;
		var initHttpPort = parseInt(v90Cfg.http_port, 10);
		var activeHttpPort = isNaN(initHttpPort) ? 8056 : initHttpPort;

		function rpcErrText(res) {
			if (res && res.error) return String(res.error);
			if (res && res.output) return String(res.output);
			return 'exit ' + ((res && res.code != null) ? String(res.code) : '?');
		}

		function controlFailed(res) {
			return (!res || !!res.error || res.ok === false);
		}

		function showRpcErr(err) {
			ui.addNotification(null, E('p', String(err && err.message ? err.message : err)), 'error');
		}

		function isLoopbackPage() {
			var h = window.location.hostname || '';
			return (h === '127.0.0.1' || h === 'localhost' || h === '[::1]' || h === '::1');
		}

		function formatUrlHost(h) {
			if (!h) return '';
			return (h.indexOf(':') !== -1 && h.charAt(0) !== '[') ? ('[' + h + ']') : h;
		}

		function isMonReachableFromBrowser() {
			return ((activeHttpBind !== '127.0.0.1' && activeHttpBind !== '::1') || isLoopbackPage());
		}

		function getMonBase() {
			var p = activeHttpPort || 8056;
			var host = (activeHttpBind && activeHttpBind !== '0.0.0.0' && activeHttpBind !== '127.0.0.1' &&
				activeHttpBind !== '::' && activeHttpBind !== '::1')
				? activeHttpBind : window.location.hostname;
			return 'http://' + formatUrlHost(host) + ':' + p;
		}

		function drawScope() {
			var c = scopeCanvas.getContext('2d');
			if (!c) return;
			c.fillStyle = '#0d1117';
			c.fillRect(0, 0, scopeCanvas.width, scopeCanvas.height);
			c.strokeStyle = '#5e72e4';
			c.lineWidth = 1.5;
			c.beginPath();
			for (var i = 0; i < audioState.wave.length; i++) {
				var x = i / (audioState.wave.length - 1) * scopeCanvas.width;
				var y = (0.5 - audioState.wave[i] * 0.45) * scopeCanvas.height;
				if (i === 0) c.moveTo(x, y);
				else c.lineTo(x, y);
			}
			c.stroke();
			if (audioState.running)
				requestAnimationFrame(drawScope);
		}

		function stopLiveAudio() {
			audioState.running = false;
			if (audioState.abortCtrl) {
				try { audioState.abortCtrl.abort(); } catch (e) {}
				audioState.abortCtrl = null;
			}
			if (audioState.ac) {
				audioState.ac.close().catch(function() {});
				audioState.ac = null;
				audioState.gain = null;
			}
			btnAudioToggle.textContent = '🔊 ' + _('Start Live Audio Monitor');
			btnAudioToggle.className = 'fx-btn good';
			audioState.wave.fill(0);
			drawScope();
		}

		function startLiveAudio() {
			if (!isMonReachableFromBrowser()) {
				ui.addNotification(null, E('p', _('Live audio monitor is bound to 127.0.0.1 for security. Switch "Monitor Bind Address" below to LAN (0.0.0.0) or use SSH port forwarding.')), 'warning');
				return;
			}
			if (window.location.protocol === 'https:') {
				ui.addNotification(null, E('p', _('Browsers block HTTP audio streams inside HTTPS pages. Click "Open Standalone Monitor" to listen in a new tab.')), 'warning');
				return;
			}
			var AC = window.AudioContext || window.webkitAudioContext;
			if (!AC) {
				ui.addNotification(null, E('p', _('Web Audio API is not supported in this browser.')), 'error');
				return;
			}
			audioState.ac = new AC();
			audioState.ac.resume().then(function() {
				audioState.gain = audioState.ac.createGain();
				audioState.gain.gain.value = parseFloat(inpAudioVol.value) || 1.0;
				audioState.gain.connect(audioState.ac.destination);
				audioState.nextTime = audioState.ac.currentTime + 0.06;
				audioState.running = true;
				btnAudioToggle.textContent = '🔇 ' + _('Stop Monitor');
				btnAudioToggle.className = 'fx-btn danger';
				drawScope();

				audioState.abortCtrl = new AbortController();
				var url = getMonBase() + '/stream.pcm?mode=' + selAudioMode.value + '&t=' + Date.now();
				return fetch(url, { signal: audioState.abortCtrl.signal });
			}).then(function(res) {
				if (!res || !res.ok || !res.body)
					throw new Error('HTTP stream unavailable');
				var reader = res.body.getReader();
				var leftover = new Uint8Array(0);
				function pump() {
					if (!audioState.running) return;
					return reader.read().then(function(chunk) {
						if (chunk.done || !audioState.running) {
							stopLiveAudio();
							return;
						}
						var val = chunk.value;
						var buf = new Uint8Array(leftover.length + val.length);
						buf.set(leftover, 0);
						buf.set(val, leftover.length);
						var usable = buf.length - (buf.length % 2);
						leftover = buf.slice(usable);
						var ns = usable / 2;
						if (ns > 0 && audioState.ac) {
							var dv = new DataView(buf.buffer, buf.byteOffset, usable);
							var ab = audioState.ac.createBuffer(1, ns, 8000);
							var ch = ab.getChannelData(0);
							for (var i = 0; i < ns; i++) {
								var s = dv.getInt16(i * 2, true) / 32768.0;
								ch[i] = s;
								if (i < audioState.wave.length) audioState.wave[i] = s;
							}
							var src = audioState.ac.createBufferSource();
							src.buffer = ab;
							src.connect(audioState.gain);
							var now = audioState.ac.currentTime;
							if (audioState.nextTime < now + 0.02 || audioState.nextTime > now + 0.30)
								audioState.nextTime = now + 0.05;
							src.start(audioState.nextTime);
							audioState.nextTime += ab.duration;
						}
						return pump();
					});
				}
				return pump();
			}).catch(function(err) {
				if (audioState.running) {
					stopLiveAudio();
					ui.addNotification(null, E('p', _('Monitor stream stopped: ') + (err && err.message ? err.message : String(err))), 'warning');
				}
			});
		}

		btnAudioToggle.addEventListener('click', function() {
			if (audioState.running) stopLiveAudio();
			else startLiveAudio();
		});
		inpAudioVol.addEventListener('input', function() {
			if (audioState.gain) audioState.gain.gain.value = parseFloat(inpAudioVol.value) || 1.0;
		});
		selAudioMode.addEventListener('change', function() {
			if (audioState.running) { stopLiveAudio(); startLiveAudio(); }
		});
		btnRefreshRec.addEventListener('click', function() {
			if (!isMonReachableFromBrowser()) {
				ui.addNotification(null, E('p', _('Live audio monitor is bound to 127.0.0.1 for security. Switch "Monitor Bind Address" below to LAN (0.0.0.0) or use SSH port forwarding.')), 'warning');
				return;
			}
			recPlayer.src = getMonBase() + '/last.wav?t=' + Date.now();
			recPlayer.play().catch(function() {});
		});

		/* Tab buttons & panels (optional tabs hidden unless installed) */
		var hasH248 = !!(st.h248 && st.h248.installed);
		var hasSip = !!(st.sip && st.sip.installed);
		var hasV90 = !!(st.v90d && st.v90d.installed);
		var tabBtnHw = E('button', { type: 'button', class: 'fx-tab' }, _('FXS Hardware & Telephony'));
		var tabBtnH248 = E('button', { type: 'button', class: 'fx-tab fx-hidden' }, _('H.248 / MEGACO Voice'));
		var tabBtnSip = E('button', { type: 'button', class: 'fx-tab fx-hidden' }, _('SIP / IMS Voice'));
		var tabBtnV90 = E('button', { type: 'button', class: 'fx-tab fx-hidden' }, _('Retro 56k Dial-Up (Optional)'));
		var tabBar = E('div', { class: 'fx-tabs fx-hidden' }, [tabBtnHw, tabBtnSip, tabBtnH248, tabBtnV90]);
		var panelHw = E('div', {});
		var panelH248 = E('div', { class: 'fx-hidden' });
		var panelSip = E('div', { class: 'fx-hidden' });
		var panelV90 = E('div', { class: 'fx-hidden' });

		function setTab(name) {
			if (name === 'h248' && !hasH248) name = 'hw';
			if (name === 'sip' && !hasSip) name = 'hw';
			if (name === 'v90d' && !hasV90) name = 'hw';
			activeTab = name;
			tabBar.className = (hasH248 || hasSip || hasV90) ? 'fx-tabs' : 'fx-tabs fx-hidden';
			tabBtnHw.className = 'fx-tab' + (name === 'hw' ? ' active' : '');
			tabBtnH248.className = 'fx-tab' + (name === 'h248' ? ' active' : '') + (hasH248 ? '' : ' fx-hidden');
			tabBtnSip.className = 'fx-tab' + (name === 'sip' ? ' active' : '') + (hasSip ? '' : ' fx-hidden');
			tabBtnV90.className = 'fx-tab' + (name === 'v90d' ? ' active' : '') + (hasV90 ? '' : ' fx-hidden');
			panelHw.className = (name === 'hw') ? '' : 'fx-hidden';
			panelH248.className = (hasH248 && name === 'h248') ? '' : 'fx-hidden';
			panelSip.className = (hasSip && name === 'sip') ? '' : 'fx-hidden';
			panelV90.className = (hasV90 && name === 'v90d') ? '' : 'fx-hidden';
		}
		tabBtnHw.addEventListener('click', function() { setTab('hw'); });
		tabBtnH248.addEventListener('click', function() { if (hasH248) setTab('h248'); });
		tabBtnSip.addEventListener('click', function() { if (hasSip) setTab('sip'); });
		tabBtnV90.addEventListener('click', function() { if (hasV90) setTab('v90d'); });

		/* Populate Hardware panel */
		panelHw.appendChild(E('div', { class: 'fx-card' }, [
			E('h3', {}, _('SLIC Line Configuration (VoIP / Handset / Modem Base)')),
			hwDesc,
			E('div', { class: 'fx-form-grid' }, [
				E('div', { class: 'fx-field' }, [E('label', {}, _('AC Impedance Profile')), selHwAc]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('High-Pass Filter (HPF)')), selHwHpf]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Default Off-Hook Dial Tone')), selHwDial]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Auto Hook State Machine')), selHwAuto])
			]),
			E('div', { class: 'fx-actions' }, [
				E('button', {
					type: 'button',
					class: 'fx-btn primary',
					disabled: canWrite ? null : 'disabled',
					click: function() {
						callSetHw(selHwAc.value, selHwHpf.value, selHwDial.value, selHwAuto.value, '', '', '').then(function(r) {
							if (r && r.ok) ui.addNotification(null, E('p', _('FXS hardware parameters applied.')), 'info');
							else ui.addNotification(null, E('p', _('Failed to apply FXS parameters.')), 'error');
							return callStatus().then(updateUI);
						}).catch(showRpcErr);
					}
				}, _('Apply Hardware Settings'))
			])
		]));

		panelHw.appendChild(E('div', { class: 'fx-card' }, [
			E('h3', {}, _('Line Diagnostics & Self-Test')),
			diagDesc,
			E('div', { class: 'fx-actions' }, [
				E('button', {
					type: 'button',
					class: 'fx-btn',
					disabled: canWrite ? null : 'disabled',
					click: function() {
						callSetHw('', '', '', '', '', '1', '').then(function(r) {
							if (r && r.ok) ui.addNotification(null, E('p', _('Ringing cadence started (stops automatically on off-hook).')), 'info');
							else ui.addNotification(null, E('p', _('Failed to apply FXS parameters.')), 'error');
							return callStatus().then(updateUI);
						}).catch(showRpcErr);
					}
				}, '🔔 ' + _('Ring Test (Cadence)')),
				E('button', {
					type: 'button',
					class: 'fx-btn',
					disabled: canWrite ? null : 'disabled',
					click: function() {
						callSetHw('', '', '', '', 'off', '0', '').then(function(r) {
							if (!r || !r.ok) ui.addNotification(null, E('p', _('Failed to apply FXS parameters.')), 'error');
							return callStatus().then(updateUI);
						}).catch(showRpcErr);
					}
				}, '⏹ ' + _('Stop Ring / Tone')),
				selTestTone,
				E('button', {
					type: 'button',
					class: 'fx-btn',
					disabled: canWrite ? null : 'disabled',
					click: function() {
						callSetHw('', '', '', '', selTestTone.value, '', '').then(function(r) {
							if (!r || !r.ok) ui.addNotification(null, E('p', _('Failed to apply FXS parameters.')), 'error');
							return callStatus().then(updateUI);
						}).catch(showRpcErr);
					}
				}, '🎵 ' + _('Play Tone')),
				btnLoopback
			]),
			diagOut
		]));

		/* Populate H.248 panel (shown only when rtl9617c-fxs-h248 is installed) */
		var h248InstalledWrap = E('div', {});

		h248InstalledWrap.appendChild(E('div', { class: 'fx-card' }, [
			E('h3', {}, [
				E('span', {}, _('H.248 / MEGACO Live Registration & Call Status')),
				E('span', { class: 'fx-badges' }, [h248RegPill, h248CallPill])
			]),
			h248LiveText,
			h248StatsText
		]));

		h248InstalledWrap.appendChild(E('div', { class: 'fx-card' }, [
			E('h3', {}, _('H.248 / MEGACO Voice Gateway Configuration')),
			E('p', { class: 'fx-desc' }, _('Lightweight pure-C11 RFC 3525 Media Gateway (fxs-h248d) directly driving /dev/fxs0 with Goertzel DTMF detection, G.711 PCMA/PCMU RTP bridging, backup MGC failover, and automatic voice VLAN IP tracking. Mutually exclusive with 56k dial-up (fxs-v90d).')),
			E('div', { class: 'fx-form-grid' }, [
				E('label', { class: 'fx-check' }, [chkH248En, _('Enable H.248 / MEGACO Voice')]),
				E('label', { class: 'fx-check' }, [chkH248Ts, _('Include 17-char Timestamp Prefix')]),
				E('label', { class: 'fx-check' }, [chkH248Sym, _('Symmetric RTP (NAT Port Learning)')]),
				E('label', { class: 'fx-check' }, [chkH248Ho, _('Allow MGC HandOff Redirect')]),
				E('label', { class: 'fx-check' }, [chkH248Verb, _('Verbose Signaling Logs')]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Voice Network Interface')), inpH248Iface]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Static Local IP (Optional)')), inpH248LocalIp]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Local H.248 UDP Port')), inpH248LocalPort]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Primary MGC / SBC IP')), inpH248MgcIp]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Primary MGC Port')), inpH248MgcPort]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Backup MGC IP (Optional)')), inpH248BakIp]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Backup MGC Port')), inpH248BakPort]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('MID Format')), selH248MidFmt]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Custom MID (Optional)')), inpH248Mid]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Physical Termination ID')), inpH248Term]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Ephemeral RTP Prefix')), inpH248RtpPfx]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Local RTP UDP Port')), inpH248RtpPort]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('G.711 Voice Codec')), selH248Codec]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('AC Impedance Profile')), selH248Ac]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Dial Tone Region')), selH248Dial]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Handset Caller ID')), selH248Cid]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('H.248 Protocol Version')), selH248Ver]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Inter-Digit Timeout (s)')), inpH248DigTo]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Max Dial Digits')), inpH248MaxDig]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Keepalive Interval (s)')), inpH248Ka])
			]),
			E('div', { class: 'fx-actions' }, [
				E('button', {
					type: 'button',
					class: 'fx-btn primary',
					disabled: canWrite ? null : 'disabled',
					click: function() {
						var mgc = (inpH248MgcIp.value || '').trim();
						if (chkH248En.checked && !/^\d{1,3}(\.\d{1,3}){3}$/.test(mgc)) {
							ui.addNotification(null, E('p', _('Please enter a valid Primary MGC / SBC IPv4 address before enabling H.248.')), 'error');
							return;
						}
						var s = 'main';
						if (!uci.get('rtl9617c_h248', s))
							uci.add('rtl9617c_h248', 'h248', s);
						uci.set('rtl9617c_h248', s, 'enabled', chkH248En.checked ? '1' : '0');
						uci.set('rtl9617c_h248', s, 'interface', (inpH248Iface.value || 'voip').trim());
						uci.set('rtl9617c_h248', s, 'local_ip', (inpH248LocalIp.value || '').trim());
						uci.set('rtl9617c_h248', s, 'local_port', inpH248LocalPort.value || '2944');
						uci.set('rtl9617c_h248', s, 'mgc_ip', mgc);
						uci.set('rtl9617c_h248', s, 'mgc_port', inpH248MgcPort.value || '2944');
						uci.set('rtl9617c_h248', s, 'backup_mgc_ip', (inpH248BakIp.value || '').trim());
						uci.set('rtl9617c_h248', s, 'backup_mgc_port', inpH248BakPort.value || '2944');
						uci.set('rtl9617c_h248', s, 'mid_format', selH248MidFmt.value);
						uci.set('rtl9617c_h248', s, 'mid', (inpH248Mid.value || '').trim());
						uci.set('rtl9617c_h248', s, 'term_id', (inpH248Term.value || 'USER0010100').trim());
						uci.set('rtl9617c_h248', s, 'rtp_prefix', (inpH248RtpPfx.value || 'RTP/').trim());
						uci.set('rtl9617c_h248', s, 'rtp_port', inpH248RtpPort.value || '9000');
						uci.set('rtl9617c_h248', s, 'codec', selH248Codec.value);
						uci.set('rtl9617c_h248', s, 'ac_profile', selH248Ac.value);
						uci.set('rtl9617c_h248', s, 'dial_tone', selH248Dial.value);
						uci.set('rtl9617c_h248', s, 'cid_format', selH248Cid.value);
						uci.set('rtl9617c_h248', s, 'proto_ver', selH248Ver.value);
						uci.set('rtl9617c_h248', s, 'digit_timeout', inpH248DigTo.value || '4');
						uci.set('rtl9617c_h248', s, 'max_digits', inpH248MaxDig.value || '11');
						uci.set('rtl9617c_h248', s, 'keepalive', inpH248Ka.value || '180');
						uci.set('rtl9617c_h248', s, 'use_timestamp', chkH248Ts.checked ? '1' : '0');
						uci.set('rtl9617c_h248', s, 'symmetric_rtp', chkH248Sym.checked ? '1' : '0');
						uci.set('rtl9617c_h248', s, 'allow_handoff', chkH248Ho.checked ? '1' : '0');
						uci.set('rtl9617c_h248', s, 'verbose', chkH248Verb.checked ? '1' : '0');

						uci.save().then(function() {
							return callUciCommit('rtl9617c_h248');
						}).then(function() {
							return callH248Control(chkH248En.checked ? 'restart' : 'stop');
						}).then(function(res) {
							if (controlFailed(res)) {
								ui.addNotification(null, E('p', rpcErrText(res)), 'error');
							} else {
								ui.addNotification(null, E('p', chkH248En.checked ? _('H.248 voice settings saved and service restarted.') : _('H.248 voice service stopped; FXS port released.')), 'info');
							}
							return callStatus().then(updateUI);
						}).catch(function(err) {
							ui.addNotification(null, E('p', _('Save failed: ') + String(err)), 'error');
						});
					}
				}, _('Save & Apply')),
				E('button', {
					type: 'button',
					class: 'fx-btn',
					disabled: canWrite ? null : 'disabled',
					click: function() {
						callH248Control('restart').then(function(res) {
							if (controlFailed(res))
								ui.addNotification(null, E('p', rpcErrText(res)), 'error');
							return callStatus().then(updateUI);
						}).catch(showRpcErr);
					}
				}, _('Restart Service')),
				E('button', {
					type: 'button',
					class: 'fx-btn danger',
					disabled: canWrite ? null : 'disabled',
					click: function() {
						callH248Control('stop').then(function(res) {
							if (controlFailed(res))
								ui.addNotification(null, E('p', rpcErrText(res)), 'error');
							return callStatus().then(updateUI);
						}).catch(showRpcErr);
					}
				}, _('Stop Service'))
			])
		]));

		h248InstalledWrap.appendChild(E('div', { class: 'fx-card' }, [
			E('h3', {}, [
				E('span', {}, _('H.248 / MEGACO Signaling & RTP Logs')),
				E('button', {
					type: 'button',
					class: 'fx-btn',
					click: function() {
						callGetLog().then(function(l) {
							h248LogPre.textContent = (l && l.h248_log) ? l.h248_log : '(empty)';
						});
					}
				}, '🔄 ' + _('Refresh Logs'))
			]),
			h248LogPre
		]));

		panelH248.appendChild(h248InstalledWrap);

		/* Populate SIP panel (shown only when rtl9617c-fxs-sip is installed) */
		var sipInstalledWrap = E('div', {});

		sipInstalledWrap.appendChild(E('div', { class: 'fx-card' }, [
			E('h3', {}, [
				E('span', {}, _('SIP / IMS Live Registration & Call Status')),
				E('span', { class: 'fx-badges' }, [sipRegPill, sipCallPill])
			]),
			sipLiveText,
			sipStatsText
		]));

		sipInstalledWrap.appendChild(E('div', { class: 'fx-card' }, [
			E('h3', {}, _('SIP / IMS Voice Configuration')),
			E('p', { class: 'fx-desc' }, _('Use a SIP account with UDP and G.711. Stop H.248 and 56k dial-up before enabling SIP. Use PT 0 for in-band DTMF or a dynamic PT for RFC 4733.')),
			E('div', { class: 'fx-form-grid' }, [
				E('label', { class: 'fx-check' }, [chkSipEn, _('Enable SIP / IMS Voice')]),
				E('label', { class: 'fx-check' }, [chkSipSym, _('Symmetric RTP (NAT Port Learning)')]),
				E('label', { class: 'fx-check' }, [chkSipStrict, _('Require configured SIP source port')]),
				E('label', { class: 'fx-check' }, [chkSipPpi, _('Send P-Preferred-Identity')]),
				E('label', { class: 'fx-check' }, [chkSipVerb, _('Verbose Signaling Logs')]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Voice Network Interface')), inpSipIface]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Static Local IP (Optional)')), inpSipLocalIp]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Local SIP UDP Port')), inpSipLocalPort]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Registrar / SIP Server')), inpSipServer]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Registrar Port')), inpSipServerPort]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Backup SIP server')), inpSipBackup]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Backup SIP port')), inpSipBackupPort]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('SIP User-Agent')), inpSipAgent]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Dial immediately (separate with |)')), inpSipImmediate]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Telephone-event PT (0 or 96-127)')), inpSipEvent]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Outbound Proxy / BAC (Optional)')), inpSipProxy]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Outbound Proxy Port')), inpSipProxyPort]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('SIP Domain')), inpSipDomain]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Username (AOR User)')), inpSipUser]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Auth Username (Optional)')), inpSipAuthUser]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Auth Password')), inpSipPassword]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Register Expires (s)')), inpSipExpires]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Local RTP UDP Port')), inpSipRtpPort]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('G.711 Voice Codec')), selSipCodec]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('AC Impedance Profile')), selSipAc]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Dial Tone Region')), selSipDial]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Handset Caller ID')), selSipCid]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Inter-Digit Timeout (s)')), inpSipDigTo]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Max Dial Digits')), inpSipMaxDig]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('OPTIONS Keepalive (s, 0=off)')), inpSipKa])
			]),
			E('div', { class: 'fx-actions' }, [
				E('button', {
					type: 'button',
					class: 'fx-btn primary',
					disabled: canWrite ? null : 'disabled',
					click: function() {
						var server = (inpSipServer.value || '').trim();
						var user = (inpSipUser.value || '').trim();
						if (chkSipEn.checked && (!/^(0|9[6-9]|1[01][0-9]|12[0-7])$/.test(inpSipEvent.value) ||
							!/^[0-9*|, ]{0,127}$/.test(inpSipImmediate.value) ||
							!/^[A-Za-z0-9 ._+()\/-]{1,127}$/.test(inpSipAgent.value))) {
							ui.addNotification(null, E('p', _('Check User-Agent, immediate numbers and telephone-event PT.')), 'error');
							return;
						}
						if (chkSipEn.checked && (!server || !user)) {
							ui.addNotification(null, E('p', _('Please enter the registrar and username before enabling SIP.')), 'error');
							return;
						}
						callSipSave({
							enabled: chkSipEn.checked ? '1' : '0',
							interface: (inpSipIface.value || 'voip').trim(),
							local_ip: (inpSipLocalIp.value || '').trim(),
							local_port: inpSipLocalPort.value || '5060',
							server: server,
							server_port: inpSipServerPort.value || '5060',
							backup_server: (inpSipBackup.value || '').trim(),
							backup_server_port: (inpSipBackupPort.value || '5060').trim(),
							user_agent: (inpSipAgent.value || 'fxs-sipd/1.0').trim(),
							immediate: inpSipImmediate.value.trim(),
							telephone_event_pt: (inpSipEvent.value || '0').trim(),
							strict_port: chkSipStrict.checked ? '1' : '0',
							p_preferred_identity: chkSipPpi.checked ? '1' : '0',
							outbound_proxy: (inpSipProxy.value || '').trim(),
							outbound_proxy_port: inpSipProxyPort.value || '5060',
							domain: (inpSipDomain.value || '').trim(),
							username: user,
							auth_username: (inpSipAuthUser.value || '').trim(),
							password: inpSipPassword.value,
							expires: inpSipExpires.value || '3600',
							rtp_port: inpSipRtpPort.value || '9000',
							codec: selSipCodec.value,
							ac_profile: selSipAc.value,
							dial_tone: selSipDial.value,
							cid_format: selSipCid.value,
							digit_timeout: inpSipDigTo.value || '4',
							max_digits: inpSipMaxDig.value || '11',
							keepalive: inpSipKa.value || '180',
							symmetric_rtp: chkSipSym.checked ? '1' : '0',
							verbose: chkSipVerb.checked ? '1' : '0'
						}).then(function(res) {
							if (controlFailed(res))
								throw new Error(rpcErrText(res));
							inpSipPassword.value = '';
							inpSipPassword.placeholder = _('Unchanged if left blank');
							return callSipControl(chkSipEn.checked ? 'restart' : 'stop');
						}).then(function(res) {
							if (controlFailed(res)) {
								ui.addNotification(null, E('p', rpcErrText(res)), 'error');
							} else {
								ui.addNotification(null, E('p', chkSipEn.checked ? _('SIP voice settings saved and service restarted.') : _('SIP voice service stopped; FXS port released.')), 'info');
							}
							return callStatus().then(updateUI);
						}).catch(function(err) {
							ui.addNotification(null, E('p', _('Save failed: ') + String(err)), 'error');
						});
					}
				}, _('Save & Apply')),
				E('button', {
					type: 'button',
					class: 'fx-btn',
					disabled: canWrite ? null : 'disabled',
					click: function() {
						callSipControl('restart').then(function(res) {
							if (controlFailed(res))
								ui.addNotification(null, E('p', rpcErrText(res)), 'error');
							return callStatus().then(updateUI);
						}).catch(showRpcErr);
					}
				}, _('Restart Service')),
				E('button', {
					type: 'button',
					class: 'fx-btn danger',
					disabled: canWrite ? null : 'disabled',
					click: function() {
						callSipControl('stop').then(function(res) {
							if (controlFailed(res))
								ui.addNotification(null, E('p', rpcErrText(res)), 'error');
							return callStatus().then(updateUI);
						}).catch(showRpcErr);
					}
				}, _('Stop Service'))
			])
		]));

		sipInstalledWrap.appendChild(E('div', { class: 'fx-card' }, [
			E('h3', {}, [
				E('span', {}, _('SIP Signaling & RTP Logs')),
				E('button', {
					type: 'button',
					class: 'fx-btn',
					click: function() {
						callGetLog().then(function(l) {
							sipLogPre.textContent = (l && l.sip_log) ? l.sip_log : '(empty)';
						});
					}
				}, '🔄 ' + _('Refresh Logs'))
			]),
			sipLogPre
		]));

		panelSip.appendChild(sipInstalledWrap);

		/* Populate V90D panel (shown only when rtl9617c-fxs-v90d is installed) */
		var v90InstalledWrap = E('div', {});

		v90InstalledWrap.appendChild(E('div', { class: 'fx-card' }, [
			E('h3', {}, [
				E('span', {}, _('56k Dial-Up Live Status & Audio Monitor')),
				v90StatusPill
			]),
			v90LiveText,
			v90MonHint,
			scopeCanvas,
			E('div', { class: 'fx-actions' }, [
				btnAudioToggle,
				selAudioMode,
				E('span', { style: 'font-size:12px;color:var(--fx-muted)' }, _('Volume')),
				inpAudioVol,
				linkStandalone,
				btnRefreshRec
			]),
			recPlayer
		]));

		v90InstalledWrap.appendChild(E('div', { class: 'fx-card' }, [
			E('h3', {}, _('56k Dial-Up PPP Server Configuration')),
			E('p', { class: 'fx-desc' }, _('When enabled, fxs-v90d answers incoming off-hook calls on /dev/fxs0 with V.92/V.90/V.34 + V.42 LAPM/V.44 and bridges the retro client straight onto the LAN via pppd + proxyarp. Disable this switch to immediately release the RJ11 port for VoIP/SIP.')),
			E('div', { class: 'fx-form-grid' }, [
				E('label', { class: 'fx-check' }, [chkV90En, _('Enable 56k Dial-Up Server')]),
				E('label', { class: 'fx-check' }, [chkV90Qc, _('V.92 Quick Connect')]),
				E('label', { class: 'fx-check' }, [chkV90Fw, _('Auto-Allow ppp-fxs0 in LAN Firewall')]),
				E('label', { class: 'fx-check' }, [chkV90Rec, _('Save Last Call Recording (/var/run/rtl9617c-fxs/last_call.raw)')]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Dial Tone Region')), selV90Dial]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Maximum Modulation')), selV90Mode]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('G.711 Codec Law')), selV90Law]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('AC Impedance Profile')), selV90Ac]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('TX Level (dBm0)')), inpV90Dbm]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Router PPP IP (Local)')), inpV90Local]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Client PPP IP (Remote)')), inpV90Remote]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('MS-DNS IP Pushed to Client')), inpV90Dns]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Live Audio Monitor HTTP Port (0=off)')), inpV90Port]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Monitor Bind Address')), selV90Bind])
			]),
			E('div', { class: 'fx-actions' }, [
				E('button', {
					type: 'button',
					class: 'fx-btn primary',
					disabled: canWrite ? null : 'disabled',
					click: function() {
						var s = 'main';
						if (!uci.get('rtl9617c_fxs_v90d', s))
							uci.add('rtl9617c_fxs_v90d', 'v90d', s);
						uci.set('rtl9617c_fxs_v90d', s, 'enabled', chkV90En.checked ? '1' : '0');
						uci.set('rtl9617c_fxs_v90d', s, 'dial_tone', selV90Dial.value);
						uci.set('rtl9617c_fxs_v90d', s, 'modem_mode', selV90Mode.value);
						uci.set('rtl9617c_fxs_v90d', s, 'law', selV90Law.value);
						uci.set('rtl9617c_fxs_v90d', s, 'ac_profile', selV90Ac.value);
						uci.set('rtl9617c_fxs_v90d', s, 'quick_connect', chkV90Qc.checked ? '1' : '0');
						uci.set('rtl9617c_fxs_v90d', s, 'tx_dbm0', inpV90Dbm.value || '-12');
						uci.set('rtl9617c_fxs_v90d', s, 'local_ip', inpV90Local.value || '192.168.1.250');
						uci.set('rtl9617c_fxs_v90d', s, 'remote_ip', inpV90Remote.value || '192.168.1.251');
						uci.set('rtl9617c_fxs_v90d', s, 'dns_ip', inpV90Dns.value || '192.168.1.1');
						uci.set('rtl9617c_fxs_v90d', s, 'http_port', inpV90Port.value || '8056');
						uci.set('rtl9617c_fxs_v90d', s, 'http_bind', selV90Bind.value || '127.0.0.1');
						uci.set('rtl9617c_fxs_v90d', s, 'auto_firewall', chkV90Fw.checked ? '1' : '0');
						uci.set('rtl9617c_fxs_v90d', s, 'record', chkV90Rec.checked ? '1' : '0');

						uci.save().then(function() {
							return callUciCommit('rtl9617c_fxs_v90d');
						}).then(function() {
							return callV90dControl(chkV90En.checked ? 'restart' : 'stop');
						}).then(function(res) {
							if (controlFailed(res)) {
								ui.addNotification(null, E('p', rpcErrText(res)), 'error');
							} else {
								ui.addNotification(null, E('p', chkV90En.checked ? _('56k dial-up settings saved and service restarted.') : _('56k dial-up service stopped; FXS port released for telephony.')), 'info');
							}
							return callStatus().then(updateUI);
						}).catch(function(err) {
							ui.addNotification(null, E('p', _('Save failed: ') + String(err)), 'error');
						});
					}
				}, _('Save & Apply')),
				E('button', {
					type: 'button',
					class: 'fx-btn',
					disabled: canWrite ? null : 'disabled',
					click: function() {
						callV90dControl('restart').then(function(res) {
							if (controlFailed(res))
								ui.addNotification(null, E('p', rpcErrText(res)), 'error');
							return callStatus().then(updateUI);
						}).catch(showRpcErr);
					}
				}, _('Restart Service')),
				E('button', {
					type: 'button',
					class: 'fx-btn danger',
					disabled: canWrite ? null : 'disabled',
					click: function() {
						stopLiveAudio();
						callV90dControl('stop').then(function(res) {
							if (controlFailed(res))
								ui.addNotification(null, E('p', rpcErrText(res)), 'error');
							return callStatus().then(updateUI);
						}).catch(showRpcErr);
					}
				}, _('Stop Service'))
			])
		]));

		v90InstalledWrap.appendChild(E('div', { class: 'fx-card' }, [
			E('h3', {}, [
				E('span', {}, _('Dial-Up & PPPD Logs')),
				E('button', {
					type: 'button',
					class: 'fx-btn',
					click: function() {
						callGetLog().then(function(l) {
							var out = '=== fxs-v90d.log ===\n' + ((l && l.v90d_log) || '(empty)');
							if (l && l.pppd_log)
								out += '\n\n=== fxs-pppd.log ===\n' + l.pppd_log;
							logPre.textContent = out;
						});
					}
				}, '🔄 ' + _('Refresh Logs'))
			]),
			logPre
		]));

		panelV90.appendChild(v90InstalledWrap);

		var titleSpan = E('span', {}, _('%s FXS Telephony & Modem').format((st && st.soc) || 'RTL9617C'));
		var hwSynced = false;
		function updateUI(s) {
			if (!s) return;
			if (s.soc)
				titleSpan.textContent = _('%s FXS Telephony & Modem').format(s.soc);
			if (!s.present) {
				badgeHw.className = 'fx-pill warn';
				badgeHw.textContent = _('No FXS Hardware Detected');
				badgeHook.className = 'fx-pill';
				badgeHook.textContent = _('N/A');
				kpiChip.textContent = _('Absent');
				kpiChipSub.textContent = _('Non-FXS board (e.g. PT1500-H01)');
				kpiState.textContent = '-';
				kpiStateSub.textContent = '-';
				kpiFrames.textContent = '-';
				kpiFramesSub.textContent = '-';
				kpiAlsa.textContent = '-';
				kpiAlsaSub.textContent = '-';
			} else {
				badgeHw.className = (s.faults > 0) ? 'fx-pill err' : 'fx-pill ok';
				badgeHw.textContent = (s.chip || 'SLIC') + ' (' + (s.ac_profile || '600r') + ')';
				badgeHook.className = s.hook ? 'fx-pill accent' : 'fx-pill';
				badgeHook.textContent = s.hook ? _('OFF-HOOK') : _('ON-HOOK');

				var isDxs = String(s.chip || '').indexOf('PEF3100') === 0;
				var isSi3219x = String(s.chip || '').indexOf('Si3219') === 0;
				kpiChip.textContent = s.chip || 'SLIC';
				if (isDxs) {
					var pcnNum = parseInt(s.pcn || '0', 16) || 0;
					var fwStr = ((pcnNum >> 4) & 0x0f) + '.' + (pcnNum & 0x0f);
					kpiChipSub.textContent = 'rev=' + s.rcn + ' FW=' + fwStr + ' (' + s.channels + 'ch PCM)';
					headerSub.textContent = _('Native ARM64 PCM SLIC management (MaxLinear/Infineon PEF31001 DuSLIC-XS, blob-free Mask ROM)');
					hwDesc.textContent = _('Native ARM64 PCM driver for MaxLinear/Infineon PEF31001 (built-in Mask ROM + open-source IB12/600Ω tables). Exposes /dev/fxs0 (8 kHz S16_LE PCM + ioctl) and ALSA hw:0,0 for VoIP/SIP, analog handsets, or 56k modems without using MIPS PE0/PE1.');
					btnLoopback.textContent = '⚡ ' + _('PCM Loopback Self-Test');
				} else if (isSi3219x) {
					kpiChipSub.textContent = 'ID=' + s.pcn + ' rev=' + s.rcn + ' (' + s.channels + 'ch ISI)';
					headerSub.textContent = _('Native ARM64 ISI SLIC management (Silicon Labs Si32192-FM1 ProSLIC, blob-free ROM DSP)');
					hwDesc.textContent = _('Native ARM64 3-wire ISI driver for Silicon Labs Si32192-FM1 ProSLIC (built-in ROM DSP + open-source LCCB/600Ω/CN tables). Exposes /dev/fxs0 (8 kHz S16_LE PCM + ioctl) and ALSA hw:0,0 for VoIP/SIP, analog handsets, or 56k modems without using MIPS PE0/PE1.');
					btnLoopback.textContent = '⚡ ' + _('ISI Loopback Self-Test');
				} else {
					kpiChipSub.textContent = 'RCN=' + s.rcn + ' PCN=' + s.pcn + ' (' + s.channels + 'ch ZSI)';
					headerSub.textContent = _('Native ARM64 ZSI SLIC management (Microsemi Le9641/Le9643)');
					hwDesc.textContent = _('Native ARM64 ZSI driver for Microsemi Le9641/Le9643. Exposes /dev/fxs0 (8 kHz S16_LE PCM + ioctl) and ALSA hw:0,0 for real-world VoIP/SIP (Asterisk, PJSIP, FreeSWITCH) or analog handsets without using MIPS PE0/PE1.');
					btnLoopback.textContent = '⚡ ' + _('ZSI Loopback Self-Test');
				}
				kpiState.textContent = String(s.state || '-').toUpperCase();
				kpiStateSub.textContent = 'hw=' + s.hw_state + ' sw=' + s.swctrl + ' tone=' + s.tone;
				kpiFrames.textContent = String(s.rx_frames || 0);
				kpiFramesSub.textContent = 'ovr=' + s.rx_overruns + ' udr=' + s.tx_underruns + ' flt=' + s.faults;
				kpiAlsa.textContent = s.alsa ? 'hw:0,0' : _('Char Only');
				kpiAlsaSub.textContent = s.chrdev ? '/dev/fxs0 (8kHz S16_LE)' : '-';

				if (!hwSynced) {
					selHwAc.value = s.ac_profile || '600r';
					selHwHpf.value = s.highpass ? '1' : '0';
					selHwDial.value = s.dial_tone || 'dial';
					selHwAuto.value = s.auto_mode ? '1' : '0';
					hwSynced = true;
				}
			}

			var h = s.h248 || {};
			var sp = s.sip || {};
			var v = s.v90d || {};
			hasH248 = !!h.installed;
			hasSip = !!sp.installed;
			hasV90 = !!v.installed;
			kpiCardH248.className = hasH248 ? 'fx-kpi' : 'fx-kpi fx-hidden';
			kpiCardSip.className = hasSip ? 'fx-kpi' : 'fx-kpi fx-hidden';
			kpiCardV90.className = hasV90 ? 'fx-kpi' : 'fx-kpi fx-hidden';
			setTab(activeTab);

			if (hasH248) {
				if (!h.running) {
					kpiH248.textContent = _('Stopped');
					kpiH248Sub.textContent = (h.config && h.config.mgc_ip) ? ('MGC ' + h.config.mgc_ip) : _('Unconfigured');
					h248RegPill.className = 'fx-pill';
					h248RegPill.textContent = _('STOPPED');
					h248CallPill.className = 'fx-pill';
					h248CallPill.textContent = _('IDLE');
					h248LiveText.textContent = _('H.248 voice gateway is stopped. Configure your voice VLAN interface and carrier MGC IP below, then enable the service.');
					h248StatsText.textContent = '-';
				} else {
					var hl = h.live || {};
					var regOk = !!hl.registered;
					var cstate = String(hl.call_state || 'idle').toUpperCase();

					kpiH248.textContent = regOk ? ((cstate !== 'IDLE') ? cstate : _('REGISTERED')) : _('REGISTERING');
					kpiH248Sub.textContent = (hl.active_mgc_ip ? (hl.active_mgc_ip + ':' + (hl.active_mgc_port || 2944)) : '-') + (hl.using_backup ? ' (BK)' : '');

					h248RegPill.className = regOk ? 'fx-pill ok' : 'fx-pill warn';
					h248RegPill.textContent = regOk ? (_('REGISTERED') + ' v' + (hl.protocol_ver || 2)) : _('REGISTERING');
					h248CallPill.className = (cstate === 'ACTIVE') ? 'fx-pill ok' : ((cstate === 'RINGING' || cstate === 'DIALING') ? 'fx-pill accent' : 'fx-pill');
					h248CallPill.textContent = cstate;

					h248LiveText.textContent = _('MGC: ') + (hl.active_mgc_ip || '-') + ':' + (hl.active_mgc_port || 2944) +
						' | ' + _('Local: ') + (hl.mid || '-') +
						' | ' + _('Term: ') + (hl.term_id || '-') +
						(hl.peer_ip ? (' | RTP: ' + hl.peer_ip + ':' + hl.peer_port + ' (' + (hl.codec || 'PCMA') + ')') : '') +
						(hl.caller_id ? (' | ' + _('Caller ID: ') + hl.caller_id) : '') +
						(hl.last_dialed ? (' | ' + _('Last Dialed: ') + hl.last_dialed) : '');
					h248StatsText.textContent = 'MGC tx=' + (hl.mgc_tx || 0) + ' rx=' + (hl.mgc_rx || 0) +
						' bad_src=' + (hl.mgc_bad_src || 0) +
						' | RTP tx=' + (hl.rtp_tx || 0) + ' rx=' + (hl.rtp_rx || 0) +
						' drops=' + (hl.rtp_drops || 0) + ' bad_src=' + (hl.rtp_bad_src || 0) +
						' | calls=' + (hl.calls_total || 0) +
						(hl.last_error ? (' | ER=' + hl.last_error) : '');
				}
			}

			if (hasSip) {
				if (!sp.running) {
					kpiSip.textContent = _('Stopped');
					kpiSipSub.textContent = (sp.config && sp.config.server) ? sp.config.server : _('Unconfigured');
					sipRegPill.className = 'fx-pill';
					sipRegPill.textContent = _('STOPPED');
					sipCallPill.className = 'fx-pill';
					sipCallPill.textContent = _('IDLE');
					sipLiveText.textContent = _('SIP voice service is stopped. Configure your voice VLAN interface, registrar and account below, then enable the service.');
					sipStatsText.textContent = '-';
				} else {
					var sl = sp.live || {};
					var regOk = !!sl.registered;
					var cstate = String(sl.call_state || 'idle').toUpperCase();

					kpiSip.textContent = regOk ? ((cstate !== 'IDLE') ? cstate : _('REGISTERED')) : String(sl.reg_state || 'unregistered').toUpperCase();
					kpiSipSub.textContent = (sl.username ? (sl.username + '@' + (sl.domain || '')) : '-');

					sipRegPill.className = regOk ? 'fx-pill ok' : 'fx-pill warn';
					sipRegPill.textContent = regOk ? _('REGISTERED') : String(sl.reg_state || 'unregistered').toUpperCase();
					sipCallPill.className = (cstate === 'ACTIVE') ? 'fx-pill ok' : ((cstate === 'RINGING' || cstate === 'CALLING' || cstate === 'DIALING') ? 'fx-pill accent' : 'fx-pill');
					sipCallPill.textContent = cstate;

					sipLiveText.textContent = _('Server: ') + (sl.active_ip || sl.server || '-') + ':' + (sl.active_port || sl.server_port || 5060) +
						' | ' + _('Account: ') + (sl.username || '-') + '@' + (sl.domain || '-') +
						' | ' + _('Local: ') + (sl.local_ip || '-') + ':' + (sl.local_port || 5060) +
						(sl.peer_ip ? (' | RTP: ' + sl.peer_ip + ':' + sl.peer_port + ' (' + (sl.codec || 'PCMA') + ')') : '') +
						(sl.caller_id ? (' | ' + _('Caller ID: ') + sl.caller_id) : '') +
						(sl.last_dialed ? (' | ' + _('Last Dialed: ') + sl.last_dialed) : '');
					sipStatsText.textContent = 'SIP tx=' + (sl.sip_tx || 0) + ' rx=' + (sl.sip_rx || 0) + ' bad_src=' + (sl.sip_bad_src || 0) +
						' | RTP tx=' + (sl.rtp_tx || 0) + ' rx=' + (sl.rtp_rx || 0) +
						' drops=' + (sl.rtp_drops || 0) + ' bad_src=' + (sl.rtp_bad_src || 0) +
						' | regs=' + (sl.reg_count || 0) + ' calls=' + (sl.calls_total || 0) +
						(sl.last_error ? (' | last SIP ' + sl.last_error) : '');
				}
			}

			if (hasV90) {
				if (!v.running) {
					kpiModem.textContent = _('Stopped');
					kpiModemSub.textContent = _('Port free for VoIP/handset');
					v90StatusPill.className = 'fx-pill';
					v90StatusPill.textContent = _('STOPPED');
					v90LiveText.textContent = _('Service is stopped. Enable it below to answer incoming 56k dial-up calls.');
					v90MonHint.className = 'fx-desc fx-hidden';
					v90MonHint.textContent = '';
					linkStandalone.className = 'fx-btn fx-hidden';
					btnAudioToggle.disabled = true;
					btnRefreshRec.disabled = true;
				} else {
					var lv = v.live || {};
					var ppp = v.ppp || {};
					var port = (v.config && v.config.http_port) ? v.config.http_port : '8056';
					activeHttpPort = parseInt(port, 10) || 0;
					activeHttpBind = (v.config && v.config.http_bind) ? v.config.http_bind : '127.0.0.1';
					var reachable = (activeHttpPort > 0 && isMonReachableFromBrowser());
					linkStandalone.href = reachable ? (getMonBase() + '/') : '#';
					linkStandalone.className = reachable ? 'fx-btn' : 'fx-btn fx-hidden';
					btnAudioToggle.disabled = !reachable;
					btnRefreshRec.disabled = !reachable;
					if (parseInt(port, 10) > 0 && !isMonReachableFromBrowser()) {
						v90MonHint.className = 'fx-desc';
						v90MonHint.textContent = _('Monitor HTTP is bound to 127.0.0.1 (secure default). To listen from this LAN browser, set "Monitor Bind Address" below to LAN (0.0.0.0), or run: ssh -L ') + port + ':127.0.0.1:' + port + ' root@' + window.location.hostname;
					} else {
						v90MonHint.className = 'fx-desc fx-hidden';
						v90MonHint.textContent = '';
					}

					if (lv.state === 'connected') {
						kpiModem.textContent = (lv.tx_bps || 0) + '/' + (lv.rx_bps || 0);
						kpiModemSub.textContent = (lv.modulation || 'V.90') + ' SNR ' + ((lv.snr_db10 >= 0) ? (lv.snr_db10 / 10).toFixed(1) + 'dB' : '-');
						v90StatusPill.className = 'fx-pill ok';
						v90StatusPill.textContent = 'CONNECTED ' + (lv.modulation || '') + ' ' + lv.tx_bps + '/' + lv.rx_bps;
						v90LiveText.textContent = _('Dialed: ') + (lv.dialed || '-') +
							' | ' + _('EC: ') + (lv.ec || '-') +
							' | ' + _('SNR: ') + ((lv.snr_db10 >= 0) ? (lv.snr_db10 / 10).toFixed(1) + ' dB' : '-') +
							(ppp.up ? (' | PPP: ' + ppp.iface + ' (' + ppp.peer_ip + ')') : '');
					} else {
						kpiModem.textContent = (lv.state || 'standby').toUpperCase();
						kpiModemSub.textContent = _('Listening on /dev/fxs0');
						v90StatusPill.className = (lv.state && lv.state !== 'standby') ? 'fx-pill accent' : 'fx-pill ok';
						v90StatusPill.textContent = _('RUNNING') + ' (' + String(lv.state || 'standby').toUpperCase() + ')';
						v90LiveText.textContent = (activeHttpPort > 0)
							? (_('Waiting for modem off-hook on RJ11 port. Built-in Web Audio monitor listening on port ') + activeHttpPort + '.')
							: _('Listening on /dev/fxs0');
					}
				}
			}
		}

		updateUI(st);
		setTab(activeTab);
		drawScope();

		poll.add(function() {
			return callStatus().then(updateUI).catch(function() {});
		}, 2);

		return E('div', { class: 'rtlfxs' }, [
			E('div', { class: 'fx-header' }, [
				E('div', {}, [
					E('h2', { class: 'fx-title' }, [
						titleSpan
					]),
					headerSub
				]),
				E('div', { class: 'fx-badges' }, [badgeHw, badgeHook, badgePe])
			]),
			E('div', { class: 'fx-kpi-grid' }, [
				E('div', { class: 'fx-kpi' }, [E('div', { class: 'k' }, _('SLIC Codec')), kpiChip, kpiChipSub]),
				E('div', { class: 'fx-kpi' }, [E('div', { class: 'k' }, _('Line State')), kpiState, kpiStateSub]),
				E('div', { class: 'fx-kpi' }, [E('div', { class: 'k' }, _('PCM Frames')), kpiFrames, kpiFramesSub]),
				E('div', { class: 'fx-kpi' }, [E('div', { class: 'k' }, _('Audio Interface')), kpiAlsa, kpiAlsaSub]),
				kpiCardSip,
				kpiCardH248,
				kpiCardV90
			]),
			tabBar,
			panelHw,
			panelSip,
			panelH248,
			panelV90
		]);
	}
});
