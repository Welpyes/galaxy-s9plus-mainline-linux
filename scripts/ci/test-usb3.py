#!/usr/bin/env python3
"""Check star2lte DT wiring and run the built USB drivers against fake registers."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile


linux = Path(os.environ['BUILD']) / 'src/mainline'
dtb = Path(sys.argv[1])
phy = (linux / 'drivers/phy/samsung/phy-exynos9810-usbdrd.c').read_text()
muic = (linux / 'drivers/soc/samsung/s9p-max77705-muic.c').read_text()


def prop(node, key, kind='i'):
    value = subprocess.check_output(['fdtget', '-t' + kind, dtb, '/soc@0/' + node, key], text=True)
    return value.strip() if kind == 's' else list(map(int, value.split()))


controller = 'usb@10c00000'
provider = 'phy@11100000'
connector = 'i2c@14360000/muic@25'
pins = 'pinctrl@10430000/'
handle = prop(provider, 'phandle')
assert prop(controller, 'maximum-speed', 's') == 'super-speed'
assert prop(controller, 'phy-names', 's') == 'usb2-phy usb3-phy'
assert prop(controller, 'phys') == handle + [0] + handle + [1]
assert prop(controller, 'usb-psy-name', 's') == 's9p-usb'
assert prop(provider, 'reg-names', 's') == 'phy pma pcs'
assert prop(provider, 'reg') == [0x11100000, 0x200, 0x110a0000, 0x1000, 0x110b0000, 0x800]
assert prop(provider, 'orientation-switch') == []
assert prop(connector, 'orientation-switch') == handle
assert prop(provider, 'orientation-gpios') == prop(pins + 'gpg0-gpio-bank', 'phandle') + [4, 1]
assert prop(provider, 'pinctrl-0') == prop(pins + 'usb-orientation-pins', 'phandle')
assert prop(pins + 'usb-orientation-pins', 'samsung,pins', 's') == 'gpg0-4'
assert prop(pins + 'usb-orientation-pins', 'samsung,pin-function') == [0]
assert prop(pins + 'usb-orientation-pins', 'samsung,pin-pud') == [3]
assert 'CONFIG_TYPEC=y' in (linux / 'out/.config').read_text().splitlines()


def section(source, start, end):
    first = source.index(start)
    return source[first:source.index(end, first)]


code = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <errno.h>
#include <stddef.h>
typedef uint32_t u32;
#define __iomem
#define BIT(n) (1UL << (n))
#define GENMASK(h,l) ((BIT((h)+1)-1) & ~(BIT(l)-1))
#define FIELD_PREP(mask,val) (((val) << __builtin_ctzl(mask)) & (mask))
#define dev_warn_ratelimited(...) ((void)0)
#define dev_info(...) ((void)0)
#define guard(kind) lockdep_assert_held
#define lockdep_assert_held(...) ((void)0)
#define udelay(us) ((void)0)
#define readl(addr) (*(u32 *)(addr))
static unsigned int writes;
#define writel(value,addr) do { writes++; *(u32 *)(addr) = (value); } while (0)
#define readl_poll_timeout(addr,val,cond,step,limit) \
    ({ (val) = readl(addr); (cond) ? 0 : -ETIMEDOUT; })
static bool dp;
#define s9p_usbdp_dp_held() dp
#define gpiod_get_value_cansleep(gpio) (*(gpio))
#define regmap_read(map,offset,value) (*(value) = *(map), 0)
enum typec_orientation { TYPEC_ORIENTATION_NONE, TYPEC_ORIENTATION_NORMAL, TYPEC_ORIENTATION_REVERSE };
struct s9p_usbphy {
    void *regs, *pma, *pcs;
    int *port_gpio, *pmu;
    bool ss_on, ss_ready;
    enum typec_orientation orientation;
};
struct phy { struct s9p_usbphy *data; };
struct typec_switch_dev { struct s9p_usbphy *data; };
#define typec_switch_get_drvdata(sw) ((sw)->data)
#define phy_get_drvdata(phy) ((phy)->data)
''' + section(phy, '#define USBCON_CTRL_VER', '/*\n * Stock star2lte HS tuning')
code += section(phy, 'static inline void rmw(', 'static void s9p_usbphy_dump(')
code += section(phy, 'static void s9p_ss_tune(', 'static const struct phy_ops s9p_ss_ops')
code += section(phy, 'static int s9p_ss_orientation_set(', 'static void s9p_ss_unregister(')
code += section(muic, '#define REG_BC_STATUS', '#define REG_PD_STATUS0')
code += r'''
static int faults;
struct s9p_muic { struct typec_switch_dev *lanes; enum typec_orientation orientation; };
#define muic_read(m,reg) faults
#define typec_switch_set s9p_ss_orientation_set
''' + section(muic, 'static enum typec_orientation muic_orientation(', 'static void muic_update_role(')
code += r'''
static u32 regs[0x200/4], pma[0x1000/4], pcs[0x800/4];
static void idle(struct s9p_usbphy *p)
{
    assert(!p->ss_on);
    assert(regs[USBCON_LINK_CTRL/4] & LINKCTRL_PIPE3_FORCE_EN);
    assert(regs[USBCON_LINK_CTRL/4] & LINKCTRL_PIPE3_FORCE_RX_ELEC_IDLE);
    assert(!(regs[USBCON_CLKRST/4] & CLKRST_LINK_PCLK_SEL));
    assert(regs[USBCON_COMBO_PMA_CTRL/4] & PMA_LOW_PWRN);
}
int main(void)
{
    int gpio = 0, pmu = 1;
    struct s9p_usbphy p = { .regs=regs, .pma=pma, .pcs=pcs, .port_gpio=&gpio, .pmu=&pmu };
    struct typec_switch_dev sw = { &p };
    struct phy phy = { &p };
    struct s9p_muic m = { .lanes=&sw };
    regs[USBCON_UTMI/4] = 0x55;
    s9p_ss_idle(&p);
    unsigned int before = writes;
    /* Attached before DWC3 initialization. Neither the Type-C event nor an
     * isolated PMA may access the shared registers. */
    muic_route_lanes(&m, 0x91, 0x81, false);
    pmu = 0;
    assert(!s9p_ss_enable(&phy) && !p.ss_ready && before == writes);
    pmu = 1;
    pma[PMA_CMN_R2F/4] = CMN2F_PLL_LOCK_DONE;
    assert(!s9p_ss_enable(&phy) && p.ss_on);
    assert(!(regs[USBCON_LINK_CTRL/4] & LINKCTRL_PIPE3_FORCE_EN));
    assert(regs[USBCON_CLKRST/4] & CLKRST_LINK_PCLK_SEL);
    assert(pma[PMA_CMN_R2D/4] == (CMN2D_USB_TX1_SEL | 1));
    assert(pma[PMA_DP_RB3/4] == DPB3_LANE_PORT0);
    assert(pcs[PCS_EBUF_PARAM/4] == 0xb0a13 && pma[PMA_TRSV_R0C/4] == 0x70);
    before = writes;
    muic_route_lanes(&m, 0xb9, 0x81, false);
    assert(!s9p_ss_enable(&phy) && writes == before);
    /* Change orientation without observing a low VBUS sample. */
    gpio = 1;
    muic_route_lanes(&m, 0x51, 0x81, false);
    assert(p.ss_on && pma[PMA_CMN_R2D/4] == (CMN2D_USB_TX3_SEL | 1));
    assert(pma[PMA_DP_RB3/4] == DPB3_LANE_PORT1);
    muic_route_lanes(&m, 0, 0, false);
    idle(&p);
    for (int cc=-1; cc<256; cc++) {
        bool sink = cc >= 0x40 && cc < 0xc0 && (cc & 7) == 1;
        assert((muic_orientation(cc, 0x81, false) != TYPEC_ORIENTATION_NONE) == sink);
        assert(muic_orientation(cc, 1, false) == TYPEC_ORIENTATION_NONE);
    }
    faults = CC_STATUS1_WATER;
    muic_route_lanes(&m, 0x51, 0x81, false);
    idle(&p);
    faults = 0;
    pma[PMA_CMN_R2F/4] = 0;
    muic_route_lanes(&m, 0x51, 0x81, false);
    idle(&p);
    before = writes;
    muic_route_lanes(&m, 0x51, 0x81, false);
    assert(before == writes);
    muic_route_lanes(&m, 0, 0, false);
    gpio = -EIO;
    muic_route_lanes(&m, 0x48, 1, true);
    idle(&p);
    assert(writes == before);
    /* Confirmed dock, detach and power cycling through the DWC3 callbacks. */
    muic_route_lanes(&m, 0, 0, false);
    pma[PMA_CMN_R2F/4] = CMN2F_PLL_LOCK_DONE;
    gpio = 1;
    muic_route_lanes(&m, 0x48, 1, true);
    assert(p.ss_on);
    before = writes;
    muic_route_lanes(&m, 0x42, 0x81, true);
    assert(before == writes);
    assert(!s9p_ss_disable(&phy));
    idle(&p);
    before = writes;
    assert(!s9p_ss_disable(&phy));
    muic_route_lanes(&m, 0x91, 0x81, false);
    assert(before == writes);
    assert(!s9p_ss_enable(&phy) && p.ss_on);
    assert(!s9p_ss_disable(&phy));
    dp = true;
    before = writes;
    assert(!s9p_ss_enable(&phy) && !p.ss_on && before == writes);
    assert(regs[USBCON_UTMI/4] == 0x55);
}
'''
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'test-usb3'
    subprocess.run(['cc', '-std=gnu11', '-Wall', '-Werror', '-O2', '-x', 'c', '-', '-o', exe],
                   input=code, text=True, check=True)
    subprocess.run([exe], check=True)
print('STAR2 SuperSpeed DTB, lane selection, replug, PLL fallback and power cycling passed')
