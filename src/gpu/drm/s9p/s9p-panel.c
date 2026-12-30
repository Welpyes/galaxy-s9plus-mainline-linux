// SPDX-License-Identifier: GPL-2.0-only
/*
 * Exynos 9810 DSIM command path and Samsung S6E3HA8 (STAR2_A3_S0) panel control.
 *
 * The bootloader leaves DSIM0 running in command mode with the panel attached. This file
 * sends DCS commands through the DSIM packet FIFOs (panel on/off, per-unit calibrated
 * gamma/brightness, the stock green-screen recovery sequence) and exposes the result as a
 * backlight device. The register sequences come from the exynos9810 boot framebuffer driver
 * (exynos9810-bootfb-core.c) of the android-mainline-exynos9810 tree by Mathias
 * Gluszczynski (kraZey) <admin@krazey.de>, split out of its fbdev ABI.
 * Adapted from android_kernel_samsung_exynos9810-mainline at 9a32b46a3ab9.
 */
#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/gpio/consumer.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>
#include <video/mipi_display.h>

#include "exynos9810-star2-mdnie.h"
#include "s9p-panel.h"
#include "s9p-dimming.h"
#include "s9p-dsu.h"

/* DSIM0 is left running by the bootloader with the panel attached. */
#define EXYNOS9810_DSIM_DPHY_STATUS 0x001c
#define EXYNOS9810_DSIM_DPHY_HS_CLK_READY BIT(10)
#define EXYNOS9810_DSIM_DPHY_CLK_STOPPED BIT(8)
#define EXYNOS9810_DSIM_CLK_CTRL 0x0020
#define EXYNOS9810_DSIM_CLK_CTRL_REQUEST_HS BIT(20)
#define EXYNOS9810_DSIM_INTSRC 0x0050
#define EXYNOS9810_DSIM_PKTHDR 0x0058
#define EXYNOS9810_DSIM_PAYLOAD 0x005c
#define EXYNOS9810_DSIM_RXFIFO 0x0060
#define EXYNOS9810_DSIM_FIFOCTRL 0x0068
#define EXYNOS9810_DSIM_INTSRC_PH_EMPTY BIT(28)
#define EXYNOS9810_DSIM_INTSRC_RX_DATA_DONE BIT(18)
#define EXYNOS9810_DSIM_FIFO_EMPTY_RX BIT(12)
#define EXYNOS9810_DSIM_FIFO_EMPTY_PH BIT(10)
#define EXYNOS9810_DSIM_FIFO_EMPTY_PL BIT(8)
#define EXYNOS9810_DSIM_FIFO_IDLE \
	(EXYNOS9810_DSIM_FIFO_EMPTY_PH | EXYNOS9810_DSIM_FIFO_EMPTY_PL)
#define EXYNOS9810_DSIM_HEADER_DATA0(_value) ((u32)(_value) << 8)
#define EXYNOS9810_DSIM_HEADER_DATA1(_value) ((u32)(_value) << 16)
#define EXYNOS9810_DSIM_HEADER_BTA BIT(24)
#define EXYNOS9810_DSIM_WRITE_TIMEOUT_US 50000
#define EXYNOS9810_DSIM_READ_TIMEOUT_US 100000
#define EXYNOS9810_DSIM_RX_FIFO_MAX_DEPTH 64
#define EXYNOS9810_DSIM_READ_RETRIES 5
#define EXYNOS9810_DSIM_RX_ERROR_MASK 0x3f3f

#define EXYNOS9810_STAR_DEFAULT_BRIGHTNESS 380 /* about 150 nits */
#define EXYNOS9810_STAR_GREENFIX_FRAME_US 16700
#define EXYNOS9810_STAR_GREENFIX_WAIT_US 126000
/* as the vendor kernel waits after each */
#define EXYNOS9810_STAR_SLEEP_IN_MS 100
#define EXYNOS9810_STAR_SLEEP_OUT_MS 10
#define EXYNOS9810_STAR_RESET_US 10000
#define EXYNOS9810_STAR_RESET_DONE_US 10000
#define EXYNOS9810_STAR_READY_US 20000
#define EXYNOS9810_STAR_START_TRIES 3

static const u8 s9p_panel_key1_enable[] = { 0x9f, 0xa5, 0xa5 };
static const u8 s9p_panel_key1_disable[] = { 0x9f, 0x5a, 0x5a };
static const u8 s9p_panel_key2_enable[] = { 0xf0, 0x5a, 0x5a };
static const u8 s9p_panel_key2_disable[] = { 0xf0, 0xa5, 0xa5 };
static const u8 s9p_panel_key3_enable[] = { 0xfc, 0x5a, 0x5a };
static const u8 s9p_panel_key3_disable[] = { 0xfc, 0xa5, 0xa5 };

struct s9p_panel {
	struct device *dev;
	void __iomem *dsim;
	struct gpio_desc *reset;
	/* high while the panel makes its voltages */
	struct gpio_desc *ready;
	struct exynos9810_star_panel panel;
	/* wanted, and what the panel was last given (-1 when unknown) */
	unsigned int panel_brightness;
	int written_brightness;
	struct work_struct brightness_work;
	bool backlight_blank;
	bool panel_enabled;
	bool asleep;
	const struct s9p_dsu_mode *mode;
	u32 panel_id;
	ktime_t sleep_time;
	bool panel_greenfix;
	/* Serializes DSIM command packets and the panel state. */
	struct mutex lock;
};

static int s9p_panel_dsim_wait_idle(struct s9p_panel *pan)
{
	void __iomem *fifoctrl = pan->dsim + EXYNOS9810_DSIM_FIFOCTRL;
	u32 value;

	return readl_poll_timeout(fifoctrl, value,
				  (value & EXYNOS9810_DSIM_FIFO_IDLE) ==
					  EXYNOS9810_DSIM_FIFO_IDLE,
				  10, EXYNOS9810_DSIM_WRITE_TIMEOUT_US);
}

static int s9p_panel_dsim_write_header(struct s9p_panel *pan, u8 type, u8 data0,
				       u8 data1, bool bus_turnaround)
{
	u32 header;
	int ret;

	ret = s9p_panel_dsim_wait_idle(pan);
	if (ret)
		return ret;

	header = type | EXYNOS9810_DSIM_HEADER_DATA0(data0) |
		 EXYNOS9810_DSIM_HEADER_DATA1(data1);
	if (bus_turnaround)
		header |= EXYNOS9810_DSIM_HEADER_BTA;

	writel(EXYNOS9810_DSIM_INTSRC_PH_EMPTY,
	       pan->dsim + EXYNOS9810_DSIM_INTSRC);
	writel(header, pan->dsim + EXYNOS9810_DSIM_PKTHDR);

	return s9p_panel_dsim_wait_idle(pan);
}

static int s9p_panel_dsim_write_long(struct s9p_panel *pan, u8 type,
				     const u8 *data, size_t len)
{
	size_t offset;
	u32 header;
	int ret;

	ret = s9p_panel_dsim_wait_idle(pan);
	if (ret)
		return ret;

	writel(EXYNOS9810_DSIM_INTSRC_PH_EMPTY,
	       pan->dsim + EXYNOS9810_DSIM_INTSRC);
	for (offset = 0; offset < len; offset += sizeof(u32)) {
		size_t count = min_t(size_t, sizeof(u32), len - offset);
		u32 payload = 0;
		size_t index;

		for (index = 0; index < count; index++)
			payload |= (u32)data[offset + index] << (index * 8);
		writel(payload, pan->dsim + EXYNOS9810_DSIM_PAYLOAD);
	}

	header = type | EXYNOS9810_DSIM_HEADER_DATA0(len & 0xff) |
		 EXYNOS9810_DSIM_HEADER_DATA1((len >> 8) & 0xff);
	writel(header, pan->dsim + EXYNOS9810_DSIM_PKTHDR);

	return s9p_panel_dsim_wait_idle(pan);
}

static int s9p_panel_dsim_write(struct s9p_panel *pan, const u8 *data,
				size_t len)
{
	if (!data || !len || len > U16_MAX)
		return -EINVAL;

	if (len == 1)
		return s9p_panel_dsim_write_header(
			pan, MIPI_DSI_DCS_SHORT_WRITE, data[0], 0, false);

	return s9p_panel_dsim_write_long(pan, MIPI_DSI_DCS_LONG_WRITE, data,
					 len);
}

static int s9p_panel_dsim_write_gpara(struct s9p_panel *pan, u8 offset)
{
	return s9p_panel_dsim_write_header(pan, MIPI_DSI_DCS_SHORT_WRITE_PARAM,
					   0xb0, offset, false);
}

static int s9p_panel_dsim_drain_rx(struct s9p_panel *pan)
{
	unsigned int depth;

	for (depth = 0; depth < EXYNOS9810_DSIM_RX_FIFO_MAX_DEPTH; depth++) {
		if (readl(pan->dsim + EXYNOS9810_DSIM_FIFOCTRL) &
		    EXYNOS9810_DSIM_FIFO_EMPTY_RX)
			return 0;
		readl(pan->dsim + EXYNOS9810_DSIM_RXFIFO);
	}

	return -EOVERFLOW;
}

struct s9p_panel_dsim_read_trace {
	u32 interrupt;
	u32 fifoctrl;
	u32 response;
	u32 response_size;
};

static int s9p_panel_dsim_read(struct s9p_panel *pan, u8 command, u8 *buffer,
			       size_t count,
			       struct s9p_panel_dsim_read_trace *trace)
{
	u32 response_size;
	u32 interrupt;
	u32 payload;
	u32 word;
	unsigned int depth = 0;
	unsigned int index;
	unsigned int offset;
	int response = -ENODATA;
	int ret;

	if (!buffer || !count || count > U16_MAX)
		return -EINVAL;
	if (trace)
		*trace = (struct s9p_panel_dsim_read_trace){};

	ret = s9p_panel_dsim_drain_rx(pan);
	if (ret)
		return ret;

	writel(EXYNOS9810_DSIM_INTSRC_RX_DATA_DONE,
	       pan->dsim + EXYNOS9810_DSIM_INTSRC);
	ret = s9p_panel_dsim_write_header(
		pan, MIPI_DSI_SET_MAXIMUM_RETURN_PACKET_SIZE, count & 0xff,
		(count >> 8) & 0xff, false);
	if (ret)
		goto clear_interrupt;

	ret = s9p_panel_dsim_write_header(pan, MIPI_DSI_DCS_READ, command, 0,
					  true);
	if (ret)
		goto clear_interrupt;

	ret = readl_poll_timeout_atomic(
		pan->dsim + EXYNOS9810_DSIM_INTSRC, interrupt,
		interrupt & EXYNOS9810_DSIM_INTSRC_RX_DATA_DONE, 10,
		EXYNOS9810_DSIM_READ_TIMEOUT_US);
	if (ret)
		goto drain_fifo;

	while (!(readl(pan->dsim + EXYNOS9810_DSIM_FIFOCTRL) &
		 EXYNOS9810_DSIM_FIFO_EMPTY_RX)) {
		if (depth >= EXYNOS9810_DSIM_RX_FIFO_MAX_DEPTH) {
			ret = -EOVERFLOW;
			goto clear_interrupt;
		}
		depth++;

		word = readl(pan->dsim + EXYNOS9810_DSIM_RXFIFO);
		if (trace && (word & 0xff) != MIPI_DSI_RX_END_OF_TRANSMISSION)
			trace->response = word;
		switch (word & 0xff) {
		case MIPI_DSI_RX_ACKNOWLEDGE_AND_ERROR_REPORT:
			if ((word >> 8) & EXYNOS9810_DSIM_RX_ERROR_MASK) {
				ret = -EIO;
				goto drain_fifo;
			}
			break;
		case MIPI_DSI_RX_END_OF_TRANSMISSION:
			break;
		case MIPI_DSI_RX_DCS_SHORT_READ_RESPONSE_1BYTE:
		case MIPI_DSI_RX_GENERIC_SHORT_READ_RESPONSE_1BYTE:
			response_size = 1;
			goto copy_short_response;
		case MIPI_DSI_RX_DCS_SHORT_READ_RESPONSE_2BYTE:
		case MIPI_DSI_RX_GENERIC_SHORT_READ_RESPONSE_2BYTE:
			response_size = 2;
copy_short_response:
			if (trace)
				trace->response_size = response_size;
			if (response >= 0) {
				ret = -EPROTO;
				goto drain_fifo;
			}
			if (response_size > count) {
				ret = -EMSGSIZE;
				goto drain_fifo;
			}
			for (index = 0; index < response_size; index++)
				buffer[index] = (word >> (8 + index * 8)) &
						0xff;
			response = response_size;
			break;
		case MIPI_DSI_RX_DCS_LONG_READ_RESPONSE:
		case MIPI_DSI_RX_GENERIC_LONG_READ_RESPONSE:
			if (response >= 0) {
				ret = -EPROTO;
				goto drain_fifo;
			}
			response_size = (word >> 8) & 0xffff;
			if (trace)
				trace->response_size = response_size;
			for (offset = 0; offset < response_size;
			     offset += sizeof(u32)) {
				if (readl(pan->dsim +
					  EXYNOS9810_DSIM_FIFOCTRL) &
				    EXYNOS9810_DSIM_FIFO_EMPTY_RX) {
					ret = -EPROTO;
					goto clear_interrupt;
				}
				if (depth >=
				    EXYNOS9810_DSIM_RX_FIFO_MAX_DEPTH) {
					ret = -EPROTO;
					goto clear_interrupt;
				}
				depth++;
				payload = readl(pan->dsim +
						EXYNOS9810_DSIM_RXFIFO);
				if (response_size > count)
					continue;
				for (index = 0;
				     index < min_t(u32, sizeof(u32),
						   response_size - offset);
				     index++)
					buffer[offset + index] =
						(payload >> (index * 8)) & 0xff;
			}
			if (response_size > count) {
				ret = -EMSGSIZE;
				goto drain_fifo;
			}
			response = response_size;
			break;
		default:
			ret = -EPROTO;
			goto drain_fifo;
		}
	}

	ret = response;
	goto clear_interrupt;

drain_fifo:
	s9p_panel_dsim_drain_rx(pan);
clear_interrupt:
	if (trace) {
		trace->interrupt = readl(pan->dsim + EXYNOS9810_DSIM_INTSRC);
		trace->fifoctrl = readl(pan->dsim + EXYNOS9810_DSIM_FIFOCTRL);
	}
	writel(EXYNOS9810_DSIM_INTSRC_RX_DATA_DONE,
	       pan->dsim + EXYNOS9810_DSIM_INTSRC);
	return ret;
}

static int s9p_panel_dsim_read_panel(struct s9p_panel *pan, u8 command,
				     u8 offset, u8 *buffer, size_t count)
{
	struct s9p_panel_dsim_read_trace trace = {};
	int ret = -EIO;
	int attempt;

	for (attempt = 0; attempt < EXYNOS9810_DSIM_READ_RETRIES; attempt++) {
		trace = (struct s9p_panel_dsim_read_trace){};
		if (offset) {
			ret = s9p_panel_dsim_write_gpara(pan, offset);
			if (ret)
				continue;
		}

		ret = s9p_panel_dsim_read(pan, command, buffer, count, &trace);
		if (ret == (int)count)
			return ret;
	}

	dev_warn(pan->dev,
		 "STAR panel 0x%02x+%u read failed: %d/%zu after %d attempts\n",
		 command, offset, ret, count, EXYNOS9810_DSIM_READ_RETRIES);
	dev_warn(pan->dev,
		 "DSIM read rx=%#010x size=%u intsrc=%#010x fifo=%#010x\n",
		 trace.response, trace.response_size, trace.interrupt,
		 trace.fifoctrl);

	return ret < 0 ? ret : -EIO;
}

static int s9p_panel_disable_calibration_keys(struct s9p_panel *pan)
{
	int current_ret;
	int ret = 0;

	current_ret = s9p_panel_dsim_write(pan, s9p_panel_key3_disable,
					   ARRAY_SIZE(s9p_panel_key3_disable));
	if (current_ret)
		ret = current_ret;
	current_ret = s9p_panel_dsim_write(pan, s9p_panel_key2_disable,
					   ARRAY_SIZE(s9p_panel_key2_disable));
	if (!ret && current_ret)
		ret = current_ret;
	current_ret = s9p_panel_dsim_write(pan, s9p_panel_key1_disable,
					   ARRAY_SIZE(s9p_panel_key1_disable));
	if (!ret && current_ret)
		ret = current_ret;

	return ret;
}

static int s9p_panel_calibrate_panel(struct s9p_panel *pan)
{
	u8 mtp[EXYNOS9810_STAR_MTP_LEN];
	u8 id[3];
	u8 elvss_temp;
	int disable_ret;
	int ret;

	ret = s9p_panel_dsim_write(pan, s9p_panel_key1_enable,
				   ARRAY_SIZE(s9p_panel_key1_enable));
	if (ret)
		goto disable_keys;
	ret = s9p_panel_dsim_write(pan, s9p_panel_key2_enable,
				   ARRAY_SIZE(s9p_panel_key2_enable));
	if (ret)
		goto disable_keys;
	ret = s9p_panel_dsim_write(pan, s9p_panel_key3_enable,
				   ARRAY_SIZE(s9p_panel_key3_enable));
	if (ret)
		goto disable_keys;

	ret = s9p_panel_dsim_read_panel(pan, 0xc8, 0, mtp, sizeof(mtp));
	if (ret < 0)
		goto disable_keys;

	ret = s9p_panel_dsim_read_panel(pan, 0xb5, 22, &elvss_temp,
					sizeof(elvss_temp));
	if (ret < 0)
		goto disable_keys;

	/* without an ID, take the default version of the panel */
	if (s9p_panel_dsim_read_panel(pan, 0x04, 0, id, sizeof(id)) == sizeof(id)) {
		pan->panel_id = id[0] << 16 | id[1] << 8 | id[2];
		dev_info(pan->dev, "panel ID %*phN\n", (int)sizeof(id), id);
	}
	ret = 0;
disable_keys:
	disable_ret = s9p_panel_disable_calibration_keys(pan);
	if (!ret)
		ret = disable_ret;
	if (ret)
		return ret;

	return exynos9810_star_panel_calibrate(&pan->panel, mtp, sizeof(mtp),
					       elvss_temp);
}

static int s9p_panel_dsim_write_offset(struct s9p_panel *pan, u8 offset,
				       const u8 *data, size_t len)
{
	int ret;

	ret = s9p_panel_dsim_write_gpara(pan, offset);
	if (ret)
		return ret;

	return s9p_panel_dsim_write(pan, data, len);
}

static int s9p_panel_write_brightness_locked(struct s9p_panel *pan,
					     unsigned int brightness)
{
	static const u8 acl_control[] = {
		0xb4, 0x00, 0x44, 0x80, 0x65, 0x26, 0x00,
	};
	static const u8 acl_dim[] = { 0xb4, 0x20 };
	static const u8 acl_off[] = { 0x55, 0x00 };
	static const u8 irc_on[] = { 0xb8, 0x15 };
	static const u8 poc_comp1[] = {
		0xb1, 0x01, 0xaf, 0x54, 0x68, 0xcc,
		0x78, 0x30, 0xcc, 0x64, 0xff,
	};
	static const u8 gamma_update[] = { 0xf7, 0x03 };
	struct exynos9810_star_setting setting;
	u8 gamma[EXYNOS9810_STAR_GAMMA_LEN + 1] = { 0xca };
	u8 aor[] = { 0xb1, 0x00, 0x00 };
	u8 tset[] = { 0xb5, 0x19, 0x00, 0x00 };
	u8 elvss_temp[] = { 0xb5, pan->panel.elvss_temp };
	u8 vgh_vint[] = { 0xf4, 0xeb, 0x00 };
	u8 irc[1 + EXYNOS9810_STAR_IRC_FIXED_LEN + 9] = { 0xb8 };
	u8 poc_comp2[] = { 0xb8, 0x00, 0x00 };
	int disable_ret;
	unsigned int index;
	int ret;

	ret = exynos9810_star_panel_get_setting(&pan->panel, brightness,
						&setting);
	if (ret)
		return ret;

	memcpy(&gamma[1], setting.gamma, EXYNOS9810_STAR_GAMMA_LEN);
	aor[1] = setting.aor[0];
	aor[2] = setting.aor[1];
	tset[2] = setting.mps;
	tset[3] = setting.elvss;
	vgh_vint[2] = setting.vint;
	memcpy(&irc[1], setting.irc_fixed, EXYNOS9810_STAR_IRC_FIXED_LEN);
	for (index = 0; index < 3; index++) {
		irc[9 + index * 3] = setting.irc[index];
		irc[10 + index * 3] = setting.irc[index];
		irc[11 + index * 3] = setting.irc[index];
	}
	poc_comp2[1] = setting.poc >> 8;
	poc_comp2[2] = setting.poc;

	ret = s9p_panel_dsim_write(pan, s9p_panel_key2_enable,
				   ARRAY_SIZE(s9p_panel_key2_enable));
	if (ret)
		return ret;

	ret = s9p_panel_dsim_write(pan, gamma, sizeof(gamma));
	if (ret)
		goto disable_key;
	ret = s9p_panel_dsim_write(pan, aor, sizeof(aor));
	if (ret)
		goto disable_key;
	ret = s9p_panel_dsim_write(pan, tset, sizeof(tset));
	if (ret)
		goto disable_key;
	ret = s9p_panel_dsim_write_offset(pan, 22, elvss_temp,
					  sizeof(elvss_temp));
	if (ret)
		goto disable_key;
	ret = s9p_panel_dsim_write(pan, vgh_vint, sizeof(vgh_vint));
	if (ret)
		goto disable_key;
	ret = s9p_panel_dsim_write(pan, acl_control, sizeof(acl_control));
	if (ret)
		goto disable_key;
	ret = s9p_panel_dsim_write_offset(pan, 0x0f, acl_dim, sizeof(acl_dim));
	if (ret)
		goto disable_key;
	ret = s9p_panel_dsim_write(pan, acl_off, sizeof(acl_off));
	if (ret)
		goto disable_key;
	ret = s9p_panel_dsim_write_offset(pan, 0x12, irc, sizeof(irc));
	if (ret)
		goto disable_key;
	ret = s9p_panel_dsim_write(pan, irc_on, sizeof(irc_on));
	if (ret)
		goto disable_key;
	ret = s9p_panel_dsim_write_offset(pan, 0x06, poc_comp1,
					  sizeof(poc_comp1));
	if (ret)
		goto disable_key;
	ret = s9p_panel_dsim_write_offset(pan, 0x53, poc_comp2,
					  sizeof(poc_comp2));
	if (ret)
		goto disable_key;
	ret = s9p_panel_dsim_write(pan, gamma_update, sizeof(gamma_update));

disable_key:
	disable_ret = s9p_panel_dsim_write(pan, s9p_panel_key2_disable,
					   ARRAY_SIZE(s9p_panel_key2_disable));
	if (!ret)
		ret = disable_ret;
	pan->written_brightness = ret ? -1 : (int)brightness;

	return ret;
}

/* Coalesce consecutive slider updates without delaying a page flip. The
 * worker never dereferences the backlight device during unregistration.
 */
static void s9p_panel_brightness_work(struct work_struct *work)
{
	struct s9p_panel *pan =
		container_of(work, struct s9p_panel, brightness_work);
	unsigned int brightness;
	int ret = 0;

	mutex_lock(&pan->lock);
	brightness = READ_ONCE(pan->panel_brightness);
	if (s9p_panel_dcs_enabled() && pan->panel_enabled && !pan->asleep &&
	    !READ_ONCE(pan->backlight_blank) &&
	    pan->written_brightness != (int)brightness)
		ret = s9p_panel_write_brightness_locked(pan, brightness);
	mutex_unlock(&pan->lock);
	if (ret)
		dev_warn_ratelimited(pan->dev, "brightness update failed: %d\n",
				     ret);
}

static int s9p_panel_backlight_update_status(struct backlight_device *backlight)
{
	struct s9p_panel *pan = bl_get_data(backlight);

	WRITE_ONCE(pan->panel_brightness, backlight->props.brightness);
	WRITE_ONCE(pan->backlight_blank, backlight_is_blank(backlight));
	queue_work(system_dfl_wq, &pan->brightness_work);
	return 0;
}

static void s9p_panel_cancel_brightness(void *data)
{
	struct s9p_panel *pan = data;

	cancel_work_sync(&pan->brightness_work);
}

static int
s9p_panel_backlight_get_brightness(struct backlight_device *backlight)
{
	struct s9p_panel *pan = bl_get_data(backlight);

	return READ_ONCE(pan->panel_brightness);
}

static const struct backlight_ops s9p_panel_backlight_ops = {
	.update_status = s9p_panel_backlight_update_status,
	.get_brightness = s9p_panel_backlight_get_brightness,
};

static ssize_t fix_green_screen_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	struct s9p_panel *pan = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", READ_ONCE(pan->panel_greenfix));
}

static ssize_t fix_green_screen_store(struct device *dev,
				      struct device_attribute *attr,
				      const char *buf, size_t count)
{
	struct s9p_panel *pan = dev_get_drvdata(dev);
	bool enabled;
	int ret;

	ret = kstrtobool(buf, &enabled);
	if (ret)
		return ret;

	WRITE_ONCE(pan->panel_greenfix, enabled);
	return count;
}
static DEVICE_ATTR_RW(fix_green_screen);

static int s9p_panel_register_backlight(struct s9p_panel *pan)
{
	struct backlight_properties properties = {
		.type = BACKLIGHT_RAW,
		.brightness = EXYNOS9810_STAR_DEFAULT_BRIGHTNESS,
		.max_brightness = EXYNOS9810_STAR_MAX_BRIGHTNESS,
		.scale = BACKLIGHT_SCALE_LINEAR,
	};
	struct backlight_device *backlight;
	int ret;

	if (!pan->panel.calibrated)
		return -ENODEV;

	/* before the backlight, so that nothing queues it afterwards */
	ret = devm_add_action_or_reset(pan->dev, s9p_panel_cancel_brightness,
				       pan);
	if (ret)
		return ret;
	pan->panel_brightness = properties.brightness;
	backlight = devm_backlight_device_register(pan->dev, "panel", pan->dev,
						   pan,
						   &s9p_panel_backlight_ops,
						   &properties);
	if (IS_ERR(backlight))
		return PTR_ERR(backlight);

	ret = device_create_file(&backlight->dev, &dev_attr_fix_green_screen);
	if (ret)
		dev_warn(pan->dev, "cannot create fix_green_screen: %d\n", ret);
	dev_info(pan->dev, "calibrated STAR panel backlight registered\n");
	return 0;
}

static int s9p_panel_disable_panel_key(struct s9p_panel *pan, const u8 *key,
				       size_t key_len, int ret)
{
	int disable_ret;

	disable_ret = s9p_panel_dsim_write(pan, key, key_len);
	if (!ret)
		ret = disable_ret;

	return ret;
}

static int s9p_panel_green_screen_recovery_locked(struct s9p_panel *pan)
{
	static const u8 lpm_aor[] = { 0xb1, 0x0b, 0x74 };
	static const u8 gamma_update[] = { 0xf7, 0x03 };
	static const u8 lpm_nit[] = {
		0xbb, 0x07, 0x0c, 0xbb, 0x4f, 0x4f, 0x84,
	};
	static const u8 avs_on[] = { 0xfd, 0x03 };
	static const u8 lpm_mode[] = { 0x53, 0x03 };
	static const u8 avc2_off[] = {
		0xf4, 0xeb, 0x23, 0x0b, 0x17, 0x8a,
	};
	static const u8 lpm_off[] = { 0xbb, 0x03 };
	static const u8 avc2_on[] = {
		0xf4, 0xeb, 0x23, 0x0b, 0x17, 0xca,
	};
	static const u8 exit_alpm[] = { 0x53, 0x00 };
	int entry_ret;
	int ret;

	/* Match the stock STAR_A3_S0 ALPM entry sequence. */
	ret = s9p_panel_dsim_write(pan, s9p_panel_key2_enable,
				   ARRAY_SIZE(s9p_panel_key2_enable));
	if (ret)
		return ret;

	ret = s9p_panel_dsim_write(pan, lpm_aor, sizeof(lpm_aor));
	if (!ret)
		ret = s9p_panel_dsim_write(pan, gamma_update,
					   sizeof(gamma_update));
	ret = s9p_panel_disable_panel_key(pan, s9p_panel_key2_disable,
					  ARRAY_SIZE(s9p_panel_key2_disable),
					  ret);
	if (ret)
		return ret;

	usleep_range(EXYNOS9810_STAR_GREENFIX_FRAME_US,
		     EXYNOS9810_STAR_GREENFIX_FRAME_US + 10);

	ret = s9p_panel_dsim_write(pan, s9p_panel_key2_enable,
				   ARRAY_SIZE(s9p_panel_key2_enable));
	if (ret)
		return ret;

	ret = s9p_panel_dsim_write(pan, lpm_nit, sizeof(lpm_nit));
	if (!ret) {
		ret = s9p_panel_dsim_write(pan, s9p_panel_key3_enable,
					   ARRAY_SIZE(s9p_panel_key3_enable));
		if (!ret) {
			ret = s9p_panel_dsim_write_offset(pan, 0x2b, avs_on,
							  sizeof(avs_on));
			ret = s9p_panel_disable_panel_key(
				pan, s9p_panel_key3_disable,
				ARRAY_SIZE(s9p_panel_key3_disable), ret);
		}
	}
	if (!ret)
		ret = s9p_panel_dsim_write(pan, lpm_mode, sizeof(lpm_mode));
	if (!ret)
		ret = s9p_panel_dsim_write(pan, avc2_off, sizeof(avc2_off));
	if (!ret)
		ret = s9p_panel_dsim_write(pan, gamma_update,
					   sizeof(gamma_update));
	ret = s9p_panel_disable_panel_key(pan, s9p_panel_key2_disable,
					  ARRAY_SIZE(s9p_panel_key2_disable),
					  ret);
	/* A failed write may still have switched the panel to ALPM. */
	entry_ret = ret;

	usleep_range(EXYNOS9810_STAR_GREENFIX_WAIT_US,
		     EXYNOS9810_STAR_GREENFIX_WAIT_US + 10);

	/* Match the stock STAR_A3_S0 ALPM exit sequence. */
	ret = s9p_panel_dsim_write(pan, s9p_panel_key2_enable,
				   ARRAY_SIZE(s9p_panel_key2_enable));
	if (ret)
		return ret;

	ret = s9p_panel_dsim_write(pan, lpm_off, sizeof(lpm_off));
	if (!ret)
		ret = s9p_panel_dsim_write(pan, avc2_on, sizeof(avc2_on));
	if (!ret)
		ret = s9p_panel_dsim_write(pan, exit_alpm, sizeof(exit_alpm));
	ret = s9p_panel_disable_panel_key(pan, s9p_panel_key2_disable,
					  ARRAY_SIZE(s9p_panel_key2_disable),
					  ret);
	if (ret)
		return ret;

	return entry_ret;
}

static int s9p_panel_write_panel_locked(struct s9p_panel *pan, bool enabled)
{
	u8 command = enabled ? MIPI_DCS_SET_DISPLAY_ON :
			       MIPI_DCS_SET_DISPLAY_OFF;
	int disable_ret;
	int ret;

	ret = s9p_panel_dsim_write(pan, s9p_panel_key1_enable,
				   ARRAY_SIZE(s9p_panel_key1_enable));
	if (ret)
		return ret;

	ret = s9p_panel_dsim_write(pan, &command, sizeof(command));
	disable_ret = s9p_panel_dsim_write(pan, s9p_panel_key1_disable,
					   ARRAY_SIZE(s9p_panel_key1_disable));
	if (ret)
		return ret;

	pan->panel_enabled = enabled;
	dev_dbg(pan->dev, "panel display %s\n", enabled ? "on" : "off");
	return disable_ret;
}

/*
 * How the frames are compressed: native slices of 720x40 with 8 bits per
 * pixel, as the bootloader set up the DECON. DSU changes the slice geometry.
 */
static int s9p_panel_write_dsc_locked(struct s9p_panel *pan)
{
	const struct s9p_dsu_mode *mode = pan->mode;
	u8 pps[128] = {
		0x11, 0x00, 0x00, 0x89, 0x30, 0x80, 0x0b, 0x90, 0x05, 0xa0,
		0x00, 0x28, 0x02, 0xd0, 0x02, 0xd0, 0x02, 0x00, 0x02, 0x68,
		0x00, 0x20, 0x04, 0x6c, 0x00, 0x0a, 0x00, 0x0c, 0x02, 0x77,
		0x01, 0xe9, 0x18, 0x00, 0x10, 0xf0, 0x03, 0x0c, 0x20, 0x00,
		0x06, 0x0b, 0x0b, 0x33, 0x0e, 0x1c, 0x2a, 0x38, 0x46, 0x54,
		0x62, 0x69, 0x70, 0x77, 0x79, 0x7b, 0x7d, 0x7e, 0x01, 0x02,
		0x01, 0x00, 0x09, 0x40, 0x09, 0xbe, 0x19, 0xfc, 0x19, 0xfa,
		0x19, 0xf8, 0x1a, 0x38, 0x1a, 0x78, 0x1a, 0xb6, 0x2a, 0xf6,
		0x2b, 0x34, 0x2b, 0x74, 0x3b, 0x74, 0x6b, 0xf4,
	};
	int ret;

	/* Samsung STAR2 DSU mode 2, 1080x2220 with two 540x30 slices.
	 * Mode 3 uses 720x1480 with two 360x74 slices. Both retain the
	 * native rate-control tables and change only these big-endian fields.
	 * Source: legacy-exynos9810-kernel 388269c371eb, s6e3ha8_star2_a3_s0_panel.h.
	 */
	put_unaligned_be16(mode->height, pps + 6);
	put_unaligned_be16(mode->width, pps + 8);
	put_unaligned_be16(mode->slice_height, pps + 10);
	put_unaligned_be16(mode->width / 2, pps + 12);
	put_unaligned_be16(mode->width / 2, pps + 14);
	put_unaligned_be16(mode->decoder_delay, pps + 18);
	put_unaligned_be16(mode->scale_inc, pps + 22);
	put_unaligned_be16(mode->scale_dec, pps + 24);
	put_unaligned_be16(mode->nfl_bpg, pps + 28);
	put_unaligned_be16(mode->slice_bpg, pps + 30);

	ret = s9p_panel_dsim_write(pan, s9p_panel_key1_enable,
				   ARRAY_SIZE(s9p_panel_key1_enable));
	if (ret)
		return ret;
	ret = s9p_panel_dsim_write_header(pan, MIPI_DSI_COMPRESSION_MODE, 1, 0,
					  false);
	if (!ret)
		ret = s9p_panel_dsim_write_long(pan, MIPI_DSI_PICTURE_PARAMETER_SET,
						pps, sizeof(pps));
	return s9p_panel_disable_panel_key(pan, s9p_panel_key1_disable,
					   ARRAY_SIZE(s9p_panel_key1_disable),
					   ret);
}

static int s9p_panel_write_window_locked(struct s9p_panel *pan)
{
	u8 caset[5] = { MIPI_DCS_SET_COLUMN_ADDRESS };
	u8 paset[5] = { MIPI_DCS_SET_PAGE_ADDRESS };
	int ret;

	put_unaligned_be16(pan->mode->width - 1, caset + 3);
	put_unaligned_be16(pan->mode->height - 1, paset + 3);
	ret = s9p_panel_dsim_write(pan, caset, sizeof(caset));
	if (!ret)
		ret = s9p_panel_dsim_write(pan, paset, sizeof(paset));
	return ret;
}

static int s9p_panel_write_scaler_locked(struct s9p_panel *pan)
{
	u8 scaler[] = { 0xba, pan->mode->scaler, 0x26, 0x08, 0x08, 0xf3 };
	int ret;

	ret = s9p_panel_dsim_write(pan, s9p_panel_key2_enable,
				   ARRAY_SIZE(s9p_panel_key2_enable));
	if (ret)
		return ret;
	ret = s9p_panel_dsim_write(pan, scaler, sizeof(scaler));
	return s9p_panel_disable_panel_key(pan, s9p_panel_key2_disable,
					   ARRAY_SIZE(s9p_panel_key2_disable), ret);
}

bool s9p_panel_supports_dsu(struct s9p_panel *pan)
{
	return pan && (pan->panel_id == 0x911443 || pan->panel_id == 0x911453);
}

/* Keep brightness work out of the shared DSIM FIFO until the entire switch
 * (including any restoration) has finished using the link.
 */
int s9p_panel_switch_mode(struct s9p_panel *pan, struct s9p_dsu *dsu,
			  const struct s9p_dsu_frame *previous,
			  const struct s9p_dsu_mode *mode, dma_addr_t black)
{
	int ret = 0;

	if (!s9p_panel_supports_dsu(pan))
		return 0;
	mutex_lock(&pan->lock);
	if (!pan->asleep && pan->mode == (previous ? previous->mode : &s9p_native_mode))
		ret = s9p_dsu_switch_locked(dsu, pan, previous, mode, black);
	mutex_unlock(&pan->lock);
	return ret;
}

/* The caller must quiesce DECON and coordinate the matching host registers. */
int s9p_panel_set_mode_locked(struct s9p_panel *pan, const struct s9p_dsu_mode *mode)
{
	int ret;

	lockdep_assert_held(&pan->lock);
	/* A timeout may still have reached the panel. The transaction owner
	 * explicitly restores the previous mode on any failed switch.
	 */
	pan->mode = mode;
	/* Samsung's DSU sequence sends PPS, address window, then scaler. */
	ret = s9p_panel_write_dsc_locked(pan);
	if (!ret)
		ret = s9p_panel_write_window_locked(pan);
	if (!ret)
		ret = s9p_panel_write_scaler_locked(pan);
	return ret;
}

/* The vendor's init sequence, from SLEEP OUT to the brightness */
static int s9p_panel_init_locked(struct s9p_panel *pan)
{
	static const u8 set_area[] = { 0x1a, 0x1f, 0x00, 0x00, 0x00, 0x00 };
	static const u8 te_on[] = { MIPI_DCS_SET_TEAR_ON, 0x00 };
	static const u8 err_fg[] = { 0xed, 0x4c };
	static const u8 ffc[] = { 0xc5, 0x0d, 0x10, 0xb4, 0x3e, 0x01 };
	static const u8 tsp_hsync[] = {
		0xb9, 0x01, 0xb0, 0x81, 0x09, 0x00, 0x00, 0x00, 0x11, 0x03,
	};
	static const u8 isc[] = { 0xf6, 0x43 };
	int ret;

	/* Full-sleep recovery must keep the selected host/panel geometry.
	 * Native remains 1440x2960, not scaled up from a smaller picture.
	 */
	ret = s9p_panel_write_scaler_locked(pan);
	if (!ret)
		ret = s9p_panel_write_window_locked(pan);
	if (ret)
		return ret;

	ret = s9p_panel_dsim_write(pan, s9p_panel_key1_enable,
				   ARRAY_SIZE(s9p_panel_key1_enable));
	if (ret)
		return ret;
	ret = s9p_panel_dsim_write(pan, set_area, sizeof(set_area));
	if (!ret)
		ret = s9p_panel_dsim_write(pan, te_on, sizeof(te_on));
	ret = s9p_panel_disable_panel_key(pan, s9p_panel_key1_disable,
					  ARRAY_SIZE(s9p_panel_key1_disable),
					  ret);
	if (ret)
		return ret;

	ret = s9p_panel_dsim_write(pan, s9p_panel_key2_enable,
				   ARRAY_SIZE(s9p_panel_key2_enable));
	if (ret)
		return ret;
	ret = s9p_panel_dsim_write(pan, err_fg, sizeof(err_fg));
	if (!ret)
		ret = s9p_panel_dsim_write(pan, s9p_panel_key3_enable,
					   ARRAY_SIZE(s9p_panel_key3_enable));
	if (!ret) {
		/* follows the frequency of the link */
		ret = s9p_panel_dsim_write(pan, ffc, sizeof(ffc));
		ret = s9p_panel_disable_panel_key(
			pan, s9p_panel_key3_disable,
			ARRAY_SIZE(s9p_panel_key3_disable), ret);
	}
	if (!ret)
		ret = s9p_panel_dsim_write(pan, tsp_hsync, sizeof(tsp_hsync));
	if (!ret)
		ret = s9p_panel_dsim_write_offset(pan, 3, isc, sizeof(isc));
	return s9p_panel_disable_panel_key(pan, s9p_panel_key2_disable,
					   ARRAY_SIZE(s9p_panel_key2_disable),
					   ret);
}

/* The colour engine sits in the panel and forgets with the panel's power */
static int s9p_panel_write_color_mode_locked(struct s9p_panel *pan)
{
	static const struct {
		u8 reg;
		u8 len;
	} blocks[] = {
		{ 0xdf, EXYNOS9810_MDNIE_DF_LEN },
		{ 0xde, EXYNOS9810_MDNIE_DE_LEN },
		{ 0xdd, EXYNOS9810_MDNIE_DD_LEN },
	};
	const u8 *table = exynos9810_mdnie_adaptive;
	u8 packet[1 + EXYNOS9810_MDNIE_DE_LEN];
	int disable_ret;
	int ret;
	int i;

	ret = s9p_panel_dsim_write(pan, s9p_panel_key2_enable,
				   ARRAY_SIZE(s9p_panel_key2_enable));
	if (ret)
		return ret;

	for (i = 0; !ret && i < ARRAY_SIZE(blocks); i++) {
		packet[0] = blocks[i].reg;
		memcpy(&packet[1], table, blocks[i].len);
		table += blocks[i].len;
		ret = s9p_panel_dsim_write(pan, packet, blocks[i].len + 1);
	}

	disable_ret = s9p_panel_dsim_write(pan, s9p_panel_key2_disable,
					   ARRAY_SIZE(s9p_panel_key2_disable));
	return ret ? ret : disable_ret;
}

/* The clock lane runs all the time. A panel has to see it start to lock on. */
static int s9p_panel_set_hs_clock(struct s9p_panel *pan, bool on)
{
	u32 want = on ? EXYNOS9810_DSIM_DPHY_HS_CLK_READY :
			EXYNOS9810_DSIM_DPHY_CLK_STOPPED;
	u32 value;

	value = readl(pan->dsim + EXYNOS9810_DSIM_CLK_CTRL);
	if (on)
		value |= EXYNOS9810_DSIM_CLK_CTRL_REQUEST_HS;
	else
		value &= ~EXYNOS9810_DSIM_CLK_CTRL_REQUEST_HS;
	writel(value, pan->dsim + EXYNOS9810_DSIM_CLK_CTRL);

	return readl_poll_timeout(pan->dsim + EXYNOS9810_DSIM_DPHY_STATUS,
				  value, value & want, 10, 10000);
}

/* SLEEP IN or SLEEP OUT */
static int s9p_panel_write_sleep_locked(struct s9p_panel *pan, u8 command)
{
	int ret;

	ret = s9p_panel_dsim_write(pan, s9p_panel_key1_enable,
				   ARRAY_SIZE(s9p_panel_key1_enable));
	if (ret)
		return ret;
	ret = s9p_panel_dsim_write(pan, &command, sizeof(command));
	return s9p_panel_disable_panel_key(pan, s9p_panel_key1_disable,
					   ARRAY_SIZE(s9p_panel_key1_disable),
					   ret);
}

static int s9p_panel_start_locked(struct s9p_panel *pan)
{
	int value;
	int ret;

	if (pan->reset) {
		ret = s9p_panel_set_hs_clock(pan, false);
		if (ret)
			dev_warn(pan->dev, "the clock lane did not stop\n");
		gpiod_set_value_cansleep(pan->reset, 1);
		usleep_range(EXYNOS9810_STAR_RESET_US,
			     EXYNOS9810_STAR_RESET_US + 100);
		gpiod_set_value_cansleep(pan->reset, 0);
		usleep_range(EXYNOS9810_STAR_RESET_DONE_US,
			     EXYNOS9810_STAR_RESET_DONE_US + 100);
		ret = s9p_panel_set_hs_clock(pan, true);
		if (ret)
			return ret;
	}

	ret = s9p_panel_write_dsc_locked(pan);
	if (ret)
		return ret;
	ret = s9p_panel_write_sleep_locked(pan, MIPI_DCS_EXIT_SLEEP_MODE);
	if (ret)
		return ret;
	msleep(EXYNOS9810_STAR_SLEEP_OUT_MS);

	ret = s9p_panel_init_locked(pan);
	if (!ret)
		ret = s9p_panel_write_brightness_locked(
			pan, READ_ONCE(pan->panel_brightness));
	if (!ret)
		ret = s9p_panel_write_color_mode_locked(pan);
	if (ret || !pan->ready)
		return ret;

	return read_poll_timeout(gpiod_get_value_cansleep, value, value > 0,
				 100, EXYNOS9810_STAR_READY_US, false,
				 pan->ready);
}

void s9p_panel_disable(struct s9p_panel *pan, bool sleep)
{
	int ret;

	mutex_lock(&pan->lock);
	ret = s9p_panel_write_panel_locked(pan, false);
	/* The FIFO can time out after DISPLAY OFF reached the panel. Always
	 * send DISPLAY ON at the next enable, even after a failed blank.
	 */
	if (ret)
		pan->panel_enabled = false;
	if (!ret && sleep) {
		msleep(20);
		ret = s9p_panel_write_sleep_locked(pan,
						   MIPI_DCS_ENTER_SLEEP_MODE);
		pan->sleep_time = ktime_get();
		pan->asleep = true;
		pan->written_brightness = -1;
	}
	mutex_unlock(&pan->lock);
	if (ret)
		dev_warn_ratelimited(pan->dev, "panel blank failed: %d\n", ret);
}

/* Restart the controller before DECON queues its first frame. A plain
 * SLEEP OUT can leave rows dark after a long sleep on this panel.
 */
void s9p_panel_wake(struct s9p_panel *pan)
{
	s64 left;
	int i, ret;

	mutex_lock(&pan->lock);
	if (!pan->asleep)
		goto out;
	left = EXYNOS9810_STAR_SLEEP_IN_MS -
	       ktime_ms_delta(ktime_get(), pan->sleep_time);
	if (left > 0)
		msleep(left);
	for (i = 0; i < EXYNOS9810_STAR_START_TRIES; i++) {
		ret = s9p_panel_start_locked(pan);
		if (!ret)
			break;
		dev_warn_ratelimited(pan->dev, "panel restart failed: %d\n",
				     ret);
	}
	if (ret) {
		/* A failed ready check must not suppress the final DISPLAY ON. */
		ret = s9p_panel_write_sleep_locked(pan,
						   MIPI_DCS_EXIT_SLEEP_MODE);
		if (ret)
			dev_warn_ratelimited(
				pan->dev, "panel sleep out failed: %d\n", ret);
		msleep(120);
	}
	pan->asleep = false;
out:
	mutex_unlock(&pan->lock);
}

/* Recovery temporarily replaces the AOR. Always restore the latest
 * calibrated setting and attempt DISPLAY ON even if recovery failed.
 */
void s9p_panel_enable(struct s9p_panel *pan)
{
	unsigned int brightness;
	bool recovered = false;
	int ret;

	mutex_lock(&pan->lock);
	if (pan->panel_enabled)
		goto out;
	if (READ_ONCE(pan->panel_greenfix)) {
		pan->written_brightness = -1;
		ret = s9p_panel_green_screen_recovery_locked(pan);
		if (ret)
			dev_warn_ratelimited(
				pan->dev,
				"STAR green-screen recovery failed: %d\n", ret);
		else
			recovered = true;
	}
	brightness = READ_ONCE(pan->panel_brightness);
	if (pan->written_brightness != (int)brightness) {
		ret = s9p_panel_write_brightness_locked(pan, brightness);
		if (ret) {
			recovered = false;
			dev_warn_ratelimited(pan->dev,
					     "brightness restore failed: %d\n",
					     ret);
		}
	}
	ret = s9p_panel_write_panel_locked(pan, true);
	if (ret == -ETIMEDOUT && !pan->panel_enabled) {
		/* Retry the idempotent display command after one frame. */
		msleep(20);
		ret = s9p_panel_write_panel_locked(pan, true);
	}
	if (ret)
		dev_warn_ratelimited(pan->dev, "panel display on failed: %d\n",
				     ret);
	else if (recovered)
		dev_info(pan->dev, "STAR green-screen recovery completed\n");
out:
	mutex_unlock(&pan->lock);
}

struct s9p_panel *s9p_panel_create(struct device *dev, void __iomem *dsim)
{
	struct s9p_panel *pan;
	int ret;

	pan = devm_kzalloc(dev, sizeof(*pan), GFP_KERNEL);
	if (!pan)
		return ERR_PTR(-ENOMEM);
	pan->dev = dev;
	pan->dsim = dsim;
	pan->mode = &s9p_native_mode;
	pan->panel_greenfix = true;
	pan->written_brightness = -1;
	mutex_init(&pan->lock);
	INIT_WORK(&pan->brightness_work, s9p_panel_brightness_work);

	/* Read the bootloader's live panel before touching its reset line. */
	ret = s9p_panel_calibrate_panel(pan);
	if (ret)
		return ERR_PTR(ret);
	pan->reset = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(pan->reset))
		return ERR_CAST(pan->reset);
	pan->ready = devm_gpiod_get_optional(dev, "panel-ready", GPIOD_IN);
	if (IS_ERR(pan->ready))
		return ERR_CAST(pan->ready);
	ret = s9p_panel_register_backlight(pan);
	if (ret)
		return ERR_PTR(ret);

	/* At boot the inherited scanout is already active. */
	s9p_panel_enable(pan);
	mutex_lock(&pan->lock);
	ret = s9p_panel_write_color_mode_locked(pan);
	mutex_unlock(&pan->lock);
	if (ret)
		dev_warn(dev, "panel colour mode failed: %d\n", ret);
	return pan;
}
