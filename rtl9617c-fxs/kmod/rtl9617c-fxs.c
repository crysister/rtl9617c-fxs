// SPDX-License-Identifier: GPL-2.0-only
/*
 * Realtek RTL9617C / RTL9615C (Taurus) Native ARM64 ZSI / PCM / ISI FXS Driver
 *
 * Directly drives Cortina SSP0 + DMA_SSP + PER_SPI and:
 *   - Microsemi/Microchip miSLIC ZSI FXS codecs (Le9641PQC, Le9643ZZ)
 *   - MaxLinear/Infineon DuSLIC-XS SPI+PCM FXS codecs (PEF31001)
 *   - Silicon Labs/Skyworks ProSLIC ISI FXS codecs (Si32192-FM1)
 * natively from ARM64 Linux — keeping MIPS PE0/PE1 100% free
 * for network offload (rtl9617c-pe-offload / WFO).
 *
 * Exposes:
 *   1. /dev/fxs0                 - Raw low-latency 8 kHz S16_LE full-duplex PCM + ioctl
 *   2. ALSA sound card (hw:0,0)  - Standard 8 kHz S16_LE mono capture/playback (if CONFIG_SND_PCM)
 *   3. /sys/class/fxs/fxs0/      - Line state, ring cadence, hook, tones, 600R/CN AC profile,
 *                                  HPF bypass, hardware loopback, real-time stats
 *   4. LED trigger "fxs0"        - Binds cleanly to LED_FXS gpio-led
 *
 * Verified live on Youhua PT1500-H10 (Le9641PQC, RCN=0x08 PCN=0x49, 1-ch ZSI)
 * and Tianyi TYFZA1 (PEF31001 DuSLIC-XS, SPI + 2.048 MHz 16-bit PCM).
 * Gracefully detects non-FXS boards (e.g. Youhua PT1500-H01) and exits with
 * -ENODEV without leaving SSP0/DMA running or creating bogus devices.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/hrtimer.h>
#include <linux/workqueue.h>
#include <linux/wait.h>
#include <linux/poll.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/kref.h>
#include <linux/uaccess.h>
#include <linux/leds.h>
#include <linux/slab.h>
#include <linux/ioctl.h>
#include <linux/gpio/consumer.h>
#include <linux/mfd/syscon.h>
#include <linux/regmap.h>

#if IS_ENABLED(CONFIG_SND_PCM)
#include <sound/core.h>
#include <sound/pcm.h>
#include <sound/memalloc.h>
#endif

#include "fxs-cid.h"

#define DRV_NAME		"rtl9617c-fxs"

/* Taurus (RTL9617C) SoC global syscon offsets (base 0xf4320000) */
#define TAURUS_GLB_PIN_MUX_1_OFF	0x0f4
#define TAURUS_GLB_GPIO_MUX_2_OFF	0x108
#define TAURUS_GLB_PSDS_INIT_OFF	0x22c
#define TAURUS_PIN_MUX_1_FXS_MASK	(BIT(4) | BIT(6))

/* Fallback MMIO high-alias physical addresses (used only if DT lacks syscon) */
#define TAURUS_PSDS_INIT_BASE	0x4f432022cULL
#define TAURUS_PSDS_INIT_SIZE	0x04
#define TAURUS_PSDS_POWER	BIT(5)
#define TAURUS_PINCTRL_BASE	0x4f43200f0ULL
#define TAURUS_PINCTRL_SIZE	0x24
#define TAURUS_PER_SPI_BASE	0x4f43290d8ULL
#define TAURUS_PER_SPI_SIZE	0x40
#define TAURUS_DMA_GLB_SSP_BASE	0x4f7001064ULL
#define TAURUS_DMA_GLB_SSP_SIZE	0x08
#define TAURUS_DMA_SSP_BASE	0x4f7001a80ULL
#define TAURUS_DMA_SSP_SIZE	0x80
#define TAURUS_SSP0_BASE	0x4f7001b80ULL
#define TAURUS_SSP0_SIZE	0x80

/* PER_SPI registers */
#define PER_SPI_CLK		0x00
#define PER_SPI_CFG		0x04
#define PER_SPI_MODE		0x08
#define PER_SPI_CTRL		0x0c
#define PER_SPI_TX0		0x10
#define PER_SPI_RX1		0x28
#define PER_SPI_IE		0x2c
#define PER_SPI_INT		0x30
#define PER_SPI_STAT		0x38
#define ZSI_SPI_DELAY_US	25

/* DMA_SSP ring parameters: 64 descriptors x 640B = 640ms (10ms / 80 samples per desc) */
#define SSP_NUM_DESC		64
#define SSP_LOG2_NUM_DESC	6
#define SSP_DESC_BYTES		640	/* 80 frames * 4 sub-slots * 2 bytes (128B aligned) */
#define SSP_FRAME_SAMPLES	80	/* 10ms @ 8000 Hz */
#define SSP_SUBSLOTS		4	/* 0x003c003c = 4 x 16-bit slots */
#define SSP_TX_AHEAD		3	/* 30ms playback cushion (zero underrun) */
#define PCM_TIMER_NS		(2 * NSEC_PER_MSEC)	/* 2ms low-jitter ring service */
#define POLL_WORK_MS		20	/* 20ms hook / cadence / fault watchdog */
#define INIT_PROBE_MAX_RETRIES	6	/* Bounded async SLIC probe retries (~12s window) */
#define INIT_PROBE_RETRY_MS	2000	/* Delay between async SLIC probe retries */

/* Userspace audio FIFO (in 16-bit mono samples, power-of-2) */
#define PCM_FIFO_SAMPLES	8192	/* 1024ms @ 8 kHz */
#define PCM_FIFO_MASK		(PCM_FIFO_SAMPLES - 1)

/* VP886 / Le964x SPI register commands (even=WR, odd=RD) */
#define VP886_R_HWRESET		0x04
#define VP886_R_NOOP		0x06
#define VP886_R_TXSLOT_WR	0x40
#define VP886_R_TXSLOT_RD	0x41
#define VP886_R_RXSLOT_WR	0x42
#define VP886_R_RXSLOT_RD	0x43
#define VP886_R_CLKSLOTS_WR	0x44
#define VP886_R_CLKSLOTS_RD	0x45
#define VP886_R_DEVCFG_WR	0x46
#define VP886_R_DEVCFG_RD	0x47
#define VP886_R_EC_WR		0x4a
#define VP886_R_EC_RD		0x4b
#define VP886_R_SIGREG_NO_UL_RD	0x4d
#define VP886_R_SIGREG_RD	0x4f
#define VP886_R_VPGAIN_WR	0x50
#define VP886_R_STATE_WR	0x56
#define VP886_R_STATE_RD	0x57
#define VP886_R_DEVMODE_WR	0x5e
#define VP886_R_DEVMODE_RD	0x5f
#define VP886_R_OPFUNC_WR	0x60
#define VP886_R_OPFUNC_RD	0x61
#define VP886_R_SSCFG_WR	0x68
#define VP886_R_OPCOND_WR	0x70
#define VP886_R_OPCOND_RD	0x71
#define VP886_R_RCNPCN_RD	0x73
#define VP886_R_GX_WR		0x80
#define VP886_R_GR_WR		0x82
#define VP886_R_BFIR_WR		0x86
#define VP886_R_XFILT_WR	0x88
#define VP886_R_RFILT_WR	0x8a
#define VP886_R_BIIR_WR		0x96
#define VP886_R_ZFIR_WR		0x98
#define VP886_R_ZIIR_WR		0x9a
#define VP886_R_RINGGEN_WR	0xc0
#define VP886_R_LOOPSUP_WR	0xc2
#define VP886_R_LOOPSUP_RD	0xc3
#define VP886_R_DCFEED_WR	0xc6
#define VP886_R_DCFEED_RD	0xc7
#define VP886_R_DISN_WR		0xca
#define VP886_R_SWPARAM_WR	0xe4
#define VP886_R_SWPARAM_RD	0xe5
#define VP886_R_SWCTRL_WR	0xe6
#define VP886_R_SWCTRL_RD	0xe7
#define VP886_R_ICR4_WR		0xf4
#define VP886_R_SWTIMING_WR	0xf6

/* VP886_R_SIGREG_NO_UL_RD (0x4d) bit masks */
#define VP886_SIG0_CFAIL	0x80
#define VP886_SIG0_OCALM	0x40
#define VP886_SIG0_TEMPA	0x20
#define VP886_SIG0_GNK		0x02
#define VP886_SIG0_HOOK		0x01
#define VP886_SIG2_OVALM	0x40
#define VP886_SIG2_CPUVLO	0x20

/* VP886_R_STATE (0x56/0x57) values */
#define VP886_STATE_DISCONNECT	0x00
#define VP886_STATE_ACTIVE	0x03
#define VP886_STATE_STANDBY	0x04	/* VP886 IDLE: ~48V Tip-Ring battery + hook detect */
#define VP886_STATE_RINGING	0x07	/* Balanced 25 Hz ringing */
#define VP886_STATE_SHUTDOWN	0x0f
#define VP886_STATE_POLREV	0x10
#define VP886_STATE_CODEC	0x20

/* VP886_R_OPFUNC values */
#define VP886_OPFUNC_LINEAR	0x80
#define VP886_OPFUNC_ALL_FILT	0x3f

/* VP886_R_OPCOND values */
#define VP886_OPCOND_NORMAL	0x00
#define VP886_OPCOND_LOOPBACK	0x04
#define VP886_OPCOND_HPF_DIS	0x20

/* Userspace ioctls for /dev/fxs0 */
#define FXS_IOC_MAGIC		'F'
#define FXS_IOC_GET_HOOK	_IOR(FXS_IOC_MAGIC, 1, int)
#define FXS_IOC_SET_STATE	_IOW(FXS_IOC_MAGIC, 2, int)
#define FXS_IOC_SET_RING	_IOW(FXS_IOC_MAGIC, 3, int)
#define FXS_IOC_SET_TONE	_IOW(FXS_IOC_MAGIC, 4, int)
#define FXS_IOC_SET_LOOPBACK	_IOW(FXS_IOC_MAGIC, 5, int)
#define FXS_IOC_SET_AC_PROFILE	_IOW(FXS_IOC_MAGIC, 6, int)

enum fxs_line_state {
	FXS_ST_DISCONNECT = 0,
	FXS_ST_STANDBY    = 1,
	FXS_ST_ACTIVE     = 2,
	FXS_ST_POLREV     = 3,
	FXS_ST_RING       = 4,
};

enum fxs_ac_profile {
	FXS_AC_600R = 0,	/* 600-ohm flat (optimal for 56k/V.34/V.90 modems) */
	FXS_AC_CN   = 1,	/* China PSTN 200+680||100nF voice impedance */
	FXS_AC_RAW  = 2,	/* AC DSP filters bypassed (calibration/debug) */
};

enum fxs_tone_mode {
	FXS_TONE_OFF      = 0,
	FXS_TONE_DIAL     = 1,	/* 450 Hz continuous (China PSTN) */
	FXS_TONE_US_DIAL  = 2,	/* 350+440 Hz dual-tone (US/Dreamcast/USR modems) */
	FXS_TONE_JP_DIAL  = 3,	/* 400 Hz continuous (Japan NTT) */
	FXS_TONE_BUSY     = 4,	/* 450 Hz 350ms ON / 350ms OFF */
	FXS_TONE_RINGBACK = 5,	/* 450 Hz 1000ms ON / 4000ms OFF */
	FXS_TONE_CED      = 6,	/* 2100 Hz ITU-T V.25 modem answer tone */
	FXS_TONE_1KHZ     = 7,	/* 1000 Hz continuous calibration tone */
};

enum fxs_slic_type {
	FXS_SLIC_AUTO = 0,
	FXS_SLIC_LE964X = 1,
	FXS_SLIC_PEF31001 = 2,
	FXS_SLIC_SI3219X = 3,
};

enum fxs_ring_mode {
	FXS_RING_OFF      = 0,
	FXS_RING_CADENCE  = 1,	/* China PSTN: 1000ms ON / 4000ms OFF, auto ring-trip */
	FXS_RING_CONT     = 2,	/* Continuous ring, auto ring-trip */
};

struct ssp_dma_desc {
	u32 buf_addr;
	u32 ctrl;
};

struct pcm_fifo {
	s16 buf[PCM_FIFO_SAMPLES];
	u32 head;
	u32 tail;
};

struct rtl9617c_fxs {
	struct kref kref;
	struct device *dev;
	struct cdev *cdev;
	dev_t devt;
	struct device *chrdev;
	bool removed;

	struct regmap *glb_regmap;
	void __iomem *psds_init;
	void __iomem *pinctrl;
	void __iomem *spi;
	void __iomem *dma_glb;
	void __iomem *dma_ssp;
	void __iomem *ssp0;

	u32 saved_mux1_bits;
	u32 saved_gpio2_bits;
	u32 gpio2_clear_mask;
	bool pinmux_applied;
	bool ready;
	enum fxs_slic_type req_type;

	/* Coherent DMA rings */
	struct ssp_dma_desc *tx_desc;
	struct ssp_dma_desc *rx_desc;
	dma_addr_t tx_desc_dma;
	dma_addr_t rx_desc_dma;
	u16 *tx_buf;
	u16 *rx_buf;
	dma_addr_t tx_buf_dma;
	dma_addr_t rx_buf_dma;

	u32 sw_rx_rp;
	u32 sw_tx_wp;
	bool dma_running;

	/* SLIC identity & bus type */
	enum fxs_slic_type slic_type;
	u32 pcm_subslot;
	struct gpio_desc *reset_gpio;
	u8 rcn;
	u8 pcn;
	u8 num_ch;
	const char *chip_name;
	u8 dxs_fw_maj;
	u8 dxs_fw_min;
	u8 dxs_fw_step;
	bool dxs_opmode_changed;
	int dxs_hook_evt;
	u32 dxs_fault_evt;
	u16 dxs_last_mbox_stat;

	/* Control state (protected by spi_lock) */
	struct mutex spi_lock;
	enum fxs_line_state line_state;
	enum fxs_ac_profile ac_profile;
	enum fxs_ring_mode ring_mode;
	enum fxs_tone_mode default_dial_tone;
	bool highpass;
	bool ring_phase_on;
	unsigned long ring_phase_jiffies;
	bool hook_off;
	bool auto_mode;
	bool loopback;
	u8 last_hw_state;
	u8 last_swctrl;
	u8 last_sig[4];

	/* Audio FIFO & tone state (protected by pcm_lock) */
	spinlock_t pcm_lock;
	struct pcm_fifo rx_fifo;
	struct pcm_fifo tx_fifo;
	struct fxs_cid cid;
	wait_queue_head_t rx_wq;
	wait_queue_head_t tx_wq;
	atomic_t open_count;
	enum fxs_tone_mode tone_mode;
	u32 tone_phase1;
	u32 tone_phase2;
	u32 tone_sample_cnt;

#if IS_ENABLED(CONFIG_SND_PCM)
	/* Optional ALSA sound card (hw:0,0 — 8 kHz S16_LE mono full-duplex) */
	struct snd_card *card;
	struct snd_pcm *pcm;
	spinlock_t alsa_lock;
	struct snd_pcm_substream *alsa_tx_sub;
	struct snd_pcm_substream *alsa_rx_sub;
	u32 alsa_tx_running;
	u32 alsa_rx_running;
	u32 alsa_tx_pos;	/* frames in runtime buffer */
	u32 alsa_rx_pos;
	u32 alsa_tx_period_acc;
	u32 alsa_rx_period_acc;
#endif

	/* Diagnostics */
	u64 rx_frames;
	u64 tx_frames;
	u64 rx_overruns;
	u64 tx_underruns;
	u32 hook_events;
	u32 faults;
	u16 rx_peak;
	u16 tx_peak;

	/* Periodic engines & SSP0 clock watchdog */
	struct mutex timer_lock;
	struct hrtimer pcm_timer;
	struct delayed_work init_work;
	struct delayed_work poll_work;
	u64 last_poll_rx_frames;
	u32 pclk_stall_cnt;
	u32 dxs_dead_cnt;
	u8 init_retries;
	bool pclk_lost;
	bool stopping;

	/* LED trigger ("fxs0") */
	struct led_trigger *led_trig;
};

static bool force_probe;
module_param(force_probe, bool, 0444);
MODULE_PARM_DESC(force_probe, "Probe SLIC even without a Device Tree node");

static char *slic_type_param = "";
module_param_named(slic_type, slic_type_param, charp, 0444);
MODULE_PARM_DESC(slic_type, "Override SLIC type: auto, le964x, pef31001, si32192");

static char *dxs_fw_name = "";
module_param(dxs_fw_name, charp, 0444);
MODULE_PARM_DESC(dxs_fw_name, "Optional DuSLIC-XS PEF31001 microcode patch in /lib/firmware[/dxs] (empty = built-in Mask ROM)");

static char *dxs_bbd_name = "";
module_param(dxs_bbd_name, charp, 0444);
MODULE_PARM_DESC(dxs_bbd_name, "Optional DuSLIC-XS PEF31001 BBD override in /lib/firmware[/dxs] (empty = built-in IB12/600R tables)");

static int dxs_subslot = -1;
module_param(dxs_subslot, int, 0444);
MODULE_PARM_DESC(dxs_subslot, "Override PEF31001 SSP0 DMA subslot (0..3, default 1 = TS2)");

static int si3219x_subslot = -1;
module_param(si3219x_subslot, int, 0444);
MODULE_PARM_DESC(si3219x_subslot, "Override Si3219x ISI SSP0 DMA subslot (0..3, default 0 = TS0)");

static bool si3219x_ctrl1_b27;
module_param(si3219x_ctrl1_b27, bool, 0444);
MODULE_PARM_DESC(si3219x_ctrl1_b27, "Optional SSP0 CTRL1 BIT(27) clock enhancer for Si3219x ISI (default 0)");

static struct class *fxs_class;
static dev_t fxs_base_devt;
static struct platform_device *fallback_pdev;
static DEFINE_SPINLOCK(fxs_dev_lock);
static struct rtl9617c_fxs *fxs_active_dev;

static void fxs_kref_release(struct kref *kref)
{
	struct rtl9617c_fxs *fxs = container_of(kref, struct rtl9617c_fxs, kref);

	kfree(fxs);
}

/* 64-entry sine LUT scaled to amplitude 5000 (~ -13 dBm0 for telephony/modem) */
static const s16 sine64_lut[64] = {
	    0,   490,   975,  1451,  1913,  2357,  2778,  3172,
	 3536,  3865,  4157,  4409,  4619,  4785,  4904,  4976,
	 5000,  4976,  4904,  4785,  4619,  4409,  4157,  3865,
	 3536,  3172,  2778,  2357,  1913,  1451,   975,   490,
	    0,  -490,  -975, -1451, -1913, -2357, -2778, -3172,
	-3536, -3865, -4157, -4409, -4619, -4785, -4904, -4976,
	-5000, -4976, -4904, -4785, -4619, -4409, -4157, -3865,
	-3536, -3172, -2778, -2357, -1913, -1451,  -975,  -490,
};

static inline u32 fifo_count(const struct pcm_fifo *f)
{
	return (f->head - f->tail) & PCM_FIFO_MASK;
}

static inline u32 fifo_space(const struct pcm_fifo *f)
{
	return PCM_FIFO_MASK - fifo_count(f);
}

/* ---------------- PER_SPI Low-Level Bus ---------------- */

static int per_spi_byte_ext(struct rtl9617c_fxs *fxs, u8 tx, bool is_write,
			    u8 *rx, unsigned int delay_us, u32 spi_mode)
{
	u32 cfg, ctrl;
	int timeout;

	writel((readl(fxs->spi + PER_SPI_CLK) & 0xff000000U) | 0x18U,
	       fxs->spi + PER_SPI_CLK);	/* 2.5 MHz, preserve upper bits [31:24] */
	writel(spi_mode, fxs->spi + PER_SPI_MODE);
	writel(0, fxs->spi + PER_SPI_IE);	/* Polling mode: keep PER_SPI IRQ masked */
	writel(1, fxs->spi + PER_SPI_INT);	/* W1C any pending PER_SPI status */

	ctrl = readl(fxs->spi + PER_SPI_CTRL);
	if (ctrl & BIT(0))
		writel(ctrl, fxs->spi + PER_SPI_CTRL);

	writel(is_write ? (((u32)tx) << 24) : 0U, fxs->spi + PER_SPI_TX0);
	cfg = (7U << 16) | (1U << 8) | 0x03U;
	writel(cfg, fxs->spi + PER_SPI_CFG);

	ctrl = readl(fxs->spi + PER_SPI_CTRL);
	writel(ctrl | BIT(7), fxs->spi + PER_SPI_CTRL);

	for (timeout = 0; timeout < 10000; timeout++) {
		ctrl = readl(fxs->spi + PER_SPI_CTRL);
		if (ctrl & BIT(0)) {
			u32 r1 = readl(fxs->spi + PER_SPI_RX1);

			writel(ctrl, fxs->spi + PER_SPI_CTRL);
			if (rx)
				*rx = (u8)(r1 & 0xff);
			if (delay_us)
				udelay(delay_us);
			return 0;
		}
		udelay(1);
	}
	return -ETIMEDOUT;
}

static int per_spi_byte_delay(struct rtl9617c_fxs *fxs, u8 tx, bool is_write,
			      u8 *rx, unsigned int delay_us)
{
	return per_spi_byte_ext(fxs, tx, is_write, rx, delay_us, 0x0fU);
}

static int per_spi_byte(struct rtl9617c_fxs *fxs, u8 tx, bool is_write, u8 *rx)
{
	return per_spi_byte_delay(fxs, tx, is_write, rx, ZSI_SPI_DELAY_US);
}

#include "dxs-pef31001.h"
#include "si3219x.h"

static void vp_mpi_nops(struct rtl9617c_fxs *fxs, int count)
{
	int i;

	for (i = 0; i < count; i++)
		per_spi_byte(fxs, VP886_R_NOOP, true, NULL);
}

static int vp_mpi_read(struct rtl9617c_fxs *fxs, u8 ec, u8 cmd, u8 *buf, int len)
{
	int i, ret;

	if (cmd != VP886_R_EC_RD) {
		ret = per_spi_byte(fxs, VP886_R_EC_WR, true, NULL);
		if (ret)
			return ret;
		ret = per_spi_byte(fxs, ec, true, NULL);
		if (ret)
			return ret;
	}
	ret = per_spi_byte(fxs, cmd, true, NULL);
	if (ret)
		return ret;
	ret = per_spi_byte(fxs, VP886_R_NOOP, true, NULL);
	if (ret)
		return ret;
	for (i = 0; i < len; i++) {
		ret = per_spi_byte(fxs, 0x00, false, &buf[i]);
		if (ret)
			return ret;
	}
	return 0;
}

static int vp_mpi_write(struct rtl9617c_fxs *fxs, u8 ec, u8 cmd, const u8 *buf, int len)
{
	int i, ret;

	if (cmd != VP886_R_EC_WR) {
		ret = per_spi_byte(fxs, VP886_R_EC_WR, true, NULL);
		if (ret)
			return ret;
		ret = per_spi_byte(fxs, ec, true, NULL);
		if (ret)
			return ret;
	}
	ret = per_spi_byte(fxs, cmd, true, NULL);
	if (ret)
		return ret;
	for (i = 0; i < len; i++) {
		ret = per_spi_byte(fxs, buf[i], true, NULL);
		if (ret)
			return ret;
	}
	return 0;
}

static int vp_mpi_w1(struct rtl9617c_fxs *fxs, u8 ec, u8 cmd, u8 val)
{
	return vp_mpi_write(fxs, ec, cmd, &val, 1);
}

static int vp_mpi_cmd(struct rtl9617c_fxs *fxs, u8 ec, u8 cmd)
{
	return vp_mpi_write(fxs, ec, cmd, NULL, 0);
}

/* ---------------- Cortina SSP0 + DMA_SSP Hardware Control ---------------- */

static u32 fxs_glb_read(struct rtl9617c_fxs *fxs, u32 off)
{
	u32 val = 0;

	if (fxs->glb_regmap) {
		regmap_read(fxs->glb_regmap, off, &val);
		return val;
	}
	if (off == TAURUS_GLB_PSDS_INIT_OFF)
		return fxs->psds_init ? readl(fxs->psds_init) : TAURUS_PSDS_POWER;
	if (fxs->pinctrl && off >= 0x0f0 && off < 0x0f0 + TAURUS_PINCTRL_SIZE)
		return readl(fxs->pinctrl + (off - 0x0f0));
	return 0;
}

static void fxs_glb_update_bits(struct rtl9617c_fxs *fxs, u32 off, u32 mask, u32 val)
{
	if (!mask)
		return;
	if (fxs->glb_regmap) {
		regmap_update_bits(fxs->glb_regmap, off, mask, val);
		return;
	}
	if (fxs->pinctrl && off >= 0x0f0 && off < 0x0f0 + TAURUS_PINCTRL_SIZE) {
		u32 cur = readl(fxs->pinctrl + (off - 0x0f0));

		writel((cur & ~mask) | (val & mask), fxs->pinctrl + (off - 0x0f0));
	}
}

static inline bool fxs_psds_clock_ready(struct rtl9617c_fxs *fxs)
{
	if (!fxs->glb_regmap && !fxs->psds_init)
		return true;
	return !!(fxs_glb_read(fxs, TAURUS_GLB_PSDS_INIT_OFF) & TAURUS_PSDS_POWER);
}

static void ssp0_dma_start(struct rtl9617c_fxs *fxs)
{
	u32 v;
	int i;

	memset(fxs->tx_buf, 0, SSP_NUM_DESC * SSP_DESC_BYTES);
	memset(fxs->rx_buf, 0, SSP_NUM_DESC * SSP_DESC_BYTES);

	for (i = 0; i < SSP_NUM_DESC; i++) {
		fxs->tx_desc[i].buf_addr = (u32)(fxs->tx_buf_dma + i * SSP_DESC_BYTES);
		fxs->tx_desc[i].ctrl = BIT(24) | ((u32)SSP_DESC_BYTES << 8);
		fxs->rx_desc[i].buf_addr = (u32)(fxs->rx_buf_dma + i * SSP_DESC_BYTES);
		fxs->rx_desc[i].ctrl = ((u32)SSP_DESC_BYTES << 8);
	}
	wmb();

	/* Exact SSP-only DMA soft reset (DMA_GLB_SSP+0x04 BIT(3), never touches DMA_LSO) */
	writel(readl(fxs->dma_glb + 0x04) | BIT(3), fxs->dma_glb + 0x04);
	udelay(20);
	writel(readl(fxs->dma_glb + 0x04) & ~BIT(3), fxs->dma_glb + 0x04);
	udelay(20);

	/* Soft-reset SSP0 core before programming clock/slots */
	if (fxs->slic_type == FXS_SLIC_SI3219X) {
		writel(1, fxs->ssp0 + 0x64);
		udelay(1000);
		writel(0, fxs->ssp0 + 0x64);
	}
	v = readl(fxs->ssp0 + 0x04);
	writel(v | BIT(3), fxs->ssp0 + 0x04);
	udelay(50);
	writel(v & ~BIT(3), fxs->ssp0 + 0x04);
	udelay(50);

	writel(readl(fxs->dma_glb + 0x00) | BIT(0), fxs->dma_glb + 0x00);
	writel(readl(fxs->dma_glb + 0x04) | BIT(0), fxs->dma_glb + 0x04);
	writel(0, fxs->dma_ssp + 0x30);
	writel(0, fxs->dma_ssp + 0x38);
	writel(0, fxs->dma_ssp + 0x34);
	writel(0, fxs->dma_ssp + 0x3c);

	/*
	 * SSP0 clock & frame format (2.048000 MHz PCLK, 8.000 kHz FSC):
	 *   - Le964x ZSI / PEF31001 PCM:
	 *       CTRL0[15:14]=11 (0xc000), BAUDRATE=0x15555555 (49.152 MHz / 24),
	 *       CTRL1 BIT(27) enhancer enabled.
	 *   - Si3219x ISI (3-wire):
	 *       CTRL0[15:14]=10 (0x8000), BAUDRATE=0x2aaaaaaa (24.576 MHz / 12;
	 *       Cortina ISI hardware halves the 49.152 MHz clock), CTRL1 BIT(21)=0.
	 *   Slot valid masks:
	 *   - Le964x ZSI:   slots 2..5 & 18..21 (0x003c003c)
	 *   - PEF31001 PCM: slots 0..3 & 16..19 (0x000f000f), subslot 1
	 *   - Si3219x ISI:  slots 0..3 & 16..19 (0x000f000f), subslot 0
	 */
	v = (readl(fxs->ssp0 + 0x18) & ~0x0fff0fffU) | (4U << 16) | (0x7fU << 20) | 0x7fU;
	writel(v, fxs->ssp0 + 0x18);
	writel((fxs->slic_type == FXS_SLIC_SI3219X) ? 0x2aaaaaaaU : 0x15555555U,
	       fxs->ssp0 + 0x14);
	writel(0xfffffffcU, fxs->ssp0 + 0x58);

	v = readl(fxs->ssp0 + 0x0c);
	if (fxs->slic_type == FXS_SLIC_SI3219X) {
		v &= ~(BIT(29) | BIT(28) | BIT(27) | BIT(24) | BIT(21) | BIT(16));
		v |= BIT(26) | BIT(25) | BIT(17);
		if (si3219x_ctrl1_b27)
			v |= BIT(27);
	} else {
		v &= ~(BIT(29) | BIT(28) | BIT(24) | BIT(16));
		v |= BIT(27) | BIT(26) | BIT(25) | BIT(17);
	}
	writel(v, fxs->ssp0 + 0x0c);

	writel((1U << 28) | (31U << 16) | (7U << 12) | 7U, fxs->ssp0 + 0x10);

	/* 4 x 16-bit slots => 640B / 10ms, 128B aligned */
	v = (fxs->slic_type == FXS_SLIC_LE964X) ? 0x003c003cU : 0x000f000fU;
	writel(v, fxs->ssp0 + 0x28);
	writel(0, fxs->ssp0 + 0x2c);
	writel(0, fxs->ssp0 + 0x30);
	writel(0, fxs->ssp0 + 0x34);
	writel(v, fxs->ssp0 + 0x38);
	writel(0, fxs->ssp0 + 0x3c);
	writel(0, fxs->ssp0 + 0x40);
	writel(0, fxs->ssp0 + 0x44);

	writel(0x77777777U, fxs->ssp0 + 0x48);
	writel(0x77777777U, fxs->ssp0 + 0x4c);
	writel(0x77777777U, fxs->ssp0 + 0x50);
	writel(0x77777777U, fxs->ssp0 + 0x54);

	v = readl(fxs->ssp0 + 0x04);
	v &= ~(0x0e000000U | 0xc000U | BIT(3) | BIT(2));
	v |= (1U << 25) |
	     ((fxs->slic_type == FXS_SLIC_SI3219X) ? 0x8000U : 0xc000U) |
	     0x03U;
	writel(v, fxs->ssp0 + 0x04);

	writel(readl(fxs->dma_ssp + 0x00) | BIT(1), fxs->dma_ssp + 0x00);
	writel((readl(fxs->dma_ssp + 0x18) & ~BIT(0)) | BIT(1), fxs->dma_ssp + 0x18);
	udelay(10);

	writel((u32)((fxs->rx_desc_dma & ~0xfU) | SSP_LOG2_NUM_DESC), fxs->dma_ssp + 0x04);
	writel((u32)((fxs->tx_desc_dma & ~0xfU) | SSP_LOG2_NUM_DESC), fxs->dma_ssp + 0x1c);

	writel(readl(fxs->dma_ssp + 0x00) & ~(BIT(3) | BIT(1)), fxs->dma_ssp + 0x00);
	v = readl(fxs->dma_ssp + 0x18) & ~(BIT(3) | BIT(1));
	writel(v, fxs->dma_ssp + 0x18);
	writel(v | BIT(0), fxs->dma_ssp + 0x18);
	udelay(10);

	fxs->sw_rx_rp = 0;
	fxs->sw_tx_wp = SSP_TX_AHEAD;
	writel(fxs->sw_rx_rp, fxs->dma_ssp + 0x10);
	writel(fxs->sw_tx_wp, fxs->dma_ssp + 0x24);

	writel(readl(fxs->ssp0 + 0x08) | BIT(0), fxs->ssp0 + 0x08);
	fxs->dma_running = true;
}

static void ssp0_dma_stop(struct rtl9617c_fxs *fxs)
{
	u32 v;

	if (!fxs->dma_running)
		return;

	v = readl(fxs->ssp0 + 0x04);
	writel(v | BIT(3), fxs->ssp0 + 0x04);
	udelay(50);
	writel(v & ~BIT(3), fxs->ssp0 + 0x04);
	udelay(50);

	writel((readl(fxs->dma_ssp + 0x18) & ~BIT(0)) | BIT(1), fxs->dma_ssp + 0x18);
	writel(readl(fxs->dma_ssp + 0x00) | BIT(1), fxs->dma_ssp + 0x00);
	writel(0, fxs->dma_ssp + 0x24);
	writel(0, fxs->dma_ssp + 0x10);
	fxs->dma_running = false;
	msleep(5);
}

/* ---------------- Le9641 / Le9643 Profile & Line Control ---------------- */

static const char *vp886_identify_pcn(u8 pcn)
{
	switch (pcn) {
	case 0x49: return "Le9641";
	case 0x4b: return "Le9661";
	case 0x4d: return "Le9643/Le9651";
	case 0x4f: return "Le9671";
	case 0x73: return "ZL88601";
	case 0x75: return "Le9642";
	case 0x77: return "Le9662/ZL88602";
	case 0x7b: return "ZL88701";
	case 0x7d: return "Le9652";
	case 0x7f: return "Le9672/ZL88702";
	default:   return NULL;
	}
}

static int fxs_probe_slic(struct rtl9617c_fxs *fxs, u8 *out_rcn, u8 *out_pcn, u8 *out_ec)
{
	u8 rcn_pcn[2] = { 0, 0 };
	u8 ec_rb = 0;
	const char *name;

	vp_mpi_nops(fxs, 16);
	if (vp_mpi_read(fxs, 0x01, VP886_R_RCNPCN_RD, rcn_pcn, 2))
		return -ENODEV;

	vp_mpi_w1(fxs, 0x01, VP886_R_EC_WR, 0x03);
	vp_mpi_read(fxs, 0x01, VP886_R_EC_RD, &ec_rb, 1);

	if (out_rcn)
		*out_rcn = rcn_pcn[0];
	if (out_pcn)
		*out_pcn = rcn_pcn[1];
	if (out_ec)
		*out_ec = ec_rb;

	name = vp886_identify_pcn(rcn_pcn[1]);
	if (!name || ec_rb == 0x00 || ec_rb == 0xff)
		return -ENODEV;

	fxs->rcn = rcn_pcn[0];
	fxs->pcn = rcn_pcn[1];
	fxs->num_ch = (ec_rb & 0x02) ? 2 : 1;
	fxs->chip_name = name;
	return 0;
}

static void fxs_apply_opcond_locked(struct rtl9617c_fxs *fxs)
{
	u8 val = VP886_OPCOND_NORMAL;

	if (fxs->slic_type == FXS_SLIC_PEF31001)
		return;
	if (fxs->slic_type == FXS_SLIC_SI3219X) {
		si3219x_apply_opcond_locked(fxs, 0);
		return;
	}

	if (fxs->loopback)
		val |= VP886_OPCOND_LOOPBACK;
	if (!fxs->highpass)
		val |= VP886_OPCOND_HPF_DIS;

	vp_mpi_w1(fxs, 0x01, VP886_R_OPCOND_WR, val);
}

static void fxs_apply_ac_profile_locked(struct rtl9617c_fxs *fxs, enum fxs_ac_profile prof)
{
	/* Exact stock PT1500-H10 AC_FXS_RF14_600R_DEF (600-ohm resistive — optimal for 56k modems) */
	static const u8 disn_600r[1]   = { 0xf5 };
	static const u8 zfir_600r[10]  = { 0xaa, 0x7b, 0xab, 0x2c, 0xa3, 0x25, 0xa5, 0x24, 0xb2, 0x3d };
	static const u8 ziir_600r[5]   = { 0x2a, 0xaa, 0xa6, 0x9f, 0x01 };
	static const u8 rflt_600r[14]  = { 0x1d, 0x01, 0xa3, 0xa0, 0x2e, 0xb2, 0xb2,
					   0xba, 0xac, 0xa2, 0xa6, 0xcb, 0x3b, 0x45 };
	static const u8 xflt_600r[12]  = { 0x2a, 0x20, 0x3c, 0xbc, 0x4e, 0xa6,
					   0x2b, 0xa5, 0x2b, 0x3e, 0xba, 0x8f };
	static const u8 bfir_600r[14]  = { 0x2a, 0x42, 0xa1, 0xcb, 0x1b, 0xa3, 0xa8,
					   0xfb, 0x87, 0xaa, 0xfb, 0x9f, 0xa9, 0xf0 };

	/* Exact stock PT1500-H10 AC_FXS_RF14_CN (China 200+680||100nF PSTN voice) */
	static const u8 disn_cn[1]     = { 0xe9 };
	static const u8 zfir_cn[10]    = { 0x5c, 0xb1, 0xaa, 0x23, 0x43, 0xeb, 0x32, 0xaa, 0x23, 0xb3 };
	static const u8 ziir_cn[5]     = { 0x98, 0x94, 0x97, 0x9f, 0x01 };
	static const u8 rflt_cn[14]    = { 0x2d, 0x01, 0x22, 0x30, 0x6a, 0x59, 0x2a,
					   0xcb, 0xb4, 0xb2, 0xbf, 0x3b, 0xa3, 0x25 };
	static const u8 xflt_cn[12]    = { 0x43, 0xc0, 0x3a, 0x45, 0x2b, 0xbd,
					   0x4c, 0x2e, 0x4c, 0x25, 0x42, 0xad };
	static const u8 bfir_cn[14]    = { 0xa4, 0x5a, 0x32, 0xb5, 0x12, 0xa1, 0xa2,
					   0x3a, 0xa4, 0xb5, 0x64, 0x97, 0xaa, 0xf0 };

	/* Shared nominal 0 dB gain & B-IIR coefficients */
	static const u8 gr[2]          = { 0xa8, 0x71 };
	static const u8 gx[2]          = { 0xa9, 0xf0 };
	static const u8 vpgain[1]      = { 0x00 };
	static const u8 biir[2]        = { 0x2e, 0x01 };

	fxs->ac_profile = prof;
	if (fxs->slic_type == FXS_SLIC_PEF31001)
		return;
	if (fxs->slic_type == FXS_SLIC_SI3219X) {
		si3219x_apply_ac_profile_locked(fxs, 0, prof);
		return;
	}

	if (prof == FXS_AC_CN) {
		vp_mpi_write(fxs, 0x01, VP886_R_DISN_WR,   disn_cn,  sizeof(disn_cn));
		vp_mpi_write(fxs, 0x01, VP886_R_ZFIR_WR,   zfir_cn,  sizeof(zfir_cn));
		vp_mpi_write(fxs, 0x01, VP886_R_ZIIR_WR,   ziir_cn,  sizeof(ziir_cn));
		vp_mpi_write(fxs, 0x01, VP886_R_RFILT_WR,  rflt_cn,  sizeof(rflt_cn));
		vp_mpi_write(fxs, 0x01, VP886_R_XFILT_WR,  xflt_cn,  sizeof(xflt_cn));
		vp_mpi_write(fxs, 0x01, VP886_R_BFIR_WR,   bfir_cn,  sizeof(bfir_cn));
	} else {
		vp_mpi_write(fxs, 0x01, VP886_R_DISN_WR,   disn_600r, sizeof(disn_600r));
		vp_mpi_write(fxs, 0x01, VP886_R_ZFIR_WR,   zfir_600r, sizeof(zfir_600r));
		vp_mpi_write(fxs, 0x01, VP886_R_ZIIR_WR,   ziir_600r, sizeof(ziir_600r));
		vp_mpi_write(fxs, 0x01, VP886_R_RFILT_WR,  rflt_600r, sizeof(rflt_600r));
		vp_mpi_write(fxs, 0x01, VP886_R_XFILT_WR,  xflt_600r, sizeof(xflt_600r));
		vp_mpi_write(fxs, 0x01, VP886_R_BFIR_WR,   bfir_600r, sizeof(bfir_600r));
	}

	vp_mpi_write(fxs, 0x01, VP886_R_GR_WR,     gr,     sizeof(gr));
	vp_mpi_write(fxs, 0x01, VP886_R_GX_WR,     gx,     sizeof(gx));
	vp_mpi_write(fxs, 0x01, VP886_R_VPGAIN_WR, vpgain, sizeof(vpgain));
	vp_mpi_write(fxs, 0x01, VP886_R_BIIR_WR,   biir,   sizeof(biir));

	if (fxs->loopback || prof == FXS_AC_RAW)
		vp_mpi_w1(fxs, 0x01, VP886_R_OPFUNC_WR, VP886_OPFUNC_LINEAR);
	else
		vp_mpi_w1(fxs, 0x01, VP886_R_OPFUNC_WR,
			  VP886_OPFUNC_LINEAR | VP886_OPFUNC_ALL_FILT);
}

static void fxs_update_led_locked(struct rtl9617c_fxs *fxs)
{
	if (!fxs->led_trig)
		return;

	if (fxs->ring_mode != FXS_RING_OFF) {
		led_trigger_blink(fxs->led_trig, 150, 150);
	} else if (fxs->hook_off ||
		   fxs->line_state == FXS_ST_ACTIVE ||
		   fxs->line_state == FXS_ST_POLREV) {
		led_trigger_event(fxs->led_trig, LED_FULL);
	} else {
		led_trigger_event(fxs->led_trig, LED_OFF);
	}
}

static void fxs_apply_hw_state_locked(struct rtl9617c_fxs *fxs, enum fxs_line_state st)
{
	enum fxs_line_state prev = fxs->line_state;
	u8 reg;

	if (fxs->slic_type == FXS_SLIC_SI3219X) {
		switch (st) {
		case FXS_ST_DISCONNECT:
			reg = SI3219X_LF_OPEN;
			break;
		case FXS_ST_STANDBY:
			reg = SI3219X_LF_FWD_OHT;
			break;
		case FXS_ST_ACTIVE:
			reg = SI3219X_LF_FWD_ACTIVE;
			break;
		case FXS_ST_POLREV:
			reg = SI3219X_LF_REV_ACTIVE;
			break;
		case FXS_ST_RING:
			reg = SI3219X_LF_RINGING;
			break;
		default:
			reg = SI3219X_LF_FWD_OHT;
			st = FXS_ST_STANDBY;
			break;
		}
		si3219x_set_linefeed_locked(fxs, 0, reg);
		fxs->line_state = st;
		fxs_update_led_locked(fxs);
		return;
	}

	if (fxs->slic_type == FXS_SLIC_PEF31001) {
		switch (st) {
		case FXS_ST_DISCONNECT:
			reg = DXS_OPMODE_DISCONNECT;
			break;
		case FXS_ST_STANDBY:
			reg = DXS_OPMODE_STANDBY;
			break;
		case FXS_ST_ACTIVE:
			reg = DXS_OPMODE_ACTIVE;
			break;
		case FXS_ST_POLREV:
			reg = DXS_OPMODE_POLREV;
			break;
		case FXS_ST_RING:
			reg = DXS_OPMODE_RING;
			break;
		default:
			reg = DXS_OPMODE_STANDBY;
			st = FXS_ST_STANDBY;
			break;
		}
		dxs_set_opmode_locked(fxs, 0, reg, 0);
		fxs->line_state = st;
		fxs_update_led_locked(fxs);
		return;
	}

	switch (st) {
	case FXS_ST_DISCONNECT:
		reg = VP886_STATE_DISCONNECT;
		break;
	case FXS_ST_STANDBY:
		reg = VP886_STATE_STANDBY;
		break;
	case FXS_ST_ACTIVE:
		reg = VP886_STATE_ACTIVE | VP886_STATE_CODEC;
		break;
	case FXS_ST_POLREV:
		reg = VP886_STATE_ACTIVE | VP886_STATE_POLREV | VP886_STATE_CODEC;
		break;
	case FXS_ST_RING:
		reg = VP886_STATE_RINGING;
		break;
	default:
		reg = VP886_STATE_STANDBY;
		st = FXS_ST_STANDBY;
		break;
	}

	vp_mpi_w1(fxs, 0x01, VP886_R_STATE_WR, reg);
	if (prev == FXS_ST_RING && st != FXS_ST_RING) {
		msleep(45);
		vp_mpi_w1(fxs, 0x01, VP886_R_STATE_WR, reg);
	}
	fxs->line_state = st;
	fxs_update_led_locked(fxs);
}

static void fxs_apply_loopback_locked(struct rtl9617c_fxs *fxs, bool enable)
{
	static const u8 icr4_ts[4]  = { 0x02, 0x00, 0x00, 0x00 };
	static const u8 icr4_off[4] = { 0x00, 0x00, 0x00, 0x00 };

	fxs->loopback = enable;
	if (fxs->slic_type == FXS_SLIC_SI3219X) {
		if (enable && fxs->line_state != FXS_ST_ACTIVE &&
		    fxs->line_state != FXS_ST_POLREV) {
			fxs_apply_hw_state_locked(fxs, FXS_ST_ACTIVE);
			msleep(20);
		}
		si3219x_apply_opcond_locked(fxs, 0);
		return;
	}
	if (fxs->slic_type == FXS_SLIC_PEF31001) {
		if (enable && fxs->line_state != FXS_ST_ACTIVE &&
		    fxs->line_state != FXS_ST_POLREV) {
			fxs_apply_hw_state_locked(fxs, FXS_ST_ACTIVE);
			msleep(20);
		}
		dxs_set_test_loop_locked(fxs, 0, enable);
		return;
	}

	if (enable) {
		vp_mpi_w1(fxs, 0x01, VP886_R_OPFUNC_WR, VP886_OPFUNC_LINEAR);
		vp_mpi_write(fxs, 0x01, VP886_R_ICR4_WR, icr4_ts, 4);
		fxs_apply_opcond_locked(fxs);
		if (fxs->line_state != FXS_ST_ACTIVE && fxs->line_state != FXS_ST_POLREV)
			fxs_apply_hw_state_locked(fxs, FXS_ST_ACTIVE);
	} else {
		fxs_apply_opcond_locked(fxs);
		vp_mpi_write(fxs, 0x01, VP886_R_ICR4_WR, icr4_off, 4);
		fxs_apply_ac_profile_locked(fxs, fxs->ac_profile);
	}
}

static void fxs_init_slic_locked(struct rtl9617c_fxs *fxs)
{
	static const u8 devmode[2]  = { 0x14, 0x04 };
	static const u8 swtiming[6] = { 0x95, 0x00, 0x94, 0x30, 0x94, 0x30 };
	static const u8 swparam[3]  = { 0x53, 0x92, 0x00 };
	static const u8 sscfg[2]    = { 0x7e, 0x19 };
	static const u8 dcfeed[2]   = { 0x92, 0x27 };       /* ~48V Voc, ~25mA ILA */
	static const u8 loopsup[5]  = { 0x1c, 0x84, 0x58, 0x80, 0x02 };
	static const u8 ringgen[11] = { 0x08, 0x00, 0x00, 0x00, 0x44, 0x3a, 0x9d,
					0x00, 0x00, 0x00, 0x00 };
	u8 sig_ul[4];

	vp_mpi_cmd(fxs, 0x01, VP886_R_HWRESET);
	msleep(10);
	vp_mpi_nops(fxs, 16);

	vp_mpi_w1(fxs, 0x01, VP886_R_DEVCFG_WR, 0x02);
	vp_mpi_w1(fxs, 0x01, VP886_R_CLKSLOTS_WR, 0x06);
	vp_mpi_write(fxs, 0x01, VP886_R_DEVMODE_WR, devmode, sizeof(devmode));

	/* Verified ZSI CH0 16-bit linear timeslots matching SSP0 sub-slot 0 */
	vp_mpi_w1(fxs, 0x01, VP886_R_TXSLOT_WR, 0x01);
	vp_mpi_w1(fxs, 0x01, VP886_R_RXSLOT_WR, 0x02);

	vp_mpi_write(fxs, 0x01, VP886_R_SWTIMING_WR, swtiming, sizeof(swtiming));
	vp_mpi_write(fxs, 0x01, VP886_R_SWPARAM_WR,  swparam,  sizeof(swparam));
	vp_mpi_write(fxs, 0x01, VP886_R_SSCFG_WR,    sscfg,    sizeof(sscfg));
	vp_mpi_write(fxs, 0x01, VP886_R_DCFEED_WR,   dcfeed,   sizeof(dcfeed));
	vp_mpi_write(fxs, 0x01, VP886_R_LOOPSUP_WR,  loopsup,  sizeof(loopsup));
	vp_mpi_write(fxs, 0x01, VP886_R_RINGGEN_WR,  ringgen,  sizeof(ringgen));

	fxs_apply_ac_profile_locked(fxs, fxs->ac_profile);
	fxs_apply_opcond_locked(fxs);

	vp_mpi_w1(fxs, 0x01, VP886_R_SWCTRL_WR, 0x65);
	msleep(20);
	vp_mpi_read(fxs, 0x01, VP886_R_SIGREG_RD, sig_ul, 4);

	fxs->ring_mode = FXS_RING_OFF;
	fxs_apply_hw_state_locked(fxs, FXS_ST_STANDBY);
	msleep(50);

	vp_mpi_read(fxs, 0x01, VP886_R_STATE_RD, &fxs->last_hw_state, 1);
	vp_mpi_read(fxs, 0x01, VP886_R_SWCTRL_RD, &fxs->last_swctrl, 1);
	vp_mpi_read(fxs, 0x01, VP886_R_SIGREG_NO_UL_RD, fxs->last_sig, 4);
	fxs->hook_off = !!(fxs->last_sig[0] & VP886_SIG0_HOOK);
}

static void fxs_powerdown_slic_locked(struct rtl9617c_fxs *fxs)
{
	if (fxs->slic_type == FXS_SLIC_SI3219X) {
		u8 reg = 0;

		fxs->loopback = false;
		si3219x_apply_opcond_locked(fxs, 0);
		if (si3219x_read_reg(fxs, 0, SI3219X_REG_PCMMODE, &reg) == 0)
			si3219x_write_reg(fxs, 0, SI3219X_REG_PCMMODE, reg & ~BIT(4));
		si3219x_powerdown_converter_locked(fxs, 0);
		if (fxs->reset_gpio) {
			gpiod_set_value_cansleep(fxs->reset_gpio, 1);
			msleep(5);
		}
		return;
	}

	if (fxs->slic_type == FXS_SLIC_PEF31001) {
		dxs_set_test_loop_locked(fxs, 0, false);
		dxs_set_opmode_locked(fxs, 0, DXS_OPMODE_DISCONNECT, 0);
		dxs_pcm_ch_enable_locked(fxs, 0, false, 2, 1);
		msleep(10);
		if (fxs->reset_gpio)
			gpiod_set_value_cansleep(fxs->reset_gpio, 1);
		return;
	}

	vp_mpi_w1(fxs, 0x01, VP886_R_OPCOND_WR, 0xc0);
	vp_mpi_w1(fxs, 0x01, VP886_R_STATE_WR, VP886_STATE_DISCONNECT);
	msleep(10);
	vp_mpi_w1(fxs, 0x01, VP886_R_SWCTRL_WR, 0x00);
	msleep(10);
	vp_mpi_cmd(fxs, 0x01, VP886_R_HWRESET);
	msleep(5);
}

/* ---------------- Real-Time 8 kHz S16_LE PCM Ring + ALSA Engine ---------------- */

static inline s16 fxs_next_tone_sample(struct rtl9617c_fxs *fxs)
{
	u32 step1 = 0, step2 = 0, cnt;
	bool gate = false;

	switch (fxs->tone_mode) {
	case FXS_TONE_DIAL:
		/* 450 Hz continuous (China PSTN): 450/8000 * 2^32 */
		step1 = 241591910U;
		gate = true;
		break;
	case FXS_TONE_US_DIAL:
		/* 350 Hz + 440 Hz dual-tone (North America / Dreamcast / USR) */
		step1 = 187904819U;
		step2 = 236223201U;
		gate = true;
		break;
	case FXS_TONE_JP_DIAL:
		/* 400 Hz continuous (Japan NTT) */
		step1 = 214748365U;
		gate = true;
		break;
	case FXS_TONE_BUSY:
		step1 = 241591910U;
		cnt = fxs->tone_sample_cnt % 5600U;
		gate = (cnt < 2800U);
		fxs->tone_sample_cnt = cnt + 1;
		break;
	case FXS_TONE_RINGBACK:
		step1 = 241591910U;
		cnt = fxs->tone_sample_cnt % 40000U;
		gate = (cnt < 8000U);
		fxs->tone_sample_cnt = cnt + 1;
		break;
	case FXS_TONE_CED:
		/* 2100 Hz ITU-T V.25 modem answer tone: 2100/8000 * 2^32 */
		step1 = 1127428915U;
		gate = true;
		break;
	case FXS_TONE_1KHZ:
		step1 = 536870912U;
		gate = true;
		break;
	default:
		return 0;
	}

	fxs->tone_phase1 += step1;
	if (step2)
		fxs->tone_phase2 += step2;
	if (!gate)
		return 0;

	if (step2)
		return (s16)((sine64_lut[fxs->tone_phase1 >> 26] +
			      sine64_lut[fxs->tone_phase2 >> 26]) >> 1);
	return sine64_lut[fxs->tone_phase1 >> 26];
}

static enum hrtimer_restart fxs_pcm_timer_cb(struct hrtimer *timer)
{
	struct rtl9617c_fxs *fxs = container_of(timer, struct rtl9617c_fxs, pcm_timer);
	unsigned long flags;
	u32 hw_rx_wp, hw_tx_rp, queued;
	bool rx_woke = false, tx_woke = false;
	s16 rx_blk[SSP_FRAME_SAMPLES];
	s16 tx_blk[SSP_FRAME_SAMPLES];
	int budget = 8;

	if (unlikely(READ_ONCE(fxs->stopping) || !READ_ONCE(fxs->dma_running)))
		return HRTIMER_NORESTART;

	/* 1. Drain completed RX descriptors into rx_fifo and ALSA capture */
	hw_rx_wp = readl(fxs->dma_ssp + 0x0c) & 0x1fff;
	if (hw_rx_wp < SSP_NUM_DESC) {
		rmb();
		while (fxs->sw_rx_rp != hw_rx_wp && budget-- > 0) {
			u32 idx = fxs->sw_rx_rp;
			const u16 *src = fxs->rx_buf + idx * (SSP_DESC_BYTES / 2);
			u16 peak = 0;
			int k;

			for (k = 0; k < SSP_FRAME_SAMPLES; k++) {
				s16 smp = (s16)src[k * SSP_SUBSLOTS + fxs->pcm_subslot];
				u16 mag = (smp < 0) ? (u16)(-smp) : (u16)smp;

				rx_blk[k] = smp;
				if (mag > peak)
					peak = mag;
			}

			spin_lock_irqsave(&fxs->pcm_lock, flags);
			for (k = 0; k < SSP_FRAME_SAMPLES; k++) {
				if (fifo_space(&fxs->rx_fifo) > 0) {
					fxs->rx_fifo.buf[fxs->rx_fifo.head] = rx_blk[k];
					fxs->rx_fifo.head = (fxs->rx_fifo.head + 1) & PCM_FIFO_MASK;
				} else if (atomic_read(&fxs->open_count) > 0) {
					fxs->rx_overruns++;
				}
			}
			fxs->rx_peak = peak;
			fxs->rx_frames++;
			spin_unlock_irqrestore(&fxs->pcm_lock, flags);

#if IS_ENABLED(CONFIG_SND_PCM)
			{
				struct snd_pcm_substream *rx_elapsed_sub = NULL;
				unsigned long aflags;

				spin_lock_irqsave(&fxs->alsa_lock, aflags);
				if (fxs->alsa_rx_sub && READ_ONCE(fxs->alsa_rx_running)) {
					struct snd_pcm_runtime *rt = fxs->alsa_rx_sub->runtime;

					if (rt && rt->dma_area && rt->buffer_size && rt->period_size) {
						u32 pos = fxs->alsa_rx_pos;
						u32 bsz = (u32)rt->buffer_size;
						u32 first = min_t(u32, SSP_FRAME_SAMPLES, bsz - pos);
						s16 *dst = (s16 *)rt->dma_area;

						memcpy(dst + pos, rx_blk, first * sizeof(s16));
						if (first < SSP_FRAME_SAMPLES)
							memcpy(dst, rx_blk + first,
							       (SSP_FRAME_SAMPLES - first) * sizeof(s16));
						pos += SSP_FRAME_SAMPLES;
						if (pos >= bsz)
							pos -= bsz;
						WRITE_ONCE(fxs->alsa_rx_pos, pos);
						fxs->alsa_rx_period_acc += SSP_FRAME_SAMPLES;
						if (fxs->alsa_rx_period_acc >= rt->period_size) {
							fxs->alsa_rx_period_acc %= rt->period_size;
							rx_elapsed_sub = fxs->alsa_rx_sub;
						}
					}
				}
				spin_unlock_irqrestore(&fxs->alsa_lock, aflags);

				if (rx_elapsed_sub)
					snd_pcm_period_elapsed(rx_elapsed_sub);
			}
#endif

			fxs->rx_desc[idx].ctrl = ((u32)SSP_DESC_BYTES << 8);
			fxs->sw_rx_rp = (idx + 1) % SSP_NUM_DESC;
			rx_woke = true;
		}
		if (rx_woke) {
			wmb();
			writel(fxs->sw_rx_rp, fxs->dma_ssp + 0x10);
		}
	}

	/* 2. Refill TX ring to stay SSP_TX_AHEAD ahead of hw_tx_rp */
	hw_tx_rp = readl(fxs->dma_ssp + 0x28) & 0x1fff;
	if (hw_tx_rp < SSP_NUM_DESC) {
		queued = (fxs->sw_tx_wp + SSP_NUM_DESC - hw_tx_rp) % SSP_NUM_DESC;
		if (queued > SSP_NUM_DESC / 2) {
			fxs->sw_tx_wp = hw_tx_rp;
			queued = 0;
			fxs->tx_underruns++;
		}
		while (queued < SSP_TX_AHEAD) {
			u32 idx = fxs->sw_tx_wp;
			u16 *dst = fxs->tx_buf + idx * (SSP_DESC_BYTES / 2);
			u16 peak = 0;
			bool got_alsa = false;
			int k;

#if IS_ENABLED(CONFIG_SND_PCM)
			{
				struct snd_pcm_substream *tx_elapsed_sub = NULL;
				unsigned long aflags;

				spin_lock_irqsave(&fxs->alsa_lock, aflags);
				if (fxs->alsa_tx_sub && READ_ONCE(fxs->alsa_tx_running)) {
					struct snd_pcm_runtime *rt = fxs->alsa_tx_sub->runtime;

					if (rt && rt->dma_area && rt->buffer_size && rt->period_size) {
						u32 pos = fxs->alsa_tx_pos;
						u32 bsz = (u32)rt->buffer_size;
						u32 first = min_t(u32, SSP_FRAME_SAMPLES, bsz - pos);
						const s16 *src = (const s16 *)rt->dma_area;

						memcpy(tx_blk, src + pos, first * sizeof(s16));
						if (first < SSP_FRAME_SAMPLES)
							memcpy(tx_blk + first, src,
							       (SSP_FRAME_SAMPLES - first) * sizeof(s16));
						pos += SSP_FRAME_SAMPLES;
						if (pos >= bsz)
							pos -= bsz;
						WRITE_ONCE(fxs->alsa_tx_pos, pos);
						fxs->alsa_tx_period_acc += SSP_FRAME_SAMPLES;
						if (fxs->alsa_tx_period_acc >= rt->period_size) {
							fxs->alsa_tx_period_acc %= rt->period_size;
							tx_elapsed_sub = fxs->alsa_tx_sub;
						}
						got_alsa = true;
					}
				}
				spin_unlock_irqrestore(&fxs->alsa_lock, aflags);

				if (tx_elapsed_sub)
					snd_pcm_period_elapsed(tx_elapsed_sub);
			}
#endif

			spin_lock_irqsave(&fxs->pcm_lock, flags);
			for (k = 0; k < SSP_FRAME_SAMPLES; k++) {
				s16 smp;
				u16 mag;

				if (fxs->cid.playing) {
					smp = fxs_cid_sample(&fxs->cid, sine64_lut);
				} else if (got_alsa) {
					smp = tx_blk[k];
				} else if (fifo_count(&fxs->tx_fifo) > 0) {
					smp = fxs->tx_fifo.buf[fxs->tx_fifo.tail];
					fxs->tx_fifo.tail = (fxs->tx_fifo.tail + 1) & PCM_FIFO_MASK;
					tx_woke = true;
				} else if (fxs->tone_mode != FXS_TONE_OFF) {
					smp = fxs_next_tone_sample(fxs);
				} else {
					smp = 0;
				}

				mag = (smp < 0) ? (u16)(-smp) : (u16)smp;
				if (mag > peak)
					peak = mag;

				dst[k * SSP_SUBSLOTS + 0] = 0;
				dst[k * SSP_SUBSLOTS + 1] = 0;
				dst[k * SSP_SUBSLOTS + 2] = 0;
				dst[k * SSP_SUBSLOTS + 3] = 0;
				dst[k * SSP_SUBSLOTS + fxs->pcm_subslot] = (u16)smp;
			}
			fxs->tx_peak = peak;
			fxs->tx_frames++;
			spin_unlock_irqrestore(&fxs->pcm_lock, flags);

			fxs->tx_desc[idx].ctrl = BIT(24) | ((u32)SSP_DESC_BYTES << 8);
			fxs->sw_tx_wp = (idx + 1) % SSP_NUM_DESC;
			queued++;
		}
		wmb();
		writel(fxs->sw_tx_wp, fxs->dma_ssp + 0x24);
	}

	if (rx_woke)
		wake_up_interruptible(&fxs->rx_wq);
	if (tx_woke)
		wake_up_interruptible(&fxs->tx_wq);

	hrtimer_forward_now(timer, ktime_set(0, PCM_TIMER_NS));
	return HRTIMER_RESTART;
}

/* ---------------- Optional ALSA PCM Driver (hw:0,0: 8 kHz S16_LE Mono) ---------------- */

#if IS_ENABLED(CONFIG_SND_PCM)
static const struct snd_pcm_hardware fxs_alsa_hw = {
	.info             = SNDRV_PCM_INFO_MMAP | SNDRV_PCM_INFO_INTERLEAVED |
			    SNDRV_PCM_INFO_BLOCK_TRANSFER | SNDRV_PCM_INFO_MMAP_VALID,
	.formats          = SNDRV_PCM_FMTBIT_S16_LE,
	.rates            = SNDRV_PCM_RATE_8000,
	.rate_min         = 8000,
	.rate_max         = 8000,
	.channels_min     = 1,
	.channels_max     = 1,
	.buffer_bytes_max = 32768,
	.period_bytes_min = 160,	/* 10ms = 80 samples */
	.period_bytes_max = 8192,
	.periods_min      = 2,
	.periods_max      = 64,
};

static int fxs_alsa_open(struct snd_pcm_substream *substream)
{
	struct rtl9617c_fxs *fxs = snd_pcm_substream_chip(substream);
	unsigned long flags;

	substream->runtime->hw = fxs_alsa_hw;
	snd_pcm_hw_constraint_step(substream->runtime, 0,
				   SNDRV_PCM_HW_PARAM_PERIOD_SIZE, SSP_FRAME_SAMPLES);
	snd_pcm_hw_constraint_step(substream->runtime, 0,
				   SNDRV_PCM_HW_PARAM_BUFFER_SIZE, SSP_FRAME_SAMPLES);

	spin_lock_irqsave(&fxs->alsa_lock, flags);
	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK) {
		fxs->alsa_tx_sub = substream;
		WRITE_ONCE(fxs->alsa_tx_running, 0);
		WRITE_ONCE(fxs->alsa_tx_pos, 0);
		fxs->alsa_tx_period_acc = 0;
	} else {
		fxs->alsa_rx_sub = substream;
		WRITE_ONCE(fxs->alsa_rx_running, 0);
		WRITE_ONCE(fxs->alsa_rx_pos, 0);
		fxs->alsa_rx_period_acc = 0;
	}
	spin_unlock_irqrestore(&fxs->alsa_lock, flags);
	return 0;
}

static void fxs_pcm_timer_sync(struct rtl9617c_fxs *fxs)
{
	mutex_lock(&fxs->timer_lock);
	hrtimer_cancel(&fxs->pcm_timer);
	if (!READ_ONCE(fxs->stopping) && READ_ONCE(fxs->dma_running) &&
	    READ_ONCE(fxs->ready) && !READ_ONCE(fxs->pclk_lost))
		hrtimer_start(&fxs->pcm_timer, ktime_set(0, PCM_TIMER_NS),
			      HRTIMER_MODE_REL);
	mutex_unlock(&fxs->timer_lock);
}

static int fxs_alsa_close(struct snd_pcm_substream *substream)
{
	struct rtl9617c_fxs *fxs = snd_pcm_substream_chip(substream);
	unsigned long flags;

	spin_lock_irqsave(&fxs->alsa_lock, flags);
	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK) {
		WRITE_ONCE(fxs->alsa_tx_running, 0);
		fxs->alsa_tx_sub = NULL;
	} else {
		WRITE_ONCE(fxs->alsa_rx_running, 0);
		fxs->alsa_rx_sub = NULL;
	}
	spin_unlock_irqrestore(&fxs->alsa_lock, flags);

	fxs_pcm_timer_sync(fxs);
	return 0;
}

static int fxs_alsa_prepare(struct snd_pcm_substream *substream)
{
	struct rtl9617c_fxs *fxs = snd_pcm_substream_chip(substream);
	unsigned long flags;

	spin_lock_irqsave(&fxs->alsa_lock, flags);
	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK) {
		WRITE_ONCE(fxs->alsa_tx_pos, 0);
		fxs->alsa_tx_period_acc = 0;
	} else {
		WRITE_ONCE(fxs->alsa_rx_pos, 0);
		fxs->alsa_rx_period_acc = 0;
	}
	spin_unlock_irqrestore(&fxs->alsa_lock, flags);
	return 0;
}

static int fxs_alsa_trigger(struct snd_pcm_substream *substream, int cmd)
{
	struct rtl9617c_fxs *fxs = snd_pcm_substream_chip(substream);
	unsigned long flags;
	int ret = 0;

	spin_lock_irqsave(&fxs->alsa_lock, flags);
	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
		if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK)
			WRITE_ONCE(fxs->alsa_tx_running, 1);
		else
			WRITE_ONCE(fxs->alsa_rx_running, 1);
		break;
	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
		if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK)
			WRITE_ONCE(fxs->alsa_tx_running, 0);
		else
			WRITE_ONCE(fxs->alsa_rx_running, 0);
		break;
	default:
		ret = -EINVAL;
		break;
	}
	spin_unlock_irqrestore(&fxs->alsa_lock, flags);
	return ret;
}

static int fxs_alsa_sync_stop(struct snd_pcm_substream *substream)
{
	struct rtl9617c_fxs *fxs = snd_pcm_substream_chip(substream);

	fxs_pcm_timer_sync(fxs);
	return 0;
}

static snd_pcm_uframes_t fxs_alsa_pointer(struct snd_pcm_substream *substream)
{
	struct rtl9617c_fxs *fxs = snd_pcm_substream_chip(substream);

	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK)
		return READ_ONCE(fxs->alsa_tx_pos);
	return READ_ONCE(fxs->alsa_rx_pos);
}

static const struct snd_pcm_ops fxs_alsa_ops = {
	.open      = fxs_alsa_open,
	.close     = fxs_alsa_close,
	.prepare   = fxs_alsa_prepare,
	.trigger   = fxs_alsa_trigger,
	.sync_stop = fxs_alsa_sync_stop,
	.pointer   = fxs_alsa_pointer,
};

static int fxs_alsa_register(struct rtl9617c_fxs *fxs)
{
	int ret;

	ret = snd_card_new(fxs->dev, -1, "rtl9617cfxs", THIS_MODULE, 0, &fxs->card);
	if (ret)
		return ret;

	strscpy(fxs->card->driver, DRV_NAME, sizeof(fxs->card->driver));
	strscpy(fxs->card->shortname, "RTL9617C FXS", sizeof(fxs->card->shortname));
	snprintf(fxs->card->longname, sizeof(fxs->card->longname),
		 "Realtek RTL9617C %s FXS (%s, 8kHz S16_LE)",
		 (fxs->slic_type == FXS_SLIC_PEF31001) ? "PCM" :
		 (fxs->slic_type == FXS_SLIC_SI3219X)  ? "ISI" : "ZSI",
		 fxs->chip_name);

	ret = snd_pcm_new(fxs->card, "FXS PCM", 0, 1, 1, &fxs->pcm);
	if (ret)
		goto err_card;

	fxs->pcm->private_data = fxs;
	strscpy(fxs->pcm->name, "FXS 8kHz PCM", sizeof(fxs->pcm->name));
	snd_pcm_set_ops(fxs->pcm, SNDRV_PCM_STREAM_PLAYBACK, &fxs_alsa_ops);
	snd_pcm_set_ops(fxs->pcm, SNDRV_PCM_STREAM_CAPTURE, &fxs_alsa_ops);
	snd_pcm_set_managed_buffer_all(fxs->pcm, SNDRV_DMA_TYPE_CONTINUOUS, NULL, 16384, 32768);

	ret = snd_card_register(fxs->card);
	if (ret)
		goto err_card;

	return 0;

err_card:
	snd_card_free(fxs->card);
	fxs->card = NULL;
	return ret;
}

static void fxs_alsa_unregister(struct rtl9617c_fxs *fxs)
{
	if (fxs->card) {
		snd_card_free(fxs->card);
		fxs->card = NULL;
	}
}
#else
static inline int fxs_alsa_register(struct rtl9617c_fxs *fxs) { return 0; }
static inline void fxs_alsa_unregister(struct rtl9617c_fxs *fxs) {}
#endif

/* ---------------- 20ms Hook, Ring Cadence & Fault Watchdog ---------------- */

/* spi_lock serializes ring control. Only the PCM timer advances the
 * waveform, under pcm_lock. No caller ID samples enter the voice FIFO. */
static void fxs_cancel_cid_locked(struct rtl9617c_fxs *fxs)
{
	unsigned long flags;

	spin_lock_irqsave(&fxs->pcm_lock, flags);
	memset(&fxs->cid, 0, sizeof(fxs->cid));
	spin_unlock_irqrestore(&fxs->pcm_lock, flags);
}

static void fxs_ring_locked(struct rtl9617c_fxs *fxs, enum fxs_ring_mode mode,
			    const struct fxs_cid *cid)
{
	unsigned long flags;

	fxs_cancel_cid_locked(fxs);
	fxs->ring_mode = mode;
	if (mode == FXS_RING_OFF) {
		fxs_apply_hw_state_locked(fxs, fxs->hook_off ? FXS_ST_ACTIVE : FXS_ST_STANDBY);
	} else if (!fxs->hook_off) {
		if (cid) {
			spin_lock_irqsave(&fxs->pcm_lock, flags);
			fxs->cid = *cid;
			spin_unlock_irqrestore(&fxs->pcm_lock, flags);
		}
		fxs->ring_phase_on = true;
		fxs->ring_phase_jiffies = jiffies;
		fxs_apply_hw_state_locked(fxs, FXS_ST_RING);
	}
}

static void fxs_cadence_locked(struct rtl9617c_fxs *fxs)
{
	unsigned long now = jiffies, flags;
	unsigned long dur = msecs_to_jiffies(fxs->ring_phase_on ? 1000 : 4000);

	if (time_before(now, fxs->ring_phase_jiffies + dur)) {
		if (!fxs->ring_phase_on && fxs->cid.len) {
			bool done;

			spin_lock_irqsave(&fxs->pcm_lock, flags);
			done = !fxs->cid.playing;
			spin_unlock_irqrestore(&fxs->pcm_lock, flags);
			if (!done)
				return;
			fxs_cancel_cid_locked(fxs);
			fxs_apply_hw_state_locked(fxs, FXS_ST_STANDBY);
		}
		return;
	}
	fxs->ring_phase_on = !fxs->ring_phase_on;
	fxs->ring_phase_jiffies = now;
	if (fxs->ring_phase_on) {
		fxs_cancel_cid_locked(fxs);
		fxs_apply_hw_state_locked(fxs, FXS_ST_RING);
	} else if (fxs->cid.len) {
		/* Si3219x standby already selects forward on-hook transmission.
		 * The other codecs need ACTIVE for the PCM path during this gap.
		 * Switch line state before arming playback so Le964x's 45 ms
		 * ring-exit settle delay does not eat into CID_LEAD_SAMPLES. */
		fxs_apply_hw_state_locked(fxs, fxs->slic_type == FXS_SLIC_SI3219X ?
					  FXS_ST_STANDBY : FXS_ST_ACTIVE);
		spin_lock_irqsave(&fxs->pcm_lock, flags);
		fxs->cid.playing = true;
		spin_unlock_irqrestore(&fxs->pcm_lock, flags);
	} else {
		fxs_apply_hw_state_locked(fxs, FXS_ST_STANDBY);
	}
}

static void fxs_set_tone_internal(struct rtl9617c_fxs *fxs, enum fxs_tone_mode mode)
{
	unsigned long flags;

	spin_lock_irqsave(&fxs->pcm_lock, flags);
	if (fxs->tone_mode != mode) {
		fxs->tone_mode = mode;
		fxs->tone_phase1 = 0;
		fxs->tone_phase2 = 0;
		fxs->tone_sample_cnt = 0;
	}
	spin_unlock_irqrestore(&fxs->pcm_lock, flags);
}

static int fxs_init_pef31001_locked(struct rtl9617c_fxs *fxs);
static int fxs_init_si3219x_locked(struct rtl9617c_fxs *fxs);

static void fxs_recover_after_pclk_loss_locked(struct rtl9617c_fxs *fxs)
{
	enum fxs_line_state saved_state = fxs->line_state;
	enum fxs_ac_profile saved_ac = fxs->ac_profile;
	enum fxs_ring_mode saved_ring = fxs->ring_mode;
	bool saved_loopback = fxs->loopback;
	unsigned long flags;
	int ret;

	if (READ_ONCE(fxs->stopping))
		return;

	mutex_lock(&fxs->timer_lock);
	hrtimer_cancel(&fxs->pcm_timer);
	ssp0_dma_stop(fxs);
	mutex_unlock(&fxs->timer_lock);

	/* A partial frame cannot survive a PCM clock interruption. */
	if (fxs->cid.len) {
		fxs_cancel_cid_locked(fxs);
		if (!fxs->ring_phase_on)
			saved_state = FXS_ST_STANDBY;
	}

	if (fxs->slic_type == FXS_SLIC_SI3219X) {
		fxs->ac_profile = saved_ac;
		ret = fxs_init_si3219x_locked(fxs);
		if (ret) {
			ssp0_dma_stop(fxs);
			dev_warn_ratelimited(fxs->dev,
					     "%s recovery after SSP0 clock loss failed (%d); will retry\n",
					     fxs->chip_name, ret);
			return;
		}
	} else if (fxs->slic_type == FXS_SLIC_PEF31001) {
		ret = fxs_init_pef31001_locked(fxs);
		if (ret) {
			ssp0_dma_stop(fxs);
			dev_warn_ratelimited(fxs->dev,
					     "PEF31001 recovery after SSP0 clock loss failed (%d); will retry\n",
					     ret);
			return;
		}
	} else {
		ssp0_dma_start(fxs);
		msleep(100);
		fxs_init_slic_locked(fxs);
		fxs_apply_ac_profile_locked(fxs, saved_ac);
	}

	fxs->ring_mode = saved_ring;
	if (saved_loopback) {
		fxs_apply_loopback_locked(fxs, true);
	} else if (saved_state != FXS_ST_STANDBY) {
		fxs_apply_hw_state_locked(fxs, saved_state);
	}

	spin_lock_irqsave(&fxs->pcm_lock, flags);
	fxs->rx_fifo.head = fxs->rx_fifo.tail = 0;
	fxs->tx_fifo.head = fxs->tx_fifo.tail = 0;
	spin_unlock_irqrestore(&fxs->pcm_lock, flags);

	WRITE_ONCE(fxs->pclk_lost, false);
	fxs->pclk_stall_cnt = 0;
	fxs->dxs_dead_cnt = 0;
	fxs->last_poll_rx_frames = READ_ONCE(fxs->rx_frames);

	mutex_lock(&fxs->timer_lock);
	if (!READ_ONCE(fxs->stopping) && READ_ONCE(fxs->dma_running))
		hrtimer_start(&fxs->pcm_timer, ktime_set(0, PCM_TIMER_NS),
			      HRTIMER_MODE_REL);
	mutex_unlock(&fxs->timer_lock);

	dev_info(fxs->dev,
		 "SSP0 clock restored after PON SerDes reset; %s re-initialized cleanly\n",
		 fxs->chip_name);
}

static void fxs_poll_work_fn(struct work_struct *work)
{
	struct rtl9617c_fxs *fxs = container_of(to_delayed_work(work),
						struct rtl9617c_fxs, poll_work);
	bool new_hook = fxs->hook_off, hook_changed = false;
	bool psds_on;
	u64 cur_rx;

	if (fxs->stopping)
		return;

	mutex_lock(&fxs->spi_lock);

	psds_on = fxs_psds_clock_ready(fxs);
	if (!psds_on) {
		if (!fxs->pclk_lost)
			dev_info(fxs->dev,
				 "PON SerDes power gated (SSP0 clock paused); awaiting restore\n");
		fxs->pclk_lost = true;
		fxs->pclk_stall_cnt = 0;
		fxs->dxs_dead_cnt = 0;
		goto out_resched;
	}

	if (fxs->pclk_lost) {
		/* Allow PON SerDes PLL to settle (pon_serdes.c msleep(100)) */
		msleep(200);
		if (fxs->stopping || !fxs_psds_clock_ready(fxs))
			goto out_resched;
		fxs_recover_after_pclk_loss_locked(fxs);
		goto out_resched;
	}

	cur_rx = READ_ONCE(fxs->rx_frames);
	if (cur_rx == fxs->last_poll_rx_frames) {
		if (++fxs->pclk_stall_cnt >= 5) {
			dev_warn(fxs->dev,
				 "SSP0 PCM DMA stalled (%llu frames); re-initializing %s\n",
				 cur_rx, fxs->chip_name);
			fxs->pclk_lost = true;
			fxs->pclk_stall_cnt = 0;
			goto out_resched;
		}
	} else {
		fxs->last_poll_rx_frames = cur_rx;
		fxs->pclk_stall_cnt = 0;
	}

	if (fxs->slic_type == FXS_SLIC_SI3219X) {
		u8 lcr = 0, hw_lf = 0, mstr = 0, irq2 = 0, irq3 = 0;

		si3219x_read_reg(fxs, 0, SI3219X_REG_LCRRTP, &lcr);
		si3219x_read_reg(fxs, 0, SI3219X_REG_LINEFEED, &hw_lf);
		si3219x_read_reg(fxs, 0, SI3219X_REG_MSTRSTAT, &mstr);
		si3219x_read_reg(fxs, 0, SI3219X_REG_IRQ2, &irq2);
		si3219x_read_reg(fxs, 0, SI3219X_REG_IRQ3, &irq3);

		fxs->last_hw_state = hw_lf;
		fxs->last_swctrl = mstr;
		fxs->last_sig[0] = lcr;
		fxs->last_sig[1] = irq2;
		fxs->last_sig[2] = irq3;
		fxs->last_sig[3] = hw_lf;

		if (mstr == 0x00 || mstr == 0xff || (mstr & 0x1f) != 0x1f) {
			if (++fxs->dxs_dead_cnt >= 5) {
				dev_warn(fxs->dev,
					 "%s ISI/clock lost (MSTRSTAT=0x%02x LF=0x%02x); re-initializing\n",
					 fxs->chip_name, mstr, hw_lf);
				fxs->pclk_lost = true;
				fxs->dxs_dead_cnt = 0;
				goto out_resched;
			}
		} else {
			fxs->dxs_dead_cnt = 0;
		}

		if ((irq3 & 0x03) ||
		    (fxs->line_state != FXS_ST_DISCONNECT &&
		     (hw_lf & 0x70) == 0x00 && (hw_lf & 0x0f) == 0x00)) {
			u32 hvic = 0;

			if (hw_lf != 0x44)
				si3219x_read_ram(fxs, 0, SI3219X_RAM_HVIC_FAULT, &hvic);
			if (fxs->line_state != FXS_ST_DISCONNECT) {
				fxs->faults++;
				dev_warn(fxs->dev,
					 "%s fault detected (IRQ3=0x%02x LF=0x%02x MSTR=0x%02x HVIC=0x%08x); disconnecting\n",
					 fxs->chip_name, irq3, hw_lf, mstr, hvic);
				fxs->ring_mode = FXS_RING_OFF;
				fxs_cancel_cid_locked(fxs);
				fxs_set_tone_internal(fxs, FXS_TONE_OFF);
				fxs_apply_hw_state_locked(fxs, FXS_ST_DISCONNECT);
			}
			goto out_resched;
		}

		new_hook = !!(lcr & BIT(1));
		if (!new_hook && fxs->ring_mode != FXS_RING_OFF && (irq2 & BIT(0)))
			new_hook = true;
	} else if (fxs->slic_type == FXS_SLIC_PEF31001) {
		fxs->dxs_hook_evt = -1;
		fxs->dxs_fault_evt = 0;
		dxs_drain_outbox_locked(fxs, NULL, 0, NULL);

		if (fxs->dxs_last_mbox_stat == 0x0000 ||
		    fxs->dxs_last_mbox_stat == 0xffff) {
			if (++fxs->dxs_dead_cnt >= 5) {
				dev_warn(fxs->dev,
					 "PEF31001 SPI/clock lost (mbox_stat=0x%04x); re-initializing\n",
					 fxs->dxs_last_mbox_stat);
				fxs->pclk_lost = true;
				fxs->dxs_dead_cnt = 0;
				goto out_resched;
			}
		} else {
			fxs->dxs_dead_cnt = 0;
		}

		if (fxs->dxs_fault_evt) {
			fxs->faults += fxs->dxs_fault_evt;
			if (fxs->line_state != FXS_ST_DISCONNECT) {
				fxs->ring_mode = FXS_RING_OFF;
				fxs_cancel_cid_locked(fxs);
				fxs_set_tone_internal(fxs, FXS_TONE_OFF);
				fxs_apply_hw_state_locked(fxs, FXS_ST_DISCONNECT);
			}
			goto out_resched;
		}
		if (fxs->dxs_hook_evt >= 0)
			new_hook = (fxs->dxs_hook_evt != 0);
	} else {
		u8 sig[4], hw_state, swctrl;

		vp_mpi_read(fxs, 0x01, VP886_R_SIGREG_NO_UL_RD, sig, 4);
		vp_mpi_read(fxs, 0x01, VP886_R_STATE_RD, &hw_state, 1);
		vp_mpi_read(fxs, 0x01, VP886_R_SWCTRL_RD, &swctrl, 1);

		memcpy(fxs->last_sig, sig, 4);
		fxs->last_hw_state = hw_state;
		fxs->last_swctrl = swctrl;

		if ((sig[0] & (VP886_SIG0_CFAIL | VP886_SIG0_OCALM | VP886_SIG0_TEMPA)) ||
		    (sig[2] & (VP886_SIG2_OVALM | VP886_SIG2_CPUVLO)) ||
		    (hw_state & 0x0f) == VP886_STATE_SHUTDOWN) {
			if (fxs->line_state != FXS_ST_DISCONNECT) {
				fxs->faults++;
				dev_warn(fxs->dev,
					 "SLIC fault detected (SIG=%02x%02x%02x%02x STATE=%02x SWCTRL=%02x); disconnecting\n",
					 sig[0], sig[1], sig[2], sig[3], hw_state, swctrl);
				fxs->ring_mode = FXS_RING_OFF;
				fxs_cancel_cid_locked(fxs);
				fxs_set_tone_internal(fxs, FXS_TONE_OFF);
				fxs_apply_hw_state_locked(fxs, FXS_ST_DISCONNECT);
			}
			vp_mpi_read(fxs, 0x01, VP886_R_SIGREG_RD, sig, 4);
			goto out_resched;
		}
		new_hook = !!(sig[0] & VP886_SIG0_HOOK);
	}

	if (new_hook != fxs->hook_off) {
		fxs->hook_off = new_hook;
		fxs->hook_events++;
		hook_changed = true;
		dev_info(fxs->dev, "line %s\n", new_hook ? "OFF-HOOK" : "ON-HOOK");

		if (new_hook) {
			if (fxs->ring_mode != FXS_RING_OFF) {
				fxs->ring_mode = FXS_RING_OFF;
				fxs_cancel_cid_locked(fxs);
				fxs_apply_hw_state_locked(fxs, FXS_ST_ACTIVE);
			} else if (fxs->auto_mode && !fxs->loopback) {
				fxs_apply_hw_state_locked(fxs, FXS_ST_ACTIVE);
				if (atomic_read(&fxs->open_count) == 0)
					fxs_set_tone_internal(fxs, fxs->default_dial_tone);
			}
		} else {
			if (fxs->auto_mode && !fxs->loopback &&
			    fxs->ring_mode == FXS_RING_OFF) {
				fxs_set_tone_internal(fxs, FXS_TONE_OFF);
				fxs_apply_hw_state_locked(fxs, FXS_ST_STANDBY);
			}
		}
		fxs_update_led_locked(fxs);
	}

	if (fxs->ring_mode == FXS_RING_CADENCE && !fxs->hook_off)
		fxs_cadence_locked(fxs);

out_resched:
	mutex_unlock(&fxs->spi_lock);

	if (hook_changed && fxs->chrdev) {
		char *envp[2] = {
			new_hook ? "FXS_HOOK=1" : "FXS_HOOK=0",
			NULL,
		};
		kobject_uevent_env(&fxs->chrdev->kobj, KOBJ_CHANGE, envp);
	}

	if (!fxs->stopping)
		schedule_delayed_work(&fxs->poll_work,
				      msecs_to_jiffies(fxs->pclk_lost ? 200 : POLL_WORK_MS));
}

/* ---------------- Character Device (/dev/fxs0: 8 kHz S16_LE PCM) ---------------- */

static int fxs_cdev_open(struct inode *inode, struct file *filp)
{
	struct rtl9617c_fxs *fxs;
	unsigned long flags;

	spin_lock_irqsave(&fxs_dev_lock, flags);
	fxs = fxs_active_dev;
	if (!fxs || READ_ONCE(fxs->removed) || !READ_ONCE(fxs->ready) ||
	    !kref_get_unless_zero(&fxs->kref))
		fxs = NULL;
	spin_unlock_irqrestore(&fxs_dev_lock, flags);
	if (!fxs)
		return -ENODEV;

	filp->private_data = fxs;
	if (atomic_inc_return(&fxs->open_count) == 1) {
		spin_lock_irqsave(&fxs->pcm_lock, flags);
		fxs->rx_fifo.head = fxs->rx_fifo.tail = 0;
		fxs->tx_fifo.head = fxs->tx_fifo.tail = 0;
		spin_unlock_irqrestore(&fxs->pcm_lock, flags);
	}
	return 0;
}

static int fxs_cdev_release(struct inode *inode, struct file *filp)
{
	struct rtl9617c_fxs *fxs = filp->private_data;

	atomic_dec(&fxs->open_count);
	kref_put(&fxs->kref, fxs_kref_release);
	return 0;
}

static ssize_t fxs_cdev_read(struct file *filp, char __user *ubuf, size_t count, loff_t *ppos)
{
	struct rtl9617c_fxs *fxs = filp->private_data;
	size_t want_samples = count / sizeof(s16);
	size_t done = 0;
	s16 tmp[160];

	if (want_samples == 0)
		return 0;

	while (done < want_samples) {
		unsigned long flags;
		size_t chunk = min_t(size_t, want_samples - done, ARRAY_SIZE(tmp));
		size_t avail, i;

		spin_lock_irqsave(&fxs->pcm_lock, flags);
		if (fxs->removed) {
			spin_unlock_irqrestore(&fxs->pcm_lock, flags);
			return done ? (ssize_t)(done * sizeof(s16)) : -ENODEV;
		}
		avail = fifo_count(&fxs->rx_fifo);
		if (avail == 0) {
			spin_unlock_irqrestore(&fxs->pcm_lock, flags);
			if (done > 0)
				break;
			if (filp->f_flags & O_NONBLOCK)
				return -EAGAIN;
			if (wait_event_interruptible(fxs->rx_wq,
						     fifo_count(&fxs->rx_fifo) > 0 ||
						     READ_ONCE(fxs->stopping) ||
						     READ_ONCE(fxs->removed)))
				return -ERESTARTSYS;
			if (READ_ONCE(fxs->removed))
				return -ENODEV;
			if (READ_ONCE(fxs->stopping))
				return 0;
			continue;
		}
		if (chunk > avail)
			chunk = avail;
		for (i = 0; i < chunk; i++) {
			tmp[i] = fxs->rx_fifo.buf[fxs->rx_fifo.tail];
			fxs->rx_fifo.tail = (fxs->rx_fifo.tail + 1) & PCM_FIFO_MASK;
		}
		spin_unlock_irqrestore(&fxs->pcm_lock, flags);

		if (copy_to_user(ubuf + done * sizeof(s16), tmp, chunk * sizeof(s16)))
			return done ? (ssize_t)(done * sizeof(s16)) : -EFAULT;
		done += chunk;
	}

	return (ssize_t)(done * sizeof(s16));
}

static ssize_t fxs_cdev_write(struct file *filp, const char __user *ubuf, size_t count, loff_t *ppos)
{
	struct rtl9617c_fxs *fxs = filp->private_data;
	size_t want_samples = count / sizeof(s16);
	size_t done = 0;
	s16 tmp[160];

	if (want_samples == 0)
		return 0;

	while (done < want_samples) {
		unsigned long flags;
		size_t chunk = min_t(size_t, want_samples - done, ARRAY_SIZE(tmp));
		size_t space, i;

		if (copy_from_user(tmp, ubuf + done * sizeof(s16), chunk * sizeof(s16)))
			return done ? (ssize_t)(done * sizeof(s16)) : -EFAULT;

		for (i = 0; i < chunk; ) {
			spin_lock_irqsave(&fxs->pcm_lock, flags);
			if (fxs->removed) {
				spin_unlock_irqrestore(&fxs->pcm_lock, flags);
				return (done + i) ? (ssize_t)((done + i) * sizeof(s16)) : -ENODEV;
			}
			space = fifo_space(&fxs->tx_fifo);
			if (space == 0) {
				spin_unlock_irqrestore(&fxs->pcm_lock, flags);
				if (done + i > 0 && (filp->f_flags & O_NONBLOCK))
					return (ssize_t)((done + i) * sizeof(s16));
				if (filp->f_flags & O_NONBLOCK)
					return -EAGAIN;
				if (wait_event_interruptible(fxs->tx_wq,
							     fifo_space(&fxs->tx_fifo) > 0 ||
							     READ_ONCE(fxs->stopping) ||
							     READ_ONCE(fxs->removed)))
					return (done + i) ? (ssize_t)((done + i) * sizeof(s16)) : -ERESTARTSYS;
				if (READ_ONCE(fxs->removed))
					return (done + i) ? (ssize_t)((done + i) * sizeof(s16)) : -ENODEV;
				if (READ_ONCE(fxs->stopping))
					return (ssize_t)((done + i) * sizeof(s16));
				continue;
			}
			while (i < chunk && space > 0) {
				fxs->tx_fifo.buf[fxs->tx_fifo.head] = tmp[i++];
				fxs->tx_fifo.head = (fxs->tx_fifo.head + 1) & PCM_FIFO_MASK;
				space--;
			}
			spin_unlock_irqrestore(&fxs->pcm_lock, flags);
		}
		done += chunk;
	}

	return (ssize_t)(done * sizeof(s16));
}

static __poll_t fxs_cdev_poll(struct file *filp, poll_table *wait)
{
	struct rtl9617c_fxs *fxs = filp->private_data;
	__poll_t mask = 0;
	unsigned long flags;

	poll_wait(filp, &fxs->rx_wq, wait);
	poll_wait(filp, &fxs->tx_wq, wait);

	spin_lock_irqsave(&fxs->pcm_lock, flags);
	if (fxs->removed) {
		spin_unlock_irqrestore(&fxs->pcm_lock, flags);
		return EPOLLERR | EPOLLHUP;
	}
	if (fifo_count(&fxs->rx_fifo) > 0)
		mask |= EPOLLIN | EPOLLRDNORM;
	if (fifo_space(&fxs->tx_fifo) > 0)
		mask |= EPOLLOUT | EPOLLWRNORM;
	spin_unlock_irqrestore(&fxs->pcm_lock, flags);

	return mask;
}

static long fxs_cdev_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct rtl9617c_fxs *fxs = filp->private_data;
	unsigned long flags;
	int val;

	switch (cmd) {
	case FXS_IOC_GET_HOOK:
		spin_lock_irqsave(&fxs->pcm_lock, flags);
		if (fxs->removed) {
			spin_unlock_irqrestore(&fxs->pcm_lock, flags);
			return -ENODEV;
		}
		val = READ_ONCE(fxs->hook_off) ? 1 : 0;
		spin_unlock_irqrestore(&fxs->pcm_lock, flags);
		return put_user(val, (int __user *)arg);
	case FXS_IOC_SET_STATE:
		if (get_user(val, (int __user *)arg))
			return -EFAULT;
		if (val < FXS_ST_DISCONNECT || val > FXS_ST_RING)
			return -EINVAL;
		mutex_lock(&fxs->spi_lock);
		if (fxs->removed) {
			mutex_unlock(&fxs->spi_lock);
			return -ENODEV;
		}
		fxs_cancel_cid_locked(fxs);
		fxs->ring_mode = (val == FXS_ST_RING) ? FXS_RING_CONT : FXS_RING_OFF;
		fxs_apply_hw_state_locked(fxs, (enum fxs_line_state)val);
		mutex_unlock(&fxs->spi_lock);
		return 0;
	case FXS_IOC_SET_RING:
		if (get_user(val, (int __user *)arg))
			return -EFAULT;
		if (val < FXS_RING_OFF || val > FXS_RING_CONT)
			return -EINVAL;
		mutex_lock(&fxs->spi_lock);
		if (fxs->removed) {
			mutex_unlock(&fxs->spi_lock);
			return -ENODEV;
		}
		fxs_ring_locked(fxs, val, NULL);
		mutex_unlock(&fxs->spi_lock);
		return 0;
	case FXS_IOC_SET_TONE:
		if (get_user(val, (int __user *)arg))
			return -EFAULT;
		if (val < FXS_TONE_OFF || val > FXS_TONE_1KHZ)
			return -EINVAL;
		spin_lock_irqsave(&fxs->pcm_lock, flags);
		if (fxs->removed) {
			spin_unlock_irqrestore(&fxs->pcm_lock, flags);
			return -ENODEV;
		}
		if (fxs->tone_mode != (enum fxs_tone_mode)val) {
			fxs->tone_mode = (enum fxs_tone_mode)val;
			fxs->tone_phase1 = 0;
			fxs->tone_phase2 = 0;
			fxs->tone_sample_cnt = 0;
		}
		spin_unlock_irqrestore(&fxs->pcm_lock, flags);
		return 0;
	case FXS_IOC_SET_LOOPBACK:
		if (get_user(val, (int __user *)arg))
			return -EFAULT;
		mutex_lock(&fxs->spi_lock);
		if (fxs->removed) {
			mutex_unlock(&fxs->spi_lock);
			return -ENODEV;
		}
		fxs_apply_loopback_locked(fxs, !!val);
		mutex_unlock(&fxs->spi_lock);
		return 0;
	case FXS_IOC_SET_AC_PROFILE:
		if (get_user(val, (int __user *)arg))
			return -EFAULT;
		if (val < FXS_AC_600R || val > FXS_AC_RAW)
			return -EINVAL;
		mutex_lock(&fxs->spi_lock);
		if (fxs->removed) {
			mutex_unlock(&fxs->spi_lock);
			return -ENODEV;
		}
		fxs_apply_ac_profile_locked(fxs, (enum fxs_ac_profile)val);
		mutex_unlock(&fxs->spi_lock);
		return 0;
	default:
		return -ENOTTY;
	}
}

static const struct file_operations fxs_cdev_fops = {
	.owner          = THIS_MODULE,
	.open           = fxs_cdev_open,
	.release        = fxs_cdev_release,
	.read           = fxs_cdev_read,
	.write          = fxs_cdev_write,
	.poll           = fxs_cdev_poll,
	.unlocked_ioctl = fxs_cdev_ioctl,
};

/* ---------------- Sysfs Attributes (/sys/class/fxs/fxs0/) ---------------- */

static const char *state_to_str(enum fxs_line_state st)
{
	switch (st) {
	case FXS_ST_DISCONNECT: return "disconnect";
	case FXS_ST_STANDBY:    return "standby";
	case FXS_ST_ACTIVE:     return "active";
	case FXS_ST_POLREV:     return "polrev";
	case FXS_ST_RING:       return "ring";
	default:                return "unknown";
	}
}

static const char *ac_to_str(enum fxs_ac_profile prof)
{
	switch (prof) {
	case FXS_AC_600R: return "600r";
	case FXS_AC_CN:   return "cn";
	case FXS_AC_RAW:  return "raw";
	default:          return "unknown";
	}
}

static const char *tone_to_str(enum fxs_tone_mode mode)
{
	switch (mode) {
	case FXS_TONE_OFF:      return "off";
	case FXS_TONE_DIAL:     return "dial";
	case FXS_TONE_US_DIAL:  return "us_dial";
	case FXS_TONE_JP_DIAL:  return "jp_dial";
	case FXS_TONE_BUSY:     return "busy";
	case FXS_TONE_RINGBACK: return "ringback";
	case FXS_TONE_CED:      return "ced";
	case FXS_TONE_1KHZ:     return "1khz";
	default:                return "unknown";
	}
}

static int parse_tone_str(const char *buf, enum fxs_tone_mode *out)
{
	if (sysfs_streq(buf, "off") || sysfs_streq(buf, "0"))
		*out = FXS_TONE_OFF;
	else if (sysfs_streq(buf, "dial"))
		*out = FXS_TONE_DIAL;
	else if (sysfs_streq(buf, "us_dial"))
		*out = FXS_TONE_US_DIAL;
	else if (sysfs_streq(buf, "jp_dial"))
		*out = FXS_TONE_JP_DIAL;
	else if (sysfs_streq(buf, "busy"))
		*out = FXS_TONE_BUSY;
	else if (sysfs_streq(buf, "ringback"))
		*out = FXS_TONE_RINGBACK;
	else if (sysfs_streq(buf, "ced"))
		*out = FXS_TONE_CED;
	else if (sysfs_streq(buf, "1khz"))
		*out = FXS_TONE_1KHZ;
	else
		return -EINVAL;
	return 0;
}

static ssize_t chip_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct rtl9617c_fxs *fxs = dev_get_drvdata(dev);

	if (fxs->slic_type == FXS_SLIC_PEF31001)
		return sysfs_emit(buf, "%s (FW=%u.%u.%u rev=0x%02x ch=%u PCM)\n",
				  fxs->chip_name, fxs->dxs_fw_maj, fxs->dxs_fw_min,
				  fxs->dxs_fw_step, fxs->rcn, fxs->num_ch);
	if (fxs->slic_type == FXS_SLIC_SI3219X)
		return sysfs_emit(buf, "%s (ID=0x%02x rev=0x%02x ch=%u ISI)\n",
				  fxs->chip_name, fxs->pcn, fxs->rcn, fxs->num_ch);

	return sysfs_emit(buf, "%s (RCN=0x%02x PCN=0x%02x ch=%u ZSI)\n",
			  fxs->chip_name, fxs->rcn, fxs->pcn, fxs->num_ch);
}
static DEVICE_ATTR_RO(chip);

static ssize_t hook_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct rtl9617c_fxs *fxs = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", fxs->hook_off ? 1 : 0);
}
static DEVICE_ATTR_RO(hook);

static ssize_t state_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct rtl9617c_fxs *fxs = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s\n", state_to_str(fxs->line_state));
}

static ssize_t state_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct rtl9617c_fxs *fxs = dev_get_drvdata(dev);
	enum fxs_line_state st;

	if (sysfs_streq(buf, "disconnect"))
		st = FXS_ST_DISCONNECT;
	else if (sysfs_streq(buf, "standby"))
		st = FXS_ST_STANDBY;
	else if (sysfs_streq(buf, "active"))
		st = FXS_ST_ACTIVE;
	else if (sysfs_streq(buf, "polrev"))
		st = FXS_ST_POLREV;
	else if (sysfs_streq(buf, "ring"))
		st = FXS_ST_RING;
	else
		return -EINVAL;

	mutex_lock(&fxs->spi_lock);
	fxs_cancel_cid_locked(fxs);
	fxs->ring_mode = (st == FXS_ST_RING) ? FXS_RING_CONT : FXS_RING_OFF;
	fxs_apply_hw_state_locked(fxs, st);
	mutex_unlock(&fxs->spi_lock);
	return count;
}
static DEVICE_ATTR_RW(state);

static ssize_t ac_profile_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct rtl9617c_fxs *fxs = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s\n", ac_to_str(fxs->ac_profile));
}

static ssize_t ac_profile_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct rtl9617c_fxs *fxs = dev_get_drvdata(dev);
	enum fxs_ac_profile prof;

	if (sysfs_streq(buf, "600r"))
		prof = FXS_AC_600R;
	else if (sysfs_streq(buf, "cn"))
		prof = FXS_AC_CN;
	else if (sysfs_streq(buf, "raw"))
		prof = FXS_AC_RAW;
	else
		return -EINVAL;

	mutex_lock(&fxs->spi_lock);
	fxs_apply_ac_profile_locked(fxs, prof);
	mutex_unlock(&fxs->spi_lock);
	return count;
}
static DEVICE_ATTR_RW(ac_profile);

static ssize_t highpass_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct rtl9617c_fxs *fxs = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", fxs->highpass ? 1 : 0);
}

static ssize_t highpass_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct rtl9617c_fxs *fxs = dev_get_drvdata(dev);
	bool val;

	if (kstrtobool(buf, &val))
		return -EINVAL;

	mutex_lock(&fxs->spi_lock);
	fxs->highpass = val;
	fxs_apply_opcond_locked(fxs);
	mutex_unlock(&fxs->spi_lock);
	return count;
}
static DEVICE_ATTR_RW(highpass);

static ssize_t ring_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct rtl9617c_fxs *fxs = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", (int)fxs->ring_mode);
}

static ssize_t ring_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	struct rtl9617c_fxs *fxs = dev_get_drvdata(dev);
	unsigned int val;

	if (kstrtouint(buf, 0, &val) || val > FXS_RING_CONT)
		return -EINVAL;

	mutex_lock(&fxs->spi_lock);
	fxs_ring_locked(fxs, val, NULL);
	mutex_unlock(&fxs->spi_lock);
	return count;
}
static DEVICE_ATTR_RW(ring);

static ssize_t ring_cid_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct rtl9617c_fxs *fxs = dev_get_drvdata(dev);
	struct fxs_cid cid = {};

	if (!fxs_cid_prepare(&cid, buf, count))
		return -EINVAL;
	mutex_lock(&fxs->spi_lock);
	fxs_ring_locked(fxs, FXS_RING_CADENCE, &cid);
	mutex_unlock(&fxs->spi_lock);
	return count;
}
static DEVICE_ATTR_WO(ring_cid);

static ssize_t tone_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct rtl9617c_fxs *fxs = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s\n", tone_to_str(fxs->tone_mode));
}

static ssize_t tone_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	struct rtl9617c_fxs *fxs = dev_get_drvdata(dev);
	enum fxs_tone_mode mode;

	if (parse_tone_str(buf, &mode))
		return -EINVAL;

	fxs_set_tone_internal(fxs, mode);
	return count;
}
static DEVICE_ATTR_RW(tone);

static ssize_t dial_tone_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct rtl9617c_fxs *fxs = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s\n", tone_to_str(fxs->default_dial_tone));
}

static ssize_t dial_tone_store(struct device *dev, struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct rtl9617c_fxs *fxs = dev_get_drvdata(dev);
	enum fxs_tone_mode mode;

	if (parse_tone_str(buf, &mode))
		return -EINVAL;

	mutex_lock(&fxs->spi_lock);
	fxs->default_dial_tone = mode;
	mutex_unlock(&fxs->spi_lock);
	return count;
}
static DEVICE_ATTR_RW(dial_tone);

static ssize_t auto_mode_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct rtl9617c_fxs *fxs = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", fxs->auto_mode ? 1 : 0);
}

static ssize_t auto_mode_store(struct device *dev, struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct rtl9617c_fxs *fxs = dev_get_drvdata(dev);
	bool val;

	if (kstrtobool(buf, &val))
		return -EINVAL;

	mutex_lock(&fxs->spi_lock);
	fxs->auto_mode = val;
	mutex_unlock(&fxs->spi_lock);
	return count;
}
static DEVICE_ATTR_RW(auto_mode);

static ssize_t loopback_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct rtl9617c_fxs *fxs = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", fxs->loopback ? 1 : 0);
}

static ssize_t loopback_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct rtl9617c_fxs *fxs = dev_get_drvdata(dev);
	bool val;

	if (kstrtobool(buf, &val))
		return -EINVAL;

	mutex_lock(&fxs->spi_lock);
	fxs_apply_loopback_locked(fxs, val);
	mutex_unlock(&fxs->spi_lock);
	return count;
}
static DEVICE_ATTR_RW(loopback);

static ssize_t stats_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct rtl9617c_fxs *fxs = dev_get_drvdata(dev);

	return sysfs_emit(buf,
			  "chip=%s rcn=0x%02x pcn=0x%02x ch=%u ac=%s hpf=%d alsa=%d\n"
			  "state=%s hw_state=0x%02x swctrl=0x%02x sig=%02x%02x%02x%02x\n"
			  "hook=%d hook_events=%u ring=%d tone=%s dial_tone=%s auto_mode=%d loopback=%d\n"
			  "rx_frames=%llu tx_frames=%llu rx_overruns=%llu tx_underruns=%llu faults=%u\n"
			  "rx_peak=%u tx_peak=%u\n",
			  fxs->chip_name, fxs->rcn, fxs->pcn, fxs->num_ch,
			  ac_to_str(fxs->ac_profile), fxs->highpass ? 1 : 0,
#if IS_ENABLED(CONFIG_SND_PCM)
			  fxs->card ? 1 : 0,
#else
			  0,
#endif
			  state_to_str(fxs->line_state), fxs->last_hw_state, fxs->last_swctrl,
			  fxs->last_sig[0], fxs->last_sig[1], fxs->last_sig[2], fxs->last_sig[3],
			  fxs->hook_off ? 1 : 0, fxs->hook_events, (int)fxs->ring_mode,
			  tone_to_str(fxs->tone_mode), tone_to_str(fxs->default_dial_tone),
			  fxs->auto_mode ? 1 : 0, fxs->loopback ? 1 : 0,
			  fxs->rx_frames, fxs->tx_frames, fxs->rx_overruns, fxs->tx_underruns,
			  fxs->faults, fxs->rx_peak, fxs->tx_peak);
}
static DEVICE_ATTR_RO(stats);

static struct attribute *fxs_attrs[] = {
	&dev_attr_chip.attr,
	&dev_attr_hook.attr,
	&dev_attr_state.attr,
	&dev_attr_ac_profile.attr,
	&dev_attr_highpass.attr,
	&dev_attr_ring.attr,
	&dev_attr_ring_cid.attr,
	&dev_attr_tone.attr,
	&dev_attr_dial_tone.attr,
	&dev_attr_auto_mode.attr,
	&dev_attr_loopback.attr,
	&dev_attr_stats.attr,
	NULL,
};
ATTRIBUTE_GROUPS(fxs);

/* ---------------- Platform Driver Probe & Remove ---------------- */

static enum fxs_slic_type fxs_parse_slic_type(struct device *dev)
{
	const char *dt_type = NULL;

	if (slic_type_param && slic_type_param[0]) {
		if (!strcmp(slic_type_param, "pef31001") || !strcmp(slic_type_param, "dxs"))
			return FXS_SLIC_PEF31001;
		if (!strcmp(slic_type_param, "si32192") || !strcmp(slic_type_param, "si3219x") ||
		    !strcmp(slic_type_param, "isi"))
			return FXS_SLIC_SI3219X;
		if (!strcmp(slic_type_param, "le964x") || !strcmp(slic_type_param, "zsi"))
			return FXS_SLIC_LE964X;
		return FXS_SLIC_AUTO;
	}

	if (dev->of_node && !of_property_read_string(dev->of_node, "realtek,slic-type", &dt_type)) {
		if (!strcmp(dt_type, "pef31001") || !strcmp(dt_type, "dxs"))
			return FXS_SLIC_PEF31001;
		if (!strcmp(dt_type, "si32192") || !strcmp(dt_type, "si3219x") ||
		    !strcmp(dt_type, "isi"))
			return FXS_SLIC_SI3219X;
		if (!strcmp(dt_type, "le964x") || !strcmp(dt_type, "zsi"))
			return FXS_SLIC_LE964X;
	}
	return FXS_SLIC_AUTO;
}

static int fxs_init_pef31001_locked(struct rtl9617c_fxs *fxs)
{
	u8 raw_rx[10] = { 0 };
	u16 rb = 0;
	int ret;

	fxs->slic_type = FXS_SLIC_PEF31001;
	fxs->pcm_subslot = (dxs_subslot >= 0 && dxs_subslot < SSP_SUBSLOTS) ?
			   (u32)dxs_subslot : 1U;
	fxs->chip_name = "PEF31001";
	fxs->dxs_hook_evt = -1;

	/*
	 * Start SSP0 2.048 MHz PCLK + 8 kHz FSC BEFORE hardware reset & SPI probe:
	 * PEF31001 DuSLIC-XS has no external crystal on TYFZA1 and clocks its PLL
	 * and digital/SPI core from the SoC SSP0 PCM clock (matching stock boot
	 * where dsp.img brings up SSP0 before SLIC_init_dxs probes PER_SPI).
	 */
	ssp0_dma_start(fxs);
	msleep(50);

	dxs_hw_reset(fxs);

	ret = dxs_probe_slic_locked(fxs, 40, &rb, raw_rx);
	if (ret) {
		/* Stock SLIC_init_dxs pulses aipc_module_voip_slic_reset() twice */
		dxs_hw_reset(fxs);
		ret = dxs_probe_slic_locked(fxs, 40, &rb, raw_rx);
	}
	if (ret) {
		/* Cold-boot safety: cycle SSP0 + hardware reset once more before giving up */
		ssp0_dma_stop(fxs);
		msleep(50);
		ssp0_dma_start(fxs);
		msleep(100);
		dxs_hw_reset(fxs);
		ret = dxs_probe_slic_locked(fxs, 40, &rb, raw_rx);
	}
	if (ret) {
		dev_info(fxs->dev,
			 "no PEF31001 DuSLIC-XS detected on PER_SPI (reg0x06=0x%04x rx=%*ph "
			 "mux1=0x%08x gpio2=0x%08x spi_ctrl=0x%08x)\n",
			 rb, (int)sizeof(raw_rx), raw_rx,
			 fxs_glb_read(fxs, TAURUS_GLB_PIN_MUX_1_OFF),
			 fxs_glb_read(fxs, TAURUS_GLB_GPIO_MUX_2_OFF),
			 readl(fxs->spi + PER_SPI_CTRL));
		return ret;
	}

	ret = dxs_load_firmware_locked(fxs, dxs_fw_name);
	if (ret)
		return ret;

	ret = dxs_fw_init_locked(fxs);
	if (ret) {
		dev_err(fxs->dev, "PEF31001 FW init failed (%d)\n", ret);
		return ret;
	}

	/* Keep unused silicon channel 1 powered down on single-RJ11 boards */
	if (fxs->num_ch >= 2)
		dxs_set_opmode_locked(fxs, 1, DXS_OPMODE_DISCONNECT, 0);

	ret = dxs_load_bbd_locked(fxs, dxs_bbd_name, 0);
	if (ret)
		return ret;

	ret = dxs_calibrate_locked(fxs, 0);
	if (ret)
		return ret;

	ret = dxs_pcm_if_cfg_locked(fxs);
	if (ret) {
		dev_err(fxs->dev, "PEF31001 PCM interface config failed (%d)\n", ret);
		return ret;
	}

	ret = dxs_pcm_ch_enable_locked(fxs, 0, true, 2, 1);
	if (ret) {
		dev_err(fxs->dev, "PEF31001 PCM channel enable failed (%d)\n", ret);
		return ret;
	}

	fxs->ring_mode = FXS_RING_OFF;
	fxs_apply_hw_state_locked(fxs, FXS_ST_STANDBY);
	dxs_wait_opmode_evt_locked(fxs, 200);
	fxs->dxs_hook_evt = -1;
	dxs_drain_outbox_locked(fxs, NULL, 0, NULL);
	if (fxs->dxs_hook_evt >= 0)
		fxs->hook_off = (fxs->dxs_hook_evt != 0);
	return 0;
}

static int fxs_init_si3219x_locked(struct rtl9617c_fxs *fxs)
{
	u8 id = 0, mstr = 0, txhi = 0, lcr = 0;
	u32 ram_rb = 0;
	int ret;

	fxs->slic_type = FXS_SLIC_SI3219X;
	fxs->pcm_subslot = (si3219x_subslot >= 0 && si3219x_subslot < SSP_SUBSLOTS) ?
			   (u32)si3219x_subslot : 0U;
	fxs->chip_name = "Si32192";

	/*
	 * Start SSP0 in 3-wire ISI mode (CTRL0[15:14]=0b10, BAUDRATE=0x2aaaaaaa)
	 * BEFORE pulsing reset & probing PER_SPI CS0: Cortina SSP0 muxes PER_SPI
	 * onto the ISI stream and clocks the Si32192-FM1.
	 */
	ssp0_dma_start(fxs);
	msleep(50);

	si3219x_hw_reset(fxs);

	ret = si3219x_probe_slic_locked(fxs, &id, &mstr, &txhi, &ram_rb);
	if (ret) {
		/* Cold-boot safety: cycle SSP0 + hardware reset once more */
		ssp0_dma_stop(fxs);
		msleep(50);
		ssp0_dma_start(fxs);
		msleep(50);
		si3219x_hw_reset(fxs);
		ret = si3219x_probe_slic_locked(fxs, &id, &mstr, &txhi, &ram_rb);
	}
	if (ret) {
		dev_info(fxs->dev,
			 "no Si3219x ProSLIC detected on ISI/PER_SPI "
			 "(id=0x%02x txhi=0x%02x mstr=0x%02x ram=0x%08x "
			 "mux1=0x%08x gpio2=0x%08x ssp0_ctrl0=0x%08x ssp0_baud=0x%08x)\n",
			 id, txhi, mstr, ram_rb,
			 fxs_glb_read(fxs, TAURUS_GLB_PIN_MUX_1_OFF),
			 fxs_glb_read(fxs, TAURUS_GLB_GPIO_MUX_2_OFF),
			 readl(fxs->ssp0 + 0x04),
			 readl(fxs->ssp0 + 0x14));
		return ret;
	}

	ret = si3219x_configure_channel_locked(fxs, 0);
	if (ret) {
		dev_err(fxs->dev, "%s ISI channel init failed (%d)\n",
			fxs->chip_name, ret);
		return ret;
	}

	fxs->ring_mode = FXS_RING_OFF;
	fxs_apply_hw_state_locked(fxs, FXS_ST_STANDBY);
	msleep(20);
	if (si3219x_read_reg(fxs, 0, SI3219X_REG_LCRRTP, &lcr) == 0)
		fxs->hook_off = !!(lcr & BIT(1));
	if (si3219x_read_reg(fxs, 0, SI3219X_REG_LINEFEED, &fxs->last_hw_state))
		fxs->last_hw_state = SI3219X_LF_FWD_OHT;
	if (si3219x_read_reg(fxs, 0, SI3219X_REG_MSTRSTAT, &fxs->last_swctrl))
		fxs->last_swctrl = 0;
	return 0;
}

static int fxs_activate_device(struct rtl9617c_fxs *fxs)
{
	struct device *dev = fxs->dev;
	enum fxs_slic_type req_type = fxs->req_type;
	int ret;

	if (READ_ONCE(fxs->stopping) || READ_ONCE(fxs->removed))
		return -ESHUTDOWN;

	/*
	 * Pinmux: PMUX_104 (SSP0) | PMUX_106 (PER_SPI / voip_spi).
	 * On PEF31001 boards (TYFZA1), GPIO_206 and GPIO_207 are LED_PWR_G / LED_PPP_G,
	 * and GPIO_202 (FPGA) / GPIO_203 (ASIC) are wired to the physical LED toggle
	 * button (btn_led). Taurus PER_SPI operates cleanly via PMUX_106 without
	 * clearing GPIO_200..203 in GPIO_MUX_2, so only clear GPIO_208..211 (0x0f00)
	 * for SSP0 PCM.
	 * On Le964x ZSI boards (PT1500-H10), keep original 0x0fc0|0x000f mask untouched.
	 * Use syscon regmap_update_bits() and save/restore only the exact FXS bits
	 * so concurrent pinctrl/LED/button changes on sibling bits are never clobbered.
	 */
	fxs->saved_mux1_bits  = fxs_glb_read(fxs, TAURUS_GLB_PIN_MUX_1_OFF) &
				TAURUS_PIN_MUX_1_FXS_MASK;
	fxs->saved_gpio2_bits = fxs_glb_read(fxs, TAURUS_GLB_GPIO_MUX_2_OFF) &
				fxs->gpio2_clear_mask;
	fxs_glb_update_bits(fxs, TAURUS_GLB_PIN_MUX_1_OFF,
			    TAURUS_PIN_MUX_1_FXS_MASK, TAURUS_PIN_MUX_1_FXS_MASK);
	fxs_glb_update_bits(fxs, TAURUS_GLB_GPIO_MUX_2_OFF,
			    fxs->gpio2_clear_mask, 0);
	fxs->pinmux_applied = true;

	led_trigger_register_simple("fxs0", &fxs->led_trig);

	if (req_type == FXS_SLIC_SI3219X) {
		mutex_lock(&fxs->spi_lock);
		ret = fxs_init_si3219x_locked(fxs);
		mutex_unlock(&fxs->spi_lock);
		if (ret)
			goto err_led;
	} else if (req_type == FXS_SLIC_PEF31001) {
		mutex_lock(&fxs->spi_lock);
		ret = fxs_init_pef31001_locked(fxs);
		mutex_unlock(&fxs->spi_lock);
		if (ret)
			goto err_led;
	} else {
		fxs->slic_type = FXS_SLIC_LE964X;
		fxs->pcm_subslot = 0;
		ssp0_dma_start(fxs);
		/* Allow cold-boot Le9641/Le9643 ZSI PLL & POR wakeup (~50-100ms) */
		msleep(100);

		mutex_lock(&fxs->spi_lock);
		{
			u8 last_rcn = 0xff, last_pcn = 0xff, last_ec = 0xff;
			int attempt;

			for (attempt = 0; attempt < 4; attempt++) {
				ret = fxs_probe_slic(fxs, &last_rcn, &last_pcn, &last_ec);
				if (!ret)
					break;
				msleep(50);
			}
			if (ret) {
				if (req_type == FXS_SLIC_AUTO && fxs->reset_gpio) {
					ssp0_dma_stop(fxs);
					ret = fxs_init_pef31001_locked(fxs);
					if (ret) {
						ssp0_dma_stop(fxs);
						ret = fxs_init_si3219x_locked(fxs);
					}
					mutex_unlock(&fxs->spi_lock);
					if (ret)
						goto err_led;
				} else {
					dev_info(fxs->dev,
						 "no SLIC detected on ZSI bus (RCN=0x%02x PCN=0x%02x EC=0x%02x); "
						 "assuming non-FXS hardware (e.g. PT1500-H01)\n",
						 last_rcn, last_pcn, last_ec);
					mutex_unlock(&fxs->spi_lock);
					goto err_led;
				}
			} else {
				fxs_init_slic_locked(fxs);
				mutex_unlock(&fxs->spi_lock);
			}
		}
	}

	fxs->devt = fxs_base_devt;
	fxs->cdev = cdev_alloc();
	if (!fxs->cdev) {
		ret = -ENOMEM;
		goto err_powerdown;
	}
	fxs->cdev->ops = &fxs_cdev_fops;
	fxs->cdev->owner = THIS_MODULE;
	{
		unsigned long dflags;

		spin_lock_irqsave(&fxs_dev_lock, dflags);
		if (READ_ONCE(fxs->stopping) || READ_ONCE(fxs->removed)) {
			spin_unlock_irqrestore(&fxs_dev_lock, dflags);
			kobject_put(&fxs->cdev->kobj);
			fxs->cdev = NULL;
			ret = -ESHUTDOWN;
			goto err_powerdown;
		}
		fxs_active_dev = fxs;
		spin_unlock_irqrestore(&fxs_dev_lock, dflags);
	}
	ret = cdev_add(fxs->cdev, fxs->devt, 1);
	if (ret) {
		unsigned long dflags;

		spin_lock_irqsave(&fxs_dev_lock, dflags);
		if (fxs_active_dev == fxs)
			fxs_active_dev = NULL;
		spin_unlock_irqrestore(&fxs_dev_lock, dflags);
		kobject_put(&fxs->cdev->kobj);
		fxs->cdev = NULL;
		goto err_powerdown;
	}

	fxs->chrdev = device_create_with_groups(fxs_class, dev, fxs->devt, fxs,
						fxs_groups, "fxs0");
	if (IS_ERR(fxs->chrdev)) {
		ret = PTR_ERR(fxs->chrdev);
		fxs->chrdev = NULL;
		goto err_cdev;
	}

	ret = fxs_alsa_register(fxs);
	if (ret)
		dev_warn(dev, "ALSA registration failed (%d); /dev/fxs0 still available\n", ret);

	WRITE_ONCE(fxs->ready, true);
	WRITE_ONCE(fxs->pclk_lost, false);
	fxs->pclk_stall_cnt = 0;
	fxs->dxs_dead_cnt = 0;
	fxs->last_poll_rx_frames = READ_ONCE(fxs->rx_frames);

	mutex_lock(&fxs->timer_lock);
	if (!READ_ONCE(fxs->stopping)) {
		hrtimer_start(&fxs->pcm_timer, ktime_set(0, PCM_TIMER_NS), HRTIMER_MODE_REL);
		schedule_delayed_work(&fxs->poll_work, msecs_to_jiffies(POLL_WORK_MS));
	}
	mutex_unlock(&fxs->timer_lock);

	if (fxs->slic_type == FXS_SLIC_PEF31001) {
		dev_info(dev, "ready: %s (FW=%u.%u.%u rev=0x%02x ch=%u PCM slot=%u, /dev/fxs0%s, PE0/PE1 free)\n",
			 fxs->chip_name, fxs->dxs_fw_maj, fxs->dxs_fw_min, fxs->dxs_fw_step,
			 fxs->rcn, fxs->num_ch, fxs->pcm_subslot,
#if IS_ENABLED(CONFIG_SND_PCM)
			 fxs->card ? " + ALSA hw:0,0" : ""
#else
			 ""
#endif
		);
	} else if (fxs->slic_type == FXS_SLIC_SI3219X) {
		dev_info(dev, "ready: %s (ID=0x%02x rev=0x%02x ch=%u ISI slot=%u, ac=%s, /dev/fxs0%s, PE0/PE1 free)\n",
			 fxs->chip_name, fxs->pcn, fxs->rcn, fxs->num_ch, fxs->pcm_subslot,
			 ac_to_str(fxs->ac_profile),
#if IS_ENABLED(CONFIG_SND_PCM)
			 fxs->card ? " + ALSA hw:0,0" : ""
#else
			 ""
#endif
		);
	} else {
		dev_info(dev, "ready: %s (RCN=0x%02x PCN=0x%02x ch=%u ZSI, ac=%s, /dev/fxs0%s, PE0/PE1 free)\n",
			 fxs->chip_name, fxs->rcn, fxs->pcn, fxs->num_ch,
			 ac_to_str(fxs->ac_profile),
#if IS_ENABLED(CONFIG_SND_PCM)
			 fxs->card ? " + ALSA hw:0,0" : ""
#else
			 ""
#endif
		);
	}
	return 0;

err_cdev:
	{
		unsigned long dflags;

		spin_lock_irqsave(&fxs_dev_lock, dflags);
		if (fxs_active_dev == fxs)
			fxs_active_dev = NULL;
		spin_unlock_irqrestore(&fxs_dev_lock, dflags);

		mutex_lock(&fxs->spi_lock);
		WRITE_ONCE(fxs->removed, true);
		mutex_unlock(&fxs->spi_lock);

		spin_lock_irqsave(&fxs->pcm_lock, dflags);
		WRITE_ONCE(fxs->removed, true);
		spin_unlock_irqrestore(&fxs->pcm_lock, dflags);

		wake_up_interruptible_all(&fxs->rx_wq);
		wake_up_interruptible_all(&fxs->tx_wq);
	}
	if (fxs->cdev) {
		cdev_del(fxs->cdev);
		fxs->cdev = NULL;
	}
err_powerdown:
	mutex_lock(&fxs->spi_lock);
	fxs_powerdown_slic_locked(fxs);
	mutex_unlock(&fxs->spi_lock);
err_led:
	if (fxs->led_trig) {
		led_trigger_unregister_simple(fxs->led_trig);
		fxs->led_trig = NULL;
	}
	ssp0_dma_stop(fxs);
	if (fxs->pinmux_applied) {
		fxs_glb_update_bits(fxs, TAURUS_GLB_PIN_MUX_1_OFF,
				    TAURUS_PIN_MUX_1_FXS_MASK, fxs->saved_mux1_bits);
		fxs_glb_update_bits(fxs, TAURUS_GLB_GPIO_MUX_2_OFF,
				    fxs->gpio2_clear_mask, fxs->saved_gpio2_bits);
		fxs->pinmux_applied = false;
	}
	return ret;
}

static void fxs_init_work_fn(struct work_struct *work)
{
	struct rtl9617c_fxs *fxs = container_of(to_delayed_work(work),
						struct rtl9617c_fxs, init_work);
	int ret;

	if (READ_ONCE(fxs->stopping) || READ_ONCE(fxs->ready))
		return;

	if (!fxs_psds_clock_ready(fxs)) {
		schedule_delayed_work(&fxs->init_work, msecs_to_jiffies(500));
		return;
	}

	/* Allow PON SerDes PLL & gearbox release to settle after PSDS_POWER rises */
	msleep(300);
	if (READ_ONCE(fxs->stopping) || !fxs_psds_clock_ready(fxs)) {
		if (!READ_ONCE(fxs->stopping))
			schedule_delayed_work(&fxs->init_work, msecs_to_jiffies(500));
		return;
	}

	ret = fxs_activate_device(fxs);
	if (ret) {
		if (ret == -ENODEV && !READ_ONCE(fxs->stopping) &&
		    ++fxs->init_retries < INIT_PROBE_MAX_RETRIES) {
			dev_info(fxs->dev,
				 "deferred SLIC probe attempt %u/%u found no device; retrying asynchronously in %u ms\n",
				 fxs->init_retries, INIT_PROBE_MAX_RETRIES, INIT_PROBE_RETRY_MS);
			schedule_delayed_work(&fxs->init_work, msecs_to_jiffies(INIT_PROBE_RETRY_MS));
			return;
		}
		dev_info(fxs->dev, "deferred SLIC probe completed with no device (%d)\n", ret);
	}
}

static int rtl9617c_fxs_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct rtl9617c_fxs *fxs;
	int ret;

	fxs = kzalloc(sizeof(*fxs), GFP_KERNEL);
	if (!fxs)
		return -ENOMEM;

	kref_init(&fxs->kref);
	fxs->dev = dev;
	fxs->auto_mode = true;
	fxs->ac_profile = FXS_AC_600R;		/* 600-ohm flat: optimal for 56k modems & voice */
	fxs->highpass = true;
	fxs->default_dial_tone = FXS_TONE_DIAL;	/* 450 Hz CN (switchable to us_dial / jp_dial) */
	fxs->dxs_hook_evt = -1;
	mutex_init(&fxs->spi_lock);
	mutex_init(&fxs->timer_lock);
	spin_lock_init(&fxs->pcm_lock);
#if IS_ENABLED(CONFIG_SND_PCM)
	spin_lock_init(&fxs->alsa_lock);
#endif
	init_waitqueue_head(&fxs->rx_wq);
	init_waitqueue_head(&fxs->tx_wq);
	INIT_DELAYED_WORK(&fxs->init_work, fxs_init_work_fn);
	INIT_DELAYED_WORK(&fxs->poll_work, fxs_poll_work_fn);
	hrtimer_setup(&fxs->pcm_timer, fxs_pcm_timer_cb, CLOCK_MONOTONIC, HRTIMER_MODE_REL);

	platform_set_drvdata(pdev, fxs);

	ret = dma_coerce_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		goto err_free;

	fxs->req_type = fxs_parse_slic_type(dev);
	fxs->reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(fxs->reset_gpio)) {
		ret = dev_err_probe(dev, PTR_ERR(fxs->reset_gpio),
				    "failed to acquire SLIC reset GPIO\n");
		goto err_free;
	}

	/*
	 * PEF31001 boards (TYFZA1) reuse GPIO_202/203/206/207 for LEDs/buttons;
	 * Le964x ZSI (PT1500-H10) and Si3219x ISI (X67S) clear GPIO_200..203 & 206..211.
	 */
	fxs->gpio2_clear_mask = (fxs->req_type == FXS_SLIC_PEF31001 ||
				 (fxs->req_type == FXS_SLIC_AUTO && fxs->reset_gpio)) ?
				0x00000f00U :
				(0x0000000fU | 0x00000fc0U);

	fxs->glb_regmap = syscon_regmap_lookup_by_compatible("realtek,taurus-soc");
	if (IS_ERR(fxs->glb_regmap)) {
		fxs->glb_regmap = NULL;
		fxs->psds_init = ioremap(TAURUS_PSDS_INIT_BASE, TAURUS_PSDS_INIT_SIZE);
		fxs->pinctrl   = ioremap(TAURUS_PINCTRL_BASE, TAURUS_PINCTRL_SIZE);
	}
	fxs->spi     = ioremap(TAURUS_PER_SPI_BASE, TAURUS_PER_SPI_SIZE);
	fxs->dma_glb = ioremap(TAURUS_DMA_GLB_SSP_BASE, TAURUS_DMA_GLB_SSP_SIZE);
	fxs->dma_ssp = ioremap(TAURUS_DMA_SSP_BASE, TAURUS_DMA_SSP_SIZE);
	fxs->ssp0    = ioremap(TAURUS_SSP0_BASE, TAURUS_SSP0_SIZE);
	if ((!fxs->glb_regmap && !fxs->pinctrl) ||
	    !fxs->spi || !fxs->dma_glb || !fxs->dma_ssp || !fxs->ssp0) {
		ret = -ENOMEM;
		goto err_unmap;
	}

	fxs->tx_desc = dma_alloc_coherent(dev, SSP_NUM_DESC * sizeof(*fxs->tx_desc),
					  &fxs->tx_desc_dma, GFP_KERNEL);
	fxs->rx_desc = dma_alloc_coherent(dev, SSP_NUM_DESC * sizeof(*fxs->rx_desc),
					  &fxs->rx_desc_dma, GFP_KERNEL);
	fxs->tx_buf  = dma_alloc_coherent(dev, SSP_NUM_DESC * SSP_DESC_BYTES,
					  &fxs->tx_buf_dma, GFP_KERNEL);
	fxs->rx_buf  = dma_alloc_coherent(dev, SSP_NUM_DESC * SSP_DESC_BYTES,
					  &fxs->rx_buf_dma, GFP_KERNEL);
	if (!fxs->tx_desc || !fxs->rx_desc || !fxs->tx_buf || !fxs->rx_buf) {
		ret = -ENOMEM;
		goto err_dma;
	}

	/*
	 * On RTL9617C, SSP0's 49.152 MHz Audio PLL clock is sourced from the
	 * PON SerDes block (enabled later during boot by S25pon). When loaded
	 * early via kmodloader before PON SerDes is powered up, defer SLIC
	 * probing cleanly until PSDS_POWER rises so we neither fail boot probe
	 * nor get desynchronized by S25pon's 102ms SerDes power-gate reset.
	 */
	if (!fxs_psds_clock_ready(fxs)) {
		dev_info(dev, "SSP0 49.152 MHz clock inactive (waiting for PON SerDes); deferring SLIC probe\n");
		schedule_delayed_work(&fxs->init_work, msecs_to_jiffies(500));
		return 0;
	}

	ret = fxs_activate_device(fxs);
	if (ret) {
		/*
		 * If the board DTB explicitly enables FXS, schedule bounded
		 * asynchronous retries via system_wq so slow SLIC POR or a
		 * secondary PON SerDes reset never causes permanent probe loss,
		 * while adding zero delay to synchronous boot.
		 */
		if (ret == -ENODEV && dev->of_node) {
			fxs->init_retries = 1;
			dev_info(dev,
				 "SLIC not ready during early boot; scheduling async retry (%u/%u)\n",
				 fxs->init_retries, INIT_PROBE_MAX_RETRIES);
			schedule_delayed_work(&fxs->init_work, msecs_to_jiffies(INIT_PROBE_RETRY_MS));
			return 0;
		}
		goto err_dma;
	}

	return 0;

err_dma:
	if (fxs->rx_buf)
		dma_free_coherent(dev, SSP_NUM_DESC * SSP_DESC_BYTES, fxs->rx_buf, fxs->rx_buf_dma);
	if (fxs->tx_buf)
		dma_free_coherent(dev, SSP_NUM_DESC * SSP_DESC_BYTES, fxs->tx_buf, fxs->tx_buf_dma);
	if (fxs->rx_desc)
		dma_free_coherent(dev, SSP_NUM_DESC * sizeof(*fxs->rx_desc), fxs->rx_desc, fxs->rx_desc_dma);
	if (fxs->tx_desc)
		dma_free_coherent(dev, SSP_NUM_DESC * sizeof(*fxs->tx_desc), fxs->tx_desc, fxs->tx_desc_dma);
err_unmap:
	if (fxs->ssp0)    iounmap(fxs->ssp0);
	if (fxs->dma_ssp) iounmap(fxs->dma_ssp);
	if (fxs->dma_glb) iounmap(fxs->dma_glb);
	if (fxs->spi)     iounmap(fxs->spi);
	if (fxs->pinctrl)   iounmap(fxs->pinctrl);
	if (fxs->psds_init) iounmap(fxs->psds_init);
err_free:
	platform_set_drvdata(pdev, NULL);
	kref_put(&fxs->kref, fxs_kref_release);
	return ret;
}

static void rtl9617c_fxs_remove(struct platform_device *pdev)
{
	struct rtl9617c_fxs *fxs = platform_get_drvdata(pdev);
	struct device *dev = &pdev->dev;
	unsigned long flags;

	if (!fxs)
		return;

	spin_lock_irqsave(&fxs_dev_lock, flags);
	if (fxs_active_dev == fxs)
		fxs_active_dev = NULL;
	spin_unlock_irqrestore(&fxs_dev_lock, flags);

	WRITE_ONCE(fxs->stopping, true);

	/* Mark removed under both locks so open /dev/fxs0 handles fail with -ENODEV */
	mutex_lock(&fxs->spi_lock);
	WRITE_ONCE(fxs->removed, true);
	mutex_unlock(&fxs->spi_lock);

	spin_lock_irqsave(&fxs->pcm_lock, flags);
	WRITE_ONCE(fxs->removed, true);
	spin_unlock_irqrestore(&fxs->pcm_lock, flags);

	wake_up_interruptible_all(&fxs->rx_wq);
	wake_up_interruptible_all(&fxs->tx_wq);

	cancel_delayed_work_sync(&fxs->init_work);
	cancel_delayed_work_sync(&fxs->poll_work);

	/* Ensure an in-flight fxs_activate_device() never leaves fxs_active_dev dangling */
	spin_lock_irqsave(&fxs_dev_lock, flags);
	if (fxs_active_dev == fxs)
		fxs_active_dev = NULL;
	spin_unlock_irqrestore(&fxs_dev_lock, flags);

	mutex_lock(&fxs->timer_lock);
	hrtimer_cancel(&fxs->pcm_timer);
	mutex_unlock(&fxs->timer_lock);

	if (fxs->ready) {
		fxs_alsa_unregister(fxs);

		if (fxs->chrdev) {
			device_destroy(fxs_class, fxs->devt);
			fxs->chrdev = NULL;
		}
		if (fxs->cdev) {
			cdev_del(fxs->cdev);
			fxs->cdev = NULL;
		}

		mutex_lock(&fxs->spi_lock);
		if (fxs->led_trig)
			led_trigger_event(fxs->led_trig, LED_OFF);
		fxs_powerdown_slic_locked(fxs);
		mutex_unlock(&fxs->spi_lock);
	}

	if (fxs->led_trig) {
		led_trigger_unregister_simple(fxs->led_trig);
		fxs->led_trig = NULL;
	}
	ssp0_dma_stop(fxs);

	dma_free_coherent(dev, SSP_NUM_DESC * SSP_DESC_BYTES, fxs->rx_buf, fxs->rx_buf_dma);
	dma_free_coherent(dev, SSP_NUM_DESC * SSP_DESC_BYTES, fxs->tx_buf, fxs->tx_buf_dma);
	dma_free_coherent(dev, SSP_NUM_DESC * sizeof(*fxs->rx_desc), fxs->rx_desc, fxs->rx_desc_dma);
	dma_free_coherent(dev, SSP_NUM_DESC * sizeof(*fxs->tx_desc), fxs->tx_desc, fxs->tx_desc_dma);

	if (fxs->pinmux_applied) {
		fxs_glb_update_bits(fxs, TAURUS_GLB_PIN_MUX_1_OFF,
				    TAURUS_PIN_MUX_1_FXS_MASK, fxs->saved_mux1_bits);
		fxs_glb_update_bits(fxs, TAURUS_GLB_GPIO_MUX_2_OFF,
				    fxs->gpio2_clear_mask, fxs->saved_gpio2_bits);
		fxs->pinmux_applied = false;
	}

	iounmap(fxs->ssp0);
	iounmap(fxs->dma_ssp);
	iounmap(fxs->dma_glb);
	iounmap(fxs->spi);
	if (fxs->pinctrl)
		iounmap(fxs->pinctrl);
	if (fxs->psds_init)
		iounmap(fxs->psds_init);

	platform_set_drvdata(pdev, NULL);
	kref_put(&fxs->kref, fxs_kref_release);

	dev_info(dev, "unloaded cleanly\n");
}

static const struct of_device_id rtl9617c_fxs_of_match[] = {
	{ .compatible = "realtek,rtl9617c-fxs" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, rtl9617c_fxs_of_match);

static struct platform_driver rtl9617c_fxs_driver = {
	.probe  = rtl9617c_fxs_probe,
	.remove = rtl9617c_fxs_remove,
	.driver = {
		.name           = DRV_NAME,
		.of_match_table = rtl9617c_fxs_of_match,
	},
};

static int __init rtl9617c_fxs_init(void)
{
	int ret;

	ret = alloc_chrdev_region(&fxs_base_devt, 0, 1, DRV_NAME);
	if (ret)
		return ret;

	fxs_class = class_create("fxs");
	if (IS_ERR(fxs_class)) {
		ret = PTR_ERR(fxs_class);
		goto err_chrdev;
	}

	ret = platform_driver_register(&rtl9617c_fxs_driver);
	if (ret)
		goto err_class;

	{
		struct device_node *np = of_find_compatible_node(NULL, NULL, "realtek,rtl9617c-fxs");

		/*
		 * Bind automatically if:
		 *  - force_probe=1 was explicitly requested, OR
		 *  - the DTB does not declare a "realtek,rtl9617c-fxs" node at all
		 *    (stock RTL9617C DTB compatibility; non-FXS boards still exit
		 *    cleanly with -ENODEV during ZSI SLIC identity detection).
		 * If the DTB explicitly declares status = "disabled" (e.g. PT1500-H01),
		 * respect it and do not touch SSP0/ZSI unless force_probe=1.
		 */
		if ((!np) || (force_probe && !of_device_is_available(np))) {
			fallback_pdev = platform_device_register_simple(DRV_NAME, -1, NULL, 0);
			if (IS_ERR(fallback_pdev)) {
				ret = PTR_ERR(fallback_pdev);
				fallback_pdev = NULL;
				of_node_put(np);
				platform_driver_unregister(&rtl9617c_fxs_driver);
				goto err_class;
			}
		}
		of_node_put(np);
	}

	return 0;

err_class:
	class_destroy(fxs_class);
err_chrdev:
	unregister_chrdev_region(fxs_base_devt, 1);
	return ret;
}

static void __exit rtl9617c_fxs_exit(void)
{
	if (fallback_pdev)
		platform_device_unregister(fallback_pdev);
	platform_driver_unregister(&rtl9617c_fxs_driver);
	class_destroy(fxs_class);
	unregister_chrdev_region(fxs_base_devt, 1);
}

module_init(rtl9617c_fxs_init);
module_exit(rtl9617c_fxs_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("ImmortalWrt RTL9617C Contributors");
MODULE_DESCRIPTION("Realtek RTL9617C/RTL9615C native ARM64 ZSI/PCM/ISI FXS/POTS & ALSA driver (Le9641/Le9643/PEF31001/Si32192)");
