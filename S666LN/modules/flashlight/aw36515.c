// SPDX-License-Identifier: GPL-2.0
/* itel RS4: AW36515 on the shared strobe_main I2C node. */
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/workqueue.h>
#include "flashlight-core.h"

#define AW_NAME "flashlights-aw36515"
#define AW_ENABLE 0x01
#define AW_FLASH 0x03
#define AW_TORCH 0x05
#define AW_TIMING 0x08
#define AW_ID 0x0c
#define AW_MAX_MS 100

/* RS4 5.10 channel tables, limited to the first flash step for bring-up. */
static const struct {
	int max_torch;
	int ma[8];
	u8 torch[7];
	u8 flash;
} aw_led[] = {
	{ 0, { 200, 600 }, { 0x65 }, 0x4c },
	{ 6, { 32, 97, 162, 227, 292, 357, 422, 487 },
	  { 0x0f, 0x30, 0x52, 0x73, 0x94, 0xb5, 0xd6 }, 0x3d },
};

static DEFINE_MUTEX(aw_lock);
static struct i2c_client *aw_client;
static int aw_level[2], aw_timeout[2], aw_users;
static int aw_active = -1;
static unsigned long aw_deadline;
static void aw_expire(struct work_struct *work);
static DECLARE_DELAYED_WORK(aw_work, aw_expire);

static int aw_write(u8 reg, u8 value)
{
	return i2c_smbus_write_byte_data(aw_client, reg, value);
}

static int aw_off(void)
{
	int ret = aw_write(AW_ENABLE, 0);

	if (!ret) {
		aw_active = -1;
		cancel_delayed_work(&aw_work);
	}
	return ret;
}

static void aw_expire(struct work_struct *work)
{
	mutex_lock(&aw_lock);
	if (aw_client && aw_active >= 0 && aw_deadline) {
		unsigned long now = jiffies;

		if (time_before(now, aw_deadline))
			mod_delayed_work(system_wq, &aw_work, aw_deadline - now);
		else if (aw_off())
			dev_err(&aw_client->dev, "failed to disable flash\n");
	}
	mutex_unlock(&aw_lock);
}

static int aw_on(int ch, int level, int timeout)
{
	bool flash = level > aw_led[ch].max_torch;
	int ret;

	if (!aw_users)
		return -EIO;
	if (aw_active >= 0 && aw_active != ch)
		return -EBUSY;
	ret = aw_off();
	if (ret)
		return ret;
	ret = aw_write((flash ? AW_FLASH : AW_TORCH) + ch,
		       flash ? aw_led[ch].flash : aw_led[ch].torch[level]);
	if (ret)
		return ret;
	ret = aw_write(AW_ENABLE, (flash ? 0x0c : 0x08) | BIT(ch));
	if (ret) {
		aw_off();
		return ret;
	}
	aw_active = ch;
	if (flash)
		timeout = min(timeout ?: AW_MAX_MS, AW_MAX_MS);
	aw_deadline = 0;
	if (timeout) {
		unsigned long delay = msecs_to_jiffies(timeout);

		aw_deadline = (jiffies + delay) ?: 1;
		mod_delayed_work(system_wq, &aw_work, delay);
	}
	return 0;
}

static int aw_driver(int set)
{
	int ret = 0;

	mutex_lock(&aw_lock);
	if (!aw_client) {
		ret = -ENODEV;
	} else if (set) {
		if (!aw_users) {
			ret = aw_off();
			if (!ret)
				ret = aw_write(AW_TIMING, 0x0f);
		}
		if (!ret)
			aw_users++;
	} else if (aw_users && !--aw_users) {
		ret = aw_off();
	}
	mutex_unlock(&aw_lock);
	return ret;
}

static int aw_ioctl(unsigned int cmd, unsigned long arg)
{
	struct flashlight_dev_arg *a = (void *)arg;
	int ch = a->channel, ret = 0, last;

	if (ch < 0 || ch >= ARRAY_SIZE(aw_led))
		return -EINVAL;
	last = aw_led[ch].max_torch + 1;
	mutex_lock(&aw_lock);
	if (!aw_client) {
		ret = -ENODEV;
		goto out;
	}
	switch (cmd) {
	case FLASH_IOC_SET_TIME_OUT_TIME_MS:
		aw_timeout[ch] = max(a->arg, 0);
		break;
	case FLASH_IOC_SET_DUTY:
		aw_level[ch] = clamp(a->arg, 0, last);
		break;
	case FLASH_DEV_IOC_SET_CURRENT:
		/* The core supplies mA here, not a duty index. Stay in torch mode. */
		if (a->arg <= 0) {
			aw_level[ch] = 0;
			ret = -ERANGE;
			break;
		}
		/* Some project presets are below the first available torch step. */
		while (last > 1 && aw_led[ch].ma[last - 1] > a->arg)
			last--;
		aw_level[ch] = last - 1;
		break;
	case FLASH_IOC_SET_ONOFF:
		if (a->arg == 1)
			ret = aw_on(ch, aw_level[ch], aw_timeout[ch]);
		else if (aw_active == ch)
			ret = aw_off();
		break;
	case FLASH_IOC_GET_DUTY_NUMBER:
		a->arg = last + 1;
		break;
	case FLASH_IOC_GET_MAX_TORCH_DUTY:
		a->arg = last - 1;
		break;
	case FLASH_IOC_GET_DUTY_CURRENT:
		a->arg = aw_led[ch].ma[clamp(a->arg, 0, last)];
		break;
	case FLASH_IOC_GET_HW_TIMEOUT:
		a->arg = AW_MAX_MS;
		break;
	case FLASH_IOC_IS_CHARGER_READY:
		a->arg = FLASHLIGHT_CHARGER_READY;
		break;
	case FLASH_IOC_SET_SCENARIO:
		break;
	default:
		ret = -ENOTTY;
	}
out:
	mutex_unlock(&aw_lock);
	return ret;
}

static int aw_open(void)
{
	return 0;
}

static ssize_t aw_strobe(struct flashlight_arg arg)
{
	int ret, ch = arg.channel;

	if (ch < 0 || ch >= ARRAY_SIZE(aw_led) || arg.dur <= 0 || arg.dur > AW_MAX_MS)
		return -EINVAL;
	ret = aw_driver(1);
	if (ret)
		return ret;
	mutex_lock(&aw_lock);
	ret = aw_client ? aw_on(ch, clamp(arg.level, 0, aw_led[ch].max_torch + 1),
			       arg.dur) : -ENODEV;
	if (!ret) {
		msleep(arg.dur);
		ret = aw_off();
	}
	mutex_unlock(&aw_lock);
	aw_driver(0);
	return ret;
}

static struct flashlight_operations aw_ops = {
	.flashlight_open = aw_open,
	.flashlight_release = aw_open,
	.flashlight_ioctl = aw_ioctl,
	.flashlight_strobe_store = aw_strobe,
	.flashlight_set_driver = aw_driver,
};

static int aw_probe(struct i2c_client *client)
{
	int id = i2c_smbus_read_byte_data(client, AW_ID);
	int ret;

	if (id < 0)
		return dev_err_probe(&client->dev, id, "cannot read flash ID\n");
	dev_info(&client->dev, "RS4 strobe ID 0x%02x\n", id);
	if (id != 0x02)
		return -ENODEV;
	mutex_lock(&aw_lock);
	if (aw_client) {
		mutex_unlock(&aw_lock);
		return -EBUSY;
	}
	aw_client = client;
	aw_users = 0;
	aw_level[0] = aw_level[1] = 0;
	aw_timeout[0] = aw_timeout[1] = AW_MAX_MS;
	ret = aw_off();
	if (ret)
		aw_client = NULL;
	mutex_unlock(&aw_lock);
	if (ret)
		return ret;
	ret = flashlight_dev_register(AW_NAME, &aw_ops);
	if (ret) {
		flashlight_dev_unregister(AW_NAME);
		mutex_lock(&aw_lock);
		aw_client = NULL;
		mutex_unlock(&aw_lock);
	}
	return ret;
}

static void aw_shutdown(struct i2c_client *client)
{
	mutex_lock(&aw_lock);
	if (aw_client == client) {
		aw_off();
		aw_client = NULL;
	}
	mutex_unlock(&aw_lock);
	cancel_delayed_work_sync(&aw_work);
}

static void aw_remove(struct i2c_client *client)
{
	flashlight_dev_unregister(AW_NAME);
	aw_shutdown(client);
}

static const struct of_device_id aw_match[] = {
	{ .compatible = "mediatek,strobe_main" },
	{}
};
MODULE_DEVICE_TABLE(of, aw_match);

static struct i2c_driver aw_i2c = {
	.driver = { .name = AW_NAME, .of_match_table = aw_match },
	.probe = aw_probe,
	.remove = aw_remove,
	.shutdown = aw_shutdown,
};
module_i2c_driver(aw_i2c);
MODULE_LICENSE("GPL");
