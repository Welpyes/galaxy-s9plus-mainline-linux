// SPDX-License-Identifier: GPL-2.0
/*
 * DECON scanout for the Galaxy S9+ (star2lte, Exynos 9810) under mainline.
 *
 * Samsung's bootloader leaves DECON0 (0x16030000) scanning out the boot
 * framebuffer at 0xcc000000 through DSIM0, with the panel fully configured
 * and running. The STAR2 DSU transaction changes geometry at takeover and
 * on KMS modesets. Unsupported routes retain the native bootloader setup.
 * The driver owns exactly two things afterwards for each page flip:
 *
 *  1. the IDMA scanout base address and pitch of the live window, and
 *  2. the update/trigger handshake that makes a new base address visible.
 *
 * The stock panel runs MIPI command mode with hardware (TE) trigger
 * (stock DT: psr_mode=2, trig_mode=0, dsi_mode=0). In that mode a new
 * frame is transferred only after the shadow update has been requested
 * AND the hardware trigger has been unmasked; the next TE edge starts
 * the transfer. The handshake follows Samsung's exynos9 CAL model
 * (cal_9845 decon_reg.c: decon_reg_update_req_and_unmask /
 * wait_update_done_and_mask):
 *
 *      wait until shadow request idle
 *      write IDMA_IN_BASE_ADDR_Y(ch)
 *      wmb
 *      SHADOW_REG_UPDATE_REQ = BIT(31) | BIT(win)   (global + window)
 *      RMW HW_SW_TRIG_CONTROL: set HW_TRIG_EN, clear HW_TRIG_MASK_DECON
 *      next TE edge latches and transfers; FRAME_START IRQ completes flips
 *
 * Everything else -- window geometry, format, size, channel map, DSC,
 * OUTFIFO, DSIM, panel, clocks, power -- is inherited from sboot and
 * never written by the page flip path. Panel control is separate:
 * s9p-panel.c sends DSIM commands and restarts the clock lane after sleep.
 * The trigger control register is only ever modified
 * read-modify-write: uniLoader's proven unlock value 0x1281 sets bits
 * (12|9|7|0) that this generation's header does not fully name, so the
 * unknown bits must survive every write.
 *
 * The live (window, channel) pair is identified by consistency, never by
 * one enable bit: window enabled && channel == CHMAP(win) &&
 * IDMA base == 0xcc000000. The driver name is "exynos" so Mesa pairs it
 * with Panfrost through kmsro.
 */
#include <linux/aperture.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>

#include <drm/clients/drm_client_setup.h>
#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_crtc_helper.h>
#include <drm/drm_drv.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <drm/drm_fbdev_dma.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_module.h>
#include <drm/drm_print.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_simple_kms_helper.h>
#include <drm/drm_vblank.h>
#include <linux/iopoll.h>

#include "s9p-panel.h"
#include "s9p-dsu.h"

/* Preserve the existing built-in parameter paths after linking the panel
 * and scanout code into one driver.
 */
#ifndef MODULE
#undef MODULE_PARAM_PREFIX
#define MODULE_PARAM_PREFIX "s9p_decon."
#endif

#define DRIVER_NAME "exynos"

/* The framebuffer sboot scans out (its boot logo), from the port's DT. */
#define S9P_SBOOT_FB_BASE	0xcc000000

/* DECON0, 0x16030000 */
#define DECON_INTERRUPT_ENABLE		0x0040
#define  DECON_FRAME_START_INT_EN	BIT(12)
#define  DECON_INT_EN			BIT(0)
#define DECON_INTERRUPT_PENDING		0x004c
#define  DECON_FRAME_START_INT_PEND	BIT(12)
#define  DECON_FRAME_DONE_INT_PEND	BIT(13)
#define  DECON_EXTRA_INT_PEND		BIT(4)
#define DECON_EXTRA_INTERRUPT_PENDING	0x0050
#define DECON_SHADOW_REG_UPDATE_REQ	0x0060
#define  DECON_SHADOW_REQ_GLOBAL	BIT(31)
#define  DECON_SHADOW_REQ_WIN(win)	BIT(win)
#define DECON_HW_SW_TRIG_CONTROL	0x0070
#define  DECON_HW_TRIG_EN		BIT(0)
#define  DECON_HW_TRIG_MASK_DECON	BIT(4)
#define DECON_DATA_PATH_CONTROL_0	0x0214
#define  DECON_WIN_EN(win)		BIT(4 * (win) + 0)
#define DECON_DATA_PATH_CONTROL_1	0x0218
#define DECON_MAX_WIN			6

/* Blender window registers, per window inside the DECON block */
#define WIN_START_POSITION(win)		(0x1008 + (win) * 0x30)
#define WIN_END_POSITION(win)		(0x100c + (win) * 0x30)

/* DPU_DMA channels, 0x16071000 + 0x1000 * channel.
 * Each channel has TWO banks: the normal registers (0x000.., the queued
 * state a flip writes) and a hardware shadow copy at +0x800 mirroring the
 * ACTIVE scanout state (the vendor dumps it as "SHADOW SFR").
 *
 * NOTE (measured live on this device, bootfb build, display active):
 * the fetch channel behind the sboot framebuffer is channel 0 -- exactly
 * what the stock DT's decon_f node declares with default_idma = <0x0>.
 * Channel 0 reads IN_CON=02000000 (format 0 = ARGB8888, IC_MAX 64),
 * SRC/IMG_SIZE=0b9005a0 (2960x1440) and BASE=0xcc000000 in BOTH banks;
 * channels 1..5 -- including the one the window's CHMAP nibble (5) would
 * suggest -- are all zero. The CHMAP value is a DMA *type* (G0/G1/VG0/
 * VG1/VGF0/VGF1), not the hardware channel index; Samsung's helper.c
 * maps G0 (channel 0) to CHMAP 5. The native handover must
 * therefore INHERIT the channel configuration untouched (programming
 * base=0 into the live channel kills the scanout) and only ever write
 * the base address for a flip. */
#define IDMA_SHD_BANK			0x800
#define IDMA_IN_CON			0x0008
#define  IDMA_IMG_FORMAT_XRGB8888	(4u << 11)
#define  IDMA_IMG_FORMAT_MASK		(0x1fu << 11)
#define IDMA_SRC_SIZE			0x0010
#define IDMA_IMG_SIZE			0x0018
#define IDMA_IN_BASE_ADDR_Y		0x0040

/*
 * DSIM0 (0x16080000), the MIPI host the bootloader configured and left
 * running. The fallback driver never reconfigures it; it only pushes single DCS
 * short writes through the packet FIFO, which is what turns the panel's
 * emission off and on. Layout from the vendor register header
 * (dpu_9810/regs-dsim.h).
 * This is the fallback path. A calibrated S9+ uses s9p-panel.c for all
 * commands, including the long packets required for brightness and wake.
 */
#define DSIM_PHYS			0x16080000
#define DSIM_INTSRC			0x0050
#define  DSIM_INTSRC_PH_FIFO_EMPTY	BIT(28)
#define DSIM_PKTHDR			0x0058
#define  DSIM_PKTHDR_ID(x)		((x) << 0)
#define  DSIM_PKTHDR_DATA0(x)		((x) << 8)
#define  DSIM_PKTHDR_DATA1(x)		((x) << 16)
#define MIPI_DCS_SHORT_WRITE		0x05
#define MIPI_DCS_ENTER_SLEEP_MODE	0x10
#define MIPI_DCS_EXIT_SLEEP_MODE	0x11
#define MIPI_DCS_SET_DISPLAY_OFF	0x28
#define MIPI_DCS_SET_DISPLAY_ON		0x29

/*
 * DCS timing from the MIPI DCS specification, which every Samsung AMOLED
 * controller in this family follows: after enter_sleep_mode the panel needs
 * a frame before its supplies are down, and after exit_sleep_mode the
 * internal boost converter needs 120 ms before it can be told to display
 * again. Sending set_display_on too early leaves the panel dark.
 */
#define PANEL_SLEEP_DELAY_MS		120
#define PANEL_FRAME_DELAY_MS		20

/*
 * Sending the panel DCS display-off is the difference between a black
 * screen and a dark one: the pixels stop emitting instead of being told to
 * show black. Switchable because it is the one thing here that writes to a
 * block the bootloader owns.
 */
static bool s9p_panel_dcs = true;
module_param_named(panel_dcs, s9p_panel_dcs, bool, 0644);
MODULE_PARM_DESC(panel_dcs, "send the panel DCS display off/on when blanking");

bool s9p_panel_dcs_enabled(void)
{
	return READ_ONCE(s9p_panel_dcs);
}

/*
 * set_display_off alone stops the emission but leaves the panel controller,
 * its gate driver and its boost converter running -- perhaps 150 mW, and on
 * a panel with a damaged spot it is still visibly lit from behind.
 * enter_sleep_mode is what actually shuts those down.
 *
 * It is a separate switch from panel_dcs because it is the riskier half: a
 * panel that does not come back out of sleep stays dark until the next
 * reboot, and this port does not carry the panel's power-on sequence (sboot
 * owns it).
 */
static bool s9p_panel_sleep = true;
module_param_named(panel_sleep, s9p_panel_sleep, bool, 0644);
MODULE_PARM_DESC(panel_sleep, "also put the panel into sleep mode when blanking");

#define PANEL_W				1440
#define PANEL_H				2960

/* The initial preference is independent of the active KMS mode. An explicit
 * native-only build retains the bootloader handover for recovery.
 */
static unsigned int s9p_resolution = 720;
module_param_named(resolution, s9p_resolution, uint, 0444);
MODULE_PARM_DESC(resolution, "preferred width: 720 (default), 1080 or 1440 (native only)");

struct s9p_decon {
	struct drm_device drm;
	struct drm_simple_display_pipe pipe;
	struct drm_connector connector;
	void __iomem *decon;
	void __iomem *dma_regs;		/* DPU_DMA region 0x16070000; the IDMA
					 * channel registers sit at
					 * 0x16071000 + 0x1000 * channel */
	unsigned int win;		/* the window sboot left scanning */
	unsigned int chan;		/* DPU_DMA channel behind that window */
	unsigned int width, height;
	unsigned int preferred_width;	/* zero for native-only fallback */
	struct s9p_dsu dsu;
	bool restore_failed;
	bool command_mode;		/* stock DT psr_mode=2: TE-driven */
	bool hw_trigger;		/* stock DT trig_mode=0 */
	bool enabled;
	bool flip_failed;
	/* Protected by drm.event_lock. Completion follows the active IDMA bank. */
	struct drm_pending_vblank_event *flip_event;
	u64 flip_cookie;
	u32 flip_address;
	bool flip_vblank_ref;
	struct drm_framebuffer *retained_fb;
	struct drm_framebuffer *retained_next_fb;
	u32 inherited_trig_ctrl;
	u32 inherited_path0;
	u32 inherited_path1;
	int irq_frame_start;
	/* one all-black frame, for display-off (see s9p_decon_blank) */
	void __iomem *dsim;		/* DSIM0, for DCS display off/on */
	struct s9p_panel *panel;
	void *black_cpu;
	dma_addr_t black_dma;
};

#define to_s9p_decon(x) container_of(x, struct s9p_decon, drm)

static void __iomem *s9p_chan_regs(const struct s9p_decon *priv,
				   unsigned int ch)
{
	/* per the stock DT: dpp@0x16021000 carries three ranges, the IDMA
	 * one starting at 0x16071000, one page per channel */
	return priv->dma_regs + 0x1000 + 0x1000 * ch;
}

static const u32 s9p_formats[] = {
	DRM_FORMAT_XRGB8888,
};

/* --------------------------------------------------------------- scanout */

static u32 s9p_shadow_mask(const struct s9p_decon *priv)
{
	/* DSU restarts DECON itself and must track the global update as well. */
	if (priv->preferred_width)
		return DECON_SHADOW_REQ_GLOBAL | DECON_SHADOW_REQ_WIN(priv->win);
	/* the vendor pan path requests the window bit only
	 * (decon_reg_update_req_window); the global bit is for GLOBAL_CONTROL
	 * changes, which this driver never makes. */
	return DECON_SHADOW_REQ_WIN(priv->win);
}

static u32 s9p_active_address(struct s9p_decon *priv)
{
	return readl(s9p_chan_regs(priv, priv->chan) +
		     IDMA_SHD_BANK + IDMA_IN_BASE_ADDR_Y);
}

/* Caller holds event_lock and has proved that old scanout is no longer read. */
static void s9p_complete_flip(struct s9p_decon *priv)
{
	if (!priv->flip_event)
		return;
	drm_crtc_send_vblank_event(&priv->pipe.crtc, priv->flip_event);
	priv->flip_event = NULL;
	if (priv->flip_vblank_ref) {
		priv->flip_vblank_ref = false;
		drm_crtc_vblank_put(&priv->pipe.crtc);
	}
}

/*
 * Poll interval for the shadow handshake.
 *
 * Before a flip the request is almost always already clear, so the first read
 * ends it. After a flip the wait is for the next TE edge, up to 16.7 ms away,
 * and a 10 us interval would put roughly 1600 timer wake-ups into every one
 * of the 60 frames a second. 250 us costs a quarter of a millisecond of
 * latency and turns that into 64.
 */
#define SHADOW_POLL_US		250
#define SHADOW_TIMEOUT_US	50000

static int s9p_wait_shadow_idle(struct s9p_decon *priv)
{
	u32 v;

	return readl_poll_timeout(priv->decon + DECON_SHADOW_REG_UPDATE_REQ,
				  v, (v & s9p_shadow_mask(priv)) == 0,
				  SHADOW_POLL_US, SHADOW_TIMEOUT_US);
}

static void s9p_hw_trigger_unmask(struct s9p_decon *priv)
{
	u32 v;

	if (!priv->command_mode || !priv->hw_trigger)
		return;

	/* read-modify-write: the inherited bits (incl. uniLoader's 0x1281
	 * bits 7/9/12) must survive; only the two proven bits change. */
	v = readl_relaxed(priv->decon + DECON_HW_SW_TRIG_CONTROL);
	v |= DECON_HW_TRIG_EN;
	v &= ~DECON_HW_TRIG_MASK_DECON;
	writel_relaxed(v, priv->decon + DECON_HW_SW_TRIG_CONTROL);
}

static void s9p_decon_program_address(struct s9p_decon *priv, dma_addr_t addr, u32 pitch)
{
	void __iomem *ch = s9p_chan_regs(priv, priv->chan);

	if (priv->preferred_width) {
		int ret = s9p_dsu_queue_frame(priv->drm.dev, priv->decon, ch,
					     priv->win, addr, priv->height << 16 | pitch / 4);

		if (ret)
			dev_warn_ratelimited(priv->drm.dev,
					     "%up frame submission failed: %d\n", priv->width, ret);
		return;
	}
	/* packed XRGB8888: the vendor writes the primary Y/C pair only;
	 * Y2/C2 are extra bitplanes of 10-bit formats, not ping-pong. */
	writel_relaxed((u32)addr, ch + IDMA_IN_BASE_ADDR_Y);
	writel_relaxed((u32)addr, ch + IDMA_IN_BASE_ADDR_Y + 4);
	wmb();
	/*
	 * Read-modify-write, as the vendor's decon_reg_update_req_window():
	 * the global request DECON2's DisplayPort setup leaves pending in
	 * this register (DP_CONNECTION_CONTROL lives in DECON0's globally
	 * shadowed range) must survive until the next TE latches it.
	 */
	writel_relaxed(readl_relaxed(priv->decon + DECON_SHADOW_REG_UPDATE_REQ) |
		       s9p_shadow_mask(priv),
		       priv->decon + DECON_SHADOW_REG_UPDATE_REQ);
	s9p_hw_trigger_unmask(priv);
}

/*
 * In native mode the fetch channel is left as sboot configured it (format, sizes,
 * alpha, the lot): it is the live pipeline feeding the panel, and the boot
 * framebuffer node describes the same layout we hand out (XRGB8888,
 * 1440*4 stride, 1440x2960). A flip only ever moves the base address.
 */

static irqreturn_t s9p_decon_irq(int irq, void *data)
{
	struct s9p_decon *priv = data;
	static bool mapped[3];
	u32 pend = readl_relaxed(priv->decon + DECON_INTERRUPT_PENDING);
	int i;

	/* First fire per IRQ line proves the 182/183/188 mapping. */
	for (i = 0; i < 3; i++) {
		if (irq == priv->irq_frame_start + i && !mapped[i]) {
			mapped[i] = true;
			dev_info(priv->drm.dev,
				 "irq %d (index %d) pending %08x\n",
				 irq, i, pend);
		}
	}

	if (pend & DECON_FRAME_START_INT_PEND) {
		unsigned long flags;
		u64 cookie;
		bool latched;

		writel_relaxed(DECON_FRAME_START_INT_PEND,
			       priv->decon + DECON_INTERRUPT_PENDING);
		spin_lock_irqsave(&priv->drm.event_lock, flags);
		/* Snapshot before vblank accounting. A worker publishing a new
		 * flip during handle_vblank must not inherit this IRQ's timestamp.
		 * Never hold event_lock across handle_vblank, which takes it too.
		 */
		cookie = priv->flip_cookie;
		latched = priv->flip_event &&
			  !(readl(priv->decon + DECON_SHADOW_REG_UPDATE_REQ) &
			    s9p_shadow_mask(priv)) &&
			  s9p_active_address(priv) == priv->flip_address;
		spin_unlock_irqrestore(&priv->drm.event_lock, flags);
		drm_crtc_handle_vblank(&priv->pipe.crtc);
		spin_lock_irqsave(&priv->drm.event_lock, flags);
		if (latched && cookie == priv->flip_cookie)
			s9p_complete_flip(priv);
		spin_unlock_irqrestore(&priv->drm.event_lock, flags);
	}
	if (pend & DECON_FRAME_DONE_INT_PEND)
		writel_relaxed(DECON_FRAME_DONE_INT_PEND,
			       priv->decon + DECON_INTERRUPT_PENDING);
	if (pend & DECON_EXTRA_INT_PEND) {
		u32 ext = readl_relaxed(priv->decon +
					DECON_EXTRA_INTERRUPT_PENDING);

		writel_relaxed(DECON_EXTRA_INT_PEND,
			       priv->decon + DECON_INTERRUPT_PENDING);
		writel_relaxed(ext, priv->decon + DECON_EXTRA_INTERRUPT_PENDING);
	}
	return IRQ_HANDLED;
}

static void s9p_frame_start_irq_set(struct s9p_decon *priv, bool on)
{
	u32 v = readl_relaxed(priv->decon + DECON_INTERRUPT_ENABLE);

	if (on)
		v |= DECON_INT_EN | DECON_FRAME_START_INT_EN;
	else
		v &= ~(DECON_INT_EN | DECON_FRAME_START_INT_EN);
	writel_relaxed(v, priv->decon + DECON_INTERRUPT_ENABLE);
}

static int s9p_decon_enable_vblank(struct drm_simple_display_pipe *pipe)
{
	s9p_frame_start_irq_set(container_of(pipe, struct s9p_decon, pipe),
				true);
	return 0;
}

static void s9p_decon_disable_vblank(struct drm_simple_display_pipe *pipe)
{
	s9p_frame_start_irq_set(container_of(pipe, struct s9p_decon, pipe),
				false);
}

/*
 * One DCS short write. The command FIFO is shared with the pixel path, so
 * the caller does this between frames; the status bit is cleared first and
 * then polled, exactly as the vendor driver does.
 */
static void s9p_decon_dcs(struct s9p_decon *priv, u8 command)
{
	u32 v;

	if (!priv->dsim || !s9p_panel_dcs_enabled())
		return;
	writel_relaxed(DSIM_INTSRC_PH_FIFO_EMPTY, priv->dsim + DSIM_INTSRC);
	writel_relaxed(DSIM_PKTHDR_ID(MIPI_DCS_SHORT_WRITE) |
		       DSIM_PKTHDR_DATA0(command) | DSIM_PKTHDR_DATA1(0),
		       priv->dsim + DSIM_PKTHDR);
	if (readl_poll_timeout_atomic(priv->dsim + DSIM_INTSRC, v,
				      v & DSIM_INTSRC_PH_FIFO_EMPTY, 10, 20000))
		dev_warn_once(priv->drm.dev,
			      "panel did not take DCS %02x (INTSRC=%08x)\n",
			      command, v);
}

/*
 * Panel down: stop the emission, then power the controller down. The order
 * is the one the MIPI DCS specification gives -- set_display_off first, so
 * the panel does not latch a half-drawn frame, then enter_sleep_mode.
 */
static void s9p_panel_down(struct s9p_decon *priv)
{
	if (priv->panel) {
		if (s9p_panel_dcs_enabled())
			s9p_panel_disable(priv->panel, READ_ONCE(s9p_panel_sleep));
		return;
	}
	s9p_decon_dcs(priv, MIPI_DCS_SET_DISPLAY_OFF);
	if (!s9p_panel_sleep)
		return;
	msleep(PANEL_FRAME_DELAY_MS);
	s9p_decon_dcs(priv, MIPI_DCS_ENTER_SLEEP_MODE);
	msleep(PANEL_SLEEP_DELAY_MS);
}

/* Panel up: the reverse, with the boost converter's settling time. */
static void s9p_panel_up(struct s9p_decon *priv)
{
	if (priv->panel) {
		if (s9p_panel_dcs_enabled())
			s9p_panel_wake(priv->panel);
		return;
	}
	if (s9p_panel_sleep) {
		s9p_decon_dcs(priv, MIPI_DCS_EXIT_SLEEP_MODE);
		msleep(PANEL_SLEEP_DELAY_MS);
	}
	s9p_decon_dcs(priv, MIPI_DCS_SET_DISPLAY_ON);
}

/* ----------------------------------------------------------------- pipe */

static void s9p_decon_pipe_enable(struct drm_simple_display_pipe *pipe,
				  struct drm_crtc_state *crtc_state,
				  struct drm_plane_state *plane_state)
{
	struct s9p_decon *priv = container_of(pipe, struct s9p_decon, pipe);
	struct drm_gem_dma_object *obj;

	/*
	 * DECON and DSIM have been running since the bootloader; "enabling"
	 * the pipeline means pointing the inherited fetch channel at our
	 * buffer (the first flip below) and arming the trigger. The channel
	 * configuration itself is never touched.
	 */
	s9p_panel_up(priv);
	obj = to_drm_gem_dma_obj(plane_state->fb->obj[0]);
	s9p_wait_shadow_idle(priv);
	s9p_decon_program_address(priv, obj->dma_addr, plane_state->fb->pitches[0]);
	/* Start the new frame before turning emission back on. */
	if (priv->panel && s9p_panel_dcs_enabled()) {
		if (s9p_wait_shadow_idle(priv))
			dev_warn_ratelimited(priv->drm.dev, "first panel frame did not latch\n");
		s9p_panel_enable(priv->panel);
	}
	s9p_frame_start_irq_set(priv, true);
	priv->enabled = true;
	drm_crtc_vblank_on(&pipe->crtc);
	/* Plane update runs before enable on a full modeset. Deliver its
	 * completion only after the new primary has latched, never on black.
	 */
	if (crtc_state->event) {
		unsigned long flags;

		spin_lock_irqsave(&priv->drm.event_lock, flags);
		drm_crtc_send_vblank_event(&pipe->crtc, crtc_state->event);
		crtc_state->event = NULL;
		spin_unlock_irqrestore(&priv->drm.event_lock, flags);
	}
}


/*
 * Turning the display off is three steps, because this is a MIPI command-mode
 * panel with its own frame memory: a panel that simply stops receiving frames
 * keeps showing the last one it got.
 *
 *  1. push one all-black frame, so the panel's own memory holds black if
 *     anything ever brings it back without a flip,
 *  2. set_display_off, which stops the emission,
 *  3. enter_sleep_mode, which powers the panel controller, its gate driver
 *     and its boost converter down -- this is the step that makes the panel
 *     actually dark instead of merely black. Measured against a damaged spot
 *     in this device's panel, step 2 alone still leaves it visibly lit.
 */
static void s9p_decon_blank(struct s9p_decon *priv)
{
	struct drm_framebuffer *fb = priv->pipe.plane.state->fb;
	struct drm_gem_dma_object *obj;

	/* The console only needs DISPLAY OFF. Keep its live scanout and the
	 * bootloader's DSC setup intact for the subsequent STAR recovery.
	 */
	if (!priv->preferred_width && priv->panel && s9p_panel_dcs_enabled() &&
	    !READ_ONCE(s9p_panel_sleep)) {
		s9p_panel_down(priv);
		return;
	}

	if (!priv->black_dma)
		return;
	if (s9p_wait_shadow_idle(priv))
		return;
	s9p_decon_program_address(priv, priv->black_dma, priv->width * 4);
	/*
	 * One frame has to leave for the panel to store it. The trigger is
	 * TE-driven at 60 Hz; 50 ms covers a frame even if TE is late.
	 */
	msleep(50);
	s9p_panel_down(priv);
	/* Park DSU on the permanent black frame. A later modeset from DPMS
	 * off must never roll back to a framebuffer the client released.
	 */
	if (fb && !priv->preferred_width) {
		/* leave the plane's own buffer as the programmed source again,
		 * so a re-enable without a flip shows the client's content */
		obj = to_drm_gem_dma_obj(fb->obj[0]);
		if (!s9p_wait_shadow_idle(priv))
			writel_relaxed((u32)obj->dma_addr,
				       s9p_chan_regs(priv, priv->chan) +
				       IDMA_IN_BASE_ADDR_Y);
	}
}

static void s9p_decon_pipe_disable(struct drm_simple_display_pipe *pipe)
{
	struct s9p_decon *priv = container_of(pipe, struct s9p_decon, pipe);
	unsigned long flags;

	/*
	 * Before the interrupt goes: the vblank core accounts for an enabled
	 * CRTC and warns ("driver forgot to call drm_crtc_vblank_off") on the
	 * first real DPMS off otherwise. It also releases anything waiting on
	 * a vblank that will now never arrive.
	 */
	drm_crtc_vblank_off(&pipe->crtc);
	/* The helper has swapped in the new state. An active-to-active
	 * modeset already switched on black; keep the panel awake for enable.
	 */
	if (!priv->preferred_width || !pipe->crtc.state->active)
		s9p_decon_blank(priv);
	s9p_frame_start_irq_set(priv, false);
	priv->enabled = false;
	/* blank() can fail or deliberately retain native scanout. A panel that
	 * stopped emitting does not prove IDMA stopped reading the old buffer.
	 */
	if (priv->black_dma &&
	    !(readl(priv->decon + DECON_SHADOW_REG_UPDATE_REQ) &
	      s9p_shadow_mask(priv)) &&
	    s9p_active_address(priv) == lower_32_bits(priv->black_dma)) {
		spin_lock_irqsave(&priv->drm.event_lock, flags);
		s9p_complete_flip(priv);
		WRITE_ONCE(priv->flip_failed, false);
		spin_unlock_irqrestore(&priv->drm.event_lock, flags);
		if (priv->retained_fb) {
			drm_framebuffer_put(priv->retained_fb);
			priv->retained_fb = NULL;
		}
		if (priv->retained_next_fb) {
			drm_framebuffer_put(priv->retained_next_fb);
			priv->retained_next_fb = NULL;
		}
	}
}

static void s9p_decon_pipe_update(struct drm_simple_display_pipe *pipe,
				  struct drm_plane_state *old_state)
{
	struct s9p_decon *priv = container_of(pipe, struct s9p_decon, pipe);
	struct drm_crtc *crtc = &pipe->crtc;
	struct drm_crtc_state *crtc_state = crtc->state;
	struct drm_gem_dma_object *obj;
	struct drm_framebuffer *fb = pipe->plane.state->fb;
	unsigned long flags;
	struct drm_framebuffer *previous = NULL;

	/* A commit accepted before the previous worker failed may reach here
	 * after the dependency timeout. Never overwrite its retained DMA pin
	 * or pending event, and never program another framebuffer after failure.
	 */
	if (READ_ONCE(priv->flip_failed))
		return;
	if (fb && priv->enabled) {
		bool changed, vblank_ok = true;

		obj = to_drm_gem_dma_obj(fb->obj[0]);
		changed = s9p_active_address(priv) != lower_32_bits(obj->dma_addr);
		if (changed) {
			/* The atomic helper can time out. Keep the old DMA allocation
			 * alive until an observed latch or a safe CRTC disable.
			 */
			spin_lock_irqsave(&crtc->dev->event_lock, flags);
			previous = old_state ? old_state->fb : NULL;
			if (previous)
				drm_framebuffer_get(previous);
			if (crtc_state->event) {
				priv->flip_vblank_ref = !drm_crtc_vblank_get(crtc);
				vblank_ok = priv->flip_vblank_ref;
				priv->flip_cookie++;
				priv->flip_address = lower_32_bits(obj->dma_addr);
				priv->flip_event = crtc_state->event;
				crtc_state->event = NULL;
			}
			spin_unlock_irqrestore(&crtc->dev->event_lock, flags);
		}
		if (!vblank_ok) {
			drm_err(&priv->drm, "cannot enable flip completion IRQ\n");
			WRITE_ONCE(priv->flip_failed, true);
		} else if (s9p_wait_shadow_idle(priv)) {
			drm_err(&priv->drm,
				"previous shadow update stuck, skipping flip\n");
			WRITE_ONCE(priv->flip_failed, true);
		} else {
			s9p_decon_program_address(priv, obj->dma_addr, fb->pitches[0]);
			/*
			 * The vendor's wait_update_done_and_mask half of the
			 * handshake. The new base address only becomes the one
			 * DECON reads when the shadow request is latched at a
			 * TE edge; until then the block is still fetching the
			 * previous framebuffer.
			 *
			 * Returning before the latch lets the atomic helper
			 * finish the commit and hand that previous framebuffer
			 * back to the compositor, which then draws the next
			 * frame into it while DECON is still reading it. On
			 * screen that is a torn, half-drawn frame right after
			 * every click, followed by the correct one.
			 */
			if (s9p_wait_shadow_idle(priv) ||
			    s9p_active_address(priv) != lower_32_bits(obj->dma_addr)) {
				drm_err_ratelimited(&priv->drm,
					"flip did not latch within 50 ms\n");
				WRITE_ONCE(priv->flip_failed, true);
			} else if (changed) {
				/* Release only this update's pin, never an IRQ-shared
				 * slot which a later commit could already have replaced.
				 */
				if (previous)
					drm_framebuffer_put(previous);
				previous = NULL;
			}
		}
	}
	if (previous)
		priv->retained_fb = previous;
	if (READ_ONCE(priv->flip_failed)) {
		/* The target may latch after the timeout. Keep both possible DMA
		 * sources alive until disable proves the permanent black is active.
		 */
		if (fb) {
			drm_framebuffer_get(fb);
			priv->retained_next_fb = fb;
		}
		return;
	}

	/* Completion can let userspace swap in its next atomic state while
	 * this worker is still polling. Only touch this update's event.
	 */
	if (crtc_state->event && (priv->enabled || !crtc_state->active)) {
		unsigned long flags;

		spin_lock_irqsave(&crtc->dev->event_lock, flags);
		if (crtc_state->active &&
		    drm_crtc_vblank_get(crtc) == 0)
			drm_crtc_arm_vblank_event(crtc, crtc_state->event);
		else
			drm_crtc_send_vblank_event(crtc, crtc_state->event);
		crtc_state->event = NULL;
		spin_unlock_irqrestore(&crtc->dev->event_lock, flags);
	}
}

/* CVT rounds 1080 down to 1072. Describe the exact command-mode surface
 * with Samsung's porches; DSIM keeps its 900 MHz link. Use the same timings
 * for connector probing and validation of userspace mode blobs.
 */
static void s9p_decon_fill_mode(struct drm_display_mode *mode,
				const struct s9p_dsu_mode *profile)
{
	mode->hdisplay = profile->width;
	mode->hsync_start = mode->hdisplay + 2;
	mode->hsync_end = mode->hsync_start + 2;
	mode->htotal = mode->hsync_end + 2;
	mode->vdisplay = profile->height;
	mode->vsync_start = mode->vdisplay + 15;
	mode->vsync_end = mode->vsync_start + 1;
	mode->vtotal = mode->vsync_end + 3;
	mode->clock = DIV_ROUND_CLOSEST(mode->htotal * mode->vtotal * 60, 1000);
}

static enum drm_mode_status s9p_decon_mode_valid(struct drm_simple_display_pipe *pipe,
						const struct drm_display_mode *mode)
{
	struct s9p_decon *priv = container_of(pipe, struct s9p_decon, pipe);
	const struct s9p_dsu_mode *profile = s9p_dsu_find_mode(mode->hdisplay);
	struct drm_display_mode expected = { };

	if (!profile || (!priv->preferred_width && profile != &s9p_native_mode))
		return MODE_BAD;
	s9p_decon_fill_mode(&expected, profile);
	if (mode->clock != expected.clock || !drm_mode_equal(mode, &expected))
		return MODE_BAD;
	return MODE_OK;
}

static int s9p_decon_pipe_check(struct drm_simple_display_pipe *pipe,
			       struct drm_plane_state *state,
			       struct drm_crtc_state *crtc_state)
{
	struct s9p_decon *priv = container_of(pipe, struct s9p_decon, pipe);
	const struct drm_display_mode *mode = &crtc_state->mode;
	struct drm_framebuffer *fb = state->fb;
	struct drm_gem_dma_object *obj;

	/* Check the proposed state, including TEST_ONLY, without changing the
	 * live mode. DSU uses packed XRGB8888 pixels with no crop or offset.
	 */
	if (!fb)
		return 0;
	if (s9p_decon_mode_valid(pipe, mode) != MODE_OK ||
	    fb->width != mode->hdisplay || fb->height != mode->vdisplay ||
	    fb->offsets[0] || state->src_x || state->src_y ||
	    fb->pitches[0] < fb->width * 4 || fb->pitches[0] % 4 ||
	    fb->pitches[0] / 4 > 0xffff ||
	    (!priv->preferred_width && fb->pitches[0] != PANEL_W * 4))
		return -EINVAL;
	obj = to_drm_gem_dma_obj(fb->obj[0]);
	if (!obj->dma_addr || upper_32_bits(obj->dma_addr) ||
	    upper_32_bits(obj->dma_addr + (fb->height - 1) * fb->pitches[0] + fb->width * 4 - 1))
		return -EINVAL;
	return 0;
}

static const struct drm_simple_display_pipe_funcs s9p_pipe_funcs = {
	.mode_valid = s9p_decon_mode_valid,
	.check = s9p_decon_pipe_check,
	.enable = s9p_decon_pipe_enable,
	.disable = s9p_decon_pipe_disable,
	.update = s9p_decon_pipe_update,
	.enable_vblank = s9p_decon_enable_vblank,
	.disable_vblank = s9p_decon_disable_vblank,
};

/* ------------------------------------------------------------- connector */

static int s9p_decon_get_modes(struct drm_connector *connector)
{
	static const unsigned int widths[] = { 720, 1080, PANEL_W };
	struct s9p_decon *priv = container_of(connector, struct s9p_decon,
					      connector);
	unsigned int preferred = priv->preferred_width ?: PANEL_W;
	int count = 0;
	size_t i;

	for (i = 0; i < ARRAY_SIZE(widths); i++) {
		struct drm_display_mode *mode;

		if (!priv->preferred_width && widths[i] != PANEL_W)
			continue;
		mode = drm_mode_create(connector->dev);
		if (!mode)
			continue;
		s9p_decon_fill_mode(mode, s9p_dsu_find_mode(widths[i]));
		mode->type = DRM_MODE_TYPE_DRIVER;
		if (widths[i] == preferred)
			mode->type |= DRM_MODE_TYPE_PREFERRED;
		drm_mode_set_name(mode);
		drm_mode_probed_add(connector, mode);
		count++;
	}

	/* 6.4 inch diagonal; userspace uses this for its scale factor. */
	connector->display_info.width_mm = 68;
	connector->display_info.height_mm = 140;

	return count;
}

static enum drm_connector_status
s9p_decon_detect(struct drm_connector *connector, bool force)
{
	return connector_status_connected;
}

static const struct drm_connector_helper_funcs s9p_conn_help = {
	.get_modes = s9p_decon_get_modes,
};

static const struct drm_connector_funcs s9p_conn_funcs = {
	.reset = drm_atomic_helper_connector_reset,
	.detect = s9p_decon_detect,
	.fill_modes = drm_helper_probe_single_connector_modes,
	.destroy = drm_connector_cleanup,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
};

/* ------------------------------------------------------------- drm device */

static void s9p_decon_commit_tail(struct drm_atomic_commit *state)
{
	struct drm_device *drm = state->dev;

	drm_atomic_helper_commit_modeset_disables(drm, state);
	drm_atomic_helper_commit_planes(drm, state, 0);
	drm_atomic_helper_commit_modeset_enables(drm, state);
	drm_atomic_helper_fake_vblank(state);
	drm_atomic_helper_commit_hw_done(state);
	/* The IRQ already proves the latch. Waiting for a fresh vblank here
	 * stalls cleanup for another refresh and throttles queued commits.
	 */
	drm_atomic_helper_wait_for_flip_done(drm, state);
	drm_atomic_helper_cleanup_planes(drm, state);
}

static const struct drm_mode_config_helper_funcs s9p_mode_helpers = {
	.atomic_commit_tail = s9p_decon_commit_tail,
};

static void s9p_decon_modeset_tail(struct work_struct *work)
{
	struct drm_atomic_commit *state = container_of(work, struct drm_atomic_commit,
						       commit_work);

	/* The preflight only reads our black buffer. Wait for the compositor's
	 * render fence before pipe_enable submits the new primary buffer.
	 */
	drm_atomic_helper_wait_for_fences(state->dev, state, false);
	drm_atomic_helper_wait_for_dependencies(state);
	s9p_decon_commit_tail(state);
	drm_atomic_helper_commit_cleanup_done(state);
	drm_atomic_commit_put(state);
}

static int s9p_decon_atomic_commit(struct drm_device *drm, struct drm_atomic_commit *state,
				    bool nonblock)
{
	struct s9p_decon *priv = to_s9p_decon(drm);
	struct drm_crtc *crtc = &priv->pipe.crtc;
	struct drm_crtc_state *next = drm_atomic_get_new_crtc_state(state, crtc);
	struct drm_crtc_state *old;
	struct s9p_dsu_frame previous;
	const struct s9p_dsu_mode *mode;
	int ret;

	if (priv->restore_failed)
		return -EIO;
	/* A disable remains available to quiesce scanout after a latch timeout. */
	if (READ_ONCE(priv->flip_failed) && (!next || next->active))
		return -EIO;
	if (!next || !next->active || next->mode.hdisplay == priv->width)
		return drm_atomic_helper_commit(drm, state, nonblock);

	/* A simple-pipe enable callback cannot report a failed modeset. Split
	 * the helper commit only for geometry changes, while the old buffer is
	 * pinned and a failed DSU transaction can still abort the ioctl.
	 */
	mode = s9p_dsu_find_mode(next->mode.hdisplay);
	if (!priv->preferred_width || !mode || !s9p_panel_dcs_enabled() ||
	    !drm_atomic_crtc_needs_modeset(next))
		return -EIO;
	old = drm_atomic_get_old_crtc_state(state, crtc);
	if (nonblock && old->commit &&
	    (!completion_done(&old->commit->hw_done) || !completion_done(&old->commit->flip_done)))
		return -EBUSY;
	ret = drm_atomic_helper_setup_commit(state, nonblock);
	if (ret)
		return ret;
	ret = drm_atomic_helper_prepare_planes(drm, state);
	if (ret)
		return ret;
	if (!nonblock) {
		ret = drm_atomic_helper_wait_for_fences(drm, state, true);
		if (ret)
			goto unprepare;
	}

	/* This device has one CRTC, one primary plane and one connector. Its
	 * modeset lock excludes new commits; drain the previous worker before
	 * touching its scanout. A disabled CRTC must be parked on black.
	 */
	if (drm_crtc_commit_wait(old->commit)) {
		ret = -EIO;
		goto unprepare;
	}
	previous.mode = s9p_dsu_find_mode(priv->width);
	if (old->active) {
		struct drm_framebuffer *fb = priv->pipe.plane.state->fb;

		previous.address = to_drm_gem_dma_obj(fb->obj[0])->dma_addr;
		previous.pitch = fb->pitches[0];
	} else {
		previous.address = priv->black_dma;
		previous.pitch = priv->width * 4;
		s9p_panel_up(priv);
	}
	ret = s9p_panel_switch_mode(priv->panel, &priv->dsu, &previous, mode, priv->black_dma);
	if (ret <= 0) {
		priv->restore_failed = ret < 0;
		if (!old->active && !priv->restore_failed)
			s9p_panel_down(priv);
		ret = -EIO;
		goto unprepare;
	}

	/* The previous commit has completed. No interruptible waits or other
	 * fallible operations remain between successful DSU and state swap.
	 */
	ret = drm_atomic_helper_swap_state(state, false);
	if (WARN_ON(ret)) {
		priv->restore_failed = true;
		goto unprepare;
	}
	priv->width = mode->width;
	priv->height = mode->height;
	drm_atomic_commit_get(state);
	INIT_WORK(&state->commit_work, s9p_decon_modeset_tail);
	if (nonblock)
		queue_work(system_dfl_wq, &state->commit_work);
	else
		s9p_decon_modeset_tail(&state->commit_work);
	return 0;

unprepare:
	drm_atomic_helper_unprepare_planes(drm, state);
	return ret;
}

static const struct drm_mode_config_funcs s9p_mode_funcs = {
	.fb_create = drm_gem_fb_create,
	.atomic_check = drm_atomic_helper_check,
	.atomic_commit = s9p_decon_atomic_commit,
};

DEFINE_DRM_GEM_FOPS(s9p_fops);

static const struct drm_driver s9p_drm_driver = {
	.driver_features = DRIVER_GEM | DRIVER_MODESET | DRIVER_ATOMIC,
	DRM_GEM_DMA_DRIVER_OPS,
	.fbdev_probe = drm_fbdev_dma_driver_fbdev_probe,
	.fops = &s9p_fops,
	.name = DRIVER_NAME,
	.desc = "Galaxy S9+ DECON scanout",
	.major = 1,
	.minor = 1,
};

/* ---------------------------------------------------------------- probe */

static int s9p_decon_select_mode(struct platform_device *pdev, struct s9p_decon *priv)
{
	const struct s9p_dsu_mode *mode = s9p_dsu_find_mode(s9p_resolution);
	struct s9p_dsu *dsu = &priv->dsu;
	int ret;

	if (s9p_resolution == PANEL_W)
		return 0;
	if (!mode || priv->chan != 0 || !s9p_panel_supports_dsu(priv->panel)) {
		dev_warn(&pdev->dev, "unsupported width %u, panel or route; retaining native mode\n",
			 s9p_resolution);
		return 0;
	}
	/* Resource 2 is only G0's preprocessor. The DMA range at resource 1
	 * does not include it. Older device trees can still run native mode.
	 */
	dsu->dev = &pdev->dev;
	dsu->decon = priv->decon;
	dsu->dsim = priv->dsim;
	dsu->idma = s9p_chan_regs(priv, priv->chan);
	dsu->win = priv->win;
	dsu->dpp = devm_platform_ioremap_resource(pdev, 2);
	if (IS_ERR(dsu->dpp)) {
		dev_warn(&pdev->dev, "G0 DPP unavailable: %ld; retaining native mode\n",
			 PTR_ERR(dsu->dpp));
		return 0;
	}
	ret = s9p_panel_switch_mode(priv->panel, dsu, NULL, mode, priv->black_dma);
	if (ret <= 0)
		return ret;
	priv->width = mode->width;
	priv->height = mode->height;
	priv->preferred_width = mode->width;
	return 0;
}

static int s9p_decon_probe(struct platform_device *pdev)
{
	struct s9p_decon *priv;
	struct drm_device *drm;
	u32 win_en, win_chmap, base, src, img;
	int ret, i, nirq = 0;

	priv = devm_drm_dev_alloc(&pdev->dev, &s9p_drm_driver,
				  struct s9p_decon, drm);
	if (IS_ERR(priv))
		return PTR_ERR(priv);
	drm = &priv->drm;

	priv->decon = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(priv->decon))
		return PTR_ERR(priv->decon);
	priv->dma_regs = devm_platform_ioremap_resource(pdev, 1);
	if (IS_ERR(priv->dma_regs))
		return PTR_ERR(priv->dma_regs);

	/*
	 * Identify the live window by geometry -- NEVER by reading DPP
	 * registers of arbitrary windows here: a clock-gated channel bus-
	 * aborts on read and wedges the SoC silently (measured). The sboot
	 * scanout window is the enabled fullscreen one.
	 */
	win_en = readl_relaxed(priv->decon + DECON_DATA_PATH_CONTROL_0);
	win_chmap = readl_relaxed(priv->decon + DECON_DATA_PATH_CONTROL_1);
	priv->inherited_path0 = win_en;
	priv->inherited_path1 = win_chmap;
	priv->inherited_trig_ctrl =
		readl_relaxed(priv->decon + DECON_HW_SW_TRIG_CONTROL);

	priv->win = DECON_MAX_WIN;
	for (i = 0; i < DECON_MAX_WIN; i++) {
		u32 start, end;

		if (!(win_en & DECON_WIN_EN(i)))
			continue;
		start = readl_relaxed(priv->decon + WIN_START_POSITION(i));
		end = readl_relaxed(priv->decon + WIN_END_POSITION(i));
		dev_info(&pdev->dev,
			 "window %u: enabled, chmap %u, start %08x end %08x\n",
			 i, (win_chmap >> (4 * i)) & 0x7, start, end);
		if (start == 0 && end == ((PANEL_H - 1) << 16 | (PANEL_W - 1))) {
			priv->win = i;
			priv->chan = (win_chmap >> (4 * i)) & 0x7;
		}
	}

	/*
	 * The channel comes from live evidence, not from the CHMAP nibble:
	 * CHMAP is a DMA type (G0..VGF1), and sboot wired the window to
	 * channel 0 (stock DT default_idma = <0x0>), whose shadow bank holds
	 * the scanout address 0xcc000000. Candidate channels are 0 and the
	 * CHMAP-derived one -- both are proven readable in a fresh boot
	 * (channel 0 is the active fetch, channel 5 was read throughout
	 * earlier probes without a bus wedge). Anything else is not touched;
	 * no blind scans: a read into a really clock-gated channel wedges
	 * the SoC and arm64 does not fix external aborts via the exception
	 * table.
	 */
	if (priv->win == DECON_MAX_WIN) {
		dev_err(&pdev->dev,
			"no fullscreen DECON window (path0=%08x path1=%08x)\n",
			win_en, win_chmap);
		return -ENODEV;
	}

	{
		static const unsigned int candidates[] = { 0 };
		unsigned int chmap_chan = (win_chmap >> (4 * priv->win)) & 0x7;
		bool found = false;
		unsigned int ci, ch;

		for (ci = 0; ci < ARRAY_SIZE(candidates) && !found; ci++) {
			ch = candidates[ci];
			if (readl_relaxed(s9p_chan_regs(priv, ch) +
					  IDMA_SHD_BANK + IDMA_IN_BASE_ADDR_Y)
			    == S9P_SBOOT_FB_BASE) {
				priv->chan = ch;
				found = true;
			}
		}
		if (!found && chmap_chan < DECON_MAX_WIN &&
		    readl_relaxed(s9p_chan_regs(priv, chmap_chan) +
				  IDMA_SHD_BANK + IDMA_IN_BASE_ADDR_Y)
		    == S9P_SBOOT_FB_BASE) {
			priv->chan = chmap_chan;
			found = true;
		}
		if (!found) {
			dev_err(&pdev->dev,
				"no fetch channel carries the sboot framebuffer (chmap_chan=%u)\n",
				chmap_chan);
			return -ENODEV;
		}
	}

	/*
	 * Identification evidence. Both banks should carry the sboot
	 * configuration; log it once so a mismatch is visible in the log.
	 */
	base = readl_relaxed(s9p_chan_regs(priv, priv->chan) +
			     IDMA_SHD_BANK + IDMA_IN_BASE_ADDR_Y);
	src = readl_relaxed(s9p_chan_regs(priv, priv->chan) + IDMA_SRC_SIZE);
	img = readl_relaxed(s9p_chan_regs(priv, priv->chan) + IDMA_IMG_SIZE);
	dev_info(&pdev->dev,
		 "inherited channel %u: shadow_base=%08x normal_base=%08x src_size=%08x img_size=%08x con=%08x\n",
		 priv->chan, base,
		 readl_relaxed(s9p_chan_regs(priv, priv->chan) +
			       IDMA_IN_BASE_ADDR_Y), src, img,
		 readl_relaxed(s9p_chan_regs(priv, priv->chan) + IDMA_IN_CON));

	/*
	 * Stock DT: psr_mode=2 (MIPI command mode), trig_mode=0 (hardware
	 * trigger, TE-driven), dsi_mode=0 (single DSI). In command mode a
	 * frame only transfers after the trigger is unmasked and TE fires.
	 */
	priv->command_mode = true;
	priv->hw_trigger = true;
	priv->width = PANEL_W;
	priv->height = PANEL_H;

	/* Enable only our observation interrupt, read-modify-write. */
	s9p_frame_start_irq_set(priv, false);
	for (i = 0; i < 3; i++) {
		int irq = platform_get_irq(pdev, i);

		if (irq < 0)
			continue;
		ret = devm_request_irq(&pdev->dev, irq, s9p_decon_irq, 0,
				       "s9p-decon", priv);
		if (ret == 0) {
			if (nirq == 0)
				priv->irq_frame_start = irq;
			nirq++;
		} else {
			dev_warn(&pdev->dev, "irq %d: %d\n", i, ret);
		}
	}
	dev_info(&pdev->dev,
		 "take over win=%u ch=%u trig=%08x, %d irq(s), command-mode\n",
		 priv->win, priv->chan, priv->inherited_trig_ctrl, nirq);

	/*
	 * Take the display away from simpledrm. The /chosen framebuffer node
	 * stays enabled so the early boot is identical to the bootfb builds
	 * that are proven on this device; this evicts the generic driver
	 * (and with it the phantom second KMS device mutter would otherwise
	 * drive as a second monitor). fbcon moves over to this driver's fbdev.
	 */
	/*
	 * One black frame, allocated once from CMA. Writing black into the
	 * client's own buffer instead would corrupt what it hands back on
	 * the next flip.
	 */
	priv->dsim = devm_ioremap(&pdev->dev, DSIM_PHYS, 0x100);

	priv->black_cpu = dma_alloc_wc(&pdev->dev, S9P_BLACK_BYTES,
				       &priv->black_dma, GFP_KERNEL);
	if (priv->black_cpu)
		memset(priv->black_cpu, 0, S9P_BLACK_BYTES);
	else
		dev_warn(&pdev->dev, "no black frame: display-off keeps the last image\n");

	aperture_remove_conflicting_devices(S9P_SBOOT_FB_BASE,
					    PANEL_W * PANEL_H * 4, DRIVER_NAME);

	drm_mode_config_init(drm);
	drm->mode_config.funcs = &s9p_mode_funcs;
	drm->mode_config.helper_private = &s9p_mode_helpers;

	ret = drm_connector_init(drm, &priv->connector, &s9p_conn_funcs,
				 DRM_MODE_CONNECTOR_DSI);
	if (ret)
		goto err_config;
	drm_connector_helper_add(&priv->connector, &s9p_conn_help);

	ret = drm_simple_display_pipe_init(drm, &priv->pipe, &s9p_pipe_funcs,
					   s9p_formats,
					   ARRAY_SIZE(s9p_formats), NULL,
					   &priv->connector);
	if (ret)
		goto err_config;

	drm_mode_config_reset(drm);
	ret = drm_vblank_init(drm, 1);
	if (ret)
		goto err_config;

	if (priv->dsim && s9p_panel_dcs_enabled() &&
	    of_machine_is_compatible("samsung,star2lte")) {
		priv->panel = s9p_panel_create(&pdev->dev, priv->dsim);
		if (IS_ERR(priv->panel)) {
			dev_warn(&pdev->dev,
				 "STAR2 panel setup failed: %ld; retaining bootloader brightness\n",
				 PTR_ERR(priv->panel));
			priv->panel = NULL;
		}
	}

	ret = s9p_decon_select_mode(pdev, priv);
	if (ret)
		goto err_config;
	drm->mode_config.min_width = priv->preferred_width ? 720 : PANEL_W;
	drm->mode_config.max_width = PANEL_W;
	drm->mode_config.min_height = priv->preferred_width ? 1480 : PANEL_H;
	drm->mode_config.max_height = PANEL_H;

	ret = drm_dev_register(drm, 0);
	if (ret)
		goto err_config;

	drm_client_setup_with_fourcc(drm, s9p_formats[0]);
	drm_info(drm, "DECON scanout %ux%u on window %u\n",
		 priv->width, priv->height, priv->win);
	return 0;

err_config:
	drm_mode_config_cleanup(drm);
	return ret;
}

static const struct of_device_id s9p_decon_of_match[] = {
	{ .compatible = "samsung,exynos9810-decon" },
	{ },
};
MODULE_DEVICE_TABLE(of, s9p_decon_of_match);

static struct platform_driver s9p_decon_driver = {
	.probe = s9p_decon_probe,
	.driver = {
		.name = "s9p-decon",
		.of_match_table = s9p_decon_of_match,
	},
};
/* after simpledrm (a device_initcall) has bound, so the eviction above
 * finds it and it cannot come back afterwards */
static int __init s9p_decon_init(void)
{
	return platform_driver_register(&s9p_decon_driver);
}
late_initcall(s9p_decon_init);

MODULE_DESCRIPTION("Galaxy S9+ DECON scanout (bootloader display takeover)");
MODULE_LICENSE("GPL v2");
