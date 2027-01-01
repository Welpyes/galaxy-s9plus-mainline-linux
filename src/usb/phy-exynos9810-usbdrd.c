// SPDX-License-Identifier: GPL-2.0
/*
 * USB 2.0 (UTMI+) PHY of the Samsung Exynos 9810.
 * SuperSpeed PHY adapted from Sourajit Karmakar's Exynos9810 port,
 * android_kernel_samsung_exynos9810-mainline, commit 0fa2c8be2855.
 * Copyright (c) 2017 Samsung Electronics Co., Ltd.
 *
 * The block is Samsung's "USB DRD combo PHY" in its 3.0 revision
 * (phy_version 0x300, sub_phy_version 0x400 in the vendor device tree).
 * The register sequence below is the vendor CAL for EXYNOS_USBCON_VER_03_0_0
 * (phy_exynos_usb_v3p1_enable / _disable / _pipe_ovrd / rewa_ready in
 * phy-exynos-usb3p1.c of the Samsung 4.9 kernel), transcribed step by step
 * with the board's own settings folded in:
 *
 *   common_block_disable = 1   -> HSP_COMMONONN set
 *   is_not_vbus_pad = 1        -> VBUS forced valid, bus filter bypassed
 *   use_io_for_ovc = 0         -> over-current from the hub, not a pad
 *   hs_rewa = 1                -> ReWA block parked in its "ready" state
 *   dual_phy = 0               -> DUALPHYSEL untouched
 *
 * Nothing here is borrowed from the Exynos 850/990 path of the mainline
 * driver: that path writes SSPPLLCTL FSEL and the PHY20 POR bits, neither of
 * which the 9810 vendor code touches, and it skips the Q-channel and link
 * reset steps the vendor code performs first.
 *
 * At PHY 0 initialization only the high-speed side is brought up.
 * The SuperSpeed/DP combo PMA at 0x110a0000 stays powered down
 * (PMA_LOW_PWRN), exactly as the vendor does before the USB3 PHY
 * instance is enabled.
 */
#include <linux/atomic.h>
#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/usb/typec_mux.h>

/* USBCON register block at 0x11100000 (vendor phy-exynos-usb3p1-reg.h) */
#define USBCON_CTRL_VER			0x00
#define USBCON_LINK_CTRL		0x04
#define  LINKCTRL_PIPE3_FORCE_RX_ELEC_IDLE	BIT(18)
#define  LINKCTRL_PIPE3_FORCE_PHY_STATUS	BIT(17)
#define  LINKCTRL_PIPE3_FORCE_EN		BIT(16)
#define  LINKCTRL_DIS_QACT_BUSPEND		BIT(13)
#define  LINKCTRL_DIS_QACT_LINKGATE		BIT(12)
#define  LINKCTRL_DIS_QACT_ID0			BIT(11)
#define  LINKCTRL_DIS_QACT_VBUS_VALID		BIT(10)
#define  LINKCTRL_DIS_QACT_BVALID		BIT(9)
#define  LINKCTRL_FORCE_QACT			BIT(8)
#define  LINKCTRL_BUS_FILTER_BYPASS_MASK	(0xf << 4)
#define USBCON_LINK_PORT		0x08
#define  LINKPORT_HUB_PORT_SEL_OCD_U3		BIT(3)
#define  LINKPORT_HUB_PORT_SEL_OCD_U2		BIT(2)
#define USBCON_CLKRST			0x20
#define  CLKRST_LINK_PCLK_SEL			BIT(7)
#define  CLKRST_PHY_SW_RST			BIT(3)
#define  CLKRST_PHY_RST_SEL			BIT(2)
#define  CLKRST_PORT_RST			BIT(1)
#define  CLKRST_LINK_SW_RST			BIT(0)
#define USBCON_PWR			0x24
#define USBCON_SSP_PLL			0x30
#define USBCON_COMBO_PMA_CTRL		0x48
#define  PMA_LOW_PWRN				BIT(4)
#define PMA_PLL_REF_REQ			GENMASK(11, 10)
#define PMA_REF_FREQ			GENMASK(9, 8)
#define PMA_TRSV_SW_RST			BIT(3)
#define PMA_CMN_SW_RST			BIT(2)
#define PMA_INIT_SW_RST			BIT(1)
#define PMA_APB_SW_RST			BIT(0)
#define USBCON_UTMI			0x50
#define  UTMI_FORCE_VBUSVALID			BIT(5)
#define  UTMI_FORCE_BVALID			BIT(4)
#define  UTMI_DP_PULLDOWN			BIT(3)
#define  UTMI_DM_PULLDOWN			BIT(2)
#define  UTMI_FORCE_SUSPEND			BIT(1)
#define  UTMI_FORCE_SLEEP			BIT(0)
#define USBCON_HSP			0x54
#define  HSP_VBUSVLDEXTSEL			BIT(13)
#define  HSP_VBUSVLDEXT				BIT(12)
#define  HSP_EN_UTMISUSPEND			BIT(9)
#define  HSP_COMMONONN				BIT(8)
#define USBCON_HSP_TUNE			0x58
#define  HSP_TUNE_TXVREF_MASK			(0xfu << 28)
#define  HSP_TUNE_TXVREF(x)			(((x) & 0xfu) << 28)
#define  HSP_TUNE_TXRISE_MASK			(0x3 << 24)
#define  HSP_TUNE_TXRISE(x)			(((x) & 0x3) << 24)
#define  HSP_TUNE_TXRES_MASK			(0x3 << 21)
#define  HSP_TUNE_TXRES(x)			(((x) & 0x3) << 21)
#define  HSP_TUNE_TXPREEMPA_MASK		(0x3 << 18)
#define  HSP_TUNE_TXPREEMPA(x)			(((x) & 0x3) << 18)
#define  HSP_TUNE_SQRX_MASK			(0x7 << 8)
#define  HSP_TUNE_SQRX(x)			(((x) & 0x7) << 8)
#define  HSP_TUNE_COMPDIS_MASK			(0x7 << 0)
#define  HSP_TUNE_COMPDIS(x)			(((x) & 0x7) << 0)
#define USBCON_HSP_TEST			0x5c
#define  HSP_TEST_SIDDQ				BIT(24)
#define USBCON_HSP_PLL_TUNE		0x60
#define USBCON_REWA_ENABLE		0x100
#define  REWA_ENABLE_HS_REWA_EN			BIT(0)
#define USBCON_HSREWA_CTRL		0x108
#define  HSREWA_CTRL_DIG_BYPASS_CON_EN		BIT(28)
#define  HSREWA_CTRL_DPDM_MON_SEL		BIT(24)
#define USBCON_HSREWA_REFTO		0x10c
#define USBCON_HSREWA_HSTK		0x110
#define USBCON_HSREWA_INT1_MASK		0x11c
#define  HSREWA_INT1_ALL			(BIT(18) | BIT(17) | BIT(16) | \
						 BIT(2) | BIT(1) | BIT(0))

/* USB/DP combo PHY, PMA registers. All of them are 8 bits wide. */
#define PMA_CMN_R0E			0x0038
#define PMA_CMN_R0F			0x003c
#define PMA_CMN_R10			0x0040
#define PMA_CMN_R24			0x0090
#define CMN24_SSC_EN			BIT(0)
#define PMA_CMN_R25			0x0094
#define PMA_CMN_R26			0x0098
#define PMA_CMN_R27			0x009c
#define PMA_CMN_R2C			0x00b0
#define CMN2C_MAN_USBDP_MODE		GENMASK(2, 1)
#define CMN2C_MAN_USBDP_MODE_EN		BIT(0)
#define PMA_CMN_R2D			0x00b4
#define CMN2D_USB_TX1_SEL		BIT(5)
#define CMN2D_USB_TX3_SEL		BIT(4)
#define CMN2D_LCPLL_SSCDIV		GENMASK(3, 0)
#define PMA_CMN_R2F			0x00bc
#define CMN2F_PLL_LOCK_DONE		BIT(0)
#define PMA_TRSV_R01			0x00c4
#define TRSV01_LEQ_ISEL_GEN2		GENMASK(7, 6)
#define TRSV01_CTLE_SEL			GENMASK(3, 2)
#define PMA_TRSV_R02			0x00c8
#define TRSV02_LEQ_CSEL_GEN2		GENMASK(7, 4)
#define PMA_TRSV_R03			0x00cc
#define TRSV03_LEQ_RSEL_GEN2		GENMASK(5, 3)
#define TRSV03_LEQ_RSEL_GEN1		GENMASK(2, 0)
#define PMA_TRSV_R0A			0x00e8
#define TRSV0A_CAL_OFFSET_DIFP		GENMASK(7, 4)
#define PMA_TRSV_R0B			0x00ec
#define TRSV0B_CAL_OFFSET_DIFN		GENMASK(3, 0)
#define PMA_TRSV_R0C			0x00f0
#define TRSV0C_TX_DE_EMP_LVL		GENMASK(7, 4)
#define TRSV0C_TX_DRVR_LVL		GENMASK(3, 0)
#define PMA_TRSV_R0D			0x00f4
#define TRSV0D_MAN_DE_EMP_EN		BIT(0)
#define PMA_TRSV_R1F			0x013c
#define TRSV1F_FBB_MAN_SEL		BIT(0)
#define PMA_TRSV_R21			0x0144
#define PMA_TRSV_R23			0x014c
#define PMA_TRSV_R24			0x0150
#define TRSV24_MAN_TX_RCV_DET_EN	BIT(7)
#define PMA_TRSV_R34			0x0190
#define PMA_TRSV_R38			0x01a0
#define PMA_TRSV_R3D			0x01b4
#define PMA_TRSV_R4B			0x01ec
#define PMA_TRSV_R56			0x0218
#define TRSV56_LFPS_IUP_CTRL		GENMASK(7, 5)
#define TRSV56_LFPS_IUP_CTRL_EN		BIT(0)
#define PMA_TRSV_R59			0x0224
#define TRSV59_TX_IUP_CTRL		GENMASK(5, 3)
#define PMA_DP_R16			0x0858
#define PMA_DP_R1A			0x0868
#define PMA_DP_R56			0x0958
#define PMA_DP_R5A			0x0968
#define PMA_DP_RB3			0x0acc
#define DPB3_LANE_PORT1			BIT(7)
#define DPB3_LANE_PORT0			(BIT(6) | BIT(1) | BIT(0))

/* USB/DP combo PHY, PCS registers */
#define PCS_FRONT_END_MODE_VEC		0x0200
#define PCS_EN_REALIGN			BIT(0)
#define PCS_EBUF_PARAM			0x0204
#define PCS_NUM_INIT_BUFFERING		GENMASK(20, 16)
#define PCS_SKP_INSERT_TH		GENMASK(12, 8)
#define PCS_SKP_REMOVE_TH		GENMASK(4, 0)
#define PCS_BACK_END_MODE_VEC		0x020c
#define PCS_DISABLE_DATA_MASK		BIT(0)
#define PCS_DET_COMP_EN_SET		0x0300
#define PCS_COMP_EN_ASSERT		GENMASK(5, 0)
#define PCS_OUT_VEC_3			0x042c
#define PCS_DYN_CON_BGR_BIAS		BIT(1)
#define PCS_SEL_OUT_BGR_BIAS		BIT(0)

/* PMU: isolation of the two PHY halves. Bit 0 set = PHY enabled. */
#define PMU_USB20_PHY_CTRL		0x72c
#define PMU_USB3DP_PHY_CTRL		0x704
#define PMU_PHY_ENABLE			BIT(0)

/*
 * Stock star2lte HS tuning, device-mode column of the vendor hs_tune node
 * (tune_value = <dev host>): tx_pre_emp 3, tx_vref 0xd, rx_sqrx 4,
 * compdis 3, tx_res 3, tx_rise 1.
 */
#define S9P_HSP_TUNE_MASK	(HSP_TUNE_TXVREF_MASK | HSP_TUNE_TXRISE_MASK | \
				 HSP_TUNE_TXRES_MASK | HSP_TUNE_TXPREEMPA_MASK | \
				 HSP_TUNE_SQRX_MASK | HSP_TUNE_COMPDIS_MASK)
#define S9P_HSP_TUNE_VAL	(HSP_TUNE_TXVREF(0xd) | HSP_TUNE_TXRISE(1) | \
				 HSP_TUNE_TXRES(3) | HSP_TUNE_TXPREEMPA(3) | \
				 HSP_TUNE_SQRX(4) | HSP_TUNE_COMPDIS(3))
#define S9P_HSP_TUNE_HOST	(HSP_TUNE_TXVREF(7) | HSP_TUNE_TXRISE(1) | \
				 HSP_TUNE_TXRES(1) | HSP_TUNE_TXPREEMPA(3) | \
				 HSP_TUNE_SQRX(6) | HSP_TUNE_COMPDIS(7))

static bool s9p_phy_tune = true;
module_param_named(tune, s9p_phy_tune, bool, 0444);
MODULE_PARM_DESC(tune, "apply the stock star2lte HS tuning (default on)");

static bool s9p_phy_rewa = true;
module_param_named(rewa, s9p_phy_rewa, bool, 0444);
MODULE_PARM_DESC(rewa, "park the ReWA block like the vendor does (default on)");

struct s9p_usbphy {
	struct device *dev;
	void __iomem *regs;
	struct regmap *pmu;
	struct clk_bulk_data clks[2];
	int nclks;
	bool clks_kept;		/* exit left them on for DP */
	struct phy *phy;

	struct phy *ss_phy;
	void __iomem *pma;
	void __iomem *pcs;
	struct gpio_desc *port_gpio;
	struct mutex ss_lock;	/* serializes Type-C events with DWC3 teardown */
	enum typec_orientation orientation;
	bool ss_ready;
	bool ss_on;
};

static inline void rmw(void __iomem *reg, u32 clear, u32 set)
{
	writel((readl(reg) & ~clear) | set, reg);
}

static void s9p_usbphy_dump(struct s9p_usbphy *p, const char *when)
{
	static const struct { u16 off; const char *name; } regs[] = {
		{ USBCON_CTRL_VER, "ver" },
		{ USBCON_LINK_CTRL, "linkctrl" },
		{ USBCON_LINK_PORT, "linkport" },
		{ USBCON_CLKRST, "clkrst" },
		{ USBCON_PWR, "pwr" },
		{ USBCON_SSP_PLL, "ssp_pll" },
		{ USBCON_COMBO_PMA_CTRL, "pma" },
		{ USBCON_UTMI, "utmi" },
		{ USBCON_HSP, "hsp" },
		{ USBCON_HSP_TUNE, "hsp_tune" },
		{ USBCON_HSP_TEST, "hsp_test" },
		{ USBCON_HSP_PLL_TUNE, "hsp_pll" },
		{ USBCON_REWA_ENABLE, "rewa" },
	};
	char buf[320];
	int i, n = 0;
	unsigned int pmu20 = 0xffffffff, pmu3 = 0xffffffff;

	for (i = 0; i < ARRAY_SIZE(regs); i++)
		n += scnprintf(buf + n, sizeof(buf) - n, " %s=%08x",
			       regs[i].name, readl(p->regs + regs[i].off));
	if (p->pmu) {
		regmap_read(p->pmu, PMU_USB20_PHY_CTRL, &pmu20);
		regmap_read(p->pmu, PMU_USB3DP_PHY_CTRL, &pmu3);
	}
	dev_info(p->dev, "%s: pmu72c=%08x pmu704=%08x%s\n", when, pmu20, pmu3,
		 buf);
}

/*
 * The DisplayPort driver (s9p-dp) drives the DP half of the same combo PHY.
 * While it holds the PHY, USB must not power down the PMA (PMA_LOW_PWRN),
 * isolate the PHY in the PMU or stop its clocks: the vendor's
 * dwc3_otg_phy_enable() keeps an owner mask for exactly this.
 */
static atomic_t s9p_usbdp_dp_users = ATOMIC_INIT(0);

void s9p_usbdp_dp_hold(bool hold)
{
	if (hold)
		atomic_inc(&s9p_usbdp_dp_users);
	else if (atomic_dec_if_positive(&s9p_usbdp_dp_users) < 0)
		pr_warn("s9p-usbphy: unbalanced DP release\n");
}
EXPORT_SYMBOL_GPL(s9p_usbdp_dp_hold);

static bool s9p_usbdp_dp_held(void)
{
	return atomic_read(&s9p_usbdp_dp_users) > 0;
}

/* Receiver and transmitter settings of the board (vendor "ss_tune" table) */
static void s9p_ss_tune(struct s9p_usbphy *p)
{
	void __iomem *pma = p->pma;

	/* transmitter: de-emphasis 7, amplitude 0, current boost 3 (code 1) */
	writel(FIELD_PREP(TRSV0C_TX_DE_EMP_LVL, 7) |
	       FIELD_PREP(TRSV0C_TX_DRVR_LVL, 0), pma + PMA_TRSV_R0C);
	rmw(pma + PMA_TRSV_R59, TRSV59_TX_IUP_CTRL,
	    FIELD_PREP(TRSV59_TX_IUP_CTRL, 1));
	rmw(pma + PMA_TRSV_R56, TRSV56_LFPS_IUP_CTRL,
	    FIELD_PREP(TRSV56_LFPS_IUP_CTRL, 1));

	/* receiver: squelch threshold, then the equaliser */
	rmw(pma + PMA_TRSV_R0A, TRSV0A_CAL_OFFSET_DIFP,
	    FIELD_PREP(TRSV0A_CAL_OFFSET_DIFP, 4));
	rmw(pma + PMA_TRSV_R0B, TRSV0B_CAL_OFFSET_DIFN,
	    FIELD_PREP(TRSV0B_CAL_OFFSET_DIFN, 4));
	rmw(pma + PMA_TRSV_R02, TRSV02_LEQ_CSEL_GEN2,
	    FIELD_PREP(TRSV02_LEQ_CSEL_GEN2, 7));
	rmw(pma + PMA_TRSV_R03,
	    TRSV03_LEQ_RSEL_GEN1 | TRSV03_LEQ_RSEL_GEN2,
	    FIELD_PREP(TRSV03_LEQ_RSEL_GEN2, 5));
	rmw(pma + PMA_TRSV_R01,
	    TRSV01_LEQ_ISEL_GEN2 | TRSV01_CTLE_SEL,
	    FIELD_PREP(TRSV01_CTLE_SEL, 3));
}

static void s9p_ss_pcs_setup(struct s9p_usbphy *p)
{
	void __iomem *pcs = p->pcs;

	/* avoid false receiver detection */
	rmw(pcs + PCS_FRONT_END_MODE_VEC, 0, PCS_EN_REALIGN);

	/* elastic buffer thresholds */
	writel(FIELD_PREP(PCS_SKP_REMOVE_TH, 0x13) |
	       FIELD_PREP(PCS_SKP_INSERT_TH, 0xa) |
	       FIELD_PREP(PCS_NUM_INIT_BUFFERING, 0xb), pcs + PCS_EBUF_PARAM);

	rmw(pcs + PCS_BACK_END_MODE_VEC, PCS_DISABLE_DATA_MASK, 0);
	writel(FIELD_PREP(PCS_COMP_EN_ASSERT, 0x3f), pcs + PCS_DET_COMP_EN_SET);

	/* keep the bandgap on in P3 */
	rmw(pcs + PCS_OUT_VEC_3, PCS_DYN_CON_BGR_BIAS,
	    PCS_SEL_OUT_BGR_BIAS);
}

static void s9p_ss_pma_setup(struct s9p_usbphy *p, bool port1)
{
	void __iomem *pma = p->pma;

	/* receiver detection off while the PHY is being set up */
	rmw(pma + PMA_TRSV_R24, 0, TRSV24_MAN_TX_RCV_DET_EN);

	s9p_ss_pcs_setup(p);

	/* PLL */
	writel(0x44, pma + PMA_CMN_R0E);
	writel(0xff, pma + PMA_CMN_R0F);
	writel(0xc8, pma + PMA_CMN_R10);
	writel(0x30, pma + PMA_CMN_R25);
	writel(0x4f, pma + PMA_CMN_R26);
	writel(0xdc, pma + PMA_CMN_R27);
	writel(0x85, pma + PMA_TRSV_R23);
	rmw(pma + PMA_CMN_R24, 0, CMN24_SSC_EN);

	/* the lanes in use depend on which way round the plug is */
	if (!port1) {
		writel(0, pma + PMA_DP_R16);
		writel(0, pma + PMA_DP_R1A);
		rmw(pma + PMA_CMN_R2C, 0,
		    CMN2C_MAN_USBDP_MODE | CMN2C_MAN_USBDP_MODE_EN);
		rmw(pma + PMA_CMN_R2D,
		    CMN2D_USB_TX3_SEL | CMN2D_LCPLL_SSCDIV,
		    CMN2D_USB_TX1_SEL |
		    FIELD_PREP(CMN2D_LCPLL_SSCDIV, 1));
		rmw(pma + PMA_DP_RB3, DPB3_LANE_PORT1,
		    DPB3_LANE_PORT0);
	} else {
		writel(0, pma + PMA_DP_R56);
		writel(0, pma + PMA_DP_R5A);
		rmw(pma + PMA_CMN_R2C, CMN2C_MAN_USBDP_MODE,
		    CMN2C_MAN_USBDP_MODE_EN);
		rmw(pma + PMA_CMN_R2D,
		    CMN2D_USB_TX1_SEL | CMN2D_LCPLL_SSCDIV,
		    CMN2D_USB_TX3_SEL |
		    FIELD_PREP(CMN2D_LCPLL_SSCDIV, 1));
		rmw(pma + PMA_DP_RB3, DPB3_LANE_PORT0,
		    DPB3_LANE_PORT1);
	}

	/* LFPS receiver threshold and enable */
	writel(0x49, pma + PMA_TRSV_R38);

	/* manual CDR bandwidth */
	rmw(pma + PMA_TRSV_R1F, 0, TRSV1F_FBB_MAN_SEL);
	writel(0x12, pma + PMA_TRSV_R21);

	/* manual de-emphasis, transmitter current boost */
	rmw(pma + PMA_TRSV_R0D, 0, TRSV0D_MAN_DE_EMP_EN);
	rmw(pma + PMA_TRSV_R56, 0, TRSV56_LFPS_IUP_CTRL_EN);

	s9p_ss_tune(p);

	/* debounce of the signal valid output */
	writel(0x0f, pma + PMA_TRSV_R34);

	rmw(pma + PMA_TRSV_R24, TRSV24_MAN_TX_RCV_DET_EN, 0);
	writel(0x78, pma + PMA_TRSV_R3D);
}

/* DWC3 initializes UTMI first. Leave PIPE3 idle until we know the lanes. */
static void s9p_ss_idle(struct s9p_usbphy *p)
{
	rmw(p->regs + USBCON_LINK_CTRL, LINKCTRL_PIPE3_FORCE_PHY_STATUS,
	    LINKCTRL_PIPE3_FORCE_EN | LINKCTRL_PIPE3_FORCE_RX_ELEC_IDLE);
	rmw(p->regs + USBCON_CLKRST, CLKRST_LINK_PCLK_SEL, 0);
	udelay(10);
	if (!s9p_usbdp_dp_held())
		rmw(p->regs + USBCON_COMBO_PMA_CTRL, 0, PMA_LOW_PWRN);
	p->ss_on = false;
}

static void s9p_ss_start(struct s9p_usbphy *p)
{
	void __iomem *ctrl = p->regs + USBCON_COMBO_PMA_CTRL;
	u32 cmn;
	int port, ret;

	/* GPG0-4 is active low. The MCU's CC pin alone doesn't select lanes. */
	port = gpiod_get_value_cansleep(p->port_gpio);
	if (port < 0) {
		dev_warn_ratelimited(p->dev, "orientation GPIO error %d, using USB 2.0\n", port);
		return;
	}

	rmw(ctrl, PMA_LOW_PWRN, 0);
	udelay(1);
	rmw(ctrl, 0, PMA_APB_SW_RST | PMA_INIT_SW_RST | PMA_CMN_SW_RST | PMA_TRSV_SW_RST);
	udelay(1);
	/* Release the APB first and select the 26 MHz clock core reference. */
	rmw(ctrl, PMA_APB_SW_RST | PMA_INIT_SW_RST | PMA_PLL_REF_REQ | PMA_REF_FREQ,
	    FIELD_PREP(PMA_REF_FREQ, 1));
	rmw(p->regs + USBCON_LINK_CTRL, LINKCTRL_PIPE3_FORCE_EN, 0);
	s9p_ss_pma_setup(p, port);
	rmw(ctrl, PMA_CMN_SW_RST | PMA_TRSV_SW_RST, 0);
	udelay(200);
	rmw(p->regs + USBCON_CLKRST, 0, CLKRST_LINK_PCLK_SEL);

	ret = readl_poll_timeout(p->pma + PMA_CMN_R2F, cmn,
				 cmn & CMN2F_PLL_LOCK_DONE, 10, 1000);
	if (ret) {
		dev_warn_ratelimited(p->dev, "SuperSpeed PLL timeout (cmn %#x trsv %#x), using USB 2.0\n",
				     cmn, readl(p->pma + PMA_TRSV_R4B));
		s9p_ss_idle(p);
		return;
	}

	p->ss_on = true;
	dev_info(p->dev, "SuperSpeed PHY PLL locked, port %d (%s)\n", port,
		 p->orientation == TYPEC_ORIENTATION_REVERSE ? "reversed" : "normal");
}

static void s9p_ss_update(struct s9p_usbphy *p)
{
	lockdep_assert_held(&p->ss_lock);
	if (p->ss_on)
		s9p_ss_idle(p);
	if (p->ss_ready && p->orientation != TYPEC_ORIENTATION_NONE &&
	    !s9p_usbdp_dp_held())
		s9p_ss_start(p);
}

/* DWC3 initializes PHY 1 before core reset, then powers PHY 1 off before
 * PHY 0 isolates the shared registers. Reset failure skips power_off and
 * goes straight to exit. Cache cable changes while the block is off.
 */
static int s9p_ss_enable(struct phy *phy)
{
	struct s9p_usbphy *p = phy_get_drvdata(phy);
	unsigned int control;

	guard(mutex)(&p->ss_lock);
	if (p->ss_ready || !p->port_gpio)
		return 0;
	if (!p->pmu || regmap_read(p->pmu, PMU_USB3DP_PHY_CTRL, &control) ||
	    !(control & PMU_PHY_ENABLE)) {
		dev_warn_ratelimited(p->dev, "USB/DP PHY isolated, using USB 2.0\n");
		return 0;
	}
	p->ss_ready = true;
	s9p_ss_update(p);
	return 0;
}

static int s9p_ss_disable(struct phy *phy)
{
	struct s9p_usbphy *p = phy_get_drvdata(phy);

	guard(mutex)(&p->ss_lock);
	p->ss_ready = false;
	s9p_ss_update(p);
	return 0;
}

static const struct phy_ops s9p_ss_ops = {
	.init		= s9p_ss_enable,
	.exit		= s9p_ss_disable,
	.power_on	= s9p_ss_enable,
	.power_off	= s9p_ss_disable,
	.owner		= THIS_MODULE,
};

static int s9p_ss_orientation_set(struct typec_switch_dev *sw,
				  enum typec_orientation orientation)
{
	struct s9p_usbphy *p = typec_switch_get_drvdata(sw);

	guard(mutex)(&p->ss_lock);
	if (p->orientation != orientation) {
		p->orientation = orientation;
		s9p_ss_update(p);
	}
	return 0;
}

static void s9p_ss_unregister(void *data)
{
	typec_switch_unregister(data);
}

static int s9p_ss_probe(struct platform_device *pdev, struct s9p_usbphy *p)
{
	struct device *dev = &pdev->dev;
	struct typec_switch_desc desc = {
		.fwnode = dev_fwnode(dev),
		.drvdata = p,
		.set = s9p_ss_orientation_set,
	};
	struct typec_switch_dev *sw;

	if (!platform_get_resource_byname(pdev, IORESOURCE_MEM, "pma"))
		return 0;

	p->pma = devm_platform_ioremap_resource_byname(pdev, "pma");
	if (IS_ERR(p->pma))
		return dev_err_probe(dev, PTR_ERR(p->pma), "USB/DP PMA\n");
	p->pcs = devm_platform_ioremap_resource_byname(pdev, "pcs");
	if (IS_ERR(p->pcs))
		return dev_err_probe(dev, PTR_ERR(p->pcs), "USB PCS\n");
	p->port_gpio = devm_gpiod_get(dev, "orientation", GPIOD_IN);
	if (IS_ERR(p->port_gpio)) {
		if (PTR_ERR(p->port_gpio) == -EPROBE_DEFER)
			return -EPROBE_DEFER;
		dev_warn(dev, "orientation GPIO unavailable (%pe), using USB 2.0\n",
			 p->port_gpio);
		p->port_gpio = NULL;
	}

	p->ss_phy = devm_phy_create(dev, NULL, &s9p_ss_ops);
	if (IS_ERR(p->ss_phy))
		return dev_err_probe(dev, PTR_ERR(p->ss_phy), "USB3 PHY\n");
	phy_set_drvdata(p->ss_phy, p);
	sw = typec_switch_register(dev, &desc);
	if (IS_ERR(sw))
		return dev_err_probe(dev, PTR_ERR(sw), "orientation switch\n");
	return devm_add_action_or_reset(dev, s9p_ss_unregister, sw);
}

static void s9p_usbphy_pmu(struct s9p_usbphy *p, bool on)
{
	if (!p->pmu)
		return;
	if (!on && s9p_usbdp_dp_held())
		return;
	regmap_update_bits(p->pmu, PMU_USB20_PHY_CTRL, PMU_PHY_ENABLE,
			   on ? PMU_PHY_ENABLE : 0);
	regmap_update_bits(p->pmu, PMU_USB3DP_PHY_CTRL, PMU_PHY_ENABLE,
			   on ? PMU_PHY_ENABLE : 0);
}

/* exynos_cal_usbphy_q_ch(): force the Q-channel active, with its delays */
static void s9p_usbphy_q_ch(struct s9p_usbphy *p, bool enable)
{
	void __iomem *reg = p->regs + USBCON_LINK_CTRL;
	u32 v;

	if (enable) {
		v = readl(reg);
		v |= LINKCTRL_DIS_QACT_ID0 | LINKCTRL_DIS_QACT_VBUS_VALID |
		     LINKCTRL_DIS_QACT_BVALID | LINKCTRL_DIS_QACT_LINKGATE;
		v &= ~LINKCTRL_FORCE_QACT;
		udelay(500);
		writel(v, reg);
		udelay(500);
		v = readl(reg);
		v |= LINKCTRL_FORCE_QACT;
		udelay(500);
		writel(v, reg);
	} else {
		v = readl(reg);
		v &= ~LINKCTRL_FORCE_QACT;
		v |= LINKCTRL_DIS_QACT_ID0 | LINKCTRL_DIS_QACT_VBUS_VALID |
		     LINKCTRL_DIS_QACT_BVALID | LINKCTRL_DIS_QACT_LINKGATE;
		writel(v, reg);
	}
}

/* phy_exynos_usb3p1_rewa_ready() */
static void s9p_usbphy_rewa_ready(struct s9p_usbphy *p)
{
	rmw(p->regs + USBCON_REWA_ENABLE, REWA_ENABLE_HS_REWA_EN, 0);
	rmw(p->regs + USBCON_HSREWA_CTRL, HSREWA_CTRL_DPDM_MON_SEL,
	    HSREWA_CTRL_DIG_BYPASS_CON_EN);
	writel(0x1, p->regs + USBCON_HSREWA_HSTK);
	writel(0xff00, p->regs + USBCON_HSREWA_REFTO);
	rmw(p->regs + USBCON_HSREWA_INT1_MASK, 0, HSREWA_INT1_ALL);
}

static int s9p_usbphy_init(struct phy *phy)
{
	struct s9p_usbphy *p = phy_get_drvdata(phy);
	void __iomem *r = p->regs;
	int ret;

	if (!p->clks_kept) {
		ret = clk_bulk_prepare_enable(p->nclks, p->clks);
		if (ret)
			return ret;
	}
	p->clks_kept = false;

	s9p_usbphy_dump(p, "before init");

	/*
	 * The vendor releases the PMU isolation in power_on, which its glue
	 * calls before init. dwc3 calls init first, so release it here too;
	 * it is idempotent.
	 */
	s9p_usbphy_pmu(p, true);

	/* --- phy_exynos_usb_v3p1_enable(), VER_03_0_0 branch --- */
	s9p_usbphy_q_ch(p, true);

	/* link reset */
	rmw(r + USBCON_CLKRST, 0, CLKRST_LINK_SW_RST);
	udelay(10);
	rmw(r + USBCON_CLKRST, CLKRST_LINK_SW_RST, 0);

	/*
	 * PHY reset high. Not while DP holds the combo PHY: this reset reaches
	 * the PMA too (vendor order: phy_sw_rst before usbdp_enable), and the
	 * vendor never re-inits USB with DP as an owner (dwc3_otg_phy_enable).
	 */
	if (!s9p_usbdp_dp_held())
		rmw(r + USBCON_CLKRST, 0, CLKRST_PHY_SW_RST | CLKRST_PHY_RST_SEL);

	/* PHY power: SIDDQ off */
	rmw(r + USBCON_HSP_TEST, HSP_TEST_SIDDQ, 0);

	/* UTMI+ out of forced suspend/sleep, pull-downs off */
	rmw(r + USBCON_UTMI, UTMI_FORCE_SUSPEND | UTMI_FORCE_SLEEP |
	    UTMI_DP_PULLDOWN | UTMI_DM_PULLDOWN, 0);

	/* HS PHY clock control; common_block_disable = 1 */
	rmw(r + USBCON_HSP, 0, HSP_EN_UTMISUSPEND | HSP_COMMONONN);

	udelay(100);

	/* PHY reset low */
	if (!s9p_usbdp_dp_held())
		rmw(r + USBCON_CLKRST, CLKRST_PHY_SW_RST | CLKRST_PORT_RST,
		    CLKRST_PHY_RST_SEL);

	/* no VBUS pad on this board: force VBUS valid, bypass the bus filter */
	rmw(r + USBCON_LINK_CTRL, 0, LINKCTRL_BUS_FILTER_BYPASS_MASK);
	rmw(r + USBCON_UTMI, 0, UTMI_FORCE_BVALID | UTMI_FORCE_VBUSVALID);
	rmw(r + USBCON_HSP, 0, HSP_VBUSVLDEXTSEL | HSP_VBUSVLDEXT);

	/* over-current from the hub, not from an IO pad */
	rmw(r + USBCON_LINK_PORT, 0, LINKPORT_HUB_PORT_SEL_OCD_U3 |
	    LINKPORT_HUB_PORT_SEL_OCD_U2);

	if (s9p_phy_rewa)
		s9p_usbphy_rewa_ready(p);

	/* --- phy_exynos_usb_v3p1_pipe_ovrd(): USB3 side forced idle --- */
	scoped_guard(mutex, &p->ss_lock)
		s9p_ss_idle(p);

	/* --- phy_exynos_usb_v3p1_tune(), device-mode values --- */
	if (s9p_phy_tune)
		rmw(r + USBCON_HSP_TUNE, S9P_HSP_TUNE_MASK, S9P_HSP_TUNE_VAL);

	s9p_usbphy_dump(p, "after init");
	return 0;
}

static int s9p_usbphy_exit(struct phy *phy)
{
	struct s9p_usbphy *p = phy_get_drvdata(phy);
	void __iomem *r = p->regs;

	/* phy_exynos_usb_v3p1_disable() */
	rmw(r + USBCON_UTMI, 0, UTMI_FORCE_SUSPEND | UTMI_FORCE_SLEEP);
	rmw(r + USBCON_HSP_TEST, 0, HSP_TEST_SIDDQ);
	s9p_usbphy_q_ch(p, false);

	if (s9p_usbdp_dp_held())
		p->clks_kept = true;	/* DP still needs the combo PHY clocks */
	else
		clk_bulk_disable_unprepare(p->nclks, p->clks);
	return 0;
}

static int s9p_usbphy_power_on(struct phy *phy)
{
	struct s9p_usbphy *p = phy_get_drvdata(phy);

	s9p_usbphy_pmu(p, true);
	s9p_usbphy_dump(p, "power_on");
	return 0;
}

static int s9p_usbphy_power_off(struct phy *phy)
{
	struct s9p_usbphy *p = phy_get_drvdata(phy);

	s9p_usbphy_pmu(p, false);
	return 0;
}

/* DWC3 calls this after its asynchronous core reset. Use the host column
 * of Samsung's hs_tune and restore the forced-valid inputs for ACM.
 */
static int s9p_usbphy_set_mode(struct phy *phy, enum phy_mode mode, int submode)
{
	struct s9p_usbphy *p = phy_get_drvdata(phy);
	u32 valid = UTMI_FORCE_BVALID | UTMI_FORCE_VBUSVALID;
	u32 pulls = UTMI_DP_PULLDOWN | UTMI_DM_PULLDOWN;
	u32 ext = HSP_VBUSVLDEXTSEL | HSP_VBUSVLDEXT;
	bool host = mode == PHY_MODE_USB_HOST;

	if (!host && mode != PHY_MODE_USB_DEVICE)
		return 0;
	rmw(p->regs + USBCON_UTMI, valid | pulls, host ? pulls : valid);
	rmw(p->regs + USBCON_HSP, ext, host ? 0 : ext);
	if (s9p_phy_tune)
		rmw(p->regs + USBCON_HSP_TUNE, S9P_HSP_TUNE_MASK,
		    host ? S9P_HSP_TUNE_HOST : S9P_HSP_TUNE_VAL);
	dev_info(p->dev, "USB PHY %s: utmi=%08x hsp=%08x\n",
		 host ? "host" : "device", readl(p->regs + USBCON_UTMI),
		 readl(p->regs + USBCON_HSP));
	return 0;
}

static const struct phy_ops s9p_usbphy_ops = {
	.init		= s9p_usbphy_init,
	.exit		= s9p_usbphy_exit,
	.set_mode	= s9p_usbphy_set_mode,
	.power_on	= s9p_usbphy_power_on,
	.power_off	= s9p_usbphy_power_off,
	.owner		= THIS_MODULE,
};

static struct phy *s9p_usbphy_xlate(struct device *dev,
				    const struct of_phandle_args *args)
{
	struct s9p_usbphy *p = dev_get_drvdata(dev);

	/* Index 0 is the UTMI+ (USB 2.0) PHY. The SuperSpeed PHY is at index 1. */
	if (!args->args_count || args->args[0] == 0)
		return p->phy;
	if (args->args[0] == 1 && p->ss_phy)
		return p->ss_phy;
	return ERR_PTR(-ENODEV);
}

static int s9p_usbphy_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct phy_provider *provider;
	struct s9p_usbphy *p;
	int ret;

	p = devm_kzalloc(dev, sizeof(*p), GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	p->dev = dev;
	mutex_init(&p->ss_lock);

	p->regs = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(p->regs))
		return PTR_ERR(p->regs);

	p->pmu = syscon_regmap_lookup_by_phandle(dev->of_node,
						 "samsung,pmu-syscon");
	if (IS_ERR(p->pmu)) {
		dev_warn(dev, "no PMU syscon (%ld), isolation left as is\n",
			 PTR_ERR(p->pmu));
		p->pmu = NULL;
	}

	p->clks[0].id = "ref";
	p->clks[1].id = "phy";
	p->nclks = 2;
	ret = devm_clk_bulk_get_optional(dev, p->nclks, p->clks);
	if (ret)
		return dev_err_probe(dev, ret, "clocks\n");

	p->phy = devm_phy_create(dev, NULL, &s9p_usbphy_ops);
	if (IS_ERR(p->phy))
		return PTR_ERR(p->phy);
	phy_set_drvdata(p->phy, p);
	dev_set_drvdata(dev, p);

	ret = s9p_ss_probe(pdev, p);
	if (ret)
		return ret;

	provider = devm_of_phy_provider_register(dev, s9p_usbphy_xlate);
	if (IS_ERR(provider))
		return PTR_ERR(provider);

	dev_info(dev, "Exynos 9810 USB 2.0%s PHY, USBCON version %08x\n",
		 p->ss_phy ? " + SuperSpeed" : "",
		 readl(p->regs + USBCON_CTRL_VER));
	return 0;
}

static const struct of_device_id s9p_usbphy_of_match[] = {
	{ .compatible = "samsung,exynos9810-usbdrd-phy" },
	{ }
};
MODULE_DEVICE_TABLE(of, s9p_usbphy_of_match);

static struct platform_driver s9p_usbphy_driver = {
	.probe	= s9p_usbphy_probe,
	.driver	= {
		.name		= "phy-exynos9810-usbdrd",
		.of_match_table	= s9p_usbphy_of_match,
	},
};
module_platform_driver(s9p_usbphy_driver);

MODULE_DESCRIPTION("Samsung Exynos 9810 USB 2.0 and SuperSpeed PHY");
MODULE_LICENSE("GPL");
