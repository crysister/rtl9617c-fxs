/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * MaxLinear / Infineon DuSLIC-XS (PEF31001 / PEF31002) Backend for rtl9617c-fxs
 *
 * Implements native ARM64 SPI + mailbox + firmware/BBD download + calibration +
 * PCM interface + linefeed/loopback/hook control over Cortina PER_SPI + SSP0.
 *
 * Hardware & protocol verified against stock Tianyi TYFZA1 Linux kernel and
 * DSP binary:
 *   - SPI bus: Cortina PER_SPI (0x4f43290d8), 2.5 MHz, Mode 3 (CPOL=1 CPHA=1),
 *     single-byte transfers with 15 us inter-byte delay.
 *   - Framing: 0x7E write / 0xBE read; read returns a 1-byte dummy prefix
 *     (rx[0]) before big-endian u16 words (rx[1..2], rx[3..4]).
 *   - Hardware reset: active-low GPIO (TYFZA1: GPIO 98 = gpio_bank3 pin 2).
 *   - Default zero-blob operation: boots directly on PEF31001 built-in silicon
 *     Mask ROM (ARCtangent-A4, ~64 KB) with built-in open-source IB12 (12V
 *     inverting buck DC-DC) + 600-ohm AC/hybrid/ring/DC-feed parameter tables.
 *   - Optional microcode patch / custom BBD override via module parameters
 *     `dxs_fw_name` / `dxs_bbd_name` (loaded via request_firmware() if set;
 *     gracefully falls back to built-in Mask ROM and tables when absent).
 *   - PCM interface: 2.048 MHz PCLK, 8 kHz FSYNC, 16-bit linear NB,
 *     DXS_PCM_IF_Cfg = 0xc701 (nOffsetTX=7, nOffsetRX=1, nSlopeTX=0, nSlopeRX=1),
 *     CH0 tx_ts=2, rx_ts=1 -> Cortina SSP0 slots 2..3 (subslot 1 in 0x000f000f).
 */

#ifndef _RTL9617C_FXS_DXS_PEF31001_H_
#define _RTL9617C_FXS_DXS_PEF31001_H_

#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/unaligned.h>

/* DuSLIC-XS SPI opcodes & register addresses */
#define DXS_SPI_CMD_WRITE		0x7e
#define DXS_SPI_CMD_READ		0xbe

#define DXS_REG_CTRL			0x06
#define DXS_REG_STAT_CTRL		0x08
#define DXS_REG_IRQ_MASK		0x0a
#define DXS_REG_MBOX_DATA		0x14
#define DXS_REG_MBOX_STAT		0x18
#define DXS_REG_BOOT_CFG		0x20
#define DXS_REG_BOOT_STAT		0x24

/* DuSLIC-XS operating modes (DXS_TAPI_LL_ALM_Line_Mode_Set, cmd 0x0100_0704 byte[6]) */
#define DXS_OPMODE_DISCONNECT		0x00
#define DXS_OPMODE_RING			0x01
#define DXS_OPMODE_STANDBY		0x02
#define DXS_OPMODE_ACTIVE		0x03
#define DXS_OPMODE_CALIBRATE		0x06
#define DXS_OPMODE_RING_REV		0x11
#define DXS_OPMODE_POLREV		0x13

/* Outbox SDD event codes (word0 byte[3]==0x09, byte[1]==0x24, word1 & 0x1f) */
#define DXS_EVT_FAULT_OVTEMP		0x03
#define DXS_EVT_FAULT_LINE		0x04
#define DXS_EVT_OPMODE_CHANGED		0x05
#define DXS_EVT_ONHOOK			0x09
#define DXS_EVT_OFFHOOK			0x0a
#define DXS_EVT_FAULT_SSI		0x0c
#define DXS_EVT_FAULT_GND		0x0d
#define DXS_EVT_FAULT_DCDC		0x0e

/* BBD block tags */
#define DXS_BBD_TAG_HEADER		0x000a
#define DXS_BBD_TAG_CRAM		0x1001
#define DXS_BBD_TAG_RING		0x1003
#define DXS_BBD_TAG_DCFEED		0x1005
#define DXS_BBD_TAG_DCDC		0x1009
#define DXS_BBD_TAG_EXT_CRAM		0x1020

/* DXSF firmware container magic */
#define DXS_FW_MAGIC_HDR		0xd0000001U
#define DXS_FW_MAGIC_DXSF		0x44585346U	/* "DXSF" */

/* Inter-byte SPI delay for PEF31001 (stock _rtl_spi_rawWrite uses 15 us) */
#define DXS_SPI_DELAY_US		15

/* Forward declaration of low-level PER_SPI single-byte helper in rtl9617c-fxs.c */
static int per_spi_byte_delay(struct rtl9617c_fxs *fxs, u8 tx, bool is_write,
			      u8 *rx, unsigned int delay_us);

/* ---------------- Low-Level PEF31001 SPI Transactions ---------------- */

static int dxs_spi_xfer(struct rtl9617c_fxs *fxs, const u8 *tx, size_t tx_len,
			u8 *rx, size_t rx_len)
{
	size_t i;
	int ret;

	for (i = 0; i < tx_len; i++) {
		ret = per_spi_byte_delay(fxs, tx[i], true, NULL, DXS_SPI_DELAY_US);
		if (ret)
			return ret;
	}
	for (i = 0; i < rx_len; i++) {
		ret = per_spi_byte_delay(fxs, 0x00, false, &rx[i], DXS_SPI_DELAY_US);
		if (ret)
			return ret;
	}
	return 0;
}

/*
 * Write a 16-bit DuSLIC-XS register (reg != 0x14).
 * Stock DXS_RegWrite duplicates the 16-bit value into a 4-byte payload:
 *   [0x7E, reg, hi, lo, hi, lo]
 */
static int dxs_reg_write(struct rtl9617c_fxs *fxs, u8 reg, u16 val)
{
	u8 tx[6] = {
		DXS_SPI_CMD_WRITE, reg,
		(u8)(val >> 8), (u8)(val & 0xff),
		(u8)(val >> 8), (u8)(val & 0xff),
	};

	return dxs_spi_xfer(fxs, tx, sizeof(tx), NULL, 0);
}

/*
 * Read N 16-bit words from a DuSLIC-XS register (handles reg 0x14 mailbox and
 * ordinary registers identically).
 * Stock dxs_spi_read (current_slicType == 3) chunks up to 4 bytes (2 u16 words)
 * per transfer: TX [0xBE, reg], RX 10 bytes, skipping rx[0] dummy byte:
 *   word0 = (rx[1] << 8) | rx[2]
 *   word1 = (rx[3] << 8) | rx[4]
 */
static int dxs_reg_read_words(struct rtl9617c_fxs *fxs, u8 reg, u16 *out,
			      size_t n_words)
{
	u8 tx[2] = { DXS_SPI_CMD_READ, reg };
	u8 rx[10];
	size_t done = 0;

	while (done < n_words) {
		size_t chunk_words = min_t(size_t, n_words - done, 2);
		int ret;

		ret = dxs_spi_xfer(fxs, tx, sizeof(tx), rx, sizeof(rx));
		if (ret)
			return ret;

		out[done++] = ((u16)rx[1] << 8) | rx[2];
		if (chunk_words == 2)
			out[done++] = ((u16)rx[3] << 8) | rx[4];
	}
	return 0;
}

static int dxs_reg_read(struct rtl9617c_fxs *fxs, u8 reg, u16 *val)
{
	u16 pair[2] = { 0, 0 };
	int ret;

	ret = dxs_reg_read_words(fxs, reg, pair, 2);
	if (ret)
		return ret;
	*val = pair[0];
	return 0;
}

/*
 * Write N big-endian u32 words to mailbox register 0x14.
 * Stock dxs_spi_write for reg == 0x14 sends each u32 as [0x7E, 0x14, b3, b2, b1, b0].
 */
static int dxs_mbox_write_dwords(struct rtl9617c_fxs *fxs, const u32 *words,
				 size_t n_dwords)
{
	size_t i;

	for (i = 0; i < n_dwords; i++) {
		u32 w = words[i];
		u8 tx[6] = {
			DXS_SPI_CMD_WRITE, DXS_REG_MBOX_DATA,
			(u8)(w >> 24), (u8)(w >> 16),
			(u8)(w >> 8),  (u8)(w & 0xff),
		};
		int ret = dxs_spi_xfer(fxs, tx, sizeof(tx), NULL, 0);

		if (ret)
			return ret;
	}
	return 0;
}

/* ---------------- Mailbox Outbox & Command Engine ---------------- */

static int dxs_cmd_write_locked(struct rtl9617c_fxs *fxs, const u32 *cmd,
				size_t total_dwords);

static void dxs_handle_event_locked(struct rtl9617c_fxs *fxs, u32 w0, u32 w1,
				    u32 w2)
{
	u8 msg_type = (u8)(w0 >> 24);
	u8 ch = (u8)((w0 >> 16) & 0xff);
	u8 sub = (u8)((w0 >> 8) & 0xff);
	u8 evt;

	if (msg_type != 0x09)
		return;

	/*
	 * System / command error event (sub == 0xe2, e.g. 0x0900e208):
	 * Per stock DXS_outbox_handler(), firmware halts command processing
	 * until CMD_ERR_ACK (0x0600e000) is written to the inbox.
	 */
	if (sub == 0xe2) {
		u32 ack = 0x0600e000U;

		dev_warn_ratelimited(fxs->dev,
				     "PEF31001 cmd/sys error event (w0=0x%08x err=0x%08x cmd=0x%08x); sending ACK\n",
				     w0, w1, w2);
		dxs_cmd_write_locked(fxs, &ack, 1);
		return;
	}

	if (sub != 0x24)
		return;
	if (ch != 0)
		return;

	evt = (u8)(w1 & 0x1f);
	switch (evt) {
	case DXS_EVT_OPMODE_CHANGED:
		fxs->dxs_opmode_changed = true;
		break;
	case DXS_EVT_OFFHOOK:
		fxs->dxs_hook_evt = 1;
		break;
	case DXS_EVT_ONHOOK:
		fxs->dxs_hook_evt = 0;
		break;
	case DXS_EVT_FAULT_OVTEMP:
	case DXS_EVT_FAULT_LINE:
	case DXS_EVT_FAULT_SSI:
	case DXS_EVT_FAULT_GND:
	case DXS_EVT_FAULT_DCDC:
		fxs->dxs_fault_evt++;
		dev_warn_ratelimited(fxs->dev,
				     "PEF31001 SDD fault event 0x%02x (w0=0x%08x w1=0x%08x)\n",
				     evt, w0, w1);
		break;
	default:
		break;
	}
}

/*
 * Drain all pending outbox messages from reg 0x18 / reg 0x14.
 * If resp_buf != NULL, captures the first command reply (word0 bit31 == 1)
 * up to resp_max_dwords and sets *resp_dwords.
 * Any asynchronous SDD event packets (0x09/0x24) are dispatched immediately.
 */
static int dxs_drain_outbox_locked(struct rtl9617c_fxs *fxs, u32 *resp_buf,
				   size_t resp_max_dwords, size_t *resp_dwords)
{
	u16 mbox_stat = 0;
	u16 raw[128];
	u8 n_u16;
	size_t n_dw, pos = 0;
	int ret;

	ret = dxs_reg_read(fxs, DXS_REG_MBOX_STAT, &mbox_stat);
	if (ret)
		return ret;

	fxs->dxs_last_mbox_stat = mbox_stat;
	if (mbox_stat == 0x0000 || mbox_stat == 0xffff)
		return 0;

	n_u16 = (u8)(mbox_stat >> 8);
	if (n_u16 == 0)
		return 0;
	if (n_u16 & 1) {
		/* Odd half-word count: read one extra u16 or truncate safely */
		if (n_u16 > ARRAY_SIZE(raw))
			n_u16 = ARRAY_SIZE(raw);
		dxs_reg_read_words(fxs, DXS_REG_MBOX_DATA, raw, n_u16);
		return 0;
	}
	if (n_u16 > ARRAY_SIZE(raw))
		n_u16 = ARRAY_SIZE(raw);

	ret = dxs_reg_read_words(fxs, DXS_REG_MBOX_DATA, raw, n_u16);
	if (ret)
		return ret;

	n_dw = n_u16 / 2;
	dev_dbg(fxs->dev, "PEF31001 outbox: n_u16=%u raw0..3=%04x %04x %04x %04x\n",
		n_u16, raw[0], n_u16 > 1 ? raw[1] : 0,
		n_u16 > 2 ? raw[2] : 0, n_u16 > 3 ? raw[3] : 0);
	while (pos < n_dw) {
		u32 w0 = ((u32)raw[pos * 2] << 16) | raw[pos * 2 + 1];
		u8 payload_bytes = (u8)(w0 & 0xff);
		size_t pkt_dw = (payload_bytes + 4) / 4;
		u8 msg_type = (u8)(w0 >> 24);

		if (pkt_dw == 0 || pos + pkt_dw > n_dw)
			break;

		if (msg_type == 0x09) {
			u32 w1 = (pkt_dw >= 2) ?
				(((u32)raw[(pos + 1) * 2] << 16) | raw[(pos + 1) * 2 + 1]) : 0;
			u32 w2 = (pkt_dw >= 3) ?
				(((u32)raw[(pos + 2) * 2] << 16) | raw[(pos + 2) * 2 + 1]) : 0;
			dxs_handle_event_locked(fxs, w0, w1, w2);
		} else if ((msg_type & 0x80) && resp_buf && resp_dwords && *resp_dwords == 0) {
			size_t copy_dw = min(pkt_dw, resp_max_dwords);
			size_t k;

			for (k = 0; k < copy_dw; k++)
				resp_buf[k] = ((u32)raw[(pos + k) * 2] << 16) |
					      raw[(pos + k) * 2 + 1];
			*resp_dwords = copy_dw;
		}
		pos += pkt_dw;
	}
	return 0;
}

static int dxs_wait_inbox_space_locked(struct rtl9617c_fxs *fxs, size_t need_bytes)
{
	int retry;

	for (retry = 0; retry < 1000; retry++) {
		u16 stat = 0;
		size_t free_bytes;
		int ret = dxs_reg_read(fxs, DXS_REG_MBOX_STAT, &stat);

		if (ret)
			return ret;
		free_bytes = (size_t)(stat & 0x7f) << 1;
		if (free_bytes >= need_bytes)
			return 0;
		udelay(50);
	}
	return -ETIMEDOUT;
}

static int dxs_cmd_write_locked(struct rtl9617c_fxs *fxs, const u32 *cmd,
				size_t total_dwords)
{
	u32 tmp[16];
	size_t total_bytes = total_dwords * 4;
	int ret;

	if (total_dwords == 0 || total_dwords > ARRAY_SIZE(tmp))
		return -EINVAL;

	memcpy(tmp, cmd, total_bytes);
	tmp[0] &= 0x7fffffffU;	/* clear Read bit */

	ret = dxs_wait_inbox_space_locked(fxs, total_bytes);
	if (ret)
		return ret;

	return dxs_mbox_write_dwords(fxs, tmp, total_dwords);
}

static int dxs_cmd_read_locked(struct rtl9617c_fxs *fxs, u32 header,
			       u32 *resp, size_t resp_dwords)
{
	u32 hdr = header | 0x80000000U;	/* set Read bit */
	size_t got = 0;
	int retry, ret;

	/* Drain stale outbox events first */
	dxs_drain_outbox_locked(fxs, NULL, 0, NULL);

	ret = dxs_wait_inbox_space_locked(fxs, 4);
	if (ret)
		return ret;

	ret = dxs_mbox_write_dwords(fxs, &hdr, 1);
	if (ret)
		return ret;

	for (retry = 0; retry < 200; retry++) {
		ret = dxs_drain_outbox_locked(fxs, resp, resp_dwords, &got);
		if (ret)
			return ret;
		if (got > 0) {
			if (got >= resp_dwords)
				return 0;
			dev_warn(fxs->dev,
				 "PEF31001 cmd_read 0x%08x short reply (%zu/%zu dwords, w0=0x%08x)\n",
				 hdr, got, resp_dwords, resp[0]);
			return 0;
		}
		usleep_range(500, 1000);
	}
	{
		u16 st = 0;

		dxs_reg_read(fxs, DXS_REG_MBOX_STAT, &st);
		dev_err(fxs->dev, "PEF31001 cmd_read 0x%08x timeout (mbox_stat=0x%04x got=%zu)\n",
			hdr, st, got);
	}
	return -ETIMEDOUT;
}

/* ---------------- Boot, Probe, Firmware & BBD Download ---------------- */

static void dxs_hw_reset(struct rtl9617c_fxs *fxs)
{
	if (!fxs->reset_gpio)
		return;

	/*
	 * Exact stock aipc_module_voip_slic_reset() sequence on active-low GPIO 98:
	 * physical HIGH 200ms -> physical LOW (reset asserted) 200ms -> physical HIGH 50ms.
	 * Because DTS declares GPIO_ACTIVE_LOW, logical 0 = physical HIGH, logical 1 = physical LOW.
	 */
	gpiod_set_value_cansleep(fxs->reset_gpio, 0);
	msleep(200);
	gpiod_set_value_cansleep(fxs->reset_gpio, 1);
	msleep(200);
	gpiod_set_value_cansleep(fxs->reset_gpio, 0);
	msleep(50);
}

static int dxs_probe_slic_locked(struct rtl9617c_fxs *fxs, int max_retries,
				 u16 *last_rb, u8 raw_rx_out[10])
{
	u8 tx_rd[2] = { DXS_SPI_CMD_READ, DXS_REG_CTRL };
	u8 rx[10] = { 0 };
	u16 rb = 0;
	int i, ret;

	for (i = 0; i < max_retries; i++) {
		ret = dxs_reg_write(fxs, DXS_REG_CTRL, 0x0006);
		if (ret)
			return ret;
		ret = dxs_spi_xfer(fxs, tx_rd, sizeof(tx_rd), rx, sizeof(rx));
		if (ret)
			return ret;
		rb = ((u16)rx[1] << 8) | rx[2];
		if (rb == 0x0006) {
			if (last_rb)
				*last_rb = rb;
			if (raw_rx_out)
				memcpy(raw_rx_out, rx, sizeof(rx));
			return 0;
		}
		msleep(5);
	}
	if (last_rb)
		*last_rb = rb;
	if (raw_rx_out)
		memcpy(raw_rx_out, rx, sizeof(rx));
	return -ENODEV;
}

static int dxs_wait_boot_finished_locked(struct rtl9617c_fxs *fxs)
{
	int i;

	for (i = 0; i < 500; i++) {
		u16 st = 0;
		int ret = dxs_reg_read(fxs, DXS_REG_BOOT_STAT, &st);

		if (ret)
			return ret;
		if ((st & 0x00f0) != 0)
			return 0;
		msleep(2);
	}
	return -ETIMEDOUT;
}

static int dxs_reset_controller_locked(struct rtl9617c_fxs *fxs, u16 boot_cfg,
				       bool wait_boot)
{
	int ret;

	ret = dxs_reg_write(fxs, DXS_REG_BOOT_CFG, boot_cfg);
	if (ret)
		return ret;
	ret = dxs_reg_write(fxs, DXS_REG_CTRL, 0x0084);
	if (ret)
		return ret;
	if (!wait_boot)
		return 0;

	ret = dxs_wait_boot_finished_locked(fxs);
	if (ret)
		return ret;

	/* dxs_DefaultRegInit */
	ret = dxs_reg_write(fxs, DXS_REG_STAT_CTRL, 0x0801);
	if (ret)
		return ret;
	return dxs_reg_write(fxs, DXS_REG_IRQ_MASK, 0x0300);
}

static int dxs_read_fw_version_locked(struct rtl9617c_fxs *fxs, u8 *chip_rev,
				      u8 *bit40, u8 *fw_maj, u8 *fw_min, u8 *fw_step)
{
	u32 resp[4] = { 0 };
	u8 b[16];
	int ret, i;

	ret = dxs_cmd_read_locked(fxs, 0x0600e60cU, resp, 4);
	if (ret)
		return ret;

	/*
	 * Convert resp[0..3] to little-endian byte array matching ARM64 memory layout
	 * in stock DXS_ReadFwVersion (resp[0]=header, resp[1..3]=12 bytes of version info):
	 *   byte[5]  = (resp[1] >> 8)  & 0xff  (bit0 = chip sub-variant bit40)
	 *   byte[9]  = (resp[2] >> 8)  & 0xff  (FW step)
	 *   byte[10] = (resp[2] >> 16) & 0xff  (FW minor)
	 *   byte[11] = (resp[2] >> 24) & 0xff  (FW major; ROM bits[6:0] = chip_rev 1 or 2)
	 */
	for (i = 0; i < 4; i++) {
		b[i * 4 + 0] = (u8)(resp[i] & 0xff);
		b[i * 4 + 1] = (u8)((resp[i] >> 8) & 0xff);
		b[i * 4 + 2] = (u8)((resp[i] >> 16) & 0xff);
		b[i * 4 + 3] = (u8)((resp[i] >> 24) & 0xff);
	}

	if (chip_rev)
		*chip_rev = b[11] & 0x7f;
	if (bit40)
		*bit40 = b[5] & 0x01;
	if (fw_maj)
		*fw_maj = b[11];
	if (fw_min)
		*fw_min = b[10];
	if (fw_step)
		*fw_step = b[9];

	fxs->last_sig[0] = b[11];
	fxs->last_sig[1] = b[10];
	fxs->last_sig[2] = b[9];
	fxs->last_sig[3] = b[5];
	return 0;
}

static int dxs_dwld_patch_locked(struct rtl9617c_fxs *fxs, const u8 *patch,
				 size_t patch_len)
{
	u32 dwords[8];
	size_t off = 0;

	patch_len &= ~3UL;
	while (off < patch_len) {
		size_t chunk = min_t(size_t, patch_len - off, 32);
		size_t n_dw = chunk / 4;
		size_t i;
		int ret;

		for (i = 0; i < n_dw; i++)
			dwords[i] = get_unaligned_be32(patch + off + i * 4);

		ret = dxs_mbox_write_dwords(fxs, dwords, n_dw);
		if (ret)
			return ret;
		off += chunk;
	}
	return 0;
}

static int dxs_load_firmware_locked(struct rtl9617c_fxs *fxs, const char *fw_name)
{
	const struct firmware *fw = NULL;
	u8 chip_rev = 0, rom_rev = 0, bit40 = 0, maj = 0, min = 0, step = 0;
	u32 hdr[11];
	u32 rel_off = 0, img_sz = 0;
	size_t img_off = 0;
	char path_buf[96];
	int i, ret;

	/* Step 1: Boot ROM and query chip revision */
	ret = dxs_reset_controller_locked(fxs, 0x0000, true);
	if (ret) {
		dev_err(fxs->dev, "PEF31001 ROM boot timeout (%d)\n", ret);
		return ret;
	}

	ret = dxs_read_fw_version_locked(fxs, &chip_rev, &bit40, &maj, &min, &step);
	if (ret) {
		dev_err(fxs->dev, "PEF31001 ROM version read failed (%d)\n", ret);
		return ret;
	}
	rom_rev = chip_rev;
	dev_info(fxs->dev, "PEF31001 ROM detected: rev=%u sub=%u rom_ver=%u.%u.%u\n",
		 rom_rev, bit40, maj, min, step);

	/* Step 2: Optional microcode errata patch (default: stay on built-in Mask ROM) */
	if (!fw_name || !fw_name[0])
		goto use_rom;

	snprintf(path_buf, sizeof(path_buf), "dxs/%s", fw_name);
	ret = request_firmware(&fw, path_buf, fxs->dev);
	if (ret)
		ret = request_firmware(&fw, fw_name, fxs->dev);
	if (ret) {
		dev_info(fxs->dev,
			 "PEF31001 optional patch %s not found (%d); using built-in Mask ROM\n",
			 fw_name, ret);
		goto use_rom;
	}

	if (fw->size < 44) {
		dev_err(fxs->dev, "PEF31001 firmware too small (%zu B)\n", fw->size);
		ret = -EINVAL;
		goto out_rel;
	}

	for (i = 0; i < 11; i++)
		hdr[i] = get_unaligned_be32(fw->data + i * 4);

	if (hdr[0] != DXS_FW_MAGIC_HDR || hdr[2] != DXS_FW_MAGIC_DXSF ||
	    (size_t)hdr[1] != fw->size - 44U) {
		dev_err(fxs->dev, "PEF31001 invalid DXSF header (0x%08x / 0x%08x / len=%u file=%zu)\n",
			hdr[0], hdr[2], hdr[1], fw->size);
		ret = -EINVAL;
		goto out_rel;
	}

	/* DXSF image offsets in hdr[5/7/9] are relative to byte 44 (0x2c) */
	if (chip_rev == 1) {
		rel_off = hdr[5];
		img_sz = hdr[6];
	} else if (chip_rev == 2 && bit40 == 1) {
		rel_off = hdr[7];
		img_sz = (hdr[8] > 24) ? (hdr[8] - 24) : 0;
	} else if (chip_rev == 2 && bit40 == 0) {
		rel_off = hdr[9];
		img_sz = (hdr[10] > 24) ? (hdr[10] - 24) : 0;
	} else {
		dev_err(fxs->dev, "PEF31001 unsupported chip_rev=%u bit40=%u\n",
			chip_rev, bit40);
		ret = -ENOTSUPP;
		goto out_rel;
	}

	if (img_sz == 0 || (size_t)rel_off > fw->size - 44U) {
		dev_err(fxs->dev, "PEF31001 patch offset invalid (rel_off=%u sz=%u file=%zu)\n",
			rel_off, img_sz, fw->size);
		ret = -EINVAL;
		goto out_rel;
	}
	img_off = 44U + (size_t)rel_off;
	if ((size_t)img_sz > fw->size - img_off) {
		dev_err(fxs->dev, "PEF31001 patch bounds invalid (off=%zu sz=%u file=%zu)\n",
			img_off, img_sz, fw->size);
		ret = -EINVAL;
		goto out_rel;
	}

	/* Step 3: Put controller into patch-download mode (boot_cfg = 0x0003) and stream patch */
	ret = dxs_reset_controller_locked(fxs, 0x0003, false);
	if (ret)
		goto out_rel;

	ret = dxs_dwld_patch_locked(fxs, fw->data + img_off, img_sz);
	if (ret) {
		dev_err(fxs->dev, "PEF31001 patch download failed (%d)\n", ret);
		goto out_rel;
	}

	/* Step 4: Wait for patched FW boot and restore normal SPI mode */
	ret = dxs_wait_boot_finished_locked(fxs);
	if (ret) {
		dev_err(fxs->dev, "PEF31001 patched FW boot timeout (%d)\n", ret);
		goto out_rel;
	}
	ret = dxs_reg_write(fxs, DXS_REG_BOOT_CFG, 0x0000);
	if (ret)
		goto out_rel;
	ret = dxs_reg_write(fxs, DXS_REG_CTRL, 0x0006);
	if (ret)
		goto out_rel;

	ret = dxs_read_fw_version_locked(fxs, &chip_rev, &bit40, &maj, &min, &step);
	if (ret)
		goto out_rel;

	fxs->rcn = rom_rev;
	fxs->pcn = (u8)((maj << 4) | (min & 0x0f));
	fxs->dxs_fw_maj = maj;
	fxs->dxs_fw_min = min;
	fxs->dxs_fw_step = step;
	fxs->num_ch = bit40 ? 1 : 2;
	fxs->chip_name = bit40 ? "PEF31001" : "PEF31002";
	dev_info(fxs->dev, "%s patched FW running: rev=%u ch=%u fw=%u.%u.%u (patch %u B)\n",
		 fxs->chip_name, rom_rev, fxs->num_ch, maj, min, step, img_sz);

out_rel:
	release_firmware(fw);
	return ret;

use_rom:
	/* Finish DXS_FW_Start for built-in Mask ROM mode (no external PRAM binary) */
	ret = dxs_reg_write(fxs, DXS_REG_CTRL, 0x0006);
	if (ret)
		return ret;

	fxs->rcn = rom_rev;
	fxs->pcn = (u8)((maj << 4) | (min & 0x0f));
	fxs->dxs_fw_maj = maj;
	fxs->dxs_fw_min = min;
	fxs->dxs_fw_step = step;
	fxs->num_ch = bit40 ? 1 : 2;
	fxs->chip_name = bit40 ? "PEF31001" : "PEF31002";
	dev_info(fxs->dev, "%s running built-in Mask ROM: rev=%u ch=%u fw=%u.%u.%u (blob-free)\n",
		 fxs->chip_name, rom_rev, fxs->num_ch, maj, min, step);
	return 0;
}

static int dxs_fw_init_locked(struct rtl9617c_fxs *fxs)
{
	u32 caps[2] = { 0 };
	u32 cfg[2] = { 0x0600e804U, 0x0000004cU };	/* polling mode (bit0 = 0) */
	int ret;

	ret = dxs_cmd_read_locked(fxs, 0x0600e704U, caps, 2);
	if (ret)
		return ret;

	/*
	 * Channel count is already determined from version bit40 in
	 * dxs_load_firmware_locked() (matching stock DXS_TAPI_LL_FW_Init:
	 * bit40 == 1 -> PEF31001 1-ch, bit40 == 0 -> PEF31002 2-ch).
	 */
	if (fxs->num_ch == 0 || fxs->num_ch > 2)
		fxs->num_ch = 1;

	return dxs_cmd_write_locked(fxs, cfg, 2);
}

/* ---------------- BBD Block Handlers (IB12_R600.BIN) ---------------- */

static int dxs_bbd_dwld_cram_locked(struct rtl9617c_fxs *fxs, u8 ch, bool ext,
				    const u8 *payload, size_t len)
{
	u16 start_addr;
	size_t total_words, done = 0, rem;
	const u8 *data;

	if (len < 6)
		return -EINVAL;

	start_addr = get_unaligned_be16(payload);
	total_words = (len - 4) / 2;
	data = payload + 2;
	rem = total_words;

	while (rem > 0) {
		u32 cmd[8];
		u8 byte_len, cnt;
		u16 addr;
		size_t extra_bytes, i;
		u8 b0, b1;
		int ret;

		if (rem > 13) {
			cnt = 13;
			byte_len = 28;
		} else {
			/* Keep (1 sub-header u16 + cnt data u16s) a multiple of 4 bytes */
			u8 w19 = (u8)(((rem + 1) << 1) & 0xfe);

			byte_len = w19 & 0xfc;
			cnt = ((w19 >> 1) & 0x7e) - 1;
			if (cnt == 0) {
				cnt = 1;
				byte_len = 4;
			}
		}

		extra_bytes = (size_t)(cnt - 1) * 2;
		addr = (u16)(start_addr + done);
		b0 = (ext ? 0x80 : 0x00) | (u8)((addr >> 3) & 0x7f);
		b1 = (u8)(((addr & 0x07) << 5) | (cnt & 0x1f));

		memset(cmd, 0, sizeof(cmd));
		cmd[0] = (0x01U << 24) | ((u32)(ch & 0x0f) << 16) | (0x0dU << 8) | byte_len;
		cmd[1] = ((u32)b0 << 24) | ((u32)b1 << 16) |
			 ((u32)data[done * 2] << 8) | data[done * 2 + 1];

		for (i = 0; i < extra_bytes / 4; i++)
			cmd[2 + i] = get_unaligned_be32(data + (done + 1) * 2 + i * 4);

		ret = dxs_cmd_write_locked(fxs, cmd, 1 + byte_len / 4);
		if (ret)
			return ret;

		done += cnt;
		rem -= cnt;
	}
	return 0;
}

static int dxs_bbd_ring_locked(struct rtl9617c_fxs *fxs, u8 ch,
			       const u8 *p, size_t len)
{
	u32 cmd[6];

	if (len < 20)
		return -EINVAL;

	memset(cmd, 0, sizeof(cmd));
	cmd[0] = 0x01000514U | ((u32)(ch & 0x0f) << 16);
	cmd[1] = ((u32)(p[0] & 0x3f) << 24) | get_unaligned_be16(p + 2);
	cmd[2] = ((u32)get_unaligned_be16(p + 4) << 16)  | get_unaligned_be16(p + 6);
	cmd[3] = ((u32)get_unaligned_be16(p + 8) << 16)  | get_unaligned_be16(p + 10);
	cmd[4] = ((u32)get_unaligned_be16(p + 12) << 16) | get_unaligned_be16(p + 14);
	cmd[5] = get_unaligned_be16(p + 18);

	return dxs_cmd_write_locked(fxs, cmd, 6);
}

static int dxs_bbd_dcfeed_locked(struct rtl9617c_fxs *fxs, u8 ch, u16 ver,
				 const u8 *p, size_t len)
{
	u32 cmd[6];
	u32 hdr = 0x01000414U | ((u32)(ch & 0x0f) << 16);
	u32 w1_fields;
	u16 w2_hi;
	int ret;

	if (len < 20)
		return -EINVAL;

	memset(cmd, 0, sizeof(cmd));
	ret = dxs_cmd_read_locked(fxs, hdr, cmd, 6);
	if (ret)
		return ret;

	cmd[0] = hdr;
	w1_fields = ((u32)(p[0] & 0x0f) << 24) |
		    ((u32)(p[1] >> 4) << 20) |
		    ((u32)(p[2] >> 4) << 12) |
		    ((u32)(p[2] & 0x0f) << 8);
	if (ver == 3 || ver == 4)
		w1_fields |= ((u32)((p[3] >> 5) & 0x01) << 5);

	cmd[1] = (cmd[1] & 0xf00f00dfU) | w1_fields;

	w2_hi = (u16)((cmd[2] >> 16) & 0xf0f9U);
	w2_hi |= (u16)((p[4] & 0x0f) << 8);
	if (ver == 4)
		w2_hi |= (u16)(((p[5] >> 1) & 0x03) << 1);
	cmd[2] = ((u32)w2_hi << 16) | get_unaligned_be16(p + 6);

	cmd[3] = ((u32)get_unaligned_be16(p + 8) << 16) | get_unaligned_be16(p + 10);
	cmd[4] = ((u32)get_unaligned_be16(p + 12) << 16) | (cmd[4] & 0xffffU);
	cmd[5] = ((u32)get_unaligned_be16(p + 16) << 16) | get_unaligned_be16(p + 18);

	return dxs_cmd_write_locked(fxs, cmd, 6);
}

static int dxs_bbd_dcdc_locked(struct rtl9617c_fxs *fxs, u8 ch,
			       const u8 *p, size_t len)
{
	u32 cmd[3];
	u32 hdr = 0x01000c08U | ((u32)(ch & 0x0f) << 16);
	u16 w0, w1, hi;
	u8 dcdc_type;
	int ret, step;

	if (len < 8)
		return -EINVAL;

	w0 = get_unaligned_be16(p + 0);
	w1 = get_unaligned_be16(p + 2);

	memset(cmd, 0, sizeof(cmd));
	ret = dxs_cmd_read_locked(fxs, hdr, cmd, 3);
	if (ret)
		return ret;

	/*
	 * Preserve bit 3 of high u16 (bit 19 of word1) from CmdRead;
	 * keep remaining bits of w0 = (b[0] << 8) | b[1] verbatim.
	 */
	cmd[0] = hdr;
	hi = (u16)(((cmd[1] >> 16) & 0x0008U) | (w0 & 0xfff7U));
	cmd[1] = ((u32)hi << 16) | w1;
	cmd[2] = get_unaligned_be32(p + 4);

	ret = dxs_cmd_write_locked(fxs, cmd, 3);
	if (ret)
		return ret;

	/*
	 * Stock DC-DC soft-start sequence for inverting-buck / buck-boost types
	 * (hw_type in {3=IB12, 4, 7, 8}, i.e. ((type - 3) & ~5) == 0):
	 * Send CMD_SYS_CFG (0x0600_e804) 4 times with bit[1]=1 and bits[4:2] = 0..3.
	 */
	dcdc_type = (u8)(((w0 >> 4) & 0x0f) + 1);
	if (((dcdc_type - 3) & ~5U) == 0) {
		for (step = 0; step < 4; step++) {
			u32 dev_cfg[2] = {
				0x0600e804U,
				(u32)((0x4cU & ~0x1cU) | 0x02U | ((u32)step << 2)),
			};

			ret = dxs_cmd_write_locked(fxs, dev_cfg, 2);
			if (ret)
				return ret;
		}
	}
	return 0;
}

/*
 * Built-in open-source hardware parameter tables for PEF31001 with 12V Inverting
 * Buck DC-DC (IB12) and 600-ohm AC line termination (R600). Zero executable
 * code — purely numeric DSP filter coefficients, 25 Hz / 60 Vrms ring params,
 * DC feed thresholds, and IB12 switching limits.
 */
static const u16 dxs_cram_main_r600[184] = {
	0x9038, 0x1c45, 0x5ed7, 0x3757, 0xe846, 0xc3e1, 0xe5a9, 0x216b,
	0x2c1b, 0xdef5, 0xad7c, 0xffff, 0xf17e, 0xfff2, 0x9f00, 0x004c,
	0x0000, 0x7fff, 0xefc8, 0x03e0, 0xfe60, 0x0079, 0xff54, 0x001e,
	0x0077, 0xff67, 0x0078, 0xffc8, 0x3c00, 0x0001, 0x5320, 0x0001,
	0x7fff, 0x4000, 0x8000, 0x0000, 0x0e00, 0x007f, 0xbb00, 0xff80,
	0xff00, 0x007f, 0x4200, 0x006e, 0xd800, 0xff8d, 0xe900, 0x007e,
	0xf400, 0x007f, 0x1200, 0x0022, 0x4100, 0xffe8, 0xd700, 0x0033,
	0x3000, 0xffc5, 0xff00, 0x0020, 0xa700, 0xff99, 0x9800, 0x0016,
	0x7000, 0x003b, 0x8400, 0xffd0, 0xd100, 0x0046, 0x0c00, 0xffac,
	0x4e00, 0x0024, 0xa300, 0xff8d, 0xd500, 0x0014, 0x2200, 0x005e,
	0xc400, 0xffb3, 0x2000, 0x0073, 0x6900, 0xffa2, 0x8400, 0x0065,
	0x5400, 0xff8c, 0x6700, 0x005c, 0x7fff, 0xfaf2, 0xfe8f, 0x014f,
	0xfdd6, 0x00d1, 0xff35, 0x00fb, 0xff24, 0x0092, 0xffbf, 0x359a,
	0x4b09, 0x7fff, 0x9e00, 0x007f, 0x7500, 0x007b, 0xf100, 0x0024,
	0x9d00, 0xffe8, 0x7c00, 0x0037, 0x5200, 0xffc8, 0xc400, 0x0021,
	0xfa00, 0xff9b, 0xf200, 0x0014, 0x7000, 0x003b, 0x8400, 0xffd0,
	0xd100, 0x0046, 0x0c00, 0xffac, 0x4e00, 0x0024, 0xa300, 0xff8d,
	0xd500, 0x0014, 0x9600, 0x005d, 0xfd00, 0xffb3, 0xc600, 0x0072,
	0xd600, 0xffa1, 0x4200, 0x0065, 0xe500, 0xff8b, 0x7a00, 0x005c,
	0xcf00, 0x007f, 0x0000, 0x0020, 0xff84, 0x313b, 0x13e5, 0xf47f,
	0x0704, 0xfad4, 0x0378, 0xfd31, 0x01ee, 0xfe32, 0x0149, 0x0010,
	0x00c9, 0x000c, 0x0a83, 0x0034, 0x019a, 0x04cd, 0x0360, 0x7fe7,
	0x0360, 0x7f1d, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
};

static const u16 dxs_cram_ext_r600[3] = { 0x2d65, 0x7cf4, 0xc491 };

/* 25 Hz / 60.35 Vrms sinusoidal ring profile (SDD_RING_CFG, cmd 0x010c_0514) */
static const u8 dxs_ring_cfg_r600[20] = {
	0x14, 0x00, 0x03, 0x33, 0x4b, 0xbc, 0x22, 0x92, 0x00, 0x00,
	0x48, 0xb4, 0x2e, 0xe0, 0x3f, 0x1c, 0x00, 0x00, 0x4a, 0x3d,
};

/* DC feed & hook thresholds (SDD_BASIC_CFG v4, cmd 0x010c_0414) */
static const u8 dxs_basic_cfg_r600[20] = {
	0x09, 0x90, 0xb8, 0x00, 0x55, 0x28, 0x00, 0xc8, 0x33, 0x33,
	0x0a, 0x3d, 0x0c, 0xcd, 0x00, 0x00, 0x2a, 0xab, 0x20, 0x00,
};

/* IB12 (12V inverting buck) DC-DC converter config (SDD_DCDC_CFG, cmd 0x010c_0c08) */
static const u8 dxs_dcdc_cfg_ib12[8] = {
	0xc6, 0x25, 0x25, 0x80, 0x2f, 0x44, 0x1d, 0xff,
};

static int dxs_write_cram_words_locked(struct rtl9617c_fxs *fxs, u8 ch, bool ext,
				       u16 start_addr, const u16 *words,
				       size_t total_words)
{
	size_t done = 0, rem = total_words;

	while (rem > 0) {
		u32 cmd[8];
		u8 byte_len, cnt;
		u16 addr;
		size_t extra_words, i;
		u8 b0, b1;
		int ret;

		if (rem > 13) {
			cnt = 13;
			byte_len = 28;
		} else {
			u8 w19 = (u8)(((rem + 1) << 1) & 0xfe);

			byte_len = w19 & 0xfc;
			cnt = ((w19 >> 1) & 0x7e) - 1;
			if (cnt == 0) {
				cnt = 1;
				byte_len = 4;
			}
		}

		extra_words = cnt - 1;
		addr = (u16)(start_addr + done);
		b0 = (ext ? 0x80 : 0x00) | (u8)((addr >> 3) & 0x7f);
		b1 = (u8)(((addr & 0x07) << 5) | (cnt & 0x1f));

		memset(cmd, 0, sizeof(cmd));
		cmd[0] = (0x01U << 24) | ((u32)(ch & 0x0f) << 16) | (0x0dU << 8) | byte_len;
		cmd[1] = ((u32)b0 << 24) | ((u32)b1 << 16) | (u32)words[done];

		for (i = 0; i < extra_words / 2; i++)
			cmd[2 + i] = ((u32)words[done + 1 + i * 2] << 16) |
				     (u32)words[done + 2 + i * 2];

		ret = dxs_cmd_write_locked(fxs, cmd, 1 + byte_len / 4);
		if (ret)
			return ret;

		done += cnt;
		rem -= cnt;
	}
	return 0;
}

static int dxs_apply_builtin_ib12_r600_locked(struct rtl9617c_fxs *fxs, u8 ch)
{
	int ret;

	ret = dxs_write_cram_words_locked(fxs, ch, false, 0x0000,
					  dxs_cram_main_r600,
					  ARRAY_SIZE(dxs_cram_main_r600));
	if (ret) {
		dev_err(fxs->dev, "PEF31001 CRAM main write failed (%d)\n", ret);
		return ret;
	}

	ret = dxs_write_cram_words_locked(fxs, ch, true, 0x0000,
					  dxs_cram_ext_r600,
					  ARRAY_SIZE(dxs_cram_ext_r600));
	if (ret) {
		dev_err(fxs->dev, "PEF31001 CRAM ext write failed (%d)\n", ret);
		return ret;
	}

	ret = dxs_bbd_ring_locked(fxs, ch, dxs_ring_cfg_r600,
				  sizeof(dxs_ring_cfg_r600));
	if (ret) {
		dev_err(fxs->dev, "PEF31001 ring cfg failed (%d)\n", ret);
		return ret;
	}

	ret = dxs_bbd_dcfeed_locked(fxs, ch, 4, dxs_basic_cfg_r600,
				    sizeof(dxs_basic_cfg_r600));
	if (ret) {
		dev_err(fxs->dev, "PEF31001 dcfeed cfg failed (%d)\n", ret);
		return ret;
	}

	ret = dxs_bbd_dcdc_locked(fxs, ch, dxs_dcdc_cfg_ib12,
				  sizeof(dxs_dcdc_cfg_ib12));
	if (ret) {
		dev_err(fxs->dev, "PEF31001 dcdc cfg failed (%d)\n", ret);
		return ret;
	}

	dev_info(fxs->dev, "PEF31001 CH%u configured with built-in IB12/600R tables (blob-free)\n",
		 ch);
	return 0;
}

static int dxs_load_bbd_locked(struct rtl9617c_fxs *fxs, const char *bbd_name, u8 ch)
{
	const struct firmware *bbd = NULL;
	char path_buf[96];
	size_t pos = 0;
	int ret, blocks = 0;

	if (!bbd_name || !bbd_name[0])
		return dxs_apply_builtin_ib12_r600_locked(fxs, ch);

	snprintf(path_buf, sizeof(path_buf), "dxs/%s", bbd_name);
	ret = request_firmware(&bbd, path_buf, fxs->dev);
	if (ret)
		ret = request_firmware(&bbd, bbd_name, fxs->dev);
	if (ret) {
		dev_info(fxs->dev,
			 "PEF31001 optional BBD %s not found (%d); using built-in IB12/600R tables\n",
			 bbd_name, ret);
		return dxs_apply_builtin_ib12_r600_locked(fxs, ch);
	}

	while (pos + 8 <= bbd->size) {
		u16 tag = get_unaligned_be16(bbd->data + pos);
		u16 ver = get_unaligned_be16(bbd->data + pos + 2);
		u32 blen = get_unaligned_be32(bbd->data + pos + 4);
		const u8 *payload = bbd->data + pos + 8;

		pos += 8;
		if (tag == 0 && blen == 0)
			break;
		if (pos + blen > bbd->size) {
			dev_err(fxs->dev, "PEF31001 BBD truncated at tag 0x%04x\n", tag);
			ret = -EINVAL;
			goto out_rel;
		}

		switch (tag) {
		case DXS_BBD_TAG_HEADER:
			if (blen < 8 || memcmp(payload, "!bbdDXS!", 8) != 0) {
				dev_err(fxs->dev, "PEF31001 invalid BBD magic\n");
				ret = -EINVAL;
				goto out_rel;
			}
			break;
		case DXS_BBD_TAG_CRAM:
			ret = dxs_bbd_dwld_cram_locked(fxs, ch, false, payload, blen);
			if (ret)
				goto out_rel;
			blocks++;
			break;
		case DXS_BBD_TAG_EXT_CRAM:
			ret = dxs_bbd_dwld_cram_locked(fxs, ch, true, payload, blen);
			if (ret)
				goto out_rel;
			blocks++;
			break;
		case DXS_BBD_TAG_RING:
			ret = dxs_bbd_ring_locked(fxs, ch, payload, blen);
			if (ret)
				goto out_rel;
			blocks++;
			break;
		case DXS_BBD_TAG_DCFEED:
			ret = dxs_bbd_dcfeed_locked(fxs, ch, ver, payload, blen);
			if (ret)
				goto out_rel;
			blocks++;
			break;
		case DXS_BBD_TAG_DCDC:
			ret = dxs_bbd_dcdc_locked(fxs, ch, payload, blen);
			if (ret)
				goto out_rel;
			blocks++;
			break;
		default:
			break;
		}
		pos += blen;
	}

	dev_info(fxs->dev, "PEF31001 BBD %s loaded (%d blocks, %zu B)\n",
		 bbd_name, blocks, bbd->size);
	ret = 0;

out_rel:
	release_firmware(bbd);
	return ret;
}

/* ---------------- Line Control, Calibration & PCM Config ---------------- */

static int dxs_wait_opmode_evt_locked(struct rtl9617c_fxs *fxs, unsigned int timeout_ms)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(timeout_ms);

	while (time_before(jiffies, deadline)) {
		dxs_drain_outbox_locked(fxs, NULL, 0, NULL);
		if (fxs->dxs_opmode_changed)
			return 0;
		msleep(10);
	}
	return -ETIMEDOUT;
}

static int dxs_set_opmode_locked(struct rtl9617c_fxs *fxs, u8 ch, u8 opmode,
				 unsigned int wait_ms)
{
	u32 cmd[2];
	int ret;

	/* DuSLIC-XS requires STANDBY/ACTIVE before entering RING (cannot jump from DISCONNECT) */
	if (ch == 0 && opmode == DXS_OPMODE_RING &&
	    fxs->last_hw_state == DXS_OPMODE_DISCONNECT) {
		ret = dxs_set_opmode_locked(fxs, ch, DXS_OPMODE_STANDBY, 100);
		if (ret)
			return ret;
	}

	cmd[0] = 0x01000704U | ((u32)(ch & 0x0f) << 16);
	cmd[1] = (u32)opmode << 16;	/* byte[6] = opmode */

	fxs->dxs_opmode_changed = false;
	ret = dxs_cmd_write_locked(fxs, cmd, 2);
	if (ret)
		return ret;

	if (ch == 0)
		fxs->last_hw_state = opmode;
	if (wait_ms > 0)
		return dxs_wait_opmode_evt_locked(fxs, wait_ms);
	return 0;
}

static int dxs_calibrate_locked(struct rtl9617c_fxs *fxs, u8 ch)
{
	int ret;

	/* Calibration must start from DISCONNECT (0x00), then wait for opmode-changed event */
	ret = dxs_set_opmode_locked(fxs, ch, DXS_OPMODE_CALIBRATE, 5000);
	if (ret) {
		dev_warn(fxs->dev, "PEF31001 CH%u calibration wait timed out (%d), continuing\n",
			 ch, ret);
		return 0;
	}
	dev_info(fxs->dev, "PEF31001 CH%u analog calibration complete\n", ch);
	return 0;
}

static int dxs_pcm_if_cfg_locked(struct rtl9617c_fxs *fxs)
{
	u32 cmd[2] = { 0 };
	u16 hi;
	int ret;

	/*
	 * Exact stock intelInit() -> DXS_PCM_IF_Cfg() (cmd 0x0600_0004):
	 *   nOpMode=1 (slave), nDCLFreq=3 (2.048 MHz), nDoubleClk=0,
	 *   nSlopeTX=0 (rising), nSlopeRX=1 (falling),
	 *   nOffsetTX=7, nOffsetRX=1, nDrive=0, nShift=0
	 * => high u16 of cmd[1] = (old_hi & 0x3800) | 0xc701.
	 */
	ret = dxs_cmd_read_locked(fxs, 0x06000004U, cmd, 2);
	if (ret)
		return ret;

	hi = (u16)(((cmd[1] >> 16) & 0x3800U) | 0xc701U);
	cmd[0] = 0x06000004U;
	cmd[1] = ((u32)hi << 16) | (cmd[1] & 0xffffU);

	return dxs_cmd_write_locked(fxs, cmd, 2);
}

static int dxs_pcm_ch_enable_locked(struct rtl9617c_fxs *fxs, u8 ch, bool enable,
				    u8 tx_ts, u8 rx_ts)
{
	/*
	 * Exact stock intelInit() -> DXS_TAPI_LL_PCM_CH_Enable() (cmd 0x0600_0104):
	 *   byte[4] (bits[6:0])   = tx_ts (2 -> Cortina SSP0 RX slots 2..3)
	 *   byte[5] (bits[14:8])  = rx_ts (1 -> Cortina SSP0 TX slots 2..3 with ROFF=1)
	 *   byte[7] bits[6:3]     = 0 (16-bit NB linear, nCoding == 2)
	 *   byte[7] bit 7         = enable (0x80)
	 */
	u32 cmd[2] = {
		0x06000104U | ((u32)(ch & 0x0f) << 16),
		(enable ? 0x80000000U : 0U) |
		((u32)(rx_ts & 0x7f) << 8) |
		(u32)(tx_ts & 0x7f),
	};

	return dxs_cmd_write_locked(fxs, cmd, 2);
}

static int dxs_set_test_loop_locked(struct rtl9617c_fxs *fxs, u8 ch, bool enable)
{
	u32 cmd[2] = {
		0x01001e04U | ((u32)(ch & 0x0f) << 16),
		enable ? 1U : 0U,
	};

	return dxs_cmd_write_locked(fxs, cmd, 2);
}

#endif /* _RTL9617C_FXS_DXS_PEF31001_H_ */
