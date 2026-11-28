// SPDX-License-Identifier: GPL-2.0-only
/*
 * Three-position alert slider of the OnePlus 12R (aston), built on an
 * AKM 3-axis Hall sensor (downstream calls it ak09970; the register map
 * is the AK09973D one: I2C 0x10, ID 48C1, 8-bit ST, POL bits in CNTL1).
 *
 * The chip's own programmable switches do the detection, so the CPU only
 * runs when the slider moves:
 *   - X switch (BOP 5500 / BRP 4500): on only at the top position
 *   - Y switch (BOP 23000 / BRP 22000): on only at the middle position
 * Measured at rest: top X=+10490 Y=18465, middle X=+365 Y=26460,
 * bottom X=-10325 Y=18430. Every move flips at least one switch.
 *
 * OD-INT (open drain, active low, tlmm gpio17) is asserted while a switch
 * bit differs from its POL bit. After each event the driver copies the
 * switch bits into the POL bits, which releases the pin.
 *
 * The position is reported as ABS_SND_PROFILE
 * (top = silent, middle = vibrate, bottom = ring).
 */
#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/devm-helpers.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pm.h>
#include <linux/pm_wakeup.h>
#include <linux/regulator/consumer.h>
#include <linux/workqueue.h>

#define AK_REG_WIA		0x00
#define AK_REG_ST		0x10
#define AK_REG_ST_YX		0x13	/* ST, HY[15:0], HX[15:0] */
#define AK_REG_CNTL1		0x20	/* 16 bit: POL bits | enable bits */
#define AK_REG_CNTL2		0x21
#define AK_REG_THR_X		0x22	/* BOP[15:0], BRP[15:0] */
#define AK_REG_THR_Y		0x23
#define AK_REG_SRST		0x30

#define AK_ST_SWX		BIT(1)
#define AK_ST_SWY		BIT(2)

#define AK_CNTL1_SWXEN		BIT(1)
#define AK_CNTL1_SWYEN		BIT(2)
#define AK_CNTL1_EN		(AK_CNTL1_SWXEN | AK_CNTL1_SWYEN)

#define AK_CNTL2_SDR_LOWPOWER	BIT(5)
#define AK_CNTL2_MODE_5HZ	0x02
#define AK_CNTL2_RUN		(AK_CNTL2_SDR_LOWPOWER | AK_CNTL2_MODE_5HZ)
#define AK_CNTL2_POWER_DOWN	0x00

#define AK_SRST_RESET		0x01

#define AK_X_BOP		5500
#define AK_X_BRP		4500
#define AK_Y_BOP		23000
#define AK_Y_BRP		22000
#define AK_Y_MIDDLE		22500	/* classification of the data itself */

#define AK_SETTLE_MS		250	/* one 5 Hz measurement plus margin */
#define AK_MAX_ROUNDS		5
#define AK_LOAD_UA		2000	/* 1.5 mA peak while measuring */

#ifndef SND_PROFILE_SILENT
#define SND_PROFILE_SILENT	0x00
#define SND_PROFILE_VIBRATE	0x01
#define SND_PROFILE_RING	0x02
#endif

static bool invert;
module_param(invert, bool, 0644);
MODULE_PARM_DESC(invert, "Swap top and bottom");

static const char * const ak_supply_names[] = { "vdd", "vio" };

struct ak_slider {
	struct i2c_client *client;
	struct input_dev *input;
	struct regulator_bulk_data supplies[ARRAY_SIZE(ak_supply_names)];
	struct delayed_work resume_work;
	struct mutex lock;
	int pol;	/* POL byte currently written, -1 = unknown */
	int last;	/* last reported profile, -1 = none */
};

static int ak_write16(struct ak_slider *ak, u8 reg, u16 hi, u16 lo)
{
	u8 buf[4] = { hi >> 8, hi & 0xff, lo >> 8, lo & 0xff };

	return i2c_smbus_write_i2c_block_data(ak->client, reg, 4, buf);
}

static int ak_write_cntl1(struct ak_slider *ak, u8 pol)
{
	u8 buf[2] = { pol, AK_CNTL1_EN };
	int ret;

	ret = i2c_smbus_write_i2c_block_data(ak->client, AK_REG_CNTL1, 2, buf);
	if (ret)
		return ret;

	/* writes to 0x20-0x25 stop measuring until CNTL2 is written again */
	return i2c_smbus_write_byte_data(ak->client, AK_REG_CNTL2, AK_CNTL2_RUN);
}

static int ak_configure(struct ak_slider *ak)
{
	int ret;

	ret = i2c_smbus_write_byte_data(ak->client, AK_REG_SRST, AK_SRST_RESET);
	if (ret)
		return ret;
	usleep_range(5000, 6000);

	ret = ak_write16(ak, AK_REG_THR_X, (u16)AK_X_BOP, (u16)AK_X_BRP);
	if (ret)
		return ret;
	ret = ak_write16(ak, AK_REG_THR_Y, (u16)AK_Y_BOP, (u16)AK_Y_BRP);
	if (ret)
		return ret;

	ak->pol = 0;
	return ak_write_cntl1(ak, 0);
}

static int ak_classify(int x, int y)
{
	if (y > AK_Y_MIDDLE)
		return SND_PROFILE_VIBRATE;
	if (x > 0)
		return invert ? SND_PROFILE_RING : SND_PROFILE_SILENT;
	return invert ? SND_PROFILE_SILENT : SND_PROFILE_RING;
}

/* read position, report it, and re-arm the polarity so OD-INT is released */
static void ak_update(struct ak_slider *ak)
{
	struct device *dev = &ak->client->dev;
	u8 buf[5];
	int round, ret, x, y, pos, pol;

	mutex_lock(&ak->lock);

	for (round = 0; round < AK_MAX_ROUNDS; round++) {
		ret = i2c_smbus_read_i2c_block_data(ak->client, AK_REG_ST_YX,
						    sizeof(buf), buf);
		if (ret != sizeof(buf)) {
			dev_warn_ratelimited(dev, "read failed: %d\n", ret);
			break;
		}

		y = (s16)((buf[1] << 8) | buf[2]);
		x = (s16)((buf[3] << 8) | buf[4]);
		pos = ak_classify(x, y);

		if (pos != ak->last) {
			ak->last = pos;
			dev_dbg(dev, "ST=%02x X=%d Y=%d -> profile %d\n",
				buf[0], x, y, pos);
			input_report_abs(ak->input, ABS_SND_PROFILE, pos);
			input_sync(ak->input);
		}

		/* POLX = bit 0, POLY = bit 1 of the CNTL1 high byte */
		pol = ((buf[0] & AK_ST_SWX) ? BIT(0) : 0) |
		      ((buf[0] & AK_ST_SWY) ? BIT(1) : 0);
		if (pol == ak->pol)
			break;	/* switch bits match POL: pin released */

		ret = ak_write_cntl1(ak, pol);
		if (ret) {
			dev_warn_ratelimited(dev, "re-arm failed: %d\n", ret);
			ak->pol = -1;
			break;
		}
		ak->pol = pol;
		msleep(AK_SETTLE_MS);
	}

	mutex_unlock(&ak->lock);
}

static irqreturn_t ak_irq(int irq, void *data)
{
	ak_update(data);
	return IRQ_HANDLED;
}

static void ak_resume_work(struct work_struct *work)
{
	struct ak_slider *ak = container_of(to_delayed_work(work),
					    struct ak_slider, resume_work);

	ak_update(ak);
}

static void ak_power_down(void *data)
{
	struct ak_slider *ak = data;

	i2c_smbus_write_byte_data(ak->client, AK_REG_CNTL2, AK_CNTL2_POWER_DOWN);
}

static void ak_disable_supplies(void *data)
{
	struct ak_slider *ak = data;

	regulator_bulk_disable(ARRAY_SIZE(ak->supplies), ak->supplies);
}

static int ak_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct input_dev *input;
	struct ak_slider *ak;
	u8 wia[2];
	int i, ret;

	if (client->irq <= 0)
		return dev_err_probe(dev, -EINVAL, "no interrupt in DT\n");

	ak = devm_kzalloc(dev, sizeof(*ak), GFP_KERNEL);
	if (!ak)
		return -ENOMEM;

	ak->client = client;
	ak->pol = -1;
	ak->last = -1;
	mutex_init(&ak->lock);
	i2c_set_clientdata(client, ak);

	for (i = 0; i < ARRAY_SIZE(ak->supplies); i++)
		ak->supplies[i].supply = ak_supply_names[i];
	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(ak->supplies), ak->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "failed to get supplies\n");

	/* lets rpmh drop the LDOs to low-power mode if the DT allows it */
	for (i = 0; i < ARRAY_SIZE(ak->supplies); i++)
		regulator_set_load(ak->supplies[i].consumer, AK_LOAD_UA);

	ret = regulator_bulk_enable(ARRAY_SIZE(ak->supplies), ak->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "failed to enable supplies\n");
	ret = devm_add_action_or_reset(dev, ak_disable_supplies, ak);
	if (ret)
		return ret;
	usleep_range(5000, 6000);

	ret = i2c_smbus_read_i2c_block_data(client, AK_REG_WIA, sizeof(wia), wia);
	if (ret != sizeof(wia))
		return dev_err_probe(dev, ret < 0 ? ret : -EIO, "chip does not answer\n");
	dev_info(dev, "id %02x%02x\n", wia[0], wia[1]);

	ret = ak_configure(ak);
	if (ret)
		return dev_err_probe(dev, ret, "failed to configure chip\n");
	ret = devm_add_action_or_reset(dev, ak_power_down, ak);
	if (ret)
		return ret;

	input = devm_input_allocate_device(dev);
	if (!input)
		return -ENOMEM;
	ak->input = input;
	input->name = "Alert slider";
	input->phys = "ak09973/input0";
	input->id.bustype = BUS_I2C;
	input_set_abs_params(input, ABS_SND_PROFILE, SND_PROFILE_SILENT,
			     SND_PROFILE_RING, 0, 0);
	ret = input_register_device(input);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register input\n");

	ret = devm_delayed_work_autocancel(dev, &ak->resume_work, ak_resume_work);
	if (ret)
		return ret;

	/* first measurement, then the initial state and polarity */
	msleep(AK_SETTLE_MS);
	ak_update(ak);

	ret = devm_request_threaded_irq(dev, client->irq, NULL, ak_irq,
					IRQF_ONESHOT, "alert-slider", ak);
	if (ret)
		return dev_err_probe(dev, ret, "failed to request irq\n");

	/* wake from suspend is off by default (lowest power); sysfs can enable it */
	device_init_wakeup(dev, device_property_read_bool(dev, "wakeup-source"));

	return 0;
}

static int ak_suspend(struct device *dev)
{
	struct ak_slider *ak = dev_get_drvdata(dev);

	cancel_delayed_work_sync(&ak->resume_work);

	if (device_may_wakeup(dev)) {
		if (enable_irq_wake(ak->client->irq))
			dev_warn(dev, "cannot enable irq wake\n");
		return 0;
	}

	disable_irq(ak->client->irq);
	if (i2c_smbus_write_byte_data(ak->client, AK_REG_CNTL2, AK_CNTL2_POWER_DOWN))
		dev_warn(dev, "power-down failed\n");

	return 0;	/* never block suspend */
}

static int ak_resume(struct device *dev)
{
	struct ak_slider *ak = dev_get_drvdata(dev);

	if (device_may_wakeup(dev)) {
		disable_irq_wake(ak->client->irq);
		return 0;
	}

	/* registers survive power-down; restart measuring */
	if (i2c_smbus_write_byte_data(ak->client, AK_REG_CNTL2, AK_CNTL2_RUN))
		dev_warn(dev, "restart failed\n");
	enable_irq(ak->client->irq);

	/* one read after the first measurement, in case the slider moved */
	queue_delayed_work(system_freezable_wq, &ak->resume_work,
			   msecs_to_jiffies(AK_SETTLE_MS));
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(ak_pm, ak_suspend, ak_resume);

static const struct of_device_id ak_of_match[] = {
	{ .compatible = "asahi-kasei,ak09973" },
	{ }
};
MODULE_DEVICE_TABLE(of, ak_of_match);

static const struct i2c_device_id ak_id[] = {
	{ "ak09973" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, ak_id);

static struct i2c_driver ak_driver = {
	.driver = {
		.name = "ak09973-slider",
		.of_match_table = ak_of_match,
		.pm = pm_sleep_ptr(&ak_pm),
	},
	.probe = ak_probe,
	.id_table = ak_id,
};
module_i2c_driver(ak_driver);

MODULE_DESCRIPTION("AKM AK09973 Hall sensor alert slider (interrupt driven)");
MODULE_LICENSE("GPL");
