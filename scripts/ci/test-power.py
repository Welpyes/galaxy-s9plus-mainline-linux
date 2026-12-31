"""Run the built kernel's STAR2 temperature and charger policy against a fake PMIC."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile


linux = Path(os.environ['BUILD']) / 'src/mainline'
dtb = Path(sys.argv[1])
adc = '/soc@0/adc@14230000'
gauge = '/soc@0/i2c@14360000/fuel-gauge@36'


def cells(node, prop):
    data = subprocess.check_output(['fdtget', '-ti', dtb, node, prop], text=True)
    return list(map(int, data.split()))


def function(path, signature):
    source = (linux / path).read_text()
    start = source.index(signature)
    return source[start:source.index('\n}', start) + 2] + '\n'


assert cells(adc, 'reg') == [0x14230000, 0x100]
assert cells(adc, 'interrupts') == [0, 8, 4]
assert 0x14202018 in cells('/clock-gates', 's9p,gate-registers')
assert cells(adc, 'vdd-supply') == cells('/regulator-adc', 'phandle')
assert cells('/regulator-adc', 'regulator-min-microvolt') == [1800000]
assert cells(gauge, 'io-channels') == cells(adc, 'phandle') + [4]
assert cells(gauge, 'maxim,cold-temp') == [0]
assert cells(gauge, 'maxim,over-heat-temp') == [450]
assert subprocess.check_output(['fdtget', '-ts', dtb, '/soc@0/usb@10c00000', 'usb-psy-name'],
                               text=True).strip() == 's9p-usb'
table = cells(gauge, 'temperature-lookup-table')
assert table[::2] == list(range(-20000, 90001, 5000))
assert table[1::2] == [3678, 3578, 3463, 3309, 3127, 2937, 2723, 2492, 2263, 2042,
                      1787, 1575, 1384, 1189, 1054, 903, 764, 667, 551, 483, 415, 336, 275]

charger = 'drivers/power/supply/max77705_charger.c'
muic = 'drivers/soc/samsung/s9p-max77705-muic.c'
code = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
typedef uint32_t u32;
typedef int32_t s32;
typedef uint16_t u16;
static int raw, adc_error, writes;
static u16 compensation;
struct max17042_chip { u32 *therm_table; int therm_cells; bool external_temp; };
static int read_adc(int *out) { *out = raw; return adc_error ? -EIO : 1; }
#define iio_read_channel_raw(chan, out) read_adc(out)
#define regmap_write(map, reg, val) (compensation = (val), writes++, 0)
#define dev_warn_ratelimited(...) ((void)0)
#define MAX77705_CHG_MASK 1
#define MAX77705_BUCK_MASK 4
#define MAX77705_OTG_CTRL 10
#define MAX77705_MODE 0
#define MAX77705_CHG_EN 1
#define MAX77705_CHG_REG_CNFG_00 0
enum max77705_field_idx { MAX77705_CHG_CHGIN_LIM = 2, MAX77705_CHG_CC_LIM };
struct max77705_charger_data { unsigned int rfield[4]; int regmap; };
struct s9p_charger { struct max77705_charger_data chg; bool blocked; };
static int supply, mode_error;
static unsigned int regs[4];
#define min(a,b) ((a) < (b) ? (a) : (b))
#define BIT(n) (1U << (n))
#define GENMASK(h,l) ((BIT((h) + 1) - 1) & ~(BIT(l) - 1))
#define clamp_val(x,l,h) ((x) < (int)(l) ? (int)(l) : min(x,(int)(h)))
#define regmap_field_write(i,value) (regs[i] = value, 0)
#define max77705_get_online(map, out) (supply < 0 ? -EIO : (*(out) = supply, 0))
#define regmap_field_read(i, out) (mode_error ? -EIO : (*(out) = regs[i], 0))
static int regmap_update_bits_check(int map, int reg, unsigned mask, unsigned value, bool *changed)
{
    assert(reg == 0 && mask == 1);
    *changed = (regs[reg] & mask) != value;
    regs[reg] = (regs[reg] & ~mask) | value;
    return 0;
}
'''
code += 'static u32 table[] = {' + ','.join(map(str, table)) + '};\n'
muic_source = (linux / muic).read_text()
code += muic_source[muic_source.index('#define REG_BC_STATUS'):muic_source.index('#define REG_PD_STATUS0')]
code += function(muic, 'static int muic_input_budget(')
code += function('include/linux/fixp-arith.h', 'static inline int fixp_linear_interpolate(')
code += function('drivers/power/supply/max17042_battery.c', 'static int max17042_read_thermistor(')
code += function(charger, 'static int max77705_set_integer(')
code += function(charger, 'static int max77705_charge_enabled(')
code += function(charger, 'static bool s9p_charge_blocked(')
code += function(charger, 'static int s9p_charge_apply(')
code += r'''
int main(void)
{
    /* Phone trace: powered OTG dock, detach, then a configured high-speed PC. */
    assert(!muic_input_budget(0x81, 0x4a, 0, 500000));
    assert(!muic_input_budget(0x80, 0, 0, 500000));
    assert(!muic_input_budget(0x81, 0x91, 8, 0));
    assert(muic_input_budget(0x81, 0x91, 8, 100000) == 100000);
    assert(muic_input_budget(0x81, 0x91, 8, 500000) == 500000);
    assert(muic_input_budget(0x81, 0x51, 8, 900000) == 500000);
    assert(muic_input_budget(0x81, 0x91, 8, 2000) == 2000);
    assert(muic_input_budget(0x80, 0xb1, 0, 0) == 900000);
    assert(muic_input_budget(0x80, 0x61, 0, 0) == 900000);
    for (int bc = 0x82; bc <= 0x83; bc++) {
        assert(muic_input_budget(bc, 0x91, 0, 0) == 900000);
        assert(!muic_input_budget(bc | 4, 0x91, 0, 0));
    }
    for (int cc = -1; cc < 256; cc++) {
        assert(!muic_input_budget(-1, cc, 0, 500000));
        assert(!muic_input_budget(3, cc, 0, 500000));
        for (int fault = 0; fault < 64; fault++)
            if ((fault & 0x36) || (cc & 7) != 1 || cc < 0x40 || cc >= 0xc0)
                assert(!muic_input_budget(0x83, cc, fault, 500000));
        assert(!muic_input_budget(0x83, cc, -EIO, 500000));
    }
    struct max17042_chip chip = { table, sizeof(table) / sizeof(*table), true };
    int temp, prev = 901;
    for (raw = 0; raw < 4096; raw++) {
        writes = 0;
        int ret = max17042_read_thermistor(&chip, &temp);
        if (raw < 275 || raw > 3678) {
            assert(ret == -ENODATA && !writes);
            continue;
        }
        assert(!ret && temp <= prev && temp >= -200 && temp <= 900);
        assert(writes == 1 && (int16_t)compensation == temp * 256 / 10);
        for (int i = 0; i < chip.therm_cells; i += 2)
            if (raw == (int)table[i + 1]) assert(temp == (s32)table[i] / 100);
        prev = temp;
    }
    raw = 2042; writes = 0; adc_error = 1;
    assert(max17042_read_thermistor(&chip, &temp) == -ENODATA && !writes);
    adc_error = 0; chip.external_temp = false;
    assert(!max17042_read_thermistor(&chip, &temp) && temp == 250 && !writes);
    for (temp = -200; temp <= 900; temp++) {
        assert(s9p_charge_blocked(true, temp) == (temp < 50 || temp > 410));
        assert(s9p_charge_blocked(false, temp) == (temp <= 0 || temp >= 450));
    }
    struct s9p_charger s = { .chg.rfield = {0, 1, 2, 3} };
    for (int v = -1000; v <= 3300000; v += 1000) {
        assert(!max77705_set_integer(&s.chg, MAX77705_CHG_CHGIN_LIM, 100000, 3200000, 25000, v));
        assert(!max77705_set_integer(&s.chg, MAX77705_CHG_CC_LIM, 100000, 3200000, 50000, v));
        int requested = v < 100000 ? 100000 : min(v, 3200000);
        assert((int)(regs[2] + 1) * 25000 == requested / 25000 * 25000);
        assert((int)regs[3] == min(63, requested / 50000));
    }
    for (int i = 0; i < 1024; i++) {
        unsigned mode = regs[0] = i & 255, gate = regs[1] = (i >> 8) & 1;
        s.blocked = i & 512;
        for (supply = -1; supply <= 1; supply++) {
            bool changed, enabled;
            regs[0] = mode;
            bool allow = !s.blocked && supply == 1 && (mode & 14) == 4;
            assert(s9p_charge_apply(&s, &changed) == (!s.blocked && supply < 0 ? -EIO : 0));
            assert(regs[0] == ((mode & ~1u) | allow) && regs[1] == gate);
            assert(changed == (regs[0] != mode));
            assert(!max77705_charge_enabled(&s.chg, &enabled) && enabled == (gate && allow));
        }
    }
    bool changed;
    s.blocked = false; supply = mode_error = 1; regs[0] = 5;
    assert(s9p_charge_apply(&s, &changed) == -EIO && changed && regs[0] == 4);
}
'''

with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'test-power'
    subprocess.run(['cc', '-x', 'c', '-std=gnu11', '-O2', '-Wall', '-Werror', '-o', exe, '-'],
                   input=code, text=True, check=True)
    subprocess.run([exe], check=True)
print('STAR2 DTB, 4096 ADC codes, compensation, charge hysteresis, current limits, OTG and inhibit passed')
