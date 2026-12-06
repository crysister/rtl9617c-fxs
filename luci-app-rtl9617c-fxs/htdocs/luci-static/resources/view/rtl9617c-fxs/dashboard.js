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
	expect: {}
});

var callSelftest = rpc.declare({
	object: 'luci.rtl9617c-fxs',
	method: 'selftest',
	expect: {}
});

var callV90dControl = rpc.declare({
	object: 'luci.rtl9617c-fxs',
	method: 'v90d_control',
	params: ['action'],
	expect: {}
});

var callGetLog = rpc.declare({
	object: 'luci.rtl9617c-fxs',
	method: 'get_log',
	expect: {}
});

return view.extend({
	handleSaveApply: null,
	handleSave: null,
	handleReset: null,

	load: function() {
		return Promise.all([
			callStatus(),
			uci.load('rtl9617c_fxs_v90d').catch(function() { return null; })
		]);
	},

	render: function(data) {
		var st = data[0] || {};
		var activeTab = (st.v90d && st.v90d.installed && st.v90d.running) ? 'v90d' : 'hw';

		if (!document.getElementById('rtlfxs-css')) {
			document.head.appendChild(E('link', {
				id: 'rtlfxs-css',
				rel: 'stylesheet',
				href: L.resource('rtl9617c-fxs/fxs.css')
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
		var headerSub = E('p', { class: 'fx-sub' }, _('Native ARM64 SLIC management (Le9641/Le9643 ZSI & PEF31001 PCM) with optional retro 56k V.92/V.90 dial-up PPP server'));
		var hwDesc = E('p', { class: 'fx-desc' }, _('Native ARM64 SLIC driver (Microsemi Le9641/Le9643 ZSI or MaxLinear PEF31001 PCM). Exposes /dev/fxs0 (8 kHz S16_LE PCM + ioctl) and ALSA hw:0,0 for real-world VoIP/SIP (Asterisk, PJSIP, FreeSWITCH) or analog handsets without using MIPS PE0/PE1.'));
		var diagDesc = E('p', { class: 'fx-desc' }, _('Test physical RJ11 ringing, audio tones, and bit-exact hardware PCM loopback.'));
		var btnLoopback = E('button', {
			type: 'button',
			class: 'fx-btn primary',
			click: function() {
				diagOut.className = 'fx-log';
				diagOut.textContent = _('Running 1-second bit-exact hardware PCM loopback test...');
				callSelftest().then(function(r) {
					diagOut.textContent = (r && r.output) ? r.output : _('No output');
					return callStatus().then(updateUI);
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
		var kpiModem = E('div', { class: 'v' }, '-');
		var kpiModemSub = E('div', { class: 'd' }, '-');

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
		var chkV90Fw = E('input', { type: 'checkbox', checked: v90Cfg.auto_firewall !== '0' ? 'checked' : null });
		var chkV90Rec = E('input', { type: 'checkbox', checked: v90Cfg.record !== '0' ? 'checked' : null });

		selV90Dial.value = v90Cfg.dial_tone || 'us_dial';
		selV90Mode.value = v90Cfg.modem_mode || 'v92';
		selV90Law.value = v90Cfg.law || 'ulaw';
		selV90Ac.value = v90Cfg.ac_profile || '600r';

		/* V90D live monitor widgets */
		var v90StatusPill = E('span', { class: 'fx-pill' }, '-');
		var v90LiveText = E('div', { class: 'fx-desc' }, '-');
		var scopeCanvas = E('canvas', { class: 'fx-scope', width: '640', height: '100' });
		var btnAudioToggle = E('button', { type: 'button', class: 'fx-btn good' }, '🔊 ' + _('Start Live Audio Monitor'));
		var selAudioMode = E('select', { style: 'padding:7px 10px;border-radius:6px;border:1px solid var(--fx-border-2);background:var(--fx-inset);color:var(--fx-text);font-size:13px' }, [
			E('option', { value: 'm1' }, _('ATM1 (Auto-Mute After Connect)')),
			E('option', { value: 'm2' }, _('ATM2 (Always On)'))
		]);
		var inpAudioVol = E('input', { type: 'range', min: '0', max: '2', step: '0.05', value: '1.0', style: 'width:110px' });
		var linkStandalone = E('a', { class: 'fx-btn', target: '_blank', rel: 'noopener' }, '↗ ' + _('Open Standalone Monitor'));
		var recPlayer = E('audio', { controls: 'controls', preload: 'none', style: 'width:100%;margin-top:8px;height:36px' });
		var btnRefreshRec = E('button', { type: 'button', class: 'fx-btn' }, '🔄 ' + _('Play Latest Recording'));
		var logPre = E('pre', { class: 'fx-log' }, _('Click Refresh to load dial-up logs...'));

		function getMonBase() {
			var p = parseInt(inpV90Port.value, 10) || 8056;
			return 'http://' + window.location.hostname + ':' + p;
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
			recPlayer.src = getMonBase() + '/last.wav?t=' + Date.now();
			recPlayer.play().catch(function() {});
		});

		/* Tab buttons & panels */
		var tabBtnHw = E('button', { type: 'button', class: 'fx-tab' }, _('FXS Hardware & Telephony'));
		var tabBtnV90 = E('button', { type: 'button', class: 'fx-tab' }, _('Retro 56k Dial-Up (Optional)'));
		var panelHw = E('div', {});
		var panelV90 = E('div', {});

		function setTab(name) {
			activeTab = name;
			tabBtnHw.className = 'fx-tab' + (name === 'hw' ? ' active' : '');
			tabBtnV90.className = 'fx-tab' + (name === 'v90d' ? ' active' : '');
			panelHw.className = (name === 'hw') ? '' : 'fx-hidden';
			panelV90.className = (name === 'v90d') ? '' : 'fx-hidden';
		}
		tabBtnHw.addEventListener('click', function() { setTab('hw'); });
		tabBtnV90.addEventListener('click', function() { setTab('v90d'); });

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
					click: function() {
						callSetHw(selHwAc.value, selHwHpf.value, selHwDial.value, selHwAuto.value, '', '', '').then(function(r) {
							if (r && r.ok) ui.addNotification(null, E('p', _('FXS hardware parameters applied.')), 'info');
							else ui.addNotification(null, E('p', _('Failed to apply FXS parameters.')), 'error');
							return callStatus().then(updateUI);
						});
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
					click: function() {
						callSetHw('', '', '', '', '', '1', '').then(function() {
							ui.addNotification(null, E('p', _('Ringing cadence started (stops automatically on off-hook).')), 'info');
							return callStatus().then(updateUI);
						});
					}
				}, '🔔 ' + _('Ring Test (Cadence)')),
				E('button', {
					type: 'button',
					class: 'fx-btn',
					click: function() {
						callSetHw('', '', '', '', 'off', '0', '').then(function() {
							return callStatus().then(updateUI);
						});
					}
				}, '⏹ ' + _('Stop Ring / Tone')),
				selTestTone,
				E('button', {
					type: 'button',
					class: 'fx-btn',
					click: function() {
						callSetHw('', '', '', '', selTestTone.value, '', '').then(function() {
							return callStatus().then(updateUI);
						});
					}
				}, '🎵 ' + _('Play Tone')),
				btnLoopback
			]),
			diagOut
		]));

		/* Populate V90D panel */
		var v90InstalledWrap = E('div', {});
		var v90NotInstalled = E('div', { class: 'fx-card' }, [
			E('h3', {}, _('Optional 56k Dial-Up Module Not Installed')),
			E('div', { class: 'fx-note' }, _('The retro 56k V.92/V.90/V.34 dial-up PPP server (rtl9617c-fxs-v90d) is intentionally unselected by default so the telephone port stays dedicated to real-world VoIP/telephony. To enable retro dial-up access for 56k modems, select package "rtl9617c-fxs-v90d" when compiling or install it via opkg/apk.'))
		]);

		v90InstalledWrap.appendChild(E('div', { class: 'fx-card' }, [
			E('h3', {}, [
				E('span', {}, _('56k Dial-Up Live Status & Audio Monitor')),
				v90StatusPill
			]),
			v90LiveText,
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
				E('label', { class: 'fx-check' }, [chkV90Fw, _('Auto-Allow ppp+ in LAN Firewall')]),
				E('label', { class: 'fx-check' }, [chkV90Rec, _('Save Last Call Recording (/tmp/last_call.raw)')]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Dial Tone Region')), selV90Dial]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Maximum Modulation')), selV90Mode]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('G.711 Codec Law')), selV90Law]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('AC Impedance Profile')), selV90Ac]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('TX Level (dBm0)')), inpV90Dbm]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Router PPP IP (Local)')), inpV90Local]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Client PPP IP (Remote)')), inpV90Remote]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('MS-DNS IP Pushed to Client')), inpV90Dns]),
				E('div', { class: 'fx-field' }, [E('label', {}, _('Live Audio Monitor HTTP Port (0=off)')), inpV90Port])
			]),
			E('div', { class: 'fx-actions' }, [
				E('button', {
					type: 'button',
					class: 'fx-btn primary',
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
						uci.set('rtl9617c_fxs_v90d', s, 'auto_firewall', chkV90Fw.checked ? '1' : '0');
						uci.set('rtl9617c_fxs_v90d', s, 'record', chkV90Rec.checked ? '1' : '0');

						uci.save().then(function() {
							return uci.apply();
						}).then(function() {
							return callV90dControl(chkV90En.checked ? 'restart' : 'stop');
						}).then(function() {
							ui.addNotification(null, E('p', chkV90En.checked ? _('56k dial-up settings saved and service restarted.') : _('56k dial-up service stopped; FXS port released for telephony.')), 'info');
							return callStatus().then(updateUI);
						}).catch(function(err) {
							ui.addNotification(null, E('p', _('Save failed: ') + String(err)), 'error');
						});
					}
				}, _('Save & Apply')),
				E('button', {
					type: 'button',
					class: 'fx-btn',
					click: function() {
						callV90dControl('restart').then(function() {
							return callStatus().then(updateUI);
						});
					}
				}, _('Restart Service')),
				E('button', {
					type: 'button',
					class: 'fx-btn danger',
					click: function() {
						stopLiveAudio();
						callV90dControl('stop').then(function() {
							return callStatus().then(updateUI);
						});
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

		panelV90.appendChild(v90NotInstalled);
		panelV90.appendChild(v90InstalledWrap);

		var hwSynced = false;
		function updateUI(s) {
			if (!s) return;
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
				kpiChip.textContent = s.chip || 'SLIC';
				if (isDxs) {
					var pcnNum = parseInt(s.pcn || '0', 16) || 0;
					var fwStr = ((pcnNum >> 4) & 0x0f) + '.' + (pcnNum & 0x0f);
					kpiChipSub.textContent = 'rev=' + s.rcn + ' FW=' + fwStr + ' (' + s.channels + 'ch PCM)';
					headerSub.textContent = _('Native ARM64 PCM SLIC management (MaxLinear/Infineon PEF31001 DuSLIC-XS, blob-free Mask ROM) with optional retro 56k V.92/V.90 dial-up PPP server');
					hwDesc.textContent = _('Native ARM64 PCM driver for MaxLinear/Infineon PEF31001 (built-in Mask ROM + open-source IB12/600Ω tables). Exposes /dev/fxs0 (8 kHz S16_LE PCM + ioctl) and ALSA hw:0,0 for VoIP/SIP, analog handsets, or 56k modems without using MIPS PE0/PE1.');
					btnLoopback.textContent = '⚡ ' + _('PCM Loopback Self-Test');
				} else {
					kpiChipSub.textContent = 'RCN=' + s.rcn + ' PCN=' + s.pcn + ' (' + s.channels + 'ch ZSI)';
					headerSub.textContent = _('Native ARM64 ZSI SLIC management (Le9641/Le9643) with optional retro 56k V.92/V.90 dial-up PPP server');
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

			var v = s.v90d || {};
			v90NotInstalled.className = v.installed ? 'fx-card fx-hidden' : 'fx-card';
			v90InstalledWrap.className = v.installed ? '' : 'fx-hidden';

			if (!v.installed) {
				kpiModem.textContent = _('Not Installed');
				kpiModemSub.textContent = _('Optional package');
			} else if (!v.running) {
				kpiModem.textContent = _('Stopped');
				kpiModemSub.textContent = _('Port free for VoIP/handset');
				v90StatusPill.className = 'fx-pill';
				v90StatusPill.textContent = _('STOPPED');
				v90LiveText.textContent = _('Service is stopped. Enable it below to answer incoming 56k dial-up calls.');
			} else {
				var lv = v.live || {};
				var ppp = v.ppp || {};
				var port = (v.config && v.config.http_port) ? v.config.http_port : '8056';
				linkStandalone.href = 'http://' + window.location.hostname + ':' + port + '/';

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
					v90LiveText.textContent = _('Waiting for modem off-hook on RJ11 port. Built-in Web Audio monitor listening on port ') + port + '.';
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
						E('span', {}, _('RTL9617C FXS Telephony & Modem'))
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
				E('div', { class: 'fx-kpi' }, [E('div', { class: 'k' }, _('56k Dial-Up')), kpiModem, kpiModemSub])
			]),
			E('div', { class: 'fx-tabs' }, [tabBtnHw, tabBtnV90]),
			panelHw,
			panelV90
		]);
	}
});
