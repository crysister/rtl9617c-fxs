<div align="center">

# ☎️ rtl9617c-fxs

**Realtek RTL9617C (Taurus) 原生 ARM64 电话口（FXS / POTS）驱动、ALSA 标准声卡、LuCI 管理面板与可选复古 56k 拨号入网服务器**

**简体中文** | [English](README_EN.md)

[![License: GPL-2.0](https://img.shields.io/badge/License-GPL--2.0-blue.svg)](LICENSE)
[![Target: RTL9617C](https://img.shields.io/badge/Target-RTL9617C%20(Taurus)-brightgreen.svg)](https://github.com/crysister/rtl9617c-packages)
[![PE0 / PE1 Usage: 0%](https://img.shields.io/badge/MIPS%20PE0%2FPE1-0%25%20Occupied%20(Free)-success.svg)](#核心卖点)
[![Live Verified: V.90 48000/31200](https://img.shields.io/badge/56k%20Modem-V.90%2048000%2F31200%20bps%20%C2%B7%2042.1dB%20SNR-blueviolet.svg)](#实机实测数据)

*抛弃原厂闭源 MIPS `dsp.img`，直接用 ARM64 Linux 驱动片上 `SSP0 + DMA_SSP + PER_SPI` ZSI 语音总线：让光猫 RJ11 电话口同时服务于现代 VoIP/SIP 座机业务与复古 56k 猫拨号情怀，且完整保留双核 PE0/PE1 算力给网络与无线卸载！*

</div>

---

## ✨ 核心卖点

- **🔓 原生 ARM64 开源驱动 · PE0/PE1 零占用**：无需加载任何闭源 `dsp.img`，不抢占 MIPS PE0 / PE1 协处理器，可与 `rtl9617c-pe-offload` 和 `rtl9617c-wfo` 完美共存。
- **🎙️ 面向现实 VoIP / SIP / 座机业务的标准接口**：
  - 同时导出 `/dev/fxs0`（8 kHz `S16_LE` 全双工 PCM + 摘挂机/振铃/阻抗 `ioctl`）、标准 Linux **ALSA 声卡（`hw:0,0`）**、`/sys/class/fxs/fxs0/` sysfs 控制接口以及 `fxs0` 电话灯触发器。
  - 开箱支持 600Ω 宽带平坦 / 国标复阻抗、200 Hz 高通滤波、国标/美标/日标拨号音、振铃测试、Goertzel DTMF 实时解码与 **100% 比特精确 ZSI 硬件环回自检**，方便对接 Asterisk / PJSIP / FreeSWITCH 等现代 VoIP 业务。
- **📞 轻量级纯 C11 H.248 / MEGACO 运营商语音网关（可选独立包 `rtl9617c-fxs-h248`）**：
  - 针对光猫有限的 Flash/RAM 资源，采用零 Python3、零重型运行时的纯 C11 洁净室实现（`fxs-h248d`，剥离后仅 ~60 KB，仅依赖 `kmod-rtl9617c-fxs` 与标准 C 库），遵循 RFC 3525 并适配国内三大运营商 IMS/SBC 固话语音 VLAN 互通特性。
  - 直接操作 `/dev/fxs0`，内置 8 kHz Goertzel DTMF 识别（首键即停拨号音）、ITU-T G.711 PCMA/PCMU RTP 双向桥接、严格 MGC/RTP 源地址校验、事务重传去重、主备 MGC 自动故障切换、热插拔语音接口动态 IP 跟踪，以及与 `fxs-v90d` 之间的独占互锁保护。
- **📞 复古彩蛋（可选独立包）：内置 56k V.92/V.90 拨号入网服务器 + 网页实时听拨号音**：
  - `rtl9617c-fxs-v90d` 默认在 `menuconfig` **不勾选**、UCI 默认关闭，完全不影响现实电话业务；喜欢折腾复古硬件的玩家勾选即可把光猫变成一台真正的 **56k 拨号接入服务器（RAS）**。
  - 基于 [libv90modem](https://github.com/georgica/libv90modem) v0.8.2，支持 **V.92 Quick Connect / V.90 / V.34 / V.32bis / V.22bis / V.21** 与 **V.42 LAPM / MNP / V.44 / V.42bis**，经由 `pppd` + `proxyarp` 让老式 56k USB 猫、Win98/XP 复古机、世嘉 Dreamcast 等插上 RJ11 拨任意号码直通现代局域网与互联网。
  - **无扬声器猫也能听握手声！** 内置低延迟 Web Audio / WAV 实时监听台（`:8056`，直接内嵌在 LuCI 中），支持 `ATM1`（握手连上自动静音）/ `ATM2`（全程监听）、实时音频示波器与上一通拨号录音回放。
- **🛡️ 无电话口机型（如 PT1500-H01）自动屏蔽，互刷零风险**：
  - 编译期：`youhua_pt1500_h01_2p5g` 机型完全排除 FXS 软件包。
  - 运行期：即使把 H10 固件跨刷到 H01，`rtl9617c-fxs.ko` 严格尊重设备树 `status = "disabled"` 并在 ZSI 探测不到 SLIC 芯片时静默返回 `-ENODEV`；`luci-app-rtl9617c-fxs` 检测到 `/sys/class/fxs/fxs0/chip` 不存在时自动隐藏 LuCI 菜单。

---

## 🖼️ 实机界面展示

### 1. FXS 硬件参数、SLIC 阻抗控制与 ZSI 环回自检
<div align="center">
  <img src="docs/images/fxs-hardware.png" alt="RTL9617C FXS 硬件与电话诊断" width="95%" />
  <br />
  <sub>Youhua PT1500-H10 实机识别 Le9641（RCN=0x08 PCN=0x49）、ALSA hw:0,0 就绪、37 万帧 0 溢出 0 欠载 0 故障、PE0/PE1 零占用</sub>
</div>

### 2. 可选 56k 复古拨号入网服务与 Web Audio 实时音频监听台
<div align="center">
  <img src="docs/images/fxs-v90d.png" alt="56k 复古拨号入网与实时音频监听台" width="95%" />
  <br />
  <sub>内嵌低延迟 Web Audio 实时拨号音与握手波形监听台（支持 ATM1 自动静音、独立监听页与录音回放），无喇叭 USB 56k 猫也能听见经典的“滋滋嘟嘟”拨号握手声</sub>
</div>

---

## 📊 实机实测数据（Youhua PT1500-H10 · `Le9641PQC`）

| 测试项 | 实测结果 |
| :--- | :--- |
| **ZSI 硬件环回自检** | `2560 / 2560` 采样 **100% 比特精确（PASS）** |
| **ALSA `hw:0,0` 播放/录音环回** | **100% 比特精确**，`rx_overruns=0`、`tx_underruns=0`、`faults=0` |
| **真实 56k 猫实测（Conexant USB CX93010 ACF）** | **V.92 Quick Connect → V.90 `48000 / 31200 bps`**，**`SNR 42.1 dB`**，**V.42 LAPM + V.44** |
| **持续数据传输稳定性** | 61 秒实测接收 `2,084` V.42 帧 / **`0` 坏帧** / **`0` 重传** / **`0` 重训练**，`proxyarp` 直连上网 |
| **PE0 / PE1 协处理器占用** | **`0%`**（完全不占用 MIPS 协处理器） |

---

## 🏗️ 软硬件架构

```mermaid
flowchart LR
    SLIC["Microsemi Le9641 / Le9643<br/>RJ11 电话口 (SLIC)"] <-->|"ZSI 总线<br/>SSP0 + DMA_SSP + PER_SPI"| KMOD["kmod-rtl9617c-fxs<br/>(原生 ARM64 驱动)"]
    KMOD --> ALSA["ALSA 声卡 hw:0,0<br/>(Asterisk / PJSIP / VoIP)"]
    KMOD --> CHR["/dev/fxs0 + /sys/class/fxs/fxs0<br/>(8 kHz S16_LE PCM & ioctl)"]
    KMOD --> LED["LED_FXS<br/>(fxs0 硬件触发器)"]
    CHR --> TOOLS["rtl9617c-fxs-tools<br/>fxs-bridge CLI & rpcd/ubus"]
    CHR -.->|"可选独立包<br/>纯 C11 零 Python"| H248["rtl9617c-fxs-h248<br/>fxs-h248d (RFC 3525 H.248)<br/>DTMF + G.711 RTP + 热插拔"]
    CHR -.->|"SIP / UDP"| SIP["rtl9617c-fxs-sip<br/>fxs-sipd · Digest + G.711 RTP"]
    CHR -.->|"可选独立包<br/>默认不启用"| V90D["rtl9617c-fxs-v90d<br/>libv90modem + pppd proxyarp<br/>+ :8056 Web Audio 监听台"]
    TOOLS --> LUCI["luci-app-rtl9617c-fxs<br/>LuCI 统一管理与示波器界面"]
    H248 -.-> LUCI
    SIP -.-> LUCI
    V90D -.-> LUCI
```

---

## 📦 包含软件包

全部软件包仅在 `@(TARGET_taurus||TARGET_rtl9617c)` 下可见：

| 软件包 | 分类 | 默认状态 | 说明 |
| :--- | :--- | :---: | :--- |
| **`kmod-rtl9617c-fxs`** | `Kernel modules → Sound Support` | H10 / TYFZA1 启用 / H01 屏蔽 | 原生 ARM64 `Le9641`/`Le9643` ZSI 与 `PEF31001` PCM 驱动，导出 `/dev/fxs0`、ALSA `hw:0,0`、sysfs 与 `fxs0` LED 触发器 |
| **`rtl9617c-fxs-tools`** | `Utilities` | H10 / TYFZA1 启用 / H01 屏蔽 | `fxs-bridge` 诊断工具（DTMF 监测 / 环回自检 / 回声 / TCP 原始音频桥接）及 `luci.rtl9617c-fxs` 后端 |
| **`luci-app-rtl9617c-fxs`** | `LuCI → Applications` | H10 / TYFZA1 启用 / H01 屏蔽 | 全中文/英文 LuCI 管理界面（硬件诊断 + SIP 语音 + H.248 语音 + 56k 拨号四标签页，无硬件自动隐藏） |
| **`rtl9617c-fxs-sip`** | `Network` | **可选（默认关闭）** | 单线 SIP/UDP 电话 `fxs-sipd`，支持 Digest MD5、出站代理和 G.711 RTP |
| **`rtl9617c-fxs-h248`** | `Network` | **可选（默认不启用）** | 轻量级纯 C11 H.248 / MEGACO（RFC 3525）运营商固话网关守护进程 `fxs-h248d`（零 Python 依赖、支持热插拔语音接口 IP 跟踪与主备 MGC 切换） |
| **`rtl9617c-fxs-v90d`** | `Network` | **默认不勾选** | 可选复古 56k V.92/V.90 拨号 PPP 服务器 + `:8056` 实时 Web Audio 音频监听台 |

---

## 🚀 安装与快速体验

> [!IMPORTANT]
> **主仓库要求**：编译 **OpenWrt** 请务必使用 [**lyq1996/rtl9617c-openwrt**](https://github.com/lyq1996/rtl9617c-openwrt)（`refactor` 分支），编译 **ImmortalWrt** 请使用 [**crysister/rtl9617c-immortalwrt**](https://github.com/crysister/rtl9617c-immortalwrt)（两者均已内置 RTL9617C 内核驱动与 `rtl9617c-packages` 源；原版上游 OpenWrt 尚未包含 `rtl9617c` 平台）。

### 1. 添加软件源
```text
src-git rtl9617c https://github.com/crysister/rtl9617c-packages.git
```

```sh
./scripts/feeds update rtl9617c
./scripts/feeds install -a -p rtl9617c
```

在 `make menuconfig` 中按需勾选 `kmod-rtl9617c-fxs`、`rtl9617c-fxs-tools`、`luci-app-rtl9617c-fxs`；如需直连运营商固话语音 VLAN，勾选 `Network → rtl9617c-fxs-h248`；如需体验复古 56k 拨号，再额外勾选 `Network → rtl9617c-fxs-v90d`（两者共享 `/dev/fxs0` 且自动互斥）。

### 使用 SIP 电话（可选）

在 `make menuconfig` 勾选 **Network → rtl9617c-fxs-sip**。编译时保留同级的 `rtl9617c-fxs-h248/src`，两个包共用其中的 FXS 线路控制、DTMF 收号和 RTP 音频线程。设备上只需安装你使用的语音服务。SIP、H.248 和 56k 拨号共用一条线路，请只启用一个。

1. 在 LuCI 的 **SIP / IMS 语音** 页配置接口、主备服务器、域名、用户名和密码。域名默认使用主服务器，鉴权用户名默认使用用户名。配置出站代理后，主信令地址使用出站代理，备用服务器仍是备用下一跳。启动时独立解析主备地址，DNS 失败自动重试。注册超时或收到 5xx 后切换可用地址，切换保留已有通话的信令目标。
2. 确认语音接口已取得地址后再启用。通过文件配置时使用 `/etc/config/rtl9617c_sip`（权限 0600），运行 `/etc/init.d/rtl9617c-fxs-sip restart`，在 `/var/run/rtl9617c-fxs/sip_status.json` 查看 `registered`、`active_ip` 和 `active_port`。
3. `strict_port=1` 默认同时校验来源 IP 和端口。设为 0 时，接受主备服务器解析出的 IPv4 地址使用其他源端口，响应发回请求的来源。通话按键设置 `telephone_event_pt` 为 96 至 127 时协商 RFC 4733 发送，未协商成功回落为带内 DTMF，填 0 始终使用带内音频。
4. 摘机拨号，按 `#` 或等末位超时（默认 4 秒）呼出。可按 `immediate` 配置立即送号的完整号码（竖线分隔），也可达到 `max_digits` 后自动呼出。立即送号留空可关闭该功能。验证拨号时请使用测试分机。

支持单账号 IPv4 UDP、Digest MD5、G.711 PCMA/PCMU、183 早媒体、主叫侧 100rel/PRACK 和对端发起的 re-INVITE/UPDATE。仅支持一条音频流。使用受信任的语音网络，不支持 TLS、SRTP、IMS AKA。Linux 主机运行 `make -C rtl9617c-fxs-sip/tests check` 可执行协议测试及本地 UDP 主备切换测试。

**来电显示**可在 **SIP / IMS 语音 → 话机来电显示** 选择 `cid_format`。默认 `sdmf`，也可选 `mdmf` 或 `off`。支持 Bell 202 的话机会在第一声和第二声铃之间收到一次日期和号码。测试时请等到第二声铃再摘机。日期使用设备本地时间。

来电优先使用可信信令对端 `P-Asserted-Identity` 中的 `tel:` 号码，其次是 SIP 号码，最后回退到 `From`。匿名或要求隐私的来电隐藏号码。LuCI 和状态文件的 `caller_id` 保留国际号码的 `+`，话机只接收数字，超过 20 位时仅振铃。关闭话机来显不影响 LuCI。

### 2. 启用 H.248 / MEGACO 运营商固话语音（可选）
1. 在 LuCI 打开 **网络 → FXS 电话口与拨号 → H.248 / MEGACO 语音**，填写运营商语音逻辑接口（如 `voip` 或 `pon0.43`）、主 MGC/SBC IP 与物理端点 ID（默认 `USER0010100`），勾选启用并点击 **保存并应用**（或命令行配置）：
   ```sh
   uci set rtl9617c_h248.main.interface='voip'
   uci set rtl9617c_h248.main.mgc_ip='10.x.x.x'
   uci set rtl9617c_h248.main.term_id='USER0010100'
   uci set rtl9617c_h248.main.enabled='1'
   uci commit rtl9617c_h248
   /etc/init.d/rtl9617c-fxs-h248 restart
   ```
2. 语音接口 DHCP 拿到地址或续租换 IP 时，`/etc/hotplug.d/iface/90-rtl9617c-fxs-h248` 会自动重启 `fxs-h248d` 并完成 `SC=ROOT` 与端点注册。

### 3. 启用复古 56k 拨号与实时听拨号音（可选）
1. 在 LuCI 打开 **网络 → FXS 电话口与拨号 → 56k 复古拨号入网（可选）**，勾选启用并点击 **保存并应用**（或命令行执行）：
   ```sh
   uci set rtl9617c_fxs_v90d.main.enabled='1'
   uci commit rtl9617c_fxs_v90d
   /etc/init.d/rtl9617c-fxs-v90d restart
   ```
2. 将 56k 调制解调器插入 RJ11 电话口，拨打任意号码（如 `1234`，无需账号密码）即可通过 `pppd + proxyarp` 接入局域网。
3. 在 LuCI 页面内点击 **开启实时拨号监听**（或访问 `http://<路由器IP>:8056/`），即可通过电脑/手机浏览器实时收听拨号音与 56k 握手声！

---

## 🔗 关联仓库

- 📦 统一软件源集合：[crysister/rtl9617c-packages](https://github.com/crysister/rtl9617c-packages)
- 🏠 ImmortalWrt 主仓库：[crysister/rtl9617c-immortalwrt](https://github.com/crysister/rtl9617c-immortalwrt)
- 🌐 OpenWrt 主仓库：[lyq1996/rtl9617c-openwrt](https://github.com/lyq1996/rtl9617c-openwrt)

---

## 📄 开源协议与致谢

本项目基于 **GNU General Public License v2.0** 协议开源（与 Linux 内核、OpenWrt 及 `libv90modem` 保持一致），详见 [LICENSE](LICENSE)。`rtl9617c-fxs-h248` 为基于 RFC 3525 的纯 C11 洁净室实现，感谢社区对国内运营商 H.248 / IMS 互通抓包与协议细节的验证反馈。
