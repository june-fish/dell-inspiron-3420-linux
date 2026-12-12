// SPDX-License-Identifier: GPL-2.0-only
/*
 * Embedded controller of the Dell Inspiron 14 3420 (Qualcomm SC8180X).
 *
 * The ENE keyboard controller has a second I2C interface (ACPI \_SB.IC10,
 * address 0x70) that speaks the request/response framing of the Lenovo Yoga
 * C630 EC: a five-byte request block written to command 0x02, a six-byte
 * response block read from command 0x01.
 *
 * On this machine the battery, the charger and the Type-C ports belong to
 * the PMIC firmware (pmic_glink), and the EC has no fan, no thermal sensor
 * and no keyboard backlight to offer. What is left, and what this driver
 * does, is what the ACPI tables make Windows do:
 *  - tell the EC that an operating system is running (RAM 0xa3 bit 6),
 *  - pass it the modern-standby notifications around system sleep
 *    (RAM 0x0c: screen off/on, standby entry/exit),
 *  - fetch the events it signals on its interrupt line.
 * The EC RAM is exposed as a regmap, so it can be read through debugfs.
 */
#include <linux/bits.h>
#include <linux/cleanup.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pm.h>
#include <linux/regmap.h>

#define DELL_EC_RESPONSE_REG		0x01
#define DELL_EC_REQUEST_REG		0x02
#define DELL_EC_REQUEST_LEN		5
#define DELL_EC_RESPONSE_LEN		6

#define DELL_EC_CMD_NEXT_EVENT		0x84
#define DELL_EC_CMD_READ_RAM		0xb0
#define DELL_EC_CMD_WRITE_RAM		0xb1

/* Modern-standby notifications (ACPI \_SB.PEP0._DSM functions 3, 4, 7, 8) */
#define DELL_EC_RAM_STANDBY		0x0c
#define DELL_EC_STANDBY_ENTRY		BIT(0)
#define DELL_EC_STANDBY_EXIT		BIT(1)
#define DELL_EC_SCREEN_OFF		BIT(2)
#define DELL_EC_SCREEN_ON		BIT(3)

/* Set from the keyboard's _PS0, cleared when the EC region goes away */
#define DELL_EC_RAM_OS			0xa3
#define DELL_EC_OS_PRESENT		BIT(6)

/* Events (ACPI \_SB.GIO0._L08) */
#define DELL_EC_EVENT_USB		0x20
#define DELL_EC_EVENT_UCSI		0x21
#define DELL_EC_EVENT_HPD		0x22
#define DELL_EC_EVENT_BAT_STATUS	0x24
#define DELL_EC_EVENT_BAT_INFO		0x25
#define DELL_EC_EVENT_ADAPTER		0x37

#define DELL_EC_MAX_EVENTS		16

static bool standby_notify = true;
module_param(standby_notify, bool, 0644);
MODULE_PARM_DESC(standby_notify,
		 "Send the screen-off/standby notifications around system sleep (default: on)");

struct dell_ec {
	struct i2c_client *client;
	struct regmap *regmap;
	struct mutex lock;	/* one request/response pair at a time */
};

static int dell_ec_request(struct dell_ec *ec, u8 cmd, u8 arg0, u8 arg1,
			   u8 *resp)
{
	u8 req[DELL_EC_REQUEST_LEN] = { cmd, arg0, arg1 };
	u8 buf[DELL_EC_RESPONSE_LEN];
	int ret;

	guard(mutex)(&ec->lock);

	ret = i2c_smbus_write_i2c_block_data(ec->client, DELL_EC_REQUEST_REG,
					     sizeof(req), req);
	if (ret < 0)
		return ret;

	if (!resp)
		return 0;

	ret = i2c_smbus_read_i2c_block_data(ec->client, DELL_EC_RESPONSE_REG,
					    sizeof(buf), buf);
	if (ret < 0)
		return ret;
	if (ret < 1)
		return -EIO;

	*resp = buf[0];

	return 0;
}

static int dell_ec_reg_read(void *context, unsigned int reg, unsigned int *val)
{
	u8 resp;
	int ret;

	ret = dell_ec_request(context, DELL_EC_CMD_READ_RAM, reg, 0, &resp);
	if (ret)
		return ret;

	*val = resp;

	return 0;
}

static int dell_ec_reg_write(void *context, unsigned int reg, unsigned int val)
{
	return dell_ec_request(context, DELL_EC_CMD_WRITE_RAM, reg, val, NULL);
}

static const struct regmap_config dell_ec_regmap_config = {
	.name = "ram",
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = 0xff,
	.reg_read = dell_ec_reg_read,
	.reg_write = dell_ec_reg_write,
	.cache_type = REGCACHE_NONE,
};

static irqreturn_t dell_ec_irq_thread(int irq, void *data)
{
	struct dell_ec *ec = data;
	struct device *dev = &ec->client->dev;
	unsigned int i;
	u8 event;
	int ret;

	for (i = 0; i < DELL_EC_MAX_EVENTS; i++) {
		ret = dell_ec_request(ec, DELL_EC_CMD_NEXT_EVENT, 0, 0, &event);
		if (ret) {
			dev_err_ratelimited(dev, "event query failed: %d\n", ret);
			/* The line is level triggered: do not spin on it. */
			msleep(100);
			break;
		}
		if (!event) {
			/* Asserted with nothing queued: do not spin on it either. */
			if (!i)
				msleep(20);
			break;
		}

		switch (event) {
		case DELL_EC_EVENT_USB:
		case DELL_EC_EVENT_UCSI:
		case DELL_EC_EVENT_HPD:
			/* Type-C is handled by the PMIC firmware (pmic_glink). */
			dev_dbg(dev, "Type-C event %#04x\n", event);
			break;
		case DELL_EC_EVENT_BAT_STATUS:
		case DELL_EC_EVENT_BAT_INFO:
		case DELL_EC_EVENT_ADAPTER:
			/* So are the battery and the charger (qcom_battmgr). */
			dev_dbg(dev, "power event %#04x\n", event);
			break;
		default:
			dev_dbg(dev, "unknown event %#04x\n", event);
			break;
		}
	}

	return IRQ_HANDLED;
}

static void dell_ec_os_absent(void *data)
{
	struct dell_ec *ec = data;

	regmap_clear_bits(ec->regmap, DELL_EC_RAM_OS, DELL_EC_OS_PRESENT);
}

static int dell_ec_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct dell_ec *ec;
	int ret;

	ec = devm_kzalloc(dev, sizeof(*ec), GFP_KERNEL);
	if (!ec)
		return -ENOMEM;

	ret = devm_mutex_init(dev, &ec->lock);
	if (ret)
		return ret;

	ec->client = client;
	i2c_set_clientdata(client, ec);

	ec->regmap = devm_regmap_init(dev, NULL, ec, &dell_ec_regmap_config);
	if (IS_ERR(ec->regmap))
		return PTR_ERR(ec->regmap);

	ret = regmap_set_bits(ec->regmap, DELL_EC_RAM_OS, DELL_EC_OS_PRESENT);
	if (ret)
		return dev_err_probe(dev, ret, "EC does not answer\n");

	ret = devm_add_action_or_reset(dev, dell_ec_os_absent, ec);
	if (ret)
		return ret;

	/* No interrupt when instantiated by hand: the EC then keeps its events. */
	if (client->irq > 0) {
		ret = devm_request_threaded_irq(dev, client->irq, NULL,
						dell_ec_irq_thread, IRQF_ONESHOT,
						"dell-inspiron-3420-ec", ec);
		if (ret)
			return dev_err_probe(dev, ret, "cannot request the event interrupt\n");
	}

	return 0;
}

static void dell_ec_shutdown(struct i2c_client *client)
{
	dell_ec_os_absent(i2c_get_clientdata(client));
}

static int dell_ec_suspend(struct device *dev)
{
	struct dell_ec *ec = dev_get_drvdata(dev);
	int ret;

	if (!standby_notify)
		return 0;

	/* Each notification is its own read-modify-write, as in the DSDT. */
	ret = regmap_set_bits(ec->regmap, DELL_EC_RAM_STANDBY, DELL_EC_SCREEN_OFF);
	if (!ret)
		ret = regmap_set_bits(ec->regmap, DELL_EC_RAM_STANDBY,
				      DELL_EC_STANDBY_ENTRY);
	if (ret)
		dev_warn(dev, "standby entry notification failed: %d\n", ret);

	/* Never a reason to refuse sleep. */
	return 0;
}

static int dell_ec_resume(struct device *dev)
{
	struct dell_ec *ec = dev_get_drvdata(dev);
	int ret;

	if (!standby_notify)
		return 0;

	ret = regmap_set_bits(ec->regmap, DELL_EC_RAM_STANDBY, DELL_EC_STANDBY_EXIT);
	if (!ret)
		ret = regmap_set_bits(ec->regmap, DELL_EC_RAM_STANDBY,
				      DELL_EC_SCREEN_ON);
	if (ret)
		dev_warn(dev, "standby exit notification failed: %d\n", ret);

	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(dell_ec_pm_ops, dell_ec_suspend, dell_ec_resume);

static const struct of_device_id dell_ec_of_match[] = {
	{ .compatible = "dell,inspiron-14-3420-ec" },
	{}
};
MODULE_DEVICE_TABLE(of, dell_ec_of_match);

static const struct i2c_device_id dell_ec_i2c_id_table[] = {
	{ .name = "inspiron-14-3420-ec" },
	{}
};
MODULE_DEVICE_TABLE(i2c, dell_ec_i2c_id_table);

static struct i2c_driver dell_ec_i2c_driver = {
	.driver = {
		.name = "dell-inspiron-3420-ec",
		.of_match_table = dell_ec_of_match,
		.pm = pm_sleep_ptr(&dell_ec_pm_ops),
	},
	.probe = dell_ec_probe,
	.shutdown = dell_ec_shutdown,
	.id_table = dell_ec_i2c_id_table,
};
module_i2c_driver(dell_ec_i2c_driver);

MODULE_DESCRIPTION("Dell Inspiron 14 3420 Embedded Controller");
MODULE_LICENSE("GPL");
