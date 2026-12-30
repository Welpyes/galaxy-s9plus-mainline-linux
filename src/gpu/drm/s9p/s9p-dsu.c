// SPDX-License-Identifier: GPL-2.0
/*
 * STAR2 boot-time and runtime DSU transitions between modes 1, 2 and 3.
 * Adapted from Samsung's dpu_9810/{dsu,decon_reg,dsim_reg,dpp_reg}.c in
 * legacy-exynos9810-kernel 388269c371ebbac9be1dc3f51df9c200622cba74.
 * Keep the active route, clocks, encoder count, format and reserved bits.
 */
#include <linux/device.h>
#include <linux/io.h>
#include <linux/iopoll.h>

#include "s9p-dsu.h"
#include "s9p-panel.h"

#define GLOBAL_CONTROL		0x0000
#define COMMAND_MODE		BIT(8)
#define IDLE_STATUS		BIT(5)
#define RUN_STATUS		BIT(4)
#define DECON_EN		BIT(1)
#define DECON_EN_F		BIT(0)
#define SHADOW_REQ		0x0060
#define TRIGGER			0x0070
#define HW_TRIG_EN		BIT(0)
#define HW_TRIG_MASK		BIT(4)
#define FRAME_PENDING		0x004c
#define INTERRUPT_ENABLE	0x0040
#define DSIM_INTSRC		0x0050
#define DSIM_FRAME_DONE		BIT(24)
#define DPP_IMG_SIZE		0x0018
#define DPP_SIZE_MASK		0x1fff1fff
#define DPP_OP_STATUS		BIT(2)
#define IDMA_OP_STATUS		BIT(2)
#define DSC0			0x4000
#define DSC1			0x5000
#define WIN_END(w)		(0x100c + (w) * 0x30)
#define SIZE(w, h)		(((h) << 16) | (w))

/* STAR2 panel PPS and scaler tables, with cmd_underrun_lp_ref from the
 * s6e3ha8_star2_ddi node. The panel and both host encoders share one mode.
 */
const struct s9p_dsu_mode s9p_native_mode = {
	.width = 1440, .height = 2960, .slice_height = 40,
	.underrun = 0x0ea0, .scaler = 1, .decoder_delay = 0x0268,
	.scale_inc = 0x046c, .scale_dec = 10, .nfl_bpg = 0x0277, .slice_bpg = 0x01e9,
};

static const struct s9p_dsu_mode reduced_modes[] = {
	{
		.width = 1080, .height = 2220, .slice_height = 30,
		.underrun = 0x14ef, .scaler = 2, .decoder_delay = 0x020e,
		.scale_inc = 0x02e3, .scale_dec = 7, .nfl_bpg = 0x0350, .slice_bpg = 0x0364,
	}, {
		.width = 720, .height = 1480, .slice_height = 74,
		.underrun = 0x1b77, .scaler = 0, .decoder_delay = 0x01b4,
		.scale_inc = 0x05ba, .scale_dec = 5, .nfl_bpg = 0x0151, .slice_bpg = 0x0210,
	},
};

const struct s9p_dsu_mode *s9p_dsu_find_mode(unsigned int width)
{
	size_t i;

	if (width == s9p_native_mode.width)
		return &s9p_native_mode;
	for (i = 0; i < ARRAY_SIZE(reduced_modes); i++)
		if (reduced_modes[i].width == width)
			return &reduced_modes[i];
	return NULL;
}

struct s9p_dsu_reg {
	void __iomem *addr;
	u32 mask;
	u32 expected;
	u32 value;
	u32 saved;
};

#define REG(base, offset, mask, expected, value) \
	{ (base) + (offset), (mask), (expected), (value), 0 }

/* Two encoders, each consuming half the image. Panel PPS picture_width is
 * 1080 or 720, but EACH encoder's PPS picture_width must be 540 or 360.
 * These are the resolution-dependent fields from dsc_calc_pps_info().
 * Encoder initial_dec_delay remains inherited, as in Samsung's fixed
 * pre-VESA_SCR_V4 encoder configuration; it is NOT the panel's 0x020e.
 */
#define DSC_GROUPS(m) (0x3000 | ((m)->width / 6))
#define DSC_PICTURE(m) SIZE((m)->slice_height, (m)->width / 2)
#define DSC_CHUNKS(m) SIZE((m)->width / 2, (m)->width / 2)
#define DSC_BPG(m) SIZE((m)->slice_bpg, (m)->nfl_bpg)
#define DSC_REGS(base, old, m) \
	REG(base, 0x0c, 0x33ff, DSC_GROUPS(old), DSC_GROUPS(m)), \
	REG(base, 0x24, 0xffff, (old)->height, (m)->height), \
	REG(base, 0x28, U32_MAX, DSC_PICTURE(old), DSC_PICTURE(m)), \
	REG(base, 0x2c, U32_MAX, DSC_CHUNKS(old), DSC_CHUNKS(m)), \
	REG(base, 0x34, 0xffff, (old)->scale_inc, (m)->scale_inc), \
	REG(base, 0x38, 0x0fff0000, (old)->scale_dec << 16, (m)->scale_dec << 16), \
	REG(base, 0x3c, U32_MAX, DSC_BPG(old), DSC_BPG(m))

static void s9p_dsu_write(struct s9p_dsu_reg *regs, size_t count, bool restore)
{
	size_t i;

	for (i = 0; i < count; i++) {
		u32 value = restore ? regs[i].saved : regs[i].value;

		writel((readl(regs[i].addr) & ~regs[i].mask) |
		       (value & regs[i].mask), regs[i].addr);
	}
}

static bool s9p_dsu_matches(struct s9p_dsu_reg *regs, size_t count, bool restore)
{
	size_t i;

	for (i = 0; i < count; i++) {
		u32 value = restore ? regs[i].saved : regs[i].value;

		if ((readl(regs[i].addr) ^ value) & regs[i].mask)
			return false;
	}
	return true;
}

/* Like Samsung's dpp_reg_wait_idle_status(), check both halves of G0. */
static int s9p_dsu_wait_idle(const struct s9p_dsu *dsu)
{
	u32 value;

	return readl_poll_timeout(dsu->decon + GLOBAL_CONTROL, value,
				  (value & IDLE_STATUS) &&
				  !(readl(dsu->idma) & IDMA_OP_STATUS) &&
				  !(readl(dsu->dpp) & DPP_OP_STATUS), 250, 50000);
}

static void s9p_dsu_status(const struct s9p_dsu *dsu, const char *phase)
{
	void __iomem *decon = dsu->decon, *dsim = dsu->dsim, *idma = dsu->idma;
	struct device *dev = dsu->dev;

	/* All addresses belong to the already validated, active route. */
	dev_warn(dev, "DSU %s: global=%08x trigger=%08x shadow=%08x pending=%08x interrupt_enable=%08x dma=%08x active_size=%08x\n",
		 phase, readl(decon + GLOBAL_CONTROL), readl(decon + TRIGGER),
		 readl(decon + SHADOW_REQ), readl(decon + FRAME_PENDING),
		 readl(decon + INTERRUPT_ENABLE),
		 readl(idma), readl(idma + 0x810));
	dev_warn(dev, "DSU %s: DSIM command=%08x fifo=%08x interrupt=%08x resolution=%08x\n",
		 phase, readl(dsim + 0x0c), readl(dsim + 0x68),
		 readl(dsim + 0x50), readl(dsim + 0x3c));
	dev_warn(dev, "DSU %s: dma_irq=%08x active_base=%08x extra_pending=%08x frame_count=%08x te_count=%08x\n",
		 phase, readl(idma + 0x04), readl(idma + 0x840),
		 readl(decon + 0x50), readl(decon + 0x2a0), readl(decon + 0x78));
	dev_warn(dev, "DSU %s: dma_image=%08x dpp=%08x dpp_irq=%08x dpp_image=%08x\n",
		 phase, readl(idma + 0x818), readl(dsu->dpp), readl(dsu->dpp + 4),
		 readl(dsu->dpp + DPP_IMG_SIZE));
}

static int s9p_dsu_stop(const struct s9p_dsu *dsu)
{
	void __iomem *decon = dsu->decon;
	u32 value;
	int ret;

	writel((readl(decon + TRIGGER) | HW_TRIG_MASK) & ~HW_TRIG_EN,
	       decon + TRIGGER);
	/* Masking TE alone leaves DECON running. Stop the frame engine before
	 * touching OUTFIFO's unshadowed sizes, following stop_perframe().
	 */
	writel(readl(decon + GLOBAL_CONTROL) & ~DECON_EN_F,
	       decon + GLOBAL_CONTROL);
	writel(readl(decon + SHADOW_REQ) | BIT(31), decon + SHADOW_REQ);
	ret = readl_poll_timeout(decon + GLOBAL_CONTROL, value,
				!(value & RUN_STATUS), 250, 50000);
	if (ret) {
		/* Samsung's stop path tries instant-off after a per-frame timeout.
		 * Do not reset DECON: that would lose the inherited route/clocks.
		 */
		dev_warn(dsu->dev, "DSU: per-frame stop timed out; trying instant stop\n");
		writel(readl(decon + GLOBAL_CONTROL) & ~(DECON_EN | DECON_EN_F),
		       decon + GLOBAL_CONTROL);
		writel(readl(decon + SHADOW_REQ) | BIT(31), decon + SHADOW_REQ);
		ret = readl_poll_timeout(decon + GLOBAL_CONTROL, value,
					!(value & RUN_STATUS), 250, 50000);
	}
	if (!ret)
		ret = readl_poll_timeout(dsu->idma, value,
					 !(value & IDMA_OP_STATUS) &&
					 !(readl(dsu->dpp) & DPP_OP_STATUS), 250, 50000);
	return ret;
}

static int s9p_dsu_start(struct device *dev, void __iomem *decon,
			 unsigned int win)
{
	u32 mask = BIT(31) | BIT(win), value;
	int ret;

	/* Match decon_reg_start(): enable both control bits, publish geometry,
	 * wait for RUN_STATUS, and only then let TE start the transfer.
	 */
	writel(readl(decon + GLOBAL_CONTROL) | DECON_EN | DECON_EN_F,
	       decon + GLOBAL_CONTROL);
	/* Publish the new DMA buffer and geometry before requesting a TE latch. */
	wmb();
	writel(readl(decon + SHADOW_REQ) | mask, decon + SHADOW_REQ);
	ret = readl_poll_timeout(decon + GLOBAL_CONTROL, value,
				value & RUN_STATUS, 250, 50000);
	if (ret) {
		dev_warn(dev, "DSU: controller start timed out\n");
		return ret;
	}
	writel((readl(decon + TRIGGER) | HW_TRIG_EN) & ~HW_TRIG_MASK,
	       decon + TRIGGER);
	return 0;
}

int s9p_dsu_queue_frame(struct device *dev, void __iomem *decon,
			void __iomem *idma, unsigned int win, dma_addr_t address,
			u32 source)
{
	if (win >= 6 || !address || upper_32_bits(address))
		return -EINVAL;
	/* After a stopped modeset, submit like Samsung's normal update path,
	 * not the native bootloader-only base-address handover. Mask TE while
	 * staging the source, rearm both enables, then publish global + window.
	 */
	writel((readl(decon + TRIGGER) | HW_TRIG_MASK) & ~HW_TRIG_EN,
	       decon + TRIGGER);
	/* IDMA uses the allocation pitch. The crop and G0 DPP stay at the
	 * visible width even for a compositor's aligned framebuffer.
	 */
	if (readl(idma + 0x10) != source)
		writel(source, idma + 0x10);
	writel(lower_32_bits(address), idma + 0x40);
	writel(lower_32_bits(address), idma + 0x44);
	return s9p_dsu_start(dev, decon, win);
}

static int s9p_dsu_wait_frame(const struct s9p_dsu *dsu, u32 image, u32 source, u32 address)
{
	u32 mask = BIT(31) | BIT(dsu->win), value;
	int ret;

	ret = readl_poll_timeout(dsu->decon + SHADOW_REQ, value,
				!(value & mask), 250, 50000);
	if (ret) {
		dev_warn(dsu->dev, "DSU: geometry shadow latch timed out\n");
		return ret;
	}
	ret = readl_poll_timeout(dsu->dsim + DSIM_INTSRC, value,
				value & DSIM_FRAME_DONE, 250, 50000);
	if (ret) {
		dev_warn(dsu->dev, "DSU: DSIM frame completion timed out\n");
		return ret;
	}
	ret = readl_poll_timeout(dsu->idma + 0x810, value,
				 value == source &&
				 (readl(dsu->idma + 0x818) & DPP_SIZE_MASK) == image &&
				 (readl(dsu->dpp + DPP_IMG_SIZE) & DPP_SIZE_MASK) == image,
				 250, 50000);
	if (ret) {
		dev_warn(dsu->dev, "DSU: DMA/DPP geometry timed out\n");
		return ret;
	}
	ret = readl_poll_timeout(dsu->idma + 0x840, value,
				value == address, 250, 50000);
	if (ret) {
		dev_warn(dsu->dev, "DSU: active DMA address timed out\n");
		return ret;
	}
	ret = s9p_dsu_wait_idle(dsu);
	if (ret)
		dev_warn(dsu->dev, "DSU: completed transfer did not become idle\n");
	return ret;
}

static int s9p_dsu_latch(const struct s9p_dsu *dsu, u32 image, u32 source)
{
	u32 address = readl(dsu->idma + 0x40);
	int ret;

	/* Probe masks DECON's observation interrupts; its pending bit is not a
	 * reliable polled completion source. DSIM's raw status records the link
	 * transfer without enabling a DECON IRQ or racing an IRQ handler.
	 * Clear only FRAME_DONE before restarting so a boot-time flag cannot
	 * certify this transfer. Keep all unrelated DSIM error/status evidence.
	 */
	writel(DSIM_FRAME_DONE, dsu->dsim + DSIM_INTSRC);
	ret = s9p_dsu_start(dsu->dev, dsu->decon, dsu->win);
	if (!ret)
		ret = s9p_dsu_wait_frame(dsu, image, source, address);
	return ret;
}

static int s9p_dsu_verify_handoff(const struct s9p_dsu *dsu, u32 source,
				  dma_addr_t black)
{
	unsigned int frame;
	int ret;

	/* The allocation has 64 spare bytes even after a native-sized image.
	 * Change the source and change it back, exercising the exact
	 * submission routine used by pipe_enable()/page flips before fbcon can
	 * enter long DRM commit waits. A one-frame modeset is not sufficient.
	 */
	for (frame = 0; frame < 2; frame++) {
		u32 address = lower_32_bits(black) + (frame ? 0 : 64);

		writel(DSIM_FRAME_DONE, dsu->dsim + DSIM_INTSRC);
		ret = s9p_dsu_queue_frame(dsu->dev, dsu->decon, dsu->idma,
					  dsu->win, address, source);
		if (!ret)
			ret = s9p_dsu_wait_frame(dsu, source, source, address);
		if (ret) {
			dev_warn(dsu->dev, "DSU: normal submission %u failed: %d\n",
				 frame + 1, ret);
			return ret;
		}
	}
	return 0;
}

int s9p_dsu_switch_locked(struct s9p_dsu *dsu, struct s9p_panel *panel,
			  const struct s9p_dsu_frame *previous,
			  const struct s9p_dsu_mode *mode, dma_addr_t black)
{
	const struct s9p_dsu_mode *old = previous ? previous->mode : &s9p_native_mode;
	void __iomem *decon = dsu->decon, *dsim = dsu->dsim, *idma = dsu->idma;
	struct device *dev = dsu->dev;
	unsigned int win = dsu->win;
	u32 width = mode->width, height = mode->height;
	u32 source = SIZE(width, height), fifo = width / 6;
	u32 old_image = SIZE(old->width, old->height), old_fifo = old->width / 6;
	u32 old_source = previous ? SIZE(previous->pitch / 4, old->height) : old_image;
	u32 old_address = previous ? previous->address : 0xcc000000;
	u32 old_end = SIZE(old->width - 1, old->height - 1);
	u32 underrun = mode == &s9p_native_mode ? dsu->native_underrun : mode->underrun;
	struct s9p_dsu_reg regs[] = {
		REG(decon, 0x00a0, 0x3fff3fff, old_image, source),
		REG(decon, 0x0120, 0x3fff3fff, SIZE(old_fifo, old->height), SIZE(fifo, height)),
		REG(decon, 0x0124, 0x3fff, old_fifo, fifo),
		REG(decon, 0x0128, 0x3fff3fff, SIZE(old_fifo, old->slice_height),
		    SIZE(fifo, mode->slice_height)),
		REG(decon, 0x0200, 0x3fff3fff, old_image, source),
		REG(decon, WIN_END(win), 0x3fff3fff, old_end, SIZE(width - 1, height - 1)),
		REG(idma, 0x10, 0x3fffffff, old_source, source),
		REG(idma, 0x18, 0x1fff1fff, old_image, source),
		/* G0 has a separate image counter downstream of the DMA crop.
		 * Samsung's dpp_reg_set_size() updates both, even without scaling.
		 */
		REG(dsu->dpp, DPP_IMG_SIZE, DPP_SIZE_MASK, old_image, source),
		REG(idma, 0x40, U32_MAX, old_address, lower_32_bits(black)),
		REG(idma, 0x44, U32_MAX, U32_MAX, lower_32_bits(black)),
		REG(dsim, 0x30, 0xfffff, old->height, height),
		REG(dsim, 0x34, 0xffff, U32_MAX, underrun),
		REG(dsim, 0x38, 0xffff, old->width / 3, width / 3),
		REG(dsim, 0x3c, 0x1fff1fff, SIZE(old->width / 3, old->height),
		    SIZE(width / 3, height)),
		REG(dsim, 0x78, U32_MAX, DSC_CHUNKS(old), DSC_CHUNKS(mode)),
		DSC_REGS(decon + DSC0, old, mode),
		DSC_REGS(decon + DSC1, old, mode),
	};
	u32 trigger, value;
	bool panel_changed = false;
	size_t i;
	int ret, rollback;

	if (!decon || !dsim || !idma || !dsu->dpp ||
	    win >= 6 || !black || upper_32_bits(black) ||
	    upper_32_bits(black + S9P_BLACK_BYTES - 1))
		return 0;
	/* Read only the active route. Never probe clock-gated DSCs or
	 * DPPs. Samsung maps IDMA_G0 to CHMAP 5 in dpu_dma_type_to_channel().
	 */
	if ((readl(decon + 0x0230) & 0x030000ff) != 0xb1 ||
	    (readl(decon + 0x0214) & 0x111111) != BIT(4 * win) ||
	    ((readl(decon + 0x0218) >> (4 * win)) & 7) != 5 ||
	    !(readl(decon + GLOBAL_CONTROL) & COMMAND_MODE) ||
	    (readl(decon + GLOBAL_CONTROL) & (DECON_EN | DECON_EN_F)) !=
						(DECON_EN | DECON_EN_F) ||
	    (readl(dsim + 0x74) & 7) != 2 || readl(idma + 0x14) ||
	    (readl(idma + 0x08) & 0xffff) ||
	    (readl(decon + DSC0) & 9) != 8 || (readl(decon + DSC1) & 9) != 8) {
		dev_warn(dev, "%up: unexpected pipeline, retaining previous mode\n", width);
		return 0;
	}
	trigger = readl(decon + TRIGGER);
	if (!(trigger & HW_TRIG_EN))
		return 0;
	/* Drain all queued global/window updates before stopping the trigger. */
	ret = readl_poll_timeout(decon + SHADOW_REQ, value,
				!(value & (BIT(31) | BIT(win))), 250, 50000);
	if (ret)
		return 0;
	/* A compositor may pad the pitch. Only restore a fully latched source;
	 * the old primary FB is still pinned until the atomic state swap.
	 */
	if (readl(idma + 0x818) != old_image || readl(idma + 0x810) != old_source ||
	    readl(idma + 0x840) != old_address) {
		dev_warn(dev, "%up: active DMA does not match the previous framebuffer\n", width);
		return 0;
	}
	writel((trigger | HW_TRIG_MASK) & ~HW_TRIG_EN, decon + TRIGGER);
	ret = s9p_dsu_wait_idle(dsu);
	if (ret) {
		s9p_dsu_status(dsu, "initial idle timeout");
		writel(trigger, decon + TRIGGER);
		return 0;
	}
	for (i = 0; i < ARRAY_SIZE(regs); i++) {
		regs[i].saved = readl(regs[i].addr);
		if (regs[i].expected != U32_MAX &&
		    ((regs[i].saved ^ regs[i].expected) & regs[i].mask)) {
			dev_warn(dev, "%up: register %zu differs (%08x), retaining previous mode\n",
				 width, i, regs[i].saved);
			writel(trigger, decon + TRIGGER);
			return 0;
		}
	}
	if (!previous)
		dsu->native_underrun = readl(dsim + 0x34) & 0xffff;
	dev_info(dev, "DSU: switching G0 DMA/DPP from %ux%u to %ux%u\n",
		 old->width, old->height, width, height);
	ret = s9p_dsu_stop(dsu);
	if (!ret) {
		panel_changed = true;
		ret = s9p_panel_set_mode_locked(panel, mode);
		if (ret)
			dev_warn(dev, "%up: panel mode commands failed: %d\n", width, ret);
	}
	if (!ret) {
		s9p_dsu_write(regs, ARRAY_SIZE(regs), false);
		ret = s9p_dsu_latch(dsu, source, source);
		if (!ret && !s9p_dsu_matches(regs, ARRAY_SIZE(regs), false))
			ret = -EIO;
		if (!ret)
			ret = s9p_dsu_verify_handoff(dsu, source, black);
	}
	if (!ret) {
		dev_info(dev, "%ux%u: panel, DSIM, dual DSC, DPP and DMA switched; three transfers verified\n",
			 width, height);
		return 1;
	}

	dev_warn(dev, "%up switch failed: %d; restoring %ux%u\n",
		 width, ret, old->width, old->height);
	s9p_dsu_status(dsu, "switch failure");
	rollback = s9p_dsu_stop(dsu);
	if (!rollback) {
		if (panel_changed)
			rollback = s9p_panel_set_mode_locked(panel, old);
		s9p_dsu_write(regs, ARRAY_SIZE(regs), true);
		if (!rollback)
			rollback = s9p_dsu_latch(dsu, old_image, old_source);
		if (!rollback && !s9p_dsu_matches(regs, ARRAY_SIZE(regs), true))
			rollback = -EIO;
	}
	if (rollback) {
		s9p_dsu_status(dsu, "restore failure");
		writel((readl(decon + TRIGGER) | HW_TRIG_MASK) & ~HW_TRIG_EN,
		       decon + TRIGGER);
		dev_err(dev, "display restore failed: %d; trigger masked\n", rollback);
		return rollback;
	}
	writel(trigger, decon + TRIGGER);
	dev_warn(dev, "%ux%u restored\n", old->width, old->height);
	return 0;
}
