// SPDX-License-Identifier: GPL-2.0-only
/*
 * The panel stores per-unit gamma offsets in MTP register 0xc8.  Generate
 * the normal 2-400 nit gamma payloads once, then keep the command path free
 * of the legacy fixed-point dimming calculations.
 */

#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/slab.h>
#include <linux/string.h>

/*
 * Exynos9810 panel dimming calculations
 *
 * Samsung AID Dimming Driver.
 *
 * Copyright (c) 2016 Samsung Electronics
 * Gwanghui Lee <gwanghui.lee@samsung.com>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 */
#include "s9p-dimming.h"
#include "exynos9810-panel-gamma.h"

#define EXYNOS9810_STAR_NR_TP 11
#define TP_V255 (EXYNOS9810_STAR_NR_TP - 1)
#define VREGOUT 114085069LL
#define MAX_NITS 400

enum { RED, GREEN, BLUE, MAX_COLOR };
enum { VREG_OUT, V0_OUT, VT_OUT };

struct tp {
	u8 level;
	u8 volt_src;
	char name[5];
	u16 center[MAX_COLOR];
	u16 numerator;
	u16 denominator;
};

struct dimming_lut {
	u16 luminance;
	u16 base_luminance;
	const int *curve;
	const s32 *gray_offset;
	const s32 *rgb_offset;
};

#define GAMMA_2_15 gamma_curve_2p15
#define GAMMA_2_20 gamma_curve_2p20
#define DIM_LUT_V0_INIT(lum, base, gamma, gray, rgb) \
	{ (lum), (base), (gamma), (gray), (rgb) }
#include "exynos9810-star2-panel-dimming.h"

static_assert(ARRAY_SIZE(star2_a3_s0_dimming_lut) ==
	      EXYNOS9810_STAR_NR_LUMINANCE);
static_assert(ARRAY_SIZE(gamma_curve_2p15) == 256);
static_assert(ARRAY_SIZE(gamma_curve_2p20) == 256);

static const struct tp exynos9810_star_tp[EXYNOS9810_STAR_NR_TP] = {
	{
		.level = 0,
		.volt_src = VREG_OUT,
		.name = "VT",
		.center = { 0x00, 0x00, 0x00 },
		.numerator = 0,
		.denominator = 860,
	},
	{
		.level = 1,
		.volt_src = V0_OUT,
		.name = "V1",
		.center = { 0x80, 0x80, 0x80 },
		.numerator = 0,
		.denominator = 256,
	},
	{
		.level = 7,
		.volt_src = V0_OUT,
		.name = "V7",
		.center = { 0x80, 0x80, 0x80 },
		.numerator = 64,
		.denominator = 320,
	},
	{
		.level = 11,
		.volt_src = VT_OUT,
		.name = "V11",
		.center = { 0x80, 0x80, 0x80 },
		.numerator = 64,
		.denominator = 320,
	},
	{
		.level = 23,
		.volt_src = VT_OUT,
		.name = "V23",
		.center = { 0x80, 0x80, 0x80 },
		.numerator = 64,
		.denominator = 320,
	},
	{
		.level = 35,
		.volt_src = VT_OUT,
		.name = "V35",
		.center = { 0x80, 0x80, 0x80 },
		.numerator = 64,
		.denominator = 320,
	},
	{
		.level = 51,
		.volt_src = VT_OUT,
		.name = "V51",
		.center = { 0x80, 0x80, 0x80 },
		.numerator = 64,
		.denominator = 320,
	},
	{
		.level = 87,
		.volt_src = VT_OUT,
		.name = "V87",
		.center = { 0x80, 0x80, 0x80 },
		.numerator = 64,
		.denominator = 320,
	},
	{
		.level = 151,
		.volt_src = VT_OUT,
		.name = "V151",
		.center = { 0x80, 0x80, 0x80 },
		.numerator = 64,
		.denominator = 320,
	},
	{
		.level = 203,
		.volt_src = VT_OUT,
		.name = "V203",
		.center = { 0x80, 0x80, 0x80 },
		.numerator = 64,
		.denominator = 320,
	},
	{
		.level = 255,
		.volt_src = VREG_OUT,
		.name = "V255",
		.center = { 0x100, 0x100, 0x100 },
		.numerator = 129,
		.denominator = 860,
	},
};

static const u8 exynos9810_star2_aor[][2] = {
	{ 0x0b, 0x72 }, { 0x0b, 0x54 }, { 0x0b, 0x40 }, { 0x0b, 0x22 },
	{ 0x0b, 0x04 }, { 0x0a, 0xec }, { 0x0a, 0xce }, { 0x0a, 0xae },
	{ 0x0a, 0x90 }, { 0x0a, 0x6e }, { 0x0a, 0x43 }, { 0x0a, 0x1f },
	{ 0x09, 0xf4 }, { 0x09, 0xca }, { 0x09, 0xac }, { 0x09, 0x84 },
	{ 0x09, 0x64 }, { 0x09, 0x46 }, { 0x09, 0x28 }, { 0x09, 0x02 },
	{ 0x08, 0xc2 }, { 0x08, 0xa2 }, { 0x08, 0x63 }, { 0x08, 0x41 },
	{ 0x08, 0x02 }, { 0x07, 0xc1 }, { 0x07, 0x80 }, { 0x07, 0x3e },
	{ 0x06, 0xfe }, { 0x06, 0xb4 }, { 0x06, 0x5a }, { 0x05, 0xe0 },
	{ 0x05, 0x7c }, { 0x05, 0x0e }, { 0x04, 0xa0 }, { 0x04, 0x50 },
	{ 0x04, 0x50 }, { 0x04, 0x50 }, { 0x04, 0x50 }, { 0x04, 0x50 },
	{ 0x04, 0x50 }, { 0x04, 0x50 }, { 0x04, 0x50 }, { 0x04, 0x50 },
	{ 0x04, 0x50 }, { 0x04, 0x50 }, { 0x04, 0x50 }, { 0x04, 0x50 },
	{ 0x04, 0x50 }, { 0x04, 0x50 }, { 0x04, 0x50 }, { 0x04, 0x50 },
	{ 0x04, 0x50 }, { 0x04, 0x4e }, { 0x03, 0xbd }, { 0x03, 0x31 },
	{ 0x02, 0x7e }, { 0x01, 0xca }, { 0x01, 0x52 }, { 0x01, 0x52 },
	{ 0x01, 0x52 }, { 0x01, 0x52 }, { 0x01, 0x52 }, { 0x01, 0x52 },
	{ 0x01, 0x52 }, { 0x01, 0x52 }, { 0x01, 0x50 }, { 0x01, 0x13 },
	{ 0x00, 0xe1 }, { 0x00, 0xae }, { 0x00, 0x14 }, { 0x00, 0x0c },
	{ 0x00, 0x0c }, { 0x00, 0x0c },
};

static const u8 exynos9810_star_elvss[] = {
	0x12, 0x12, 0x13, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x1a, 0x1c,
	0x1e, 0x20, 0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0x22,
	0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0x22,
	0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0x22,
	0x22, 0x22, 0x22, 0x22, 0x21, 0x21, 0x20, 0x20, 0x1f, 0x1f, 0x1f,
	0x1e, 0x1e, 0x1e, 0x1e, 0x1d, 0x1c, 0x1b, 0x1b, 0x1a, 0x19, 0x19,
	0x18, 0x18, 0x17, 0x17, 0x17, 0x17, 0x16, 0x16,
};

/*
 * The stock IRC payload has eight fixed bytes followed by three repeated
 * RGB-neutral compensation values.  Store only those three values here.
 */
static const u8 exynos9810_star2_irc_fixed[EXYNOS9810_STAR_IRC_FIXED_LEN] = {
	0x25, 0x69, 0xc6, 0x90, 0x06, 0x40, 0x3e, 0x6a,
};

static const u8 exynos9810_star2_irc[][3] = {
	{ 0x00, 0x00, 0x00 }, { 0x00, 0x00, 0x00 }, { 0x00, 0x00, 0x00 },
	{ 0x00, 0x00, 0x00 }, { 0x00, 0x00, 0x00 }, { 0x00, 0x00, 0x00 },
	{ 0x00, 0x00, 0x00 }, { 0x00, 0x00, 0x00 }, { 0x02, 0x01, 0x00 },
	{ 0x02, 0x01, 0x01 }, { 0x02, 0x01, 0x01 }, { 0x03, 0x00, 0x01 },
	{ 0x03, 0x01, 0x01 }, { 0x03, 0x01, 0x01 }, { 0x03, 0x01, 0x01 },
	{ 0x03, 0x01, 0x02 }, { 0x04, 0x01, 0x01 }, { 0x04, 0x01, 0x01 },
	{ 0x04, 0x01, 0x02 }, { 0x04, 0x01, 0x02 }, { 0x04, 0x02, 0x01 },
	{ 0x05, 0x01, 0x02 }, { 0x05, 0x02, 0x01 }, { 0x05, 0x02, 0x02 },
	{ 0x06, 0x02, 0x01 }, { 0x06, 0x02, 0x02 }, { 0x06, 0x03, 0x02 },
	{ 0x07, 0x02, 0x02 }, { 0x07, 0x03, 0x02 }, { 0x08, 0x02, 0x03 },
	{ 0x08, 0x03, 0x03 }, { 0x09, 0x03, 0x03 }, { 0x09, 0x03, 0x04 },
	{ 0x0a, 0x03, 0x04 }, { 0x0b, 0x03, 0x04 }, { 0x0b, 0x04, 0x04 },
	{ 0x0c, 0x04, 0x04 }, { 0x0d, 0x04, 0x04 }, { 0x0d, 0x05, 0x04 },
	{ 0x0e, 0x05, 0x05 }, { 0x0f, 0x05, 0x05 }, { 0x10, 0x06, 0x05 },
	{ 0x11, 0x06, 0x06 }, { 0x12, 0x06, 0x07 }, { 0x14, 0x06, 0x07 },
	{ 0x15, 0x07, 0x06 }, { 0x16, 0x07, 0x08 }, { 0x17, 0x08, 0x08 },
	{ 0x19, 0x08, 0x09 }, { 0x1b, 0x08, 0x09 }, { 0x1c, 0x0a, 0x09 },
	{ 0x1e, 0x0a, 0x0a }, { 0x20, 0x0b, 0x0a }, { 0x22, 0x0b, 0x0c },
	{ 0x24, 0x0c, 0x0c }, { 0x26, 0x0d, 0x0d }, { 0x29, 0x0e, 0x0d },
	{ 0x2b, 0x0f, 0x0e }, { 0x2e, 0x10, 0x0f }, { 0x31, 0x11, 0x10 },
	{ 0x34, 0x12, 0x11 }, { 0x38, 0x12, 0x13 }, { 0x3b, 0x13, 0x14 },
	{ 0x3e, 0x14, 0x15 }, { 0x41, 0x16, 0x15 }, { 0x42, 0x16, 0x17 },
	{ 0x44, 0x16, 0x17 }, { 0x45, 0x17, 0x17 }, { 0x47, 0x17, 0x18 },
	{ 0x48, 0x18, 0x18 }, { 0x49, 0x19, 0x18 }, { 0x4b, 0x19, 0x19 },
	{ 0x4c, 0x1a, 0x19 }, { 0x4e, 0x1a, 0x1a },
};

static const u16 exynos9810_star_poc[] = {
	0x0c68, 0x0c68, 0x0c68, 0x0c68, 0x0c68, 0x0c68, 0x0c68, 0x0c68, 0x0c68,
	0x0c68, 0x0c68, 0x0c68, 0x0c68, 0x0c68, 0x0c6a, 0x0c6c, 0x0c6e, 0x0c70,
	0x0c72, 0x0c74, 0x0c78, 0x0c7a, 0x0c7e, 0x0c80, 0x0c84, 0x0c88, 0x0c8c,
	0x0c90, 0x0c94, 0x0c98, 0x0c9e, 0x0ca4, 0x0caa, 0x0cb0, 0x0cb6, 0x0cbc,
	0x0cc4, 0x0ccc, 0x0ce0, 0x0cf4, 0x0d0c, 0x0d25, 0x0d3e, 0x0d5b, 0x0d78,
	0x0d85, 0x0d95, 0x0da4, 0x0db5, 0x0dc6, 0x0dda, 0x0ded, 0x0e03, 0x0e19,
	0x0e30, 0x0e47, 0x0e5f, 0x0e77, 0x0e91, 0x0eaf, 0x0ecc, 0x0ef5, 0x0f18,
	0x0f3e, 0x0f64, 0x0f74, 0x0f84, 0x0f94, 0x0fa6, 0x0fb6, 0x0fc6, 0x0fd8,
	0x0fea, 0x0ffc,
};

static void exynos9810_star_mtp_to_int(s32 dst[][MAX_COLOR], const u8 *src)
{
	int color;
	int point;
	int position = 1;
	int sign;

	for (point = EXYNOS9810_STAR_NR_TP - 1; point > 0; point--) {
		for (color = 0; color < MAX_COLOR; color++) {
			if (point == EXYNOS9810_STAR_NR_TP - 1) {
				sign = src[0] & BIT(0) ? -1 : 1;
				dst[point][color] = sign * src[position++];
			} else {
				sign = src[position] & BIT(7) ? -1 : 1;
				dst[point][color] = sign * (src[position++] &
							    GENMASK(6, 0));
			}
		}
	}

	dst[0][RED] = src[position + 1] & GENMASK(3, 0);
	dst[0][GREEN] = (src[position + 2] >> 4) & GENMASK(3, 0);
	dst[0][BLUE] = src[position + 2] & GENMASK(3, 0);
}

static void exynos9810_star_copy_gamma(u8 *output, u32 value, u32 point,
				       u32 color)
{
	int index = EXYNOS9810_STAR_NR_TP - point - 1;

	if (point == EXYNOS9810_STAR_NR_TP - 1) {
		output[0] &= ~BIT(color);
		output[0] |= !!(value & BIT(8)) << color;
		output[color + 1] = value;
	} else if (!point) {
		if (color == RED) {
			output[index * MAX_COLOR + 1] &= ~GENMASK(7, 4);
			output[index * MAX_COLOR + 2] &= ~GENMASK(3, 0);
			output[index * MAX_COLOR + 2] |= value & GENMASK(3, 0);
		} else if (color == GREEN) {
			output[index * MAX_COLOR + 1] &= ~GENMASK(3, 0);
			output[index * MAX_COLOR + 3] &= ~GENMASK(7, 4);
			output[index * MAX_COLOR + 3] |= (value & GENMASK(3, 0))
							 << 4;
		} else {
			output[index * MAX_COLOR + 2] &= ~GENMASK(7, 4);
			output[index * MAX_COLOR + 2] |= (value & GENMASK(3, 0))
							 << 4;
			output[index * MAX_COLOR + 3] &= ~GENMASK(3, 0);
			output[index * MAX_COLOR + 3] |= value & GENMASK(3, 0);
		}
	} else {
		output[index * MAX_COLOR + color + 1] = value;
	}
}

/* STAR2_A3_S0 specialization of Samsung's AID algorithm. Work on one
 * colour at a time so the only scratch allocation is a 256-entry curve.
 * All voltages and gamma curves use 24 fractional bits.
 */
static int s9p_voltage_curve(const s32 mtp[][MAX_COLOR], int color,
			     s64 *voltage, s64 *vt)
{
	static const u8 vt_voltage[] = {
		0,  12,	 24,  36,  48,	60,  72,  84,
		96, 108, 138, 148, 158, 168, 178, 186,
	};
	const struct tp *tp = exynos9810_star_tp;
	int i, gray;

	*vt = VREGOUT -
	      div_s64(VREGOUT * vt_voltage[mtp[0][color]], tp[0].denominator);
	voltage[0] = VREGOUT;
	/* Each tap depends on the next higher voltage point. */
	for (i = TP_V255; i > 0; i--) {
		s64 src = tp[i].volt_src == VT_OUT ? *vt : VREGOUT;
		s64 span = src;
		int code =
			tp[i].numerator + tp[i].center[color] + mtp[i][color];

		if (i < TP_V255)
			span -= voltage[tp[i + 1].level];
		voltage[tp[i].level] =
			src - div_s64(span * code, tp[i].denominator);
		if (voltage[tp[i].level] < 0)
			return -ERANGE;
	}
	for (i = 1; i <= TP_V255; i++) {
		int lo = tp[i - 1].level, hi = tp[i].level;
		s64 delta = voltage[hi] - voltage[lo];

		for (gray = lo + 1; gray < hi; gray++)
			voltage[gray] = voltage[lo] +
					div_s64(delta * (gray - lo), hi - lo);
	}
	return 0;
}

/* Find the closest gray on the panel's 400-nit reference curve, choosing
 * the lower point on ties. V1 is fixed by the panel specification.
 */
static int s9p_gray(const struct dimming_lut *lut, int point)
{
	int level = exynos9810_star_tp[point].level;
	s64 target = (s64)lut->base_luminance * lut->curve[level];
	int lo = 0, hi = 255;

	if (level <= 1)
		return level;
	while (hi - lo > 1) {
		int mid = (lo + hi) / 2;

		if ((s64)MAX_NITS * gamma_curve_2p20[mid] < target)
			lo = mid;
		else
			hi = mid;
	}
	if (2 * target >
	    (s64)MAX_NITS * (gamma_curve_2p20[lo] + gamma_curve_2p20[hi]))
		lo = hi;
	return clamp(lo + lut->gray_offset[point], 0, 255);
}

/* Samsung's disp_div64_round(num, den, 2) adds five ten-thousandths
 * to the absolute quotient before truncating it toward zero.
 */
static s64 s9p_gamma_div(s64 num, s64 den)
{
	if (!den)
		return 0;
	return div64_s64(num * 10000 + (num < 0 ? -5 : 5) * abs(den),
			 den * 10000);
}

int exynos9810_star_panel_calibrate(struct exynos9810_star_panel *panel,
				    const u8 *mtp, size_t mtp_len,
				    u8 elvss_temp)
{
	const struct tp *tp = exynos9810_star_tp;
	s32 offsets[EXYNOS9810_STAR_NR_TP][MAX_COLOR];
	s64 *voltage, vt;
	int color, index, i, ret;

	static_assert(ARRAY_SIZE(exynos9810_star2_aor) ==
		      EXYNOS9810_STAR_NR_LUMINANCE);
	static_assert(ARRAY_SIZE(exynos9810_star2_irc) ==
		      EXYNOS9810_STAR_NR_LUMINANCE);
	static_assert(ARRAY_SIZE(exynos9810_star_poc) ==
		      EXYNOS9810_STAR_NR_LUMINANCE);
	static_assert(ARRAY_SIZE(exynos9810_star_elvss) ==
		      EXYNOS9810_STAR_NR_LUMINANCE);
	if (mtp_len != EXYNOS9810_STAR_MTP_LEN)
		return -EINVAL;
	voltage = kmalloc_array(256, sizeof(*voltage), GFP_KERNEL);
	if (!voltage)
		return -ENOMEM;
	exynos9810_star_mtp_to_int(offsets, mtp);
	memset(panel->gamma, 0, sizeof(panel->gamma));
	for (color = 0; color < MAX_COLOR; color++) {
		ret = s9p_voltage_curve(offsets, color, voltage, &vt);
		if (ret)
			goto out;
		for (index = 0; index < EXYNOS9810_STAR_NR_LUMINANCE; index++) {
			const struct dimming_lut *lut =
				&star2_a3_s0_dimming_lut[index];
			u8 *gamma = panel->gamma[index];
			s64 next = 0;

			for (i = TP_V255; i > 0; i--) {
				s64 src = tp[i].volt_src == VT_OUT ? vt :
								     VREGOUT;
				s64 value = voltage[s9p_gray(lut, i)];
				s64 den = src - next;
				s64 num = (src - value) * tp[i].denominator;
				s64 code;

				num -= den *
				       (tp[i].numerator + offsets[i][color]);
				code = s9p_gamma_div(num, den) +
				       lut->rgb_offset[i * MAX_COLOR + color];
				code = clamp_t(s64, code, 0,
					       i == TP_V255 ? 511 : 255);
				exynos9810_star_copy_gamma(gamma, code, i,
							   color);
				next = value;
			}
			exynos9810_star_copy_gamma(gamma, tp[0].center[color],
						   0, color);
		}
	}
	panel->elvss_temp = elvss_temp;
	panel->calibrated = true;
out:
	kfree(voltage);
	return ret;
}

int exynos9810_star_panel_get_setting(const struct exynos9810_star_panel *panel,
				      unsigned int brightness,
				      struct exynos9810_star_setting *setting)
{
	unsigned int index, nits100;

	if (!panel || !panel->calibrated || !setting)
		return -ENODEV;

	brightness =
		min_t(unsigned int, brightness, EXYNOS9810_STAR_MAX_BRIGHTNESS);
	/*
	 * Equal steps of the level are equal steps of light, from the dimmest
	 * to the brightest table entry: userspace applies the perceptual curve.
	 * In hundredths of a nit, take the nearest entry.
	 */
	nits100 =
		star2_a3_s0_dimming_lut[0].luminance * 100 +
		brightness * 100 *
			(star2_a3_s0_dimming_lut[EXYNOS9810_STAR_NR_LUMINANCE -
						 1]
				 .luminance -
			 star2_a3_s0_dimming_lut[0].luminance) /
			EXYNOS9810_STAR_MAX_BRIGHTNESS;
	for (index = 0; index < EXYNOS9810_STAR_NR_LUMINANCE - 1; index++)
		if (2 * nits100 <=
		    100 * (star2_a3_s0_dimming_lut[index].luminance +
			   star2_a3_s0_dimming_lut[index + 1].luminance))
			break;

	setting->gamma = panel->gamma[index];
	setting->aor = exynos9810_star2_aor[index];
	setting->irc_fixed = exynos9810_star2_irc_fixed;
	setting->irc = exynos9810_star2_irc[index];
	setting->poc = exynos9810_star_poc[index];
	setting->mps = star2_a3_s0_dimming_lut[index].luminance <= 39 ? 0xcc :
									0xdc;
	setting->elvss = exynos9810_star_elvss[index];
	setting->vint = 0x23;
	return 0;
}
