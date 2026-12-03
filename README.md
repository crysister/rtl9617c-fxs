# rtl9617c-fxs

Native ARM64 FXS / POTS telephone port driver, diagnostics, LuCI management UI, and optional retro 56k dial-up PPP server for **Realtek RTL9617C (Taurus)** ONTs (such as **Youhua PT1500-H10** with Microsemi `Le9641PQC` / `Le9643ZZ`).

Drives Cortina `SSP0` + `DMA_SSP` + `PER_SPI` (ZSI bridge) directly from ARM64 Linux — **zero closed-source MIPS `dsp.img`**, keeping **MIPS PE0 / PE1 100% free** for `rtl9617c-pe-offload` and `rtl9617c-wfo` hardware offload.

## Packages Included

All packages are scoped to `@TARGET_rtl9617c` and are **optional (unchecked by default)** in `menuconfig`:

| Package | Category | Purpose |
| --- | --- | --- |
| `kmod-rtl9617c-fxs` | Kernel modules → Sound Support | Core native ARM64 `Le9641`/`Le9643` ZSI FXS/POTS driver exposing `/dev/fxs0` (8 kHz `S16_LE` PCM + ioctl), standard ALSA sound card (`hw:0,0`), `/sys/class/fxs/fxs0/` sysfs controls, and `fxs0` LED trigger. Ready for real-world VoIP/SIP (Asterisk / PJSIP / FreeSWITCH) and analog handsets. Gracefully exits with `-ENODEV` on non-FXS boards (e.g. **Youhua PT1500-H01**). |
| `rtl9617c-fxs-tools` | Utilities | `fxs-bridge` diagnostic CLI (`monitor` with Goertzel DTMF, bit-exact `loopback`, `echo`, raw PCM `tcp`) + `luci.rtl9617c-fxs` `rpcd/ucode` backend. |
| `rtl9617c-fxs-v90d` | Network | **Optional** retro 56k dial-up answering PPP server (`fxs-v90d`, powered by [libv90modem](https://github.com/georgica/libv90modem) v0.8.2): V.92 / V.90 / V.34 / V.32bis / V.22bis / V.21 + V.42 LAPM / MNP / V.44 / V.42bis, bridging retro modems (e.g. Conexant CX93010, USR, Dreamcast, Win98/XP) straight onto the LAN via `pppd` + `proxyarp`, with a built-in low-latency Web Audio / WAV live dial-tone monitor (`:8056`). Disabled in UCI by default so the RJ11 port stays free for real-world telephony until explicitly enabled. |
| `luci-app-rtl9617c-fxs` | LuCI → Applications | LuCI dashboard (`Network → FXS Telephony & Modem`) supporting Vantage, Argon, and Bootstrap (light/dark/mobile). Manages core FXS hardware & line diagnostics (600Ω/CN impedance, ring test, tones, ZSI self-test) and automatically reveals full 56k dial-up controls + embedded live Web Audio oscilloscope when `rtl9617c-fxs-v90d` is installed. |

## Hardware & Board Compatibility

- **Youhua PT1500-H10** (`youhua,pt1500-h10-2p5g`): Verified live on `Le9641PQC` (`RCN=0x08 PCN=0x49`, 1-ch ZSI).
  - ZSI hardware loopback: `2560 / 2560` samples bit-exact (100% PASS)
  - ALSA `hw:0,0` playback/capture loopback: 100% bit-exact, 0 overruns/underruns
  - Live Conexant USB CX93010 ACF 56k Modem test: **V.92 Quick Connect → V.90 `48000 / 31200 bps`**, **`SNR 42.1 dB`**, **V.42 LAPM + V.44**, `2,084` frames / `0` bad frames / `0` retransmits, direct LAN access via `proxyarp`.
- **Youhua PT1500-H01** (`youhua,pt1500-h01-2p5g`): No RJ11 port; DTS sets `&fxs { status = "disabled"; }`, and even when cross-flashing H10 firmware onto H01, the driver cleanly detects absence on ZSI and exits with `-ENODEV` without touching SSP0/DMA.
- **Stock RTL9617C DTBs** (without a `realtek,rtl9617c-fxs` DT node): Automatically performs safe ZSI probing and binds only if a valid Le964x SLIC responds.

## Quick Start (Retro 56k Dial-Up)

1. Select `kmod-rtl9617c-fxs`, `rtl9617c-fxs-tools`, `rtl9617c-fxs-v90d`, and `luci-app-rtl9617c-fxs` in `make menuconfig`.
2. In LuCI (**Network → FXS Telephony & Modem → Retro 56k Dial-Up**), enable the service and click **Save & Apply** (or via CLI):
   ```sh
   uci set rtl9617c_fxs_v90d.main.enabled='1'
   uci commit rtl9617c_fxs_v90d
   /etc/init.d/rtl9617c-fxs-v90d restart
   ```
3. Plug your 56k modem into the PT1500-H10 RJ11 port and dial any number (e.g. `1234`, no username/password needed).
4. Want to hear the dial tone and 56k handshake on a speakerless USB modem? Open `http://192.168.1.1:8056/` (or use the embedded monitor inside LuCI) and click **Start Live Audio Monitor**!

## License

GPL-2.0-only (matching Linux kernel, OpenWrt, and `libv90modem`).
