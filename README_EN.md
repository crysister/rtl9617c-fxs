<div align="center">

# ☎️ rtl9617c-fxs

**Native ARM64 FXS / POTS Telephone Port Driver, Standard ALSA Sound Card, LuCI Dashboard & Optional Retro 56k Dial-Up Server for Realtek RTL9617C (Taurus)**

[简体中文](README.md) | **English**

[![License: GPL-2.0](https://img.shields.io/badge/License-GPL--2.0-blue.svg)](LICENSE)
[![Target: RTL9617C](https://img.shields.io/badge/Target-RTL9617C%20(Taurus)-brightgreen.svg)](https://github.com/crysister/rtl9617c-packages/blob/main/README_EN.md)
[![PE0 / PE1 Usage: 0%](https://img.shields.io/badge/MIPS%20PE0%2FPE1-0%25%20Occupied%20(Free)-success.svg)](#key-highlights)
[![Live Verified: V.90 48000/31200](https://img.shields.io/badge/56k%20Modem-V.90%2048000%2F31200%20bps%20%C2%B7%2042.1dB%20SNR-blueviolet.svg)](#live-hardware-verification)

*Ditch proprietary MIPS `dsp.img` blobs forever: drives Cortina `SSP0 + DMA_SSP + PER_SPI` ZSI straight from ARM64 Linux — serving real-world VoIP/SIP handsets and optional retro 56k dial-up while keeping MIPS PE0 / PE1 100% free for network & Wi-Fi offload.*

</div>

---

## ✨ Key Highlights

- **🔓 Native Open-Source ARM64 Driver · Zero PE0/PE1 Usage**: Requires zero closed-source MIPS `dsp.img` and leaves both 800 MHz PE coprocessors 100% untouched for `rtl9617c-pe-offload` and `rtl9617c-wfo`.
- **🎙️ Real-World VoIP / SIP / POTS Ready**:
  - Exposes `/dev/fxs0` (8 kHz `S16_LE` full-duplex PCM + hook/ring/impedance `ioctl`), standard Linux **ALSA sound card (`hw:0,0`)**, `/sys/class/fxs/fxs0/` sysfs controls, and the `fxs0` hardware LED trigger.
  - Supports 600Ω wideband flat / CN complex impedance, 200 Hz HPF, CN/US/JP dial tones, ring test, Goertzel DTMF detection, and **100% bit-exact ZSI hardware loopback self-test** — ready for Asterisk / PJSIP / FreeSWITCH and analog handsets.
- **📞 Lightweight Pure-C11 H.248 / MEGACO Carrier Voice Gateway (Optional `rtl9617c-fxs-h248`)**:
  - Clean-room pure-C11 RFC 3525 Media Gateway (`fxs-h248d`, ~60 KB stripped, zero Python3 or heavy runtime dependencies) tailored for resource-constrained ONT flash/RAM and Chinese carrier IMS/SBC voice VLAN interoperability.
  - Drives `/dev/fxs0` directly with in-process 8 kHz Goertzel DTMF detection, ITU-T G.711 PCMA/PCMU RTP bridging, strict MGC/RTP source address validation, transaction deduplication, primary/backup MGC failover, hotplug dynamic voice-VLAN IP tracking, and exclusive `/dev/fxs0` mutual exclusion with `fxs-v90d`.
- **📞 Optional Retro 56k V.92/V.90 Dial-Up PPP Server + Live Browser Audio Monitor**:
  - Packaged separately as `rtl9617c-fxs-v90d` (**unselected by default in `menuconfig`**, `enabled='0'` in UCI by default) so the RJ11 port stays dedicated to real-world telephony unless opted in.
  - Powered by [libv90modem](https://github.com/georgica/libv90modem) v0.8.2 (**V.92 Quick Connect / V.90 / V.34 / V.32bis / V.22bis / V.21** + **V.42 LAPM / MNP / V.44 / V.42bis**), bridging retro modems (Conexant CX93010, USR, Win98/XP, Dreamcast) straight onto the LAN via `pppd` + `proxyarp`.
  - **Hear the 56k handshake even on speakerless USB modems!** Includes a built-in low-latency Web Audio / WAV live monitor (`:8056`, embedded in LuCI) with `ATM1` (auto-mute after connect) / `ATM2`, live oscilloscope, and last-call WAV playback.
- **🛡️ Automatic Shielding on Non-FXS Hardware (e.g. Youhua PT1500-H01)**:
  - Compile-time: `youhua_pt1500_h01_2p5g` omits all FXS packages.
  - Runtime: Even if H10 firmware is cross-flashed onto H01, `rtl9617c-fxs.ko` respects DT `status = "disabled"` and silently exits with `-ENODEV` when no SLIC responds on ZSI, and `luci-app-rtl9617c-fxs` automatically hides its LuCI menu entry when `/sys/class/fxs/fxs0/chip` is absent.

---

## 🖼️ Live Screenshots

### 1. FXS Hardware Controls, SLIC Impedance & ZSI Self-Test
<div align="center">
  <img src="docs/images/fxs-hardware.png" alt="RTL9617C FXS Hardware & Line Diagnostics" width="95%" />
  <br />
  <sub>Live Youhua PT1500-H10 capture: Le9641 (RCN=0x08 PCN=0x49), ALSA hw:0,0 active, 374k frames with 0 overruns / 0 underruns / 0 faults, PE0/PE1 0% used</sub>
</div>

### 2. Optional Retro 56k Dial-Up Server & Embedded Live Web Audio Oscilloscope
<div align="center">
  <img src="docs/images/fxs-v90d.png" alt="Retro 56k Dial-Up & Live Web Audio Monitor" width="95%" />
  <br />
  <sub>Embedded low-latency Web Audio dial-tone & handshake oscilloscope (ATM1 auto-mute, standalone :8056 monitor, and last-call WAV playback)</sub>
</div>

---

## 📊 Live Hardware Verification (Youhua PT1500-H10 · `Le9641PQC`)

| Test Item | Measured Result |
| :--- | :--- |
| **ZSI Hardware Loopback Self-Test** | `2560 / 2560` samples **100% bit-exact (PASS)** |
| **ALSA `hw:0,0` Playback / Capture Loopback** | **100% bit-exact**, `rx_overruns=0`, `tx_underruns=0`, `faults=0` |
| **Live 56k Modem Test (Conexant USB CX93010 ACF)** | **V.92 Quick Connect → V.90 `48000 / 31200 bps`**, **`SNR 42.1 dB`**, **V.42 LAPM + V.44** |
| **Sustained Data Stability (61s)** | `2,084` V.42 frames received / **`0` bad frames** / **`0` retransmits** / **`0` retrains**, direct LAN access via `proxyarp` |
| **PE0 / PE1 Coprocessor Usage** | **`0%`** (completely untouched) |

---

## 🏗️ Architecture

```mermaid
flowchart LR
    SLIC["Microsemi Le9641 / Le9643<br/>RJ11 Port (SLIC)"] <-->|"ZSI Bus<br/>SSP0 + DMA_SSP + PER_SPI"| KMOD["kmod-rtl9617c-fxs<br/>(Native ARM64 Driver)"]
    KMOD --> ALSA["ALSA hw:0,0<br/>(Asterisk / PJSIP / VoIP)"]
    KMOD --> CHR["/dev/fxs0 + /sys/class/fxs/fxs0<br/>(8 kHz S16_LE PCM & ioctl)"]
    KMOD --> LED["LED_FXS<br/>(fxs0 Trigger)"]
    CHR --> TOOLS["rtl9617c-fxs-tools<br/>fxs-bridge CLI & rpcd/ubus"]
    CHR -.->|"Optional Package<br/>Pure C11 Zero-Python"| H248["rtl9617c-fxs-h248<br/>fxs-h248d (RFC 3525 H.248)<br/>DTMF + G.711 RTP + Hotplug"]
    CHR -.->|"SIP / UDP"| SIP["rtl9617c-fxs-sip<br/>fxs-sipd · Digest + G.711 RTP"]
    CHR -.->|"Optional Package<br/>Unselected by Default"| V90D["rtl9617c-fxs-v90d<br/>libv90modem + pppd proxyarp<br/>+ :8056 Web Audio Monitor"]
    TOOLS --> LUCI["luci-app-rtl9617c-fxs<br/>LuCI Dashboard & Oscilloscope"]
    H248 -.-> LUCI
    SIP -.-> LUCI
    V90D -.-> LUCI
```

---

## 📦 Packages Included

| Package | Category | Default | Description |
| :--- | :--- | :---: | :--- |
| **`kmod-rtl9617c-fxs`** | `Kernel modules → Sound Support` | H10 / TYFZA1 on / H01 off | Native ARM64 `Le9641`/`Le9643` ZSI & `PEF31001` PCM driver (`/dev/fxs0`, ALSA `hw:0,0`, sysfs, `fxs0` LED trigger) |
| **`rtl9617c-fxs-tools`** | `Utilities` | H10 / TYFZA1 on / H01 off | `fxs-bridge` diagnostic CLI (DTMF, loopback, echo, raw PCM TCP) & `luci.rtl9617c-fxs` backend |
| **`luci-app-rtl9617c-fxs`** | `LuCI → Applications` | H10 / TYFZA1 on / H01 off | Bilingual LuCI dashboard (Hardware, SIP Voice, H.248 Voice, and 56k Dial-Up tabs; auto-hides on non-FXS hardware) |
| **`rtl9617c-fxs-sip`** | `Network` | **Optional (disabled by default)** | Single-line SIP/UDP phone with Digest MD5, an optional outbound proxy and G.711 RTP |
| **`rtl9617c-fxs-h248`** | `Network` | **Optional (disabled by default)** | Lightweight pure-C11 H.248/MEGACO (RFC 3525) carrier voice gateway `fxs-h248d` (zero Python, hotplug IP tracking, primary/backup MGC failover) |
| **`rtl9617c-fxs-v90d`** | `Network` | **Unselected** | Optional retro 56k V.92/V.90 dial-up PPP server + `:8056` live Web Audio dial-tone monitor |

---

## 🚀 Installation & Quick Start

> [!IMPORTANT]
> **Required Main Tree**: To build **OpenWrt**, you **must** use [**lyq1996/rtl9617c-openwrt**](https://github.com/lyq1996/rtl9617c-openwrt) (`refactor` branch). To build **ImmortalWrt**, use [**crysister/rtl9617c-immortalwrt**](https://github.com/crysister/rtl9617c-immortalwrt). Both trees include the RTL9617C SoC kernel drivers and pre-configure `rtl9617c-packages` (vanilla upstream OpenWrt does not yet include the `rtl9617c` target).

```text
src-git rtl9617c https://github.com/crysister/rtl9617c-packages.git
```

```sh
./scripts/feeds update rtl9617c
./scripts/feeds install -a -p rtl9617c
```

Select `kmod-rtl9617c-fxs`, `rtl9617c-fxs-tools`, `luci-app-rtl9617c-fxs` in `make menuconfig` (plus `Network → rtl9617c-fxs-h248` for carrier H.248 voice VLANs, or `Network → rtl9617c-fxs-v90d` for the optional retro 56k server; both enforce exclusive access to `/dev/fxs0`).

For SIP, select **Network → rtl9617c-fxs-sip**. Keep the sibling `rtl9617c-fxs-h248/src` directory in the feed for the shared FXS, DTMF and RTP sources. Only one daemon can own the line at a time.

In **SIP / IMS Voice**, set the interface, primary and backup servers, domain, username and password. The domain defaults to the primary server. Authentication defaults to the username. An outbound proxy overrides the primary next hop. Registration timeouts and 5xx responses rotate through resolved peers. Existing calls retain their peer. Protect `/etc/config/rtl9617c_sip` with mode 0600 and restart `/etc/init.d/rtl9617c-fxs-sip`. Check `registered`, `active_ip` and `active_port` in `/var/run/rtl9617c-fxs/sip_status.json`.

Set `strict_port=0` only if your trusted signalling peers use other source ports. The default checks both IP and port. Dial and press `#`, wait four seconds, or reach the digit limit. Numbers listed in `immediate` are sent immediately. Leave this field blank to disable immediate dialling. Use test extensions for verification. Set `telephone_event_pt` to 96 through 127 for negotiated RFC 4733 transmission or 0 for in-band DTMF.

This single-account SIP/IPv4 UDP client supports Digest MD5, one G.711 audio stream, 183 early media, outbound 100rel/PRACK and incoming re-INVITE/UPDATE. Use a trusted voice network. TLS, SRTP and IMS AKA are unsupported. Run `make -C rtl9617c-fxs-sip/tests check` on Linux for protocol and UDP failover tests.

For **handset caller ID**. Choose `sdmf` (default), `mdmf` or `off` with `cid_format`. Bell 202 handsets receive the device's local date, time and caller number once between the first two rings. Wait for the second ring before answering a test call.

The display prefers a trusted peer's `P-Asserted-Identity` telephone URI, then a SIP identity, then `From`. Anonymous and privacy-restricted calls suppress the number. LuCI and the `caller_id` status field retain the international `+`. The handset receives only digits, with plain ringing for numbers longer than 20 digits. Turning off handset signalling leaves the LuCI display available.

To enable H.248 / MEGACO voice after flashing:
```sh
uci set rtl9617c_h248.main.interface='voip'
uci set rtl9617c_h248.main.mgc_ip='10.x.x.x'
uci set rtl9617c_h248.main.term_id='USER0010100'
uci set rtl9617c_h248.main.enabled='1'
uci commit rtl9617c_h248
/etc/init.d/rtl9617c-fxs-h248 restart
```

To enable retro 56k dial-up after flashing:
```sh
uci set rtl9617c_fxs_v90d.main.enabled='1'
uci commit rtl9617c_fxs_v90d
/etc/init.d/rtl9617c-fxs-v90d restart
```
Plug your 56k modem into RJ11, dial any number (e.g. `1234`), and click **Start Live Audio Monitor** in LuCI (or visit `http://<router-ip>:8056/`) to hear the dial tone and 56k handshake live!

---

## 🔗 Related Repositories

- 📦 Unified Package Feed: [crysister/rtl9617c-packages](https://github.com/crysister/rtl9617c-packages/blob/main/README_EN.md)
- 🏠 ImmortalWrt Main Tree: [crysister/rtl9617c-immortalwrt](https://github.com/crysister/rtl9617c-immortalwrt)
- 🌐 OpenWrt Main Tree: [lyq1996/rtl9617c-openwrt](https://github.com/lyq1996/rtl9617c-openwrt)

---

## 📄 License & Acknowledgments

Licensed under the **GNU General Public License v2.0 (GPL-2.0)** — matching Linux kernel, OpenWrt, and `libv90modem`. See [LICENSE](LICENSE). `rtl9617c-fxs-h248` is a clean-room C11 RFC 3525 implementation informed by community carrier H.248/IMS interoperability captures.
