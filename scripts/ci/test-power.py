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
#include <stddef.h>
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
struct max77705_charger_data { unsigned int rfield[4]; int regmap, psy_chg; };
struct s9p_charger {
    struct max77705_charger_data chg;
    bool blocked, manage_input;
    int user_limit_ua, target_ua;
    unsigned int backoff_s;
    unsigned long next_raise;
};
static int supply, mode_error;
static unsigned int regs[4];
#define min(a,b) ((a) < (b) ? (a) : (b))
#define max(a,b) ((a) > (b) ? (a) : (b))
#define rounddown(x,n) ((x) / (n) * (n))
#define BIT(n) (1U << (n))
#define GENMASK(h,l) ((BIT((h) + 1) - 1) & ~(BIT(l) - 1))
#define clamp_val(x,l,h) ((x) < (int)(l) ? (int)(l) : min(x,(int)(h)))
static int write_error;
#define regmap_field_write(i,value) (write_error ? -EIO : (regs[i] = value, 0))
#define max77705_get_online(map, out) (supply < 0 ? -EIO : (*(out) = supply, 0))
#define regmap_field_read(i, out) (mode_error ? -EIO : (*(out) = regs[i], 0))
static int regmap_update_bits_check(int map, int reg, unsigned mask, unsigned value, bool *changed)
{
    assert(reg == 0 && mask == 1);
    *changed = (regs[reg] & mask) != value;
    regs[reg] = (regs[reg] & ~mask) | value;
    return 0;
}
#define HZ 100
static unsigned long jiffies;
#define time_before(a,b) ((long)((a) - (b)) < 0)
#define msleep(ms) (jiffies += (ms) * HZ / 1000)
#define scoped_guard(...) if (1)
#define ignore_lock(...) ((void)0)
#define guard(type) ignore_lock
#define container_of(ptr,type,member) ((type *)((char *)(ptr) - offsetof(type, member)))
#define dev_info_ratelimited(...) ((void)0)
typedef int irqreturn_t;
#define IRQ_HANDLED 1
enum { MAX77705_CHG_REG_INT_OK, MAX77705_CHG_REG_DETAILS_00, MAX77705_CHG_REG_DETAILS_01 };
static unsigned int pmic[] = {0xc0, 0x60, 0x31};
static int read_error = -1, budget_ua;
#define regmap_read(map,idx,out) (read_error == (idx) ? -EIO : (*(out) = pmic[idx], 0))
union power_supply_propval { int intval; };
#define power_supply_get_property_from_supplier(psy,prop,out) \
    (budget_ua < 0 ? -ENODEV : ((out)->intval = budget_ua, 0))
struct power_supply { struct max77705_charger_data *data; };
#define power_supply_get_drvdata(psy) ((psy)->data)
enum power_supply_property { POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT,
    POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT, POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR };
enum { POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO, POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE };
#define max77705_charger_enable(chg) regmap_field_write(MAX77705_CHG_EN, 1)
'''
header = (linux / 'include/linux/power/max77705_charger.h').read_text()
for line in header.splitlines():
    if line.startswith(('#define MAX77705_', '#define AICL_WORK_DELAY_MS')) and \
            line.split()[1] not in {'MAX77705_CHG_MASK', 'MAX77705_BUCK_MASK', 'MAX77705_OTG_CTRL'}:
        code += line + '\n'
private = (linux / 'include/linux/mfd/max77705-private.h').read_text()
for name in ('battery_state', 'charge_type'):
    start = private.index('enum max77705_charger_' + name)
    code += private[start:private.index('};', start) + 2] + '\n'
code += 'static u32 table[] = {' + ','.join(map(str, table)) + '};\n'
muic_source = (linux / muic).read_text()
code += muic_source[muic_source.index('#define REG_BC_STATUS'):muic_source.index('#define REG_PD_STATUS0')]
code += function(muic, 'static int muic_input_budget(')
code += function('include/linux/fixp-arith.h', 'static inline int fixp_linear_interpolate(')
code += function('drivers/power/supply/max17042_battery.c', 'static int max17042_read_thermistor(')
code += function(charger, 'static int max77705_set_integer(')
code += function(charger, 'static int max77705_charge_enabled(')
code += function(charger, 'static int max77705_get_input_current(')
code += function(charger, 'static void s9p_input_sag(')
code += function(charger, 'static irqreturn_t max77705_aicl_irq(')
code += function(charger, 'static int s9p_input_update(')
code += function(charger, 'static int max77705_set_property(')
code += function(charger, 'static bool s9p_charge_blocked(')
code += function(charger, 'static int s9p_charge_apply(')
code += r'''
static void test_recovery(void)
{
    struct s9p_charger s = { .chg.rfield = {0, 1, 2, 3}, .manage_input = true,
                             .user_limit_ua = 3200000 };
    struct power_supply psy = { &s.chg };
    union power_supply_propval value;
    regs[0] = 5; regs[1] = 1; regs[2] = 19; regs[3] = 9;
    budget_ua = muic_input_budget(0x81, 0x91, 8, 500000);
    assert(!s9p_input_update(&s, false));
    /* An active AICL interrupt runs the actual 25 mA reduction loop. */
    pmic[0] = 0x40;
    assert(max77705_aicl_irq(0, &s.chg) == IRQ_HANDLED);
    assert(regs[2] == 3 && s.backoff_s == 20);
    jiffies += 30 * HZ;
    assert(!s9p_input_update(&s, true) && regs[2] == 3);
    pmic[0] = 0xc0;
    assert(max77705_aicl_irq(0, &s.chg) == IRQ_HANDLED && s.backoff_s == 20);
    jiffies += 20 * HZ - 1;
    assert(!s9p_input_update(&s, true) && regs[2] == 3);
    jiffies++;
    for (unsigned int step = 5; step <= 19; step += 2) {
        assert(!s9p_input_update(&s, true) && regs[2] == step);
        assert(!s9p_input_update(&s, true) && regs[2] == step);
        jiffies += 5 * HZ;
    }
    assert(!s9p_input_update(&s, true) && regs[2] == 19);
    assert(regs[0] == 5 && regs[1] == 1 && regs[3] == 9);
    for (unsigned int sec = 40; sec <= 640; sec *= 2) {
        pmic[0] = 0x40;
        assert(max77705_aicl_irq(0, &s.chg) == IRQ_HANDLED);
        assert(regs[2] == 3 && s.backoff_s == min(sec, 300u));
    }
    pmic[0] = 0xc0;
    /* Detach, stale AICL floor at startup, OTG, suspend and a weaker source. */
    budget_ua = 0;
    assert(!s9p_input_update(&s, false) && !s.backoff_s);
    budget_ua = 900000;
    assert(!s9p_input_update(&s, true) && regs[2] == 3);
    jiffies += 10 * HZ;
    assert(!s9p_input_update(&s, true) && regs[2] == 5);
    regs[2] = 35; budget_ua = 500000;
    assert(!s9p_input_update(&s, false) && regs[2] == 19);
    budget_ua = 2000;
    assert(!s9p_input_update(&s, false) && regs[2] == 3);
    budget_ua = 500000;
    assert(!s9p_input_update(&s, false));
    for (int mode = 0; mode < 16; mode++) {
        if (mode == 5 || mode == 1) continue;
        regs[0] = mode; jiffies += 60 * HZ;
        assert(!s9p_input_update(&s, true) && regs[2] == 3);
    }
    regs[0] = 5;
    for (int i = 0; i < 3; i++) {
        unsigned int good = pmic[i];
        read_error = i; jiffies += 60 * HZ;
        assert(s9p_input_update(&s, true) == -EIO && regs[2] == 3);
        read_error = -1; pmic[i] = 0; jiffies += 60 * HZ;
        assert(!s9p_input_update(&s, true) && regs[2] == 3);
        pmic[i] = good;
    }
    mode_error = 1; jiffies += 60 * HZ;
    assert(s9p_input_update(&s, true) == -EIO && regs[2] == 3);
    mode_error = 0; write_error = 1; jiffies += 60 * HZ;
    assert(s9p_input_update(&s, true) == -EIO && regs[2] == 3);
    write_error = 0;
    value.intval = POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE;
    assert(!max77705_set_property(&psy, POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR, &value));
    jiffies += 60 * HZ;
    assert(!s9p_input_update(&s, true) && regs[2] == 3 && !regs[1]);
    value.intval = POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO;
    assert(!max77705_set_property(&psy, POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR, &value));
    value.intval = 186000;
    assert(!max77705_set_property(&psy, POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT, &value));
    assert(regs[2] == 3);
    for (int i = 0; i < 10; i++) {
        jiffies += 60 * HZ;
        assert(!s9p_input_update(&s, false) && regs[2] == 3);
    }
    for (int i = 0; i < 10; i++) {
        jiffies += 10 * HZ;
        assert(!s9p_input_update(&s, true));
    }
    assert(regs[2] == 6 && regs[3] == 9);
    budget_ua = -1;
    assert(!s9p_input_update(&s, true) && regs[2] == 3);
}

int main(void)
{
    test_recovery();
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
print('STAR2 DTB, 4096 ADC codes, compensation, charge hysteresis, USB budgets, AICL recovery, OTG and inhibit passed')
