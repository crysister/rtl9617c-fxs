/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Silicon Labs / Skyworks Si3219x (Si32192-FM1 ProSLIC) ISI Backend
 * for rtl9617c-fxs
 *
 * Clean-room open-source implementation (zero proprietary PRAM patch blobs):
 * runs directly on Si32192-FM1's built-in silicon ROM DSP (JMPEN=0) with
 * User Mode unlocked for extended RAM access, over Cortina SSP0 ISI bridge
 * + PER_SPI CS0.
 *
 * Hardware & bus parameters verified from stock Generic X67S (RTL9615C):
 *   - Bus mode: 3-wire ISI bridged by Cortina SSP0 (CTRL0[15:14]=0b10,
 *     BAUDRATE_CTRL=0x2aaaaaaa [24.576 MHz / 12 = 2.048 MHz PCLK], 8 kHz FSC,
 *     TX/RX slots 0..3 & 16..19 [0x000f000f], CH0 on DMA subslot 0).
 *   - Control bus: Cortina PER_SPI (0x4f43290d8), 2.5 MHz, Mode 1
 *     (CPOL=0 CPHA=1 -> PER_SPI_MODE = 0x0e), single-byte transfers on CS0.
 *   - Hardware reset: active-low GPIO 98 (gpio_bank3 pin 2), pulsed after
 *     SSP0 ISI clock is active.
 *   - Register framing:
 *       WriteReg: [0x20 | ((ch & 1) << 4), reg, val] (0xa0 for broadcast)
 *       ReadReg:  [0x60 | ((ch & 1) << 4), reg] -> 1 byte
 *   - 29-bit Indirect RAM (11-bit address):
 *       RAMSTAT (reg 4 bit 0) busy poll; RAM_ADDR_HI (reg 5) = (addr>>3)&0xe0;
 *       RAM_DATA_B0..B3 (regs 6..9) carry val<<3; RAM_ADDR_LO (reg 10) kicks op.
 *   - DC-DC converter: LCCB / buck-boost topology (VBAT ~60 V idle, up to ~83 V
 *     during 25 Hz sinusoidal ringing), 48 V / 20 mA DC feed, 600-ohm flat &
 *     China PSTN (200+680||100nF) AC impedance profiles with ZCAL.
 */

#ifndef _RTL9617C_FXS_SI3219X_H_
#define _RTL9617C_FXS_SI3219X_H_

#include <linux/delay.h>
#include <linux/gpio/consumer.h>

/* Si3219x SPI control bytes (ch=0 -> 0x20/0x60, ch=1 -> 0x30/0x70, bcast -> 0xa0) */
#define SI3219X_SPI_WR_BASE		0x20U
#define SI3219X_SPI_RD_BASE		0x60U
#define SI3219X_SPI_WR_BCAST		0xa0U
#define SI3219X_PER_SPI_MODE		0x0eU	/* Mode 1: CPOL=0 CPHA=1 + bits[3:2] */
#define SI3219X_SPI_DELAY_US		25U	/* 2.048 MHz ISI byte turnaround pacing */

/* Direct Registers */
#define SI3219X_REG_ID			0x00U
#define SI3219X_REG_RESET		0x01U
#define SI3219X_REG_MSTRSTAT		0x03U
#define SI3219X_REG_RAMSTAT		0x04U
#define SI3219X_REG_RAM_ADDR_HI		0x05U
#define SI3219X_REG_RAM_DATA_B0		0x06U
#define SI3219X_REG_RAM_DATA_B1		0x07U
#define SI3219X_REG_RAM_DATA_B2		0x08U
#define SI3219X_REG_RAM_DATA_B3		0x09U
#define SI3219X_REG_RAM_ADDR_LO		0x0aU
#define SI3219X_REG_PCMMODE		0x0bU
#define SI3219X_REG_PCMTXLO		0x0cU
#define SI3219X_REG_PCMTXHI		0x0dU
#define SI3219X_REG_PCMRXLO		0x0eU
#define SI3219X_REG_PCMRXHI		0x0fU
#define SI3219X_REG_IRQ0		0x11U
#define SI3219X_REG_IRQ1		0x12U
#define SI3219X_REG_IRQ2		0x13U
#define SI3219X_REG_IRQ3		0x14U
#define SI3219X_REG_IRQ4		0x15U
#define SI3219X_REG_IRQEN1		0x16U
#define SI3219X_REG_IRQEN2		0x17U
#define SI3219X_REG_IRQEN3		0x18U
#define SI3219X_REG_IRQEN4		0x19U
#define SI3219X_REG_CALR0		0x1aU
#define SI3219X_REG_CALR1		0x1bU
#define SI3219X_REG_CALR2		0x1cU
#define SI3219X_REG_CALR3		0x1dU
#define SI3219X_REG_LINEFEED		0x1eU
#define SI3219X_REG_LCRRTP		0x22U
#define SI3219X_REG_RINGCON		0x26U
#define SI3219X_REG_RINGTALO		0x27U
#define SI3219X_REG_RINGTAHI		0x28U
#define SI3219X_REG_RINGTILO		0x29U
#define SI3219X_REG_RINGTIHI		0x2aU
#define SI3219X_REG_LOOPBACK		0x2bU
#define SI3219X_REG_DIGCON		0x2cU
#define SI3219X_REG_ZSYNTH_SCALE	0x2dU
#define SI3219X_REG_DIAG1		0x2eU
#define SI3219X_REG_ENHANCE		0x2fU
#define SI3219X_REG_USERSTAT		0x42U
#define SI3219X_REG_CLKCON		0x44U
#define SI3219X_REG_AUTO		0x50U
#define SI3219X_REG_JMPEN		0x51U
#define SI3219X_REG_EXT98		0x62U
#define SI3219X_REG_USERMODE		0x7eU

/* Linefeed register (0x1e) encodings */
#define SI3219X_LF_OPEN			0x00U
#define SI3219X_LF_FWD_ACTIVE		0x01U
#define SI3219X_LF_FWD_OHT		0x02U
#define SI3219X_LF_TIP_OPEN		0x03U
#define SI3219X_LF_RINGING		0x04U
#define SI3219X_LF_REV_ACTIVE		0x05U
#define SI3219X_LF_REV_OHT		0x06U
#define SI3219X_LF_RING_OPEN		0x07U

/* Key RAM addresses */
#define SI3219X_RAM_MADC_VBAT		0x003U
#define SI3219X_RAM_SCRATCH_TEST	0x1c1U
#define SI3219X_RAM_VBATH_EXPECT	0x2ffU
#define SI3219X_RAM_VBATR_EXPECT	0x300U
#define SI3219X_RAM_IRNG_LIM		0x35cU
#define SI3219X_RAM_HVIC_FAULT		0x5dbU
#define SI3219X_RAM_DCDC_CTRL		0x602U
#define SI3219X_RAM_DCDC_STATUS		0x60fU
#define SI3219X_RAM_DCDC_POL		0x611U
#define SI3219X_RAM_DCDC_CFG613		0x613U
#define SI3219X_RAM_DCDC_CFG627		0x627U
#define SI3219X_RAM_DCDC_CFG663		0x663U

/* Voltage scale in MADC_VBAT / VBATH_EXPECT: ~1,074,000 counts/V -> 5.0 V */
#define SI3219X_VBAT_5V_COUNTS		0x0051eb82

struct si3219x_ram_entry {
	u16 addr;
	u32 val;
};

/* Forward declaration of extended PER_SPI single-byte helper in rtl9617c-fxs.c */
static int per_spi_byte_ext(struct rtl9617c_fxs *fxs, u8 tx, bool is_write,
			    u8 *rx, unsigned int delay_us, u32 spi_mode);

static inline s32 si3219x_sext29(u32 v)
{
	return ((s32)(v << 3)) >> 3;
}

/* ---------------- Low-Level Si3219x Register & RAM I/O ---------------- */

static int si3219x_write_reg(struct rtl9617c_fxs *fxs, u8 ch, u8 reg, u8 val)
{
	u8 ctrl = (ch == 0xffU) ? SI3219X_SPI_WR_BCAST :
		  (u8)(SI3219X_SPI_WR_BASE | ((ch & 1U) << 4));
	int ret;

	ret = per_spi_byte_ext(fxs, ctrl, true, NULL, SI3219X_SPI_DELAY_US,
			       SI3219X_PER_SPI_MODE);
	if (ret)
		return ret;
	ret = per_spi_byte_ext(fxs, reg, true, NULL, SI3219X_SPI_DELAY_US,
			       SI3219X_PER_SPI_MODE);
	if (ret)
		return ret;
	return per_spi_byte_ext(fxs, val, true, NULL, SI3219X_SPI_DELAY_US,
				SI3219X_PER_SPI_MODE);
}

static int si3219x_read_reg(struct rtl9617c_fxs *fxs, u8 ch, u8 reg, u8 *val)
{
	u8 ctrl = (u8)(SI3219X_SPI_RD_BASE | ((ch & 1U) << 4));
	int ret;

	ret = per_spi_byte_ext(fxs, ctrl, true, NULL, SI3219X_SPI_DELAY_US,
			       SI3219X_PER_SPI_MODE);
	if (ret)
		return ret;
	ret = per_spi_byte_ext(fxs, reg, true, NULL, SI3219X_SPI_DELAY_US,
			       SI3219X_PER_SPI_MODE);
	if (ret)
		return ret;
	return per_spi_byte_ext(fxs, 0x00, false, val, SI3219X_SPI_DELAY_US,
				SI3219X_PER_SPI_MODE);
}

static int si3219x_wait_ram_idle(struct rtl9617c_fxs *fxs, u8 ch)
{
	int retry;

	for (retry = 0; retry < 2000; retry++) {
		u8 stat = 0;
		int ret = si3219x_read_reg(fxs, ch, SI3219X_REG_RAMSTAT, &stat);

		if (ret)
			return ret;
		if (!(stat & BIT(0)))
			return 0;
		udelay(10);
	}
	return -ETIMEDOUT;
}

static int si3219x_write_ram(struct rtl9617c_fxs *fxs, u8 ch, u16 addr, u32 val)
{
	int ret;

	ret = si3219x_wait_ram_idle(fxs, ch);
	if (ret)
		return ret;

	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_RAM_ADDR_HI,
				(u8)((addr >> 3) & 0xe0U));
	if (ret)
		return ret;
	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_RAM_DATA_B0,
				(u8)((val << 3) & 0xf8U));
	if (ret)
		return ret;
	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_RAM_DATA_B1,
				(u8)((val >> 5) & 0xffU));
	if (ret)
		return ret;
	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_RAM_DATA_B2,
				(u8)((val >> 13) & 0xffU));
	if (ret)
		return ret;
	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_RAM_DATA_B3,
				(u8)((val >> 21) & 0xffU));
	if (ret)
		return ret;
	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_RAM_ADDR_LO,
				(u8)(addr & 0xffU));
	if (ret)
		return ret;

	return si3219x_wait_ram_idle(fxs, ch);
}

static int si3219x_read_ram(struct rtl9617c_fxs *fxs, u8 ch, u16 addr, u32 *val)
{
	u8 b0 = 0, b1 = 0, b2 = 0, b3 = 0;
	int ret;

	ret = si3219x_wait_ram_idle(fxs, ch);
	if (ret)
		return ret;

	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_RAM_ADDR_HI,
				(u8)((addr >> 3) & 0xe0U));
	if (ret)
		return ret;
	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_RAM_ADDR_LO,
				(u8)(addr & 0xffU));
	if (ret)
		return ret;

	ret = si3219x_wait_ram_idle(fxs, ch);
	if (ret)
		return ret;

	ret = si3219x_read_reg(fxs, ch, SI3219X_REG_RAM_DATA_B0, &b0);
	if (ret)
		return ret;
	ret = si3219x_read_reg(fxs, ch, SI3219X_REG_RAM_DATA_B1, &b1);
	if (ret)
		return ret;
	ret = si3219x_read_reg(fxs, ch, SI3219X_REG_RAM_DATA_B2, &b2);
	if (ret)
		return ret;
	ret = si3219x_read_reg(fxs, ch, SI3219X_REG_RAM_DATA_B3, &b3);
	if (ret)
		return ret;

	*val = ((u32)b0 >> 3) | ((u32)b1 << 5) | ((u32)b2 << 13) | ((u32)b3 << 21);
	return 0;
}

static int si3219x_write_ram_table(struct rtl9617c_fxs *fxs, u8 ch,
				   const struct si3219x_ram_entry *tbl,
				   size_t count)
{
	size_t i;

	for (i = 0; i < count; i++) {
		int ret = si3219x_write_ram(fxs, ch, tbl[i].addr, tbl[i].val);

		if (ret)
			return ret;
	}
	return 0;
}

/* ---------------- Open-Source Parameter Tables (X67S LCCB) ---------------- */

/*
 * General & DC-DC converter parameters (LCCB / buck-boost topology,
 * VBATH_EXPECT = ~60.0 V, VBATR_MAX = ~100.0 V).
 */
static const struct si3219x_ram_entry si3219x_gen_params[] = {
	{ 0x02f4, 0x0048d15bU },
	{ 0x02f7, 0x07feb800U },
	{ 0x02fc, 0x00083120U },
	{ 0x02ff, 0x03d70a20U },	/* VBATH_EXPECT (~60.0 V) */
	{ 0x0300, 0x06666635U },	/* VBATR_EXPECT ceiling (~100.0 V) */
	{ 0x0393, 0x0fff0000U },
	{ 0x0394, 0x01999a00U },
	{ 0x0397, 0x00f00000U },
	{ 0x0398, 0x00f00000U },
	{ 0x03ca, 0x00800000U },
	{ 0x03cd, 0x00ffffffU },
	{ 0x03ce, 0x00a18937U },
	{ 0x03cf, 0x00e49ba5U },
	{ 0x03ec, 0x01018900U },
	{ 0x03ed, 0x0080c480U },
	{ 0x03ee, 0x00000000U },
	{ 0x03ef, 0x01a00000U },
	{ 0x0604, 0x00400000U },
	{ 0x0605, 0x00400000U },
	{ 0x0606, 0x00200000U },
	{ 0x0607, 0x00400000U },
	{ 0x0612, 0x00000000U },
	{ 0x0618, 0x00200000U },
	{ 0x0632, 0x00180000U },
	{ 0x0633, 0x00100000U },
	{ 0x0634, 0x012fc000U },
	/* Fixed baseline DSP constants */
	{ 0x0215, 0x071eb851U },
	{ 0x0623, 0x00200000U },
	{ 0x0201, 0x004eddb9U },
	{ 0x0202, 0x000806d6U },
	{ 0x0204, 0x0010038dU },
	{ 0x0616, 0x00000000U },
	{ 0x02c5, 0x00106240U },
	{ 0x0205, 0x0010059fU },
	{ 0x02c4, 0x000f0000U },
	{ 0x02ee, 0x00206280U },
	/* Computed DC-DC switching & supervision limits */
	{ 0x060b, 0x00a00000U },
	{ 0x060a, 0x00500000U },
	{ 0x0609, 0x00900000U },
	{ 0x03c7, 0x03a2e8baU },
	{ 0x0370, 0x0099999aU },
	{ 0x061d, 0x00c00000U },
};

/* Narrowband 8 kHz decimator/interpolator filter table */
static const struct si3219x_ram_entry si3219x_pcm_nb_filters[] = {
	{ 0x0206, 0x03538e80U }, { 0x0207, 0x03538e80U },
	{ 0x0208, 0x01aa9100U }, { 0x0209, 0x0216d100U },
	{ 0x020a, 0x02505400U }, { 0x020b, 0x0216d100U },
	{ 0x020c, 0x02cb8100U }, { 0x020d, 0x1d7fa500U },
	{ 0x020e, 0x02cd9b00U }, { 0x020f, 0x01276d00U },
	{ 0x0210, 0x02cd9b00U }, { 0x0211, 0x02335300U },
	{ 0x0212, 0x19d5f700U },
	{ 0x0226, 0x06a71d00U }, { 0x0227, 0x06a71d00U },
	{ 0x0228, 0x01aa9100U }, { 0x0229, 0x0216d100U },
	{ 0x022a, 0x02505400U }, { 0x022b, 0x0216d100U },
	{ 0x022c, 0x02cb8100U }, { 0x022d, 0x1d7fa500U },
	{ 0x022e, 0x02cd9b00U }, { 0x022f, 0x01276d00U },
	{ 0x0230, 0x02cd9b00U }, { 0x0231, 0x02335300U },
	{ 0x0232, 0x19d5f700U },
};

/* DC Feed: 48.0 V open-circuit, 20.0 mA loop current (V_CM=43 V, V_OV=34 V) */
static const struct si3219x_ram_entry si3219x_dcfeed_48v_20ma[] = {
	{ 0x027a, 0x1c8a024cU }, { 0x027b, 0x1f909679U },
	{ 0x027c, 0x0040a0e0U }, { 0x027e, 0x1d5b21a9U },
	{ 0x027f, 0x1dd87a3eU }, { 0x0280, 0x05a38633U },	/* V_OC = 48 V */
	{ 0x0281, 0x050d2839U }, { 0x0282, 0x03fe7f0fU },
	{ 0x0283, 0x00b4f3c3U }, { 0x0284, 0x005d0fa6U },	/* I_LIM = 20 mA */
	{ 0x0285, 0x002d8d96U }, { 0x0355, 0x005b0afbU },
	{ 0x0354, 0x006d4060U }, { 0x02bd, 0x00008000U },
	{ 0x035a, 0x0048d595U }, { 0x035b, 0x003fbae2U },
	{ 0x02be, 0x00008000U }, { 0x0356, 0x000f0000U },
	{ 0x0357, 0x00080000U }, { 0x0358, 0x00140000U },
	{ 0x0359, 0x00140000U }, { 0x02ec, 0x01ba5e35U },
	{ 0x02f0, 0x0051eb85U }, { 0x02ef, 0x00418937U },
};

/* Ringing: 25 Hz sinusoidal, ~55 Vrms / 77.9 Vpk (VBATR = 82.9 V, China PSTN) */
static const struct si3219x_ram_entry si3219x_ring_25hz[] = {
	{ 0x02f3, 0x00040000U },	/* RTPER */
	{ 0x034c, 0x07e6c000U },	/* RINGFR (25.0 Hz) */
	{ 0x034d, 0x0025a3b2U },	/* RINGAMP (~77.9 Vpk / ~55 Vrms) */
	{ 0x034e, 0x00000000U },	/* RINGOF */
	{ 0x034b, 0x00000000U },	/* RINGPHAS */
	{ 0x027d, 0x15e5200eU },	/* SLOPE_RING */
	{ 0x035c, 0x006c94d7U },	/* IRNG_LIM (clamped) */
	{ 0x0350, 0x005bb14eU },	/* RTACTH */
	{ 0x034f, 0x0fffffffU },	/* RTDCTH */
	{ 0x0352, 0x00008000U },	/* RTACDB */
	{ 0x0351, 0x00008000U },	/* RTDCDB */
	{ 0x02f1, 0x0051eb82U },	/* VOV_RING_BAT (5 V) */
	{ 0x0380, 0x00000000U },	/* VOV_RING_GND */
	{ 0x0300, 0x054eaec9U },	/* VBATR_EXPECT (~82.9 V) */
	{ 0x0398, 0x01893740U },	/* DCDC_VREF_MIN_RNG */
	{ 0x02ed, 0x02a75764U },	/* VCM_RING */
	{ 0x01e2, 0x02a75764U },	/* VBAT_TRACK_MIN_RNG */
	{ 0x01e3, 0x003126e8U },	/* RING_HYST (~3 V) */
	{ 0x0618, 0x00200000U },	/* DCDC_RNGTYPE */
};

/* AC Impedance: 600-ohm flat resistive (-1 dB TX/RX gain, optimal for 56k modems) */
static const struct si3219x_ram_entry si3219x_ac_600r[] = {
	{ 0x021c, 0x07167066U }, { 0x021d, 0x000cb63dU },
	{ 0x021e, 0x00007656U }, { 0x021f, 0x1ffdacd7U },
	{ 0x0220, 0x088e0c58U },
	{ 0x0221, 0x0121f3f5U }, { 0x038a, 0x0121f3f5U },
	{ 0x0222, 0x07ef4fa0U }, { 0x0223, 0x0013f560U },
	{ 0x0224, 0x1ffde108U }, { 0x0225, 0x1ffcb440U },
	{ 0x0233, 0x0027cb00U }, { 0x0234, 0x1f8a8880U },
	{ 0x0235, 0x02801180U }, { 0x0236, 0x1f625c80U },
	{ 0x0237, 0x0314fb00U }, { 0x0238, 0x1e6b8e80U },
	{ 0x0239, 0x00c5ff00U }, { 0x023a, 0x1fc96f00U },
	{ 0x023b, 0x1ffd1200U }, { 0x023c, 0x00023c00U },
	{ 0x023d, 0x0ed29d00U }, { 0x023e, 0x192a9400U },
	{ 0x028d, 0x00810e00U }, { 0x028e, 0x1efebe80U },
	{ 0x028f, 0x00803500U }, { 0x0290, 0x0ff66d00U },
	{ 0x0291, 0x18099080U }, { 0x0292, 0x07abe580U },
	{ 0x0293, 0x18541b00U }, { 0x0294, 0x0757cb00U },
};

/* AC Impedance: China PSTN 200 ohm + 680 ohm || 100 nF (-1 dB TX/RX gain) */
static const struct si3219x_ram_entry si3219x_ac_cn[] = {
	{ 0x021c, 0x066d1b29U }, { 0x021d, 0x1fcc8de8U },
	{ 0x021e, 0x0001eabfU }, { 0x021f, 0x1ffd39fcU },
	{ 0x0220, 0x07fffd28U },
	{ 0x0221, 0x00ef3a54U }, { 0x038a, 0x00ef3a54U },
	{ 0x0222, 0x09c28518U }, { 0x0223, 0x1d1fdae0U },
	{ 0x0224, 0x0071a1d8U }, { 0x0225, 0x1fdf77e0U },
	{ 0x0233, 0x1ff15a00U }, { 0x0234, 0x005c0600U },
	{ 0x0235, 0x00828200U }, { 0x0236, 0x01b11d00U },
	{ 0x0237, 0x027bb800U }, { 0x0238, 0x1ee9f200U },
	{ 0x0239, 0x028bab80U }, { 0x023a, 0x1e57be80U },
	{ 0x023b, 0x01007580U }, { 0x023c, 0x1ef8b780U },
	{ 0x023d, 0x0556ee80U }, { 0x023e, 0x028dfb80U },
	{ 0x028d, 0x014f2c00U }, { 0x028e, 0x1c7a1180U },
	{ 0x028f, 0x02369a00U }, { 0x0290, 0x0a138100U },
	{ 0x0291, 0x1dea2280U }, { 0x0292, 0x07bb2500U },
	{ 0x0293, 0x1844db80U }, { 0x0294, 0x07764980U },
};

/* ---------------- Helpers: Reset, User Mode, Calibration, Linefeed ---------------- */

static void si3219x_hw_reset(struct rtl9617c_fxs *fxs)
{
	if (!fxs->reset_gpio)
		return;

	/*
	 * Stock aipc_module_voip_slic_reset() on active-low GPIO 98:
	 * physical HIGH 200ms -> physical LOW (reset) 200ms -> physical HIGH 250ms.
	 * With GPIO_ACTIVE_LOW in DT: logical 0 = physical HIGH, logical 1 = LOW.
	 */
	gpiod_set_value_cansleep(fxs->reset_gpio, 0);
	msleep(200);
	gpiod_set_value_cansleep(fxs->reset_gpio, 1);
	msleep(200);
	gpiod_set_value_cansleep(fxs->reset_gpio, 0);
	msleep(250);
}

static int si3219x_unlock_usermode_locked(struct rtl9617c_fxs *fxs, u8 ch)
{
	static const u8 seq[4] = { 0x02, 0x08, 0x0e, 0x00 };
	u8 um = 0;
	int i, ret;

	ret = si3219x_read_reg(fxs, ch, SI3219X_REG_USERMODE, &um);
	if (ret)
		return ret;
	if (um & BIT(0))
		return 0;

	for (i = 0; i < ARRAY_SIZE(seq); i++) {
		ret = si3219x_write_reg(fxs, ch, SI3219X_REG_USERMODE, seq[i]);
		if (ret)
			return ret;
	}
	return 0;
}

static int si3219x_calibrate_locked(struct rtl9617c_fxs *fxs, u8 ch,
				    u8 c0, u8 c1, u8 c2, u8 c3,
				    unsigned int step_ms, unsigned int max_iters)
{
	unsigned int i;
	u8 status = 0;
	int ret;

	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_CALR0, c0);
	if (ret)
		return ret;
	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_CALR1, c1);
	if (ret)
		return ret;
	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_CALR2, c2);
	if (ret)
		return ret;
	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_CALR3, c3);
	if (ret)
		return ret;

	msleep(step_ms);
	for (i = 0; i < max_iters; i++) {
		ret = si3219x_read_reg(fxs, ch, SI3219X_REG_CALR3, &status);
		if (ret)
			return ret;
		if (!(status & BIT(7)))
			return 0;
		msleep(step_ms);
	}
	return -ETIMEDOUT;
}

static int si3219x_set_linefeed_locked(struct rtl9617c_fxs *fxs, u8 ch, u8 new_lf)
{
	u8 lf = 0, auto_save = 0;
	int ret;

	new_lf &= 0x0fU;
	if (new_lf == SI3219X_LF_RINGING) {
		ret = si3219x_read_reg(fxs, ch, SI3219X_REG_LINEFEED, &lf);
		if (ret)
			return ret;
		if ((lf & 0x0fU) == SI3219X_LF_RINGING)
			return 0;
		ret = si3219x_write_reg(fxs, ch, SI3219X_REG_LINEFEED, SI3219X_LF_RINGING);
		if (!ret && ch == 0)
			fxs->last_hw_state = SI3219X_LF_RINGING;
		return ret;
	}

	/* Guard non-ringing transitions with AUTO bit 2 cleared & zero-crossing check */
	ret = si3219x_read_reg(fxs, ch, SI3219X_REG_AUTO, &auto_save);
	if (ret)
		return ret;
	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_AUTO, auto_save & ~BIT(2));
	if (ret)
		return ret;

	ret = si3219x_read_reg(fxs, ch, SI3219X_REG_LINEFEED, &lf);
	if (!ret) {
		if ((lf & 0x0fU) != SI3219X_LF_RINGING && (lf & 0xf0U) == 0x40U) {
			/* Hardware is mid zero-crossing exit from ringing (auto-ring-trip) */
			if (new_lf == (lf & 0x0fU))
				goto out_restore;
			msleep(25);
		}
		ret = si3219x_write_reg(fxs, ch, SI3219X_REG_LINEFEED, new_lf);
		if (!ret && ch == 0)
			fxs->last_hw_state = new_lf;
	}

out_restore:
	si3219x_write_reg(fxs, ch, SI3219X_REG_AUTO, auto_save);
	return ret;
}

/* ---------------- Probe, Power-Up, Power-Down & Full Init ---------------- */

static const char *si3219x_part_name(u8 part)
{
	switch (part) {
	case 4: return "Si32194";
	case 5: return "Si32192";
	case 6: return "Si32195";
	case 7: return "Si32193";
	default: return NULL;
	}
}

static int si3219x_probe_slic_locked(struct rtl9617c_fxs *fxs, u8 *out_id,
				     u8 *out_mstr, u8 *out_txhi, u32 *out_ram)
{
	u8 id = 0, part, rev, txhi = 0, mstr = 0;
	u32 ram_rb = 0;
	const char *name;
	int attempt, ret;

	for (attempt = 0; attempt < 15; attempt++) {
		ret = si3219x_read_reg(fxs, 0, SI3219X_REG_ID, &id);
		if (ret)
			return ret;

		part = (id >> 3) & 0x07U;
		rev = id & 0x07U;
		name = si3219x_part_name(part);

		/* Catch floating bus (0x00 / 0xff) via PCMTXHI write/readback */
		if (name && id != 0x00U && id != 0xffU) {
			ret = si3219x_write_reg(fxs, 0, SI3219X_REG_PCMTXHI, 0x13U);
			if (!ret) {
				msleep(5);
				ret = si3219x_read_reg(fxs, 0, SI3219X_REG_PCMTXHI, &txhi);
			}
			if (!ret && txhi == 0x13U) {
				/* Verify ISI clock / PLL lock via MSTRSTAT == 0x1f */
				si3219x_write_reg(fxs, 0, SI3219X_REG_MSTRSTAT, 0xffU);
				ret = si3219x_read_reg(fxs, 0, SI3219X_REG_MSTRSTAT, &mstr);
				if (!ret && mstr == 0x1fU) {
					/* Verify indirect RAM write/readback */
					ret = si3219x_write_ram(fxs, 0,
								SI3219X_RAM_SCRATCH_TEST,
								0x12345678U);
					if (!ret)
						ret = si3219x_read_ram(fxs, 0,
								       SI3219X_RAM_SCRATCH_TEST,
								       &ram_rb);
					if (!ret && ram_rb == 0x12345678U) {
						if (out_id)
							*out_id = id;
						if (out_mstr)
							*out_mstr = mstr;
						if (out_txhi)
							*out_txhi = txhi;
						if (out_ram)
							*out_ram = ram_rb;
						fxs->rcn = rev;
						fxs->pcn = id;
						fxs->num_ch = 1;
						fxs->chip_name = name;
						return 0;
					}
				}
			}
		}
		msleep(20);
	}

	if (out_id)
		*out_id = id;
	if (out_mstr)
		*out_mstr = mstr;
	if (out_txhi)
		*out_txhi = txhi;
	if (out_ram)
		*out_ram = ram_rb;
	return -ENODEV;
}

static int si3219x_powerup_converter_locked(struct rtl9617c_fxs *fxs, u8 ch)
{
	u8 enh = 0;
	u32 raw_exp = 0, raw_vbat = 0, dcdc_stat = 0;
	s32 vbat_exp, vbat, thresh;
	int i, ret;

	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_LINEFEED, SI3219X_LF_FWD_OHT);
	if (ret)
		return ret;
	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_LINEFEED, SI3219X_LF_OPEN);
	if (ret)
		return ret;

	ret = si3219x_read_reg(fxs, ch, SI3219X_REG_ENHANCE, &enh);
	if (ret)
		return ret;
	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_ENHANCE, enh & 0x07U);
	if (ret)
		return ret;

	/*
	 * Si32192 Rev A built-in ROM DSP erratum workaround (zero-blob):
	 * Calibration Pass 1 resets RAM 0x0604 to 0x00400000, which causes the
	 * ROM DC-DC soft-start controller to collapse 0x0604 -> 0 and stall
	 * VBAT at ~1 V when JMPEN=0. Programming RAM 0x0604 = 0x00700000 after
	 * Calibration Pass 1 enables clean LCCB soft-start to ~60 V with zero
	 * proprietary PRAM patch blobs.
	 */
	ret = si3219x_write_ram(fxs, ch, 0x0604U, 0x00700000U);
	if (ret)
		return ret;

	/* LCCB / buck-boost startup sequence (batType = 0x0c) */
	ret = si3219x_write_ram(fxs, ch, SI3219X_RAM_DCDC_CTRL, 0x00700000U);
	if (ret)
		return ret;
	ret = si3219x_write_ram(fxs, ch, SI3219X_RAM_DCDC_CFG663, 0x00000000U);
	if (ret)
		return ret;
	ret = si3219x_write_ram(fxs, ch, SI3219X_RAM_DCDC_POL, 0x00000000U);
	if (ret)
		return ret;
	ret = si3219x_write_ram(fxs, ch, SI3219X_RAM_DCDC_CFG613, 0x00100000U);
	if (ret)
		return ret;
	msleep(20);

	/* Soft-start & initial charge */
	ret = si3219x_write_ram(fxs, ch, SI3219X_RAM_DCDC_CTRL, 0x00600000U);
	if (ret)
		return ret;
	ret = si3219x_write_ram(fxs, ch, 0x0585, 0x00200000U);
	if (ret)
		return ret;
	ret = si3219x_write_ram(fxs, ch, 0x0596, 0x00200000U);
	if (ret)
		return ret;
	msleep(50);

	/* Short-circuit check: VBAT must reach at least VBATH_EXPECT / 2 (~30 V) */
	ret = si3219x_read_ram(fxs, ch, SI3219X_RAM_VBATH_EXPECT, &raw_exp);
	if (ret)
		return ret;
	ret = si3219x_read_ram(fxs, ch, SI3219X_RAM_MADC_VBAT, &raw_vbat);
	if (ret)
		return ret;

	vbat_exp = si3219x_sext29(raw_exp);
	vbat = si3219x_sext29(raw_vbat);
	if (vbat < (vbat_exp / 2)) {
		si3219x_write_ram(fxs, ch, SI3219X_RAM_DCDC_CTRL, 0x00300000U);
		si3219x_read_ram(fxs, ch, SI3219X_RAM_DCDC_STATUS, &dcdc_stat);
		dev_err(fxs->dev,
			"Si3219x DC-DC short-circuit / soft-start fault (vbat=%d exp=%d stat=0x%08x)\n",
			vbat, vbat_exp, dcdc_stat);
		return -EIO;
	}

	/* Full closed-loop regulation enable */
	ret = si3219x_write_ram(fxs, ch, SI3219X_RAM_DCDC_STATUS, 0x00000000U);
	if (ret)
		return ret;
	ret = si3219x_write_ram(fxs, ch, SI3219X_RAM_DCDC_CTRL, 0x00400000U);
	if (ret)
		return ret;
	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_ENHANCE, enh);
	if (ret)
		return ret;
	msleep(50);

	/* Poll until VBAT >= VBATH_EXPECT - 5.0 V (up to ~2.0 s) */
	thresh = vbat_exp - SI3219X_VBAT_5V_COUNTS;
	for (i = 0; i < 201; i++) {
		ret = si3219x_read_ram(fxs, ch, SI3219X_RAM_MADC_VBAT, &raw_vbat);
		if (ret)
			return ret;
		vbat = si3219x_sext29(raw_vbat);
		if (vbat >= thresh) {
			dev_info(fxs->dev, "Si3219x DC-DC ready (VBAT ~%d.%d V)\n",
				 vbat / 1074000, abs((vbat % 1074000) / 107400));
			return 0;
		}
		msleep(10);
	}

	si3219x_write_ram(fxs, ch, SI3219X_RAM_DCDC_CTRL, 0x00900000U);
	si3219x_read_ram(fxs, ch, SI3219X_RAM_DCDC_STATUS, &dcdc_stat);
	dev_err(fxs->dev,
		"Si3219x DC-DC ramp timeout (vbat=%d thresh=%d stat=0x%08x)\n",
		vbat, thresh, dcdc_stat);
	return -ETIMEDOUT;
}

static void si3219x_powerdown_converter_locked(struct rtl9617c_fxs *fxs, u8 ch)
{
	u32 ctrl = 0, raw_vbat = 0;
	int i;

	si3219x_write_reg(fxs, ch, SI3219X_REG_LINEFEED, SI3219X_LF_FWD_OHT);
	msleep(10);
	si3219x_write_reg(fxs, ch, SI3219X_REG_LINEFEED, SI3219X_LF_OPEN);
	msleep(50);

	if (si3219x_read_ram(fxs, ch, SI3219X_RAM_DCDC_CTRL, &ctrl) == 0 &&
	    (ctrl & 0x00100000U))
		return;

	si3219x_write_ram(fxs, ch, SI3219X_RAM_DCDC_CTRL, 0x00900000U);
	msleep(50);

	for (i = 0; i < 201; i++) {
		if (si3219x_read_ram(fxs, ch, SI3219X_RAM_MADC_VBAT, &raw_vbat))
			break;
		if (si3219x_sext29(raw_vbat) <= SI3219X_VBAT_5V_COUNTS)
			break;
		msleep(10);
	}
}

static int si3219x_apply_ac_profile_locked(struct rtl9617c_fxs *fxs, u8 ch,
					   enum fxs_ac_profile prof)
{
	const struct si3219x_ram_entry *tbl;
	size_t n;
	u8 scale, saved_lf = 0;
	int ret;

	if (prof == FXS_AC_CN) {
		tbl = si3219x_ac_cn;
		n = ARRAY_SIZE(si3219x_ac_cn);
		scale = 0x8eU;
	} else {
		tbl = si3219x_ac_600r;
		n = ARRAY_SIZE(si3219x_ac_600r);
		scale = 0x59U;
	}

	ret = si3219x_read_reg(fxs, ch, SI3219X_REG_LINEFEED, &saved_lf);
	if (ret)
		return ret;
	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_LINEFEED, SI3219X_LF_OPEN);
	if (ret)
		return ret;

	ret = si3219x_write_ram_table(fxs, ch, tbl, n);
	if (!ret)
		ret = si3219x_write_reg(fxs, ch, SI3219X_REG_ZSYNTH_SCALE, scale);
	if (!ret) {
		/* ZCAL: CALR1 bit 6 + CALR3 bit 7, 1 ms polling up to 500 ms */
		int cal_ret = si3219x_calibrate_locked(fxs, ch, 0x00, 0x40,
						       0x00, 0x80, 1, 500);
		if (cal_ret)
			dev_warn(fxs->dev, "Si3219x ZCAL timed out (%d), continuing\n",
				 cal_ret);
	}

	si3219x_write_reg(fxs, ch, SI3219X_REG_LINEFEED, saved_lf & 0x0fU);
	return ret;
}

static void si3219x_apply_opcond_locked(struct rtl9617c_fxs *fxs, u8 ch)
{
	u8 reg = 0;

	/* Reg 43 (LOOPBACK) bit 0 = PCM digital loopback */
	if (si3219x_read_reg(fxs, ch, SI3219X_REG_LOOPBACK, &reg) == 0) {
		reg &= ~0x11U;
		if (fxs->loopback)
			reg |= BIT(0);
		si3219x_write_reg(fxs, ch, SI3219X_REG_LOOPBACK, reg);
	}

	/* Reg 44 (DIGCON) bit 4 = HPF bypass (0 = HPF enabled, 1 = bypassed) */
	if (si3219x_read_reg(fxs, ch, SI3219X_REG_DIGCON, &reg) == 0) {
		if (fxs->highpass)
			reg &= ~BIT(4);
		else
			reg |= BIT(4);
		si3219x_write_reg(fxs, ch, SI3219X_REG_DIGCON, reg);
	}
}

static int si3219x_setup_pcm_locked(struct rtl9617c_fxs *fxs, u8 ch, u16 slot_bit)
{
	u8 reg = 0;
	int ret;

	/* TX / RX timeslot (bit-clock offset; CH0 slot 0..1 -> slot_bit = 1) */
	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_PCMTXLO, (u8)(slot_bit & 0xffU));
	if (ret)
		return ret;
	ret = si3219x_read_reg(fxs, ch, SI3219X_REG_PCMTXHI, &reg);
	if (ret)
		return ret;
	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_PCMTXHI,
				(u8)((reg & 0x10U) | ((slot_bit >> 8) & 0x03U)));
	if (ret)
		return ret;

	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_PCMRXLO, (u8)(slot_bit & 0xffU));
	if (ret)
		return ret;
	ret = si3219x_read_reg(fxs, ch, SI3219X_REG_PCMRXHI, &reg);
	if (ret)
		return ret;
	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_PCMRXHI,
				(u8)((reg & 0xfcU) | ((slot_bit >> 8) & 0x03U)));
	if (ret)
		return ret;

	/* Narrowband 8 kHz decimator/interpolator coefficients */
	ret = si3219x_write_ram_table(fxs, ch, si3219x_pcm_nb_filters,
				      ARRAY_SIZE(si3219x_pcm_nb_filters));
	if (ret)
		return ret;

	/* Clear wideband bits: DIGCON[3:2] = 0, ENHANCE[0] = 0 */
	ret = si3219x_read_reg(fxs, ch, SI3219X_REG_DIGCON, &reg);
	if (ret)
		return ret;
	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_DIGCON, reg & ~0x0cU);
	if (ret)
		return ret;

	ret = si3219x_read_reg(fxs, ch, SI3219X_REG_ENHANCE, &reg);
	if (ret)
		return ret;
	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_ENHANCE, reg & ~BIT(0));
	if (ret)
		return ret;

	/* Preset 0: 16-bit linear (3), tri-state on (bit 5), tx_edge = 0 -> 0x23 */
	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_PCMMODE, 0x23U);
	if (ret)
		return ret;
	ret = si3219x_read_reg(fxs, ch, SI3219X_REG_PCMTXHI, &reg);
	if (ret)
		return ret;
	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_PCMTXHI, reg & 0x03U);
	if (ret)
		return ret;

	/* PCMStart: set PCM_EN (bit 4) -> 0x33 */
	return si3219x_write_reg(fxs, ch, SI3219X_REG_PCMMODE, 0x33U);
}

static int si3219x_setup_ring_locked(struct rtl9617c_fxs *fxs, u8 ch)
{
	int ret;

	ret = si3219x_write_ram_table(fxs, ch, si3219x_ring_25hz,
				      ARRAY_SIZE(si3219x_ring_25hz));
	if (ret)
		return ret;

	/* Cadence timers left disabled (RINGCON=0x80); software drives 1s/4s cadence */
	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_RINGTALO, 0x80U);
	if (ret)
		return ret;
	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_RINGTAHI, 0x3eU);
	if (ret)
		return ret;
	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_RINGTILO, 0x00U);
	if (ret)
		return ret;
	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_RINGTIHI, 0x7dU);
	if (ret)
		return ret;
	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_RINGCON, 0x80U);
	if (ret)
		return ret;
	return si3219x_write_reg(fxs, ch, SI3219X_REG_USERSTAT, 0x00U);
}

static int si3219x_setup_dcfeed_locked(struct rtl9617c_fxs *fxs, u8 ch)
{
	u8 saved_lf = 0;
	int ret;

	ret = si3219x_read_reg(fxs, ch, SI3219X_REG_LINEFEED, &saved_lf);
	if (ret)
		return ret;
	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_LINEFEED, SI3219X_LF_OPEN);
	if (ret)
		return ret;

	ret = si3219x_write_ram_table(fxs, ch, si3219x_dcfeed_48v_20ma,
				      ARRAY_SIZE(si3219x_dcfeed_48v_20ma));
	si3219x_write_reg(fxs, ch, SI3219X_REG_LINEFEED, saved_lf & 0x0fU);
	return ret;
}

static int si3219x_lbcal_locked(struct rtl9617c_fxs *fxs, u8 ch)
{
	u8 orig_lf = 0, orig_enh = 0;
	int ret;

	ret = si3219x_read_reg(fxs, ch, SI3219X_REG_LINEFEED, &orig_lf);
	if (ret)
		return ret;
	ret = si3219x_read_reg(fxs, ch, SI3219X_REG_ENHANCE, &orig_enh);
	if (ret)
		return ret;

	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_ENHANCE, orig_enh & 0x07U);
	if (ret)
		return ret;
	ret = si3219x_set_linefeed_locked(fxs, ch, SI3219X_LF_FWD_ACTIVE);
	if (ret)
		goto restore;

	/* LBCal: CALR0 = 0x0f, CALR3 = 0x80, poll every 10 ms up to ~24 s */
	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_CALR0, 0x0fU);
	if (!ret)
		ret = si3219x_write_reg(fxs, ch, SI3219X_REG_CALR3, 0x80U);
	if (!ret) {
		int i;
		u8 st = 0;

		ret = -ETIMEDOUT;
		for (i = 0; i < 2410; i++) {
			msleep(10);
			if (si3219x_read_reg(fxs, ch, SI3219X_REG_CALR3, &st))
				break;
			if (!(st & BIT(7))) {
				ret = 0;
				break;
			}
		}
	}

restore:
	if (ret) {
		si3219x_write_reg(fxs, ch, SI3219X_REG_LINEFEED, SI3219X_LF_OPEN);
		si3219x_write_reg(fxs, ch, SI3219X_REG_ENHANCE, orig_enh);
	} else {
		si3219x_write_reg(fxs, ch, SI3219X_REG_LINEFEED, orig_lf & 0x0fU);
		si3219x_write_reg(fxs, ch, SI3219X_REG_ENHANCE, orig_enh);
	}
	return ret;
}

static int si3219x_configure_channel_locked(struct rtl9617c_fxs *fxs, u8 ch)
{
	u8 reg = 0, dummy = 0;
	u32 ram_val = 0;
	int ret;

	/*
	 * Zero-blob ROM DSP mode: keep JMPEN = 0 and unlock User Mode (reg 0x7e)
	 * so extended RAM (>= 0x400, including all DC-DC registers) is writable.
	 */
	ret = si3219x_unlock_usermode_locked(fxs, ch);
	if (ret)
		return ret;
	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_JMPEN, 0x00U);
	if (ret)
		return ret;

	/* GenParamUpdate(4): baseline general + DC-DC configuration */
	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_ENHANCE, 0x00U);
	if (ret)
		return ret;
	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_AUTO, 0x2fU);
	if (ret)
		return ret;
	ret = si3219x_write_ram_table(fxs, ch, si3219x_gen_params,
				      ARRAY_SIZE(si3219x_gen_params));
	if (ret)
		return ret;

	ret = si3219x_read_reg(fxs, ch, SI3219X_REG_CLKCON, &reg);
	if (ret)
		return ret;
	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_CLKCON, (u8)((reg & 0xf9U) | 0x60U));
	if (ret)
		return ret;
	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_EXT98, 0x80U);
	if (ret)
		return ret;

	ret = si3219x_read_ram(fxs, ch, SI3219X_RAM_DCDC_CFG627, &ram_val);
	if (ret)
		return ret;
	ret = si3219x_write_ram(fxs, ch, SI3219X_RAM_DCDC_CFG627, ram_val & 0x07ffffffU);
	if (ret)
		return ret;
	ret = si3219x_write_ram(fxs, ch, SI3219X_RAM_IRNG_LIM, 0x006c94d7U);
	if (ret)
		return ret;

	/* Calibration Pass 1 (MADC calibration before DC-DC power-up) */
	ret = si3219x_calibrate_locked(fxs, ch, 0x00, 0x00, 0x01, 0x80, 10, 100);
	if (ret) {
		dev_err(fxs->dev, "Si3219x calibration pass 1 failed (%d)\n", ret);
		return ret;
	}

	/* Bring up LCCB DC-DC converter (~60 V VBAT) */
	ret = si3219x_powerup_converter_locked(fxs, ch);
	if (ret)
		return ret;

	/* Calibration Pass 2 (analog offset/gain calibration after DC-DC) */
	ret = si3219x_calibrate_locked(fxs, ch, 0x00, 0xc0, 0x18, 0x80, 10, 300);
	if (ret) {
		dev_err(fxs->dev, "Si3219x calibration pass 2 failed (%d)\n", ret);
		si3219x_powerdown_converter_locked(fxs, ch);
		return ret;
	}

	/* GenParamUpdate(5): enable powersave, auto state transitions, DIAG1 */
	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_ENHANCE, 0x10U);
	if (ret)
		return ret;
	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_AUTO, 0x3fU);
	if (ret)
		return ret;
	ret = si3219x_write_reg(fxs, ch, SI3219X_REG_DIAG1, 0x04U);
	if (ret)
		return ret;

	/* Calibration Pass 3: Longitudinal Balance calibration */
	ret = si3219x_lbcal_locked(fxs, ch);
	if (ret)
		dev_warn(fxs->dev, "Si3219x LBCal did not complete (%d); continuing\n", ret);

	/* Verify MSTRSTAT after calibration */
	if (si3219x_read_reg(fxs, ch, SI3219X_REG_MSTRSTAT, &reg) == 0 && reg != 0x1fU)
		dev_warn(fxs->dev, "Si3219x MSTRSTAT=0x%02x after cal (expected 0x1f)\n", reg);

	/* PCM (16-bit linear NB, slot bit offset 1 -> SSP0 subslot 0), ring, DC feed, AC */
	ret = si3219x_setup_pcm_locked(fxs, ch, 1U);
	if (ret)
		return ret;
	ret = si3219x_setup_ring_locked(fxs, ch);
	if (ret)
		return ret;
	ret = si3219x_setup_dcfeed_locked(fxs, ch);
	if (ret)
		return ret;
	ret = si3219x_apply_ac_profile_locked(fxs, ch, fxs->ac_profile);
	if (ret)
		return ret;

	/* Post-init supervision threshold override (stock proslic_init 0xa7390) */
	ret = si3219x_write_ram(fxs, ch, 0x02ee, 0x00624f00U);
	if (ret)
		return ret;

	/* Configure IRQ masks for polled fault & ring-trip detection, then clear stale latches */
	si3219x_write_reg(fxs, ch, SI3219X_REG_IRQEN1, 0x50U);
	si3219x_write_reg(fxs, ch, SI3219X_REG_IRQEN2, 0x13U);
	si3219x_write_reg(fxs, ch, SI3219X_REG_IRQEN3, 0x03U);
	si3219x_write_reg(fxs, ch, SI3219X_REG_IRQEN4, 0x00U);
	si3219x_read_reg(fxs, ch, SI3219X_REG_IRQ1, &dummy);
	si3219x_read_reg(fxs, ch, SI3219X_REG_IRQ2, &dummy);
	si3219x_read_reg(fxs, ch, SI3219X_REG_IRQ3, &dummy);
	si3219x_read_reg(fxs, ch, SI3219X_REG_IRQ4, &dummy);

	si3219x_apply_opcond_locked(fxs, ch);
	return 0;
}

#endif /* _RTL9617C_FXS_SI3219X_H_ */
