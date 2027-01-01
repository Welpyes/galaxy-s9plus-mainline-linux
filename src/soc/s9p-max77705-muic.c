// SPDX-License-Identifier: GPL-2.0
/*
 * MAX77705 USB-C/MUIC path switch for the Galaxy S9+ (star2lte).
 *
 * The MAX77705 carries an embedded MCU ("USBC") that owns the Type-C CC
 * logic, BC1.2 charger detection and the D+/D- switches between the
 * connector and the AP. The AP talks to it over I2C at address 0x25 with an
 * opcode protocol: the opcode and its data go into AP_DATAOUT0.. (0x21..),
 * a write to AP_DATAOUT32 (0x41) terminates the command, the MCU answers in
 * AP_DATAIN0.. (0x51..).
 *
 * The switches are not set by the MCU itself. Samsung's MUIC driver sends
 * COMMAND_CONTROL1_WRITE (0x06) with COM_USB (D+ and D- to the AP) whenever
 * a USB host is attached, and its shutdown path resets the MCU
 * (max77705_reset_ic: register 0x80 = 0x0f), so a kernel entered from TWRP
 * finds the switches in their post-reset state and the host sees nothing on
 * D+/D- however well the SoC PHY is configured. This driver does the one
 * thing that is needed: it routes D+/D- to the AP, and repeats that whenever
 * VBUS reappears.
 *
 * On the dual-role board the same MCU reports the CC power role. Follow
 * it here so one driver owns the connector throughout boot and hotplug.
 */
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/iopoll.h>
#include <linux/jiffies.h>
#include <linux/mfd/max77705-private.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/power/max77705_charger.h>
#include <linux/power_supply.h>
#include <linux/usb/role.h>
#include <linux/usb/typec_mux.h>
#include <linux/workqueue.h>

#define REG_UIC_HW_REV		0x00
#define REG_UIC_FW_REV		0x01
#define REG_UIC_INT		0x02
#define REG_CC_INT		0x03
#define REG_PD_INT		0x04
#define REG_VDM_INT		0x05
#define REG_USBC_STATUS1	0x06
#define  USBC_STATUS1_VBADC	GENMASK(7, 4)
#define REG_USBC_STATUS2	0x07
#define REG_BC_STATUS		0x08
#define  BC_STATUS_VBUSDET		BIT(7)
#define  BC_STATUS_PRCHGTYP_MASK	(0x7 << 3)
#define  BC_STATUS_DCDTMO		BIT(2)
#define  BC_STATUS_CHGTYP_MASK		(0x3 << 0)
#define  BC_STATUS_USB			0x01
#define REG_CC_STATUS0		0x0a
#define  CC_STATUS0_CC1		BIT(6)
#define  CC_STATUS0_CC2		BIT(7)
#define  CC_STATUS0_RP		GENMASK(5, 4)
#define  CC_STATUS0_VCONN	BIT(3)
#define  CC_STATUS0_STAT	GENMASK(2, 0)
#define  CCSTAT_SINK		1
#define  CCSTAT_SOURCE		2
#define REG_CC_STATUS1		0x0b
#define  CC_STATUS1_VCONN_FAULT	GENMASK(5, 4)
#define  CC_STATUS1_SOURCE_ERR	BIT(2)
#define  CC_STATUS1_WATER	BIT(1)
#define  CC_STATUS1_FAULTS	(CC_STATUS1_VCONN_FAULT | CC_STATUS1_SOURCE_ERR | \
				 CC_STATUS1_WATER)
#define REG_PD_STATUS0		0x0c
#define REG_PD_STATUS1		0x0d
#define REG_UIC_INT_M		0x0e
#define REG_CC_INT_M		0x0f
#define REG_PD_INT_M		0x10
#define REG_VDM_INT_M		0x11
#define REG_AP_DATAOUT0		0x21	/* OPCODE_WRITE */
#define REG_AP_DATAOUT32	0x41	/* OPCODE_WRITE_END */
#define REG_AP_DATAIN0		0x51	/* OPCODE_READ */

#define OPCODE_BC_CTRL1_READ	0x01
#define OPCODE_BC_CTRL1_WRITE	0x02
#define OPCODE_CONTROL1_READ	0x05
#define OPCODE_CONTROL1_WRITE	0x06
#define OPCODE_AUTO_VBUS	0x54

/*
 * CONTROL1: NoBCComp[7] RCPS[6] COMP2SW(D+)[5:3] COMN1SW(D-)[2:0]
 * 001 = USB (AP), 011 = UART, 111 = open.
 */
#define COM_USB			0x09
#define COM_OPEN		0x3f

static int s9p_muic_path = COM_USB;
module_param_named(path, s9p_muic_path, int, 0644);
MODULE_PARM_DESC(path, "CONTROL1 switch value to apply (0x09 USB, 0x3f open, -1 none)");

static int s9p_muic_poll_ms = 50;
module_param_named(poll_ms, s9p_muic_poll_ms, int, 0444);
MODULE_PARM_DESC(poll_ms, "USB-C polling interval during transitions and while sourcing VBUS");

#define MUIC_IDLE_MS	200

struct s9p_muic {
	struct i2c_client *client;
	struct delayed_work work;
	struct usb_role_switch *sw;
	struct typec_switch *lanes;
	enum typec_orientation orientation;
	struct power_supply *usb;
	int draw_ua;
	bool host;
	bool boost;
	bool probe_adapter;
	bool adapter_tried;
	u8 adapter_cc;
	unsigned long adapter_ready;
	int last_cc;
	u8 last_bc;
	bool applied;
};

static int muic_read(struct s9p_muic *m, u8 reg)
{
	return i2c_smbus_read_byte_data(m->client, reg);
}

/* Only an enumerated gadget may use its MaxPower on a standard USB port.
 * A charging port (BC1.2 CDP/DCP) or Type-C Rp of at least 1.5 A can
 * supply power without enumeration. Keep the board below 1 A even there.
 */
static int muic_input_budget(int bc, int cc, int cc1, int draw_ua)
{
	if (bc < 0 || cc < 0 || cc1 < 0 || (cc1 & CC_STATUS1_FAULTS) ||
	    !(bc & BC_STATUS_VBUSDET) || (cc & CC_STATUS0_STAT) != CCSTAT_SINK ||
	    !!(cc & CC_STATUS0_CC1) == !!(cc & CC_STATUS0_CC2))
		return 0;
	if (((cc & CC_STATUS0_RP) >> 4) >= 2 ||
	    (!(bc & BC_STATUS_DCDTMO) && (bc & BC_STATUS_CHGTYP_MASK) >= 2))
		return 900000;
	if ((bc & (BC_STATUS_DCDTMO | BC_STATUS_CHGTYP_MASK)) == BC_STATUS_USB)
		return min(draw_ua, 500000);
	return 0;
}

static int muic_usb_get(struct power_supply *psy, enum power_supply_property prop,
			union power_supply_propval *val)
{
	struct s9p_muic *m = power_supply_get_drvdata(psy);
	int bc, cc, cc1;

	switch (prop) {
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		val->intval = READ_ONCE(m->draw_ua);
		return 0;
	case POWER_SUPPLY_PROP_CURRENT_MAX:
		/* Recheck the live connector on every recovery attempt. */
		bc = muic_read(m, REG_BC_STATUS);
		cc = muic_read(m, REG_CC_STATUS0);
		cc1 = muic_read(m, REG_CC_STATUS1);
		val->intval = muic_input_budget(bc, cc, cc1, READ_ONCE(m->draw_ua));
		return 0;
	default:
		return -EINVAL;
	}
}

/* DWC3 calls this on configuration, reset, suspend, resume and disconnect.
 * Keep its allowance separate from the user's limit on max77705-charger.
 */
static int muic_usb_set(struct power_supply *psy, enum power_supply_property prop,
			const union power_supply_propval *val)
{
	struct s9p_muic *m = power_supply_get_drvdata(psy);

	if (prop != POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT || val->intval < 0)
		return -EINVAL;
	WRITE_ONCE(m->draw_ua, val->intval);
	power_supply_changed(psy);
	return 0;
}

static const enum power_supply_property muic_usb_props[] = {
	POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
	POWER_SUPPLY_PROP_CURRENT_MAX,
};

static const struct power_supply_desc muic_usb_desc = {
	.name = "s9p-usb",
	.type = POWER_SUPPLY_TYPE_USB,
	.properties = muic_usb_props,
	.num_properties = ARRAY_SIZE(muic_usb_props),
	.get_property = muic_usb_get,
	.set_property = muic_usb_set,
};

static void muic_log_status(struct s9p_muic *m, const char *when)
{
	u8 st[8];
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(st); i++) {
		ret = muic_read(m, REG_USBC_STATUS1 + i);
		st[i] = ret < 0 ? 0xee : ret;
	}
	dev_info(&m->client->dev,
		 "%s: usbc1=%02x usbc2=%02x bc=%02x(vbus=%d chgtyp=%d prchg=%d) cc0=%02x cc1=%02x pd0=%02x pd1=%02x int=%02x/%02x/%02x/%02x\n",
		 when, st[0], st[1], st[2], !!(st[2] & BC_STATUS_VBUSDET),
		 st[2] & BC_STATUS_CHGTYP_MASK,
		 (st[2] & BC_STATUS_PRCHGTYP_MASK) >> 3,
		 st[4], st[5], st[6], st[7],
		 muic_read(m, REG_UIC_INT), muic_read(m, REG_CC_INT),
		 muic_read(m, REG_PD_INT), muic_read(m, REG_VDM_INT));
}

/* max77705_i2c_opcode_write(): opcode + data, then the end marker */
static int muic_opcode_write(struct s9p_muic *m, u8 opcode, const u8 *data,
			     int len)
{
	u8 buf[33];
	int ret;

	if (len > 32)
		return -EMSGSIZE;
	buf[0] = opcode;
	if (len)
		memcpy(buf + 1, data, len);
	ret = i2c_smbus_write_i2c_block_data(m->client, REG_AP_DATAOUT0,
					     len + 1, buf);
	if (ret < 0)
		return ret;
	if (len < 32)
		ret = i2c_smbus_write_byte_data(m->client, REG_AP_DATAOUT32, 0);
	return ret < 0 ? ret : 0;
}

static int muic_opcode_result(struct s9p_muic *m, u8 *out, int len)
{
	return i2c_smbus_read_i2c_block_data(m->client, REG_AP_DATAIN0, len,
					     out);
}

static int muic_set_path(struct s9p_muic *m, u8 val)
{
	u8 res[4] = {};
	int ret;

	m->applied = false;
	ret = muic_opcode_write(m, OPCODE_CONTROL1_WRITE, &val, 1);
	if (ret) {
		dev_err_ratelimited(&m->client->dev, "CONTROL1 write failed: %d\n", ret);
		return ret;
	}
	msleep(20);
	ret = muic_opcode_result(m, res, sizeof(res));
	if (ret != sizeof(res) || res[0] != OPCODE_CONTROL1_WRITE) {
		dev_warn_ratelimited(&m->client->dev, "missing CONTROL1 response\n");
		return ret < 0 ? ret : -EIO;
	}
	dev_info(&m->client->dev,
		 "CONTROL1 <= %02x, MCU answered %02x %02x %02x %02x\n",
		 val, res[0], res[1], res[2], res[3]);
	m->applied = true;
	return 0;
}

/* The charger driver owns the current limit and the charger/buck bits.
 * Only change OTG and BOOST. Take a fresh reference on each transition:
 * a keyboard can be attached before the charger finishes probing.
 * STAR2 also clears CHG when starting boost, but never enables CHG here.
 */
static int muic_vbus(struct s9p_muic *m, bool on)
{
	struct device *dev = &m->client->dev;
	struct device_node *np;
	struct i2c_client *chg;
	struct regmap *map;
	unsigned int status, mask = MAX77705_OTG_CTRL;
	int ret = -ENODEV;

	np = of_parse_phandle(dev->of_node, "power-supplies", 0);
	if (!np)
		return -ENODEV;
	chg = of_find_i2c_device_by_node(np);
	of_node_put(np);
	if (!chg)
		return -ENODEV;
	device_lock(&chg->dev);
	map = device_is_bound(&chg->dev) ? dev_get_regmap(&chg->dev, NULL) : NULL;
	if (map) {
		if (on) {
			ret = regmap_read(map, MAX77705_CHG_REG_INT_OK, &status);
			if (ret)
				goto unlock;
			if (status & MAX77705_CHGIN_OK) {
				ret = -EBUSY;
				goto unlock;
			}
			/* Interlock for a fast sink-to-host swap: clear CHG in the
			 * same write. Only the temperature monitor may restore it.
			 */
			if (of_machine_is_compatible("samsung,star2lte"))
				mask |= MAX77705_CHG_MASK;
		}
		/* A timed-out write may have reached the chip. Keep trying to
		 * turn VBUS off until a read/modify/write succeeds.
		 */
		if (on)
			m->boost = true;
		ret = regmap_update_bits(map, MAX77705_CHG_REG_CNFG_00,
					 mask, on ? MAX77705_OTG_CTRL : 0);
	}
unlock:
	device_unlock(&chg->dev);
	put_device(&chg->dev);
	if (ret) {
		dev_err_ratelimited(dev, "VBUS %s failed: %d\n", on ? "on" : "off", ret);
		return ret;
	}
	m->boost = on;
	dev_info(dev, "VBUS %s\n", on ? "on" : "off");
	return 0;
}

static bool muic_source(int cc)
{
	return cc >= 0 && (cc & CC_STATUS0_STAT) == CCSTAT_SOURCE;
}

/* A USB-C dock can set VCONN (48 or 88) before VBUS rises. VCONN can
 * change during boost without changing the active pin or the power role.
 * Keep the raw byte for debounce and the final check before enabling VBUS.
 */
static bool muic_cc_matches(int cc, int expected)
{
	return cc >= 0 && !((cc ^ expected) & ~CC_STATUS0_VCONN);
}

/* On star2lte with USBC 13/32 a passive adapter sets BC=01, then reports
 * only the active pin (40 or 80). CCSTAT_SOURCE appears only after VBUS
 * rises. Debounce this specific combination and try once per insertion.
 */
static bool muic_adapter_ready(struct s9p_muic *m, int cc, int bc)
{
	if (!m->probe_adapter)
		return false;
	if (!cc && !bc)
		m->adapter_tried = false;
	if (m->adapter_tried || m->host || m->boost ||
	    (!muic_cc_matches(cc, CC_STATUS0_CC1) &&
	     !muic_cc_matches(cc, CC_STATUS0_CC2)) ||
	    bc != BC_STATUS_USB || muic_read(m, REG_CC_STATUS1) != 0) {
		m->adapter_cc = 0;
		return false;
	}
	if (m->adapter_cc != cc) {
		m->adapter_cc = cc;
		m->adapter_ready = jiffies + msecs_to_jiffies(200);
		return false;
	}
	return time_after_eq(jiffies, m->adapter_ready);
}

static bool muic_confirm_source(struct s9p_muic *m, int pin)
{
	int cc, ret;

	/* Stop immediately on detach, a sink, a pin change or a read error.
	 * The tested adapter goes from 40 to 42 within 20 ms of boost.
	 */
	ret = read_poll_timeout(muic_read, cc, !muic_cc_matches(cc, pin),
				10000, 200000, true, m, REG_CC_STATUS0);
	if (ret || !muic_cc_matches(cc, pin | CCSTAT_SOURCE)) {
		dev_warn(&m->client->dev, "OTG source not confirmed: CC_STATUS0 %02x\n", cc);
		return false;
	}
	return true;
}

/* A passive adapter can present a CC pin before the MCU confirms source
 * mode. Only the existing boost and confirmation path can authorize host.
 * Ignore VCONN and Rp changes so they never reset an established link.
 */
static enum typec_orientation muic_orientation(int cc, int bc, bool host)
{
	if (cc < 0 || bc < 0 ||
	    !!(cc & CC_STATUS0_CC1) == !!(cc & CC_STATUS0_CC2))
		return TYPEC_ORIENTATION_NONE;
	if (!host && (!(bc & BC_STATUS_VBUSDET) ||
		      (cc & CC_STATUS0_STAT) != CCSTAT_SINK))
		return TYPEC_ORIENTATION_NONE;
	return cc & CC_STATUS0_CC2 ? TYPEC_ORIENTATION_REVERSE : TYPEC_ORIENTATION_NORMAL;
}

static void muic_route_lanes(struct s9p_muic *m, int cc, int bc, bool host)
{
	enum typec_orientation next = muic_orientation(cc, bc, host);
	int ret;

	if (!m->lanes || m->orientation == next)
		return;
	if (next != TYPEC_ORIENTATION_NONE) {
		int status = muic_read(m, REG_CC_STATUS1);

		if (status < 0 || (status & CC_STATUS1_FAULTS))
			next = TYPEC_ORIENTATION_NONE;
	}
	ret = typec_switch_set(m->lanes, next);
	if (ret)
		dev_warn_ratelimited(&m->client->dev, "USB orientation failed: %d\n", ret);
	else
		m->orientation = next;
}

static void muic_update_role(struct s9p_muic *m, int cc, int bc)
{
	struct device *dev = &m->client->dev;
	bool adapter = muic_adapter_ready(m, cc, bc);
	bool host = muic_source(cc) || adapter;
	enum usb_role role = host ? USB_ROLE_HOST : USB_ROLE_DEVICE;
	int ret, voltage, cc1;

	/* Both an empty port and a PC use the default peripheral role. */
	if (host == m->host && host == m->boost) {
		muic_route_lanes(m, cc, bc, host);
		return;
	}
	if (m->boost && !m->host) {
		muic_vbus(m, false);
		return;
	}
	if (host) {
		/* Never turn on the boost into an externally powered port. */
		if (bc < 0 || (bc & BC_STATUS_VBUSDET))
			return;
		if (!m->sw) {
			struct usb_role_switch *sw = usb_role_switch_get(dev);

			if (IS_ERR_OR_NULL(sw)) {
				dev_warn_ratelimited(dev, "waiting for DWC3 role switch\n");
				return;
			}
			m->sw = sw;
		}
		/* The MCU opens D+/D- at detach. Route them before powering the
		 * peripheral, then check the cable again after the opcode delay.
		 */
		if (muic_set_path(m, COM_USB))
			return;
		voltage = muic_read(m, REG_USBC_STATUS1);
		cc1 = muic_read(m, REG_CC_STATUS1);
		bc = muic_read(m, REG_BC_STATUS);
		if (voltage < 0 || (voltage & USBC_STATUS1_VBADC) ||
		    cc1 < 0 || (cc1 & CC_STATUS1_FAULTS) ||
		    bc < 0 || (bc & BC_STATUS_VBUSDET) ||
		    cc != muic_read(m, REG_CC_STATUS0))
			return;
		if (adapter && (bc != BC_STATUS_USB || cc1))
			return;
		ret = muic_vbus(m, true);
		if (adapter && m->boost)
			m->adapter_tried = true;
		if (ret || (adapter && !muic_confirm_source(m, cc))) {
			if (m->boost)
				muic_vbus(m, false);
			return;
		}
	} else if (m->boost && muic_vbus(m, false)) {
		return;
	}
	/* Select the lanes before DWC3 starts the new role. */
	muic_route_lanes(m, cc, bc, host);
	ret = usb_role_switch_set_role(m->sw, role);
	if (ret) {
		muic_route_lanes(m, 0, 0, false);
		dev_err_ratelimited(dev, "USB role %s failed: %d\n", usb_role_string(role), ret);
		if (host)
			muic_vbus(m, false);
		return;
	}
	m->host = host;
	dev_info(dev, "requested USB role %s\n", usb_role_string(role));
}

/* Slow down only after two identical empty or powered sink samples.
 * Keep the fast path for debounce, read errors and all VBUS shutdowns.
 */
static int muic_poll_interval(struct s9p_muic *m, int cc, int bc)
{
	if (m->host || m->boost || cc < 0 || bc < 0 ||
	    cc != m->last_cc || bc != m->last_bc)
		return s9p_muic_poll_ms;
	if ((!cc && !bc) || (m->applied && (bc & BC_STATUS_VBUSDET) &&
			     (cc & CC_STATUS0_STAT) == CCSTAT_SINK))
		return max(s9p_muic_poll_ms, MUIC_IDLE_MS);
	return s9p_muic_poll_ms;
}

static void muic_poll(struct work_struct *work)
{
	struct s9p_muic *m = container_of(work, struct s9p_muic, work.work);
	int bc = muic_read(m, REG_BC_STATUS);
	int cc = muic_read(m, REG_CC_STATUS0);
	int interval = muic_poll_interval(m, cc, bc);

	if (m->usb && (cc != m->last_cc || (bc >= 0 && bc != m->last_bc))) {
		if ((bc >= 0 && !(bc & BC_STATUS_VBUSDET)) || muic_source(cc))
			WRITE_ONCE(m->draw_ua, 0);
		power_supply_changed(m->usb);
	}

	/* Read the live CC level, including at boot. The MUIC has no IRQ in
	 * this DT and a clear-on-read interrupt can miss a whole transition.
	 */
	if (cc != m->last_cc) {
		dev_info(&m->client->dev, "CC_STATUS0 %02x\n", cc);
		/* On a fast host-to-PC swap VBUS may never sample low. */
		if (cc >= 0 && (cc & CC_STATUS0_STAT) == CCSTAT_SINK &&
		    (m->last_cc < 0 || (m->last_cc & CC_STATUS0_STAT) != CCSTAT_SINK))
			m->applied = false;
		m->last_cc = cc;
	}
	muic_update_role(m, cc, bc);
	if (bc >= 0 && (u8)bc != m->last_bc) {
		dev_info(&m->client->dev, "BC_STATUS %02x -> %02x\n",
			 m->last_bc, bc);
		/* VBUS came back: the MCU may have dropped the switch setting */
		if ((bc & BC_STATUS_VBUSDET) && !(m->last_bc & BC_STATUS_VBUSDET))
			m->applied = false;
		m->last_bc = bc;
	}
	if (!m->boost && !m->applied && bc >= 0 && (bc & BC_STATUS_VBUSDET) &&
	    s9p_muic_path >= 0)
		muic_set_path(m, s9p_muic_path);
	if (s9p_muic_poll_ms > 0)
		schedule_delayed_work(&m->work, msecs_to_jiffies(interval));
}

static void muic_put_lanes(void *data)
{
	struct s9p_muic *m = data;

	muic_route_lanes(m, 0, 0, false);
	typec_switch_put(m->lanes);
}

static int s9p_muic_probe(struct i2c_client *client)
{
	static char *consumers[] = { "max77705-charger" };
	struct power_supply_config cfg = {
		.supplied_to = consumers,
		.num_supplicants = ARRAY_SIZE(consumers),
	};
	struct s9p_muic *m;
	u8 manual = 0;
	int hw, fw, bc, ret;

	m = devm_kzalloc(&client->dev, sizeof(*m), GFP_KERNEL);
	if (!m)
		return -ENOMEM;
	m->client = client;
	i2c_set_clientdata(client, m);

	m->lanes = typec_switch_get(&client->dev);
	if (IS_ERR(m->lanes))
		return dev_err_probe(&client->dev, PTR_ERR(m->lanes), "USB orientation switch\n");
	ret = devm_add_action_or_reset(&client->dev, muic_put_lanes, m);
	if (ret)
		return ret;

	hw = muic_read(m, REG_UIC_HW_REV);
	fw = muic_read(m, REG_UIC_FW_REV);
	if (hw < 0 || fw < 0)
		return dev_err_probe(&client->dev, hw < 0 ? hw : fw,
				     "MAX77705 USBC does not answer\n");
	dev_info(&client->dev, "MAX77705 USBC: HW rev %02x, FW rev %02x\n",
		 hw, fw);
	muic_log_status(m, "at probe");

	/* As in s9p-usbc, leave VBUS control to the AP. */
	if (of_property_present(client->dev.of_node, "power-supplies")) {
		if (muic_opcode_write(m, OPCODE_AUTO_VBUS, &manual, 1))
			dev_warn(&client->dev, "cannot disable MCU auto-VBUS\n");
		else if (hw == 0x13 && fw == 0x32 &&
			 of_device_is_compatible(of_root, "samsung,star2lte"))
			m->probe_adapter = true;
		msleep(20);
	}
	m->last_cc = -1;
	bc = muic_read(m, REG_BC_STATUS);
	m->last_bc = bc < 0 ? 0 : bc;
	/* A PC may already be attached when we reconnect D+/D- at boot. */
	muic_route_lanes(m, muic_read(m, REG_CC_STATUS0), bc, false);

	if (s9p_muic_path >= 0) {
		muic_set_path(m, s9p_muic_path);
		muic_log_status(m, "after switch");
	}

	if (of_machine_is_compatible("samsung,star2lte")) {
		cfg.drv_data = m;
		m->usb = devm_power_supply_register(&client->dev, &muic_usb_desc, &cfg);
		if (IS_ERR(m->usb))
			return dev_err_probe(&client->dev, PTR_ERR(m->usb),
					     "cannot register USB supply\n");
	}

	INIT_DELAYED_WORK(&m->work, muic_poll);
	if (s9p_muic_poll_ms > 0)
		schedule_delayed_work(&m->work, msecs_to_jiffies(s9p_muic_poll_ms));
	return 0;
}

static void s9p_muic_shutdown(struct i2c_client *client)
{
	struct s9p_muic *m = i2c_get_clientdata(client);

	cancel_delayed_work_sync(&m->work);
	if (m->boost)
		muic_vbus(m, false);
	muic_route_lanes(m, 0, 0, false);
}

static void s9p_muic_remove(struct i2c_client *client)
{
	struct s9p_muic *m = i2c_get_clientdata(client);

	s9p_muic_shutdown(client);
	if (m->host)
		usb_role_switch_set_role(m->sw, USB_ROLE_DEVICE);
	usb_role_switch_put(m->sw);
}

static const struct of_device_id s9p_muic_of_match[] = {
	{ .compatible = "samsung,s9p-max77705-muic" },
	{ }
};
MODULE_DEVICE_TABLE(of, s9p_muic_of_match);

static struct i2c_driver s9p_muic_driver = {
	.driver = {
		.name		= "s9p-max77705-muic",
		.of_match_table	= s9p_muic_of_match,
	},
	.probe	= s9p_muic_probe,
	.remove	= s9p_muic_remove,
	.shutdown = s9p_muic_shutdown,
};
module_i2c_driver(s9p_muic_driver);

MODULE_DESCRIPTION("MAX77705 USB-C D+/D- path switch (Galaxy S9+)");
MODULE_LICENSE("GPL");
