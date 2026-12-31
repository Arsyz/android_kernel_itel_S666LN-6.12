// SPDX-License-Identifier: GPL-2.0
/*
 * itel RS4 dual analog PA. Preset format and power sequencing adapted from
 * FourSemi v4.1.2.1 (Copyright (C) Fourier Semiconductor Inc. 2016-2020),
 * sound/soc/transsion/fs1599 in ramabondanp/alps-kernel_device_modules
 * 701c96fc85841ce37b66dade93104088e3b037e5.
 */
#include <linux/cleanup.h>
#include <linux/crc16.h>
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/gpio.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/of_gpio.h>
#include <linux/regmap.h>
#include <linux/unaligned.h>
#include <rs4_fs1599.h>

#define FSM_FW "fs1599.fsm"
#define FSM_ID 0x21
#define FSM_KEY 0x1f
#define FSM_PWR 0x10
#define FSM_SYS 0x11

struct fs1599 {
	struct regmap *map;
	struct device *dev;
	const struct firmware *fw;
	const u8 *common, *scenes;
	u16 supported;
	int reset;
	bool shared_dwl;
	bool camera_avdd;
	bool resume_after_dwl;
	bool running;
};

/* Serialize both I2C buses against mixer, DAPM and device removal. */
static DEFINE_MUTEX(fs_lock);
static struct fs1599 *amps[2];
static int dwl_gpio = -1;
static unsigned int scene;
static bool powered, stopped;

/* amps[0] shares its enable GPIO with the analog supply of the main camera. */
static DEFINE_MUTEX(avdd_lock);
static int avdd_gpio = -1;
static bool avdd_amp, avdd_camera;

static void fs_set_reset(struct fs1599 *amp, bool on)
{
	if (!amp->camera_avdd) {
		gpio_set_value_cansleep(amp->reset, on);
		return;
	}
	mutex_lock(&avdd_lock);
	avdd_amp = on;
	gpio_set_value_cansleep(amp->reset, on || avdd_camera);
	mutex_unlock(&avdd_lock);
}

/*
 * The camera calls this around its own pinctrl change. False means that the
 * speaker still needs the line, so the camera must not pull it low. The
 * speaker does that when it stops. Raise the GPIO here as well, because
 * pinctrl skips a state that it believes is already selected.
 */
bool rs4_fs1599_camera_avdd_begin(bool on)
{
	mutex_lock(&avdd_lock);
	avdd_camera = on;
	if (on && avdd_gpio >= 0)
		gpio_set_value_cansleep(avdd_gpio, 1);
	return on || !avdd_amp;
}
EXPORT_SYMBOL_GPL(rs4_fs1599_camera_avdd_begin);

void rs4_fs1599_camera_avdd_end(void)
{
	mutex_unlock(&avdd_lock);
}
EXPORT_SYMBOL_GPL(rs4_fs1599_camera_avdd_end);

/* Each device has a directory relative to its first index entry.
 * Table 2: count + {register, bitfield, value}; table 3 adds a scene mask.
 */
static int fs_parse(struct fs1599 *amp, const struct firmware *fw, u16 addr)
{
	const u8 *b = fw->data, *dev, *idx, *tbl, *row;
	size_t off, end, pos;
	unsigned int i, j, count, stride, type;
	u16 available = 0;

	if (fw->size < 36 || fw->size > U16_MAX ||
	    get_unaligned_le16(b + 22) != fw->size ||
	    get_unaligned_le16(b + 26) != 2 ||
	    crc16(0, b + 26, fw->size - 26) != get_unaligned_le16(b + 24))
		return -EINVAL;

	for (i = 0; i < 2; i++) {
		off = get_unaligned_le16(b + 28 + i * 4);
		end = i ? fw->size : get_unaligned_le16(b + 32);
		if (off < 36 || off + 52 > end || end > fw->size)
			return -EINVAL;
		dev = b + off;
		if (get_unaligned_le16(dev + 30) == addr)
			break;
	}
	if (i == 2 || !(dev[1] & 0x80) || dev[33] != FSM_ID ||
	    get_unaligned_le16(dev + 26) != 3)
		return -EINVAL;

	idx = dev + 40;
	amp->common = amp->scenes = NULL;
	for (i = 0; i < 3; i++) {
		type = get_unaligned_le16(idx + i * 4 + 2);
		if (type != 2 && type != 3)
			continue;
		pos = off + 40 + get_unaligned_le16(idx + i * 4);
		if (pos < off + 52 || pos + 2 > end)
			return -EINVAL;
		tbl = b + pos;
		stride = type == 2 ? 4 : 6;
		count = get_unaligned_le16(tbl);
		if (!count || count > (end - pos - 2) / stride)
			return -EINVAL;
		for (j = 0; j < count; j++) {
			row = tbl + 2 + j * stride;
			if (type == 3) {
				available |= get_unaligned_le16(row);
				row += 2;
			}
			if ((row[1] >> 4) + (row[1] & 15) > 15 ||
			    row[0] == FSM_SYS || row[0] == FSM_PWR)
				return -EINVAL;
		}
		if (type == 2)
			amp->common = tbl;
		else
			amp->scenes = tbl;
	}
	amp->supported = available & get_unaligned_le16(dev + 36);
	return amp->common && amp->scenes && (amp->supported & 1) ? 0 : -EINVAL;
}

static int fs_load(struct fs1599 *amp)
{
	const struct firmware *fw;
	int ret;

	if (amp->fw)
		return 0;
	ret = request_firmware(&fw, FSM_FW, amp->dev);
	if (ret)
		return ret;
	ret = fs_parse(amp, fw, to_i2c_client(amp->dev)->addr);
	if (ret) {
		release_firmware(fw);
		dev_err(amp->dev, "invalid FS1599 preset\n");
		return ret;
	}
	amp->fw = fw;
	return 0;
}

static int fs_apply(struct fs1599 *amp, const u8 *tbl, u16 select)
{
	unsigned int n = get_unaligned_le16(tbl), shift, width, value;
	const u8 *p = tbl + 2;
	int ret;

	for (; n; n--, p += 4) {
		if (select) {
			u16 mask = get_unaligned_le16(p);

			p += 2;
			if (!(mask & select))
				continue;
		}
		shift = p[1] & 15;
		width = (p[1] >> 4) + 1;
		value = get_unaligned_le16(p + 2);
		if (width == 16)
			ret = regmap_write(amp->map, p[0], value);
		else
			ret = regmap_update_bits(amp->map, p[0],
					(BIT(width) - 1) << shift, value << shift);
		if (ret)
			return ret;
	}
	return 0;
}

/*
 * The secondary PA enable doubles as NFC DWL_REQ on the RS4 overlay.
 * Hold the GPIO exclusively from identification through power down.
 */
static int fs_claim_reset(struct fs1599 *amp)
{
	int ret;

	if (!amp->shared_dwl)
		return 0;
	ret = gpio_request(amp->reset, dev_name(amp->dev));
	if (ret)
		return ret;
	ret = gpio_direction_output(amp->reset, 0);
	if (ret) {
		gpio_free(amp->reset);
		return ret;
	}
	usleep_range(2000, 2500);
	return 0;
}

static void fs_release_reset(struct fs1599 *amp)
{
	fs_set_reset(amp, false);
	if (amp->shared_dwl)
		gpio_free(amp->reset);
}

static void fs_off(struct fs1599 *amp)
{
	if (!amp->running)
		return;
	regmap_update_bits(amp->map, 0x3f, BIT(15), 0);
	msleep(8);
	regmap_write(amp->map, FSM_SYS, 0);
	regmap_write(amp->map, FSM_PWR, 1);
	fs_release_reset(amp);
	amp->running = false;
}

static int fs_identify(struct fs1599 *amp)
{
	unsigned int id, i;
	int ret;

	fs_set_reset(amp, true);
	for (i = 0; i < 3; i++) {
		msleep(5);
		ret = regmap_read(amp->map, 0x01, &id);
		if (!ret && (id & 0xff) == FSM_ID)
			return 0;
	}
	return ret ?: -ENODEV;
}

static int fs_start(struct fs1599 *amp)
{
	static const struct reg_sequence start[] = {
		{ FSM_KEY, 0xca91 }, { 0xc0, 0x0010 }, { FSM_PWR, 0 },
		{ FSM_SYS, 0x00c0 }, { FSM_KEY, 0 },
	};
	struct regmap *map = amp->map;
	unsigned int status, i;
	int ret;

	ret = fs_claim_reset(amp);
	if (ret)
		return ret;
	ret = fs_identify(amp);
	if (ret)
		goto reset;
	/* The software reset itself may NACK. Verify CHIPINI before tuning. */
	regmap_write(map, FSM_PWR, 2);
	msleep(15);
	ret = regmap_write(map, FSM_PWR, 1);
	if (!ret)
		ret = regmap_read(map, 0x0e, &status);
	if (!ret && status != 3 && status != 0x300)
		ret = -ETIMEDOUT;
	if (!ret)
		ret = regmap_write(map, FSM_KEY, 0x91);
	if (!ret)
		ret = fs_apply(amp, amp->common, 0);
	if (!ret)
		ret = fs_apply(amp, amp->scenes, BIT(scene));
	if (!ret)
		ret = regmap_write(map, FSM_KEY, 0);
	for (i = 0; !ret && i < ARRAY_SIZE(start); i++)
		ret = regmap_write(map, start[i].reg, start[i].def);
	if (!ret) {
		msleep(10);
		ret = regmap_write(map, FSM_KEY, 0xca91);
	}
	if (!ret)
		ret = regmap_write(map, 0xc0, 0);
	if (!ret)
		ret = regmap_write(map, FSM_KEY, 0);
	if (!ret) {
		amp->running = true;
		return 0;
	}
reset:
	fs_release_reset(amp);
	dev_err(amp->dev, "speaker scene %u failed: %d\n", scene, ret);
	return ret;
}

/* Called under fs_lock. DAPM or the mixer may have changed during reset. */
static void fs_resume_secondary(void)
{
	struct fs1599 *amp = amps[1];
	int ret;

	if (!amp || !amp->resume_after_dwl)
		return;
	amp->resume_after_dwl = false;
	if (!powered || stopped || !(amp->supported & BIT(scene)))
		return;
	ret = fs_start(amp);
	if (ret)
		dev_err(amp->dev, "cannot restore speaker after NFC reset: %d\n", ret);
}

/*
 * PN553 takes p61_state_mutex before fs_lock. Never hold fs_lock across
 * NFC ioctls. The GPIO request excludes other owners while VEN changes.
 */
int rs4_fs1599_dwl_get(int gpio)
{
	struct fs1599 *amp;
	int ret;

	mutex_lock(&fs_lock);
	amp = amps[1];
	if (dwl_gpio >= 0 || (amp && (!amp->shared_dwl || amp->reset != gpio))) {
		ret = -EBUSY;
		goto out;
	}
	if (amp && amp->running) {
		amp->resume_after_dwl = true;
		fs_off(amp);
	}
	ret = gpio_request(gpio, "nfc_firm_gpio");
	if (ret)
		goto restore;
	ret = gpio_direction_output(gpio, 0);
	if (ret) {
		gpio_free(gpio);
		goto restore;
	}
	dwl_gpio = gpio;
	goto out;
restore:
	fs_resume_secondary();
out:
	mutex_unlock(&fs_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(rs4_fs1599_dwl_get);

void rs4_fs1599_dwl_put(int gpio)
{
	mutex_lock(&fs_lock);
	if (gpio >= 0 && dwl_gpio == gpio) {
		gpio_set_value_cansleep(gpio, 0);
		gpio_free(gpio);
		dwl_gpio = -1;
		fs_resume_secondary();
	}
	mutex_unlock(&fs_lock);
}
EXPORT_SYMBOL_GPL(rs4_fs1599_dwl_put);

static int fs_sync(void)
{
	int i, ret = 0;
	bool active = false;

	if (amps[1])
		amps[1]->resume_after_dwl = false;
	for (i = 0; i < ARRAY_SIZE(amps); i++)
		if (amps[i])
			fs_off(amps[i]);
	if (!powered || stopped)
		return 0;
	for (i = 0; i < ARRAY_SIZE(amps); i++) {
		struct fs1599 *amp = amps[i];

		if (!amp)
			continue;
		ret = fs_load(amp);
		if (ret)
			break;
		if (!(amp->supported & BIT(scene)))
			continue;
		if (amp->shared_dwl && dwl_gpio == amp->reset) {
			amp->resume_after_dwl = true;
			active = true;
			continue;
		}
		ret = fs_start(amp);
		if (ret)
			break;
		active = true;
	}
	if (ret) {
		for (i = 0; i < ARRAY_SIZE(amps); i++)
			if (amps[i])
				fs_off(amps[i]);
		return ret;
	}
	return active ? 0 : -ENODEV;
}

int rs4_fs1599_power(bool on)
{
	int ret;

	mutex_lock(&fs_lock);
	powered = on;
	ret = fs_sync();
	if (!on) {
		scene = 0;
		stopped = false;
	}
	mutex_unlock(&fs_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(rs4_fs1599_power);

int rs4_fs1599_get(struct snd_kcontrol *ctl, struct snd_ctl_elem_value *val)
{
	int i, ready = 0;

	mutex_lock(&fs_lock);
	for (i = 0; i < ARRAY_SIZE(amps); i++) {
		if (!amps[i])
			continue;
		ready = !!amps[i]->fw;
		if (!ready)
			break;
	}
	if (!strcmp(ctl->id.name, "FSM_Scene"))
		val->value.integer.value[0] = scene;
	else if (!strcmp(ctl->id.name, "FSM_Stop"))
		val->value.integer.value[0] = stopped;
	else
		val->value.integer.value[0] = ready;
	mutex_unlock(&fs_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(rs4_fs1599_get);

int rs4_fs1599_put(struct snd_kcontrol *ctl, struct snd_ctl_elem_value *val)
{
	long v = val->value.integer.value[0];
	int i, ret = 0;

	mutex_lock(&fs_lock);
	if (!strcmp(ctl->id.name, "FSM_Init")) {
		for (i = 0; i < ARRAY_SIZE(amps) && !ret; i++)
			if (amps[i])
				ret = fs_load(amps[i]);
		goto out;
	}
	if (!strcmp(ctl->id.name, "FSM_Scene")) {
		if (v < 0 || v > 15) {
			ret = -EINVAL;
			goto out;
		}
		if (scene == v)
			goto out;
		scene = v;
	} else {
		if (stopped == !!v)
			goto out;
		stopped = !!v;
	}
	ret = fs_sync();
	if (!ret)
		ret = 1;
out:
	mutex_unlock(&fs_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(rs4_fs1599_put);

static int fs_probe(struct i2c_client *client)
{
	static const struct regmap_config config = {
		.reg_bits = 8, .val_bits = 16, .val_format_endian = REGMAP_ENDIAN_BIG,
		.cache_type = REGCACHE_NONE,
	};
	struct device *dev = &client->dev;
	struct device_node *np;
	struct fs1599 *amp;
	int index = client->addr - 0x34;
	int ret;

	if (index < 0 || index >= ARRAY_SIZE(amps))
		return -ENODEV;
	amp = devm_kzalloc(dev, sizeof(*amp), GFP_KERNEL);
	if (!amp)
		return -ENOMEM;
	amp->dev = dev;
	amp->map = devm_regmap_init_i2c(client, &config);
	if (IS_ERR(amp->map))
		return PTR_ERR(amp->map);
	/* RS4's bootloader overlay keeps both enable pins on tran_audio. */
	np = of_find_compatible_node(NULL, NULL, "tran_audio,audio");
	if (!np)
		return -ENODEV;
	amp->reset = of_get_named_gpio(np, index ? "dual_speaker_gpio" : "extamp_gpio", 0);
	of_node_put(np);
	if (amp->reset < 0)
		return amp->reset;
	if (index) {
		np = of_find_compatible_node(NULL, NULL, "nxp,pn544");
		if (np) {
			ret = of_get_named_gpio(np, "nxp,pn544-fw-dwnld", 0);
			of_node_put(np);
			if (ret == -EPROBE_DEFER)
				return ret;
			amp->shared_dwl = ret == amp->reset;
		}
	}
	guard(mutex)(&fs_lock);
	if (amps[index])
		return -EBUSY;
	if (amp->shared_dwl) {
		if (dwl_gpio == amp->reset)
			return -EPROBE_DEFER;
		ret = fs_claim_reset(amp);
		if (ret)
			return dev_err_probe(dev, ret, "shared PA enable GPIO\n");
	} else {
		amp->camera_avdd = !index;
		mutex_lock(&avdd_lock);
		ret = devm_gpio_request_one(dev, amp->reset,
					    amp->camera_avdd && avdd_camera ?
					    GPIOF_OUT_INIT_HIGH : GPIOF_OUT_INIT_LOW,
					    dev_name(dev));
		if (!ret && amp->camera_avdd)
			avdd_gpio = amp->reset;
		mutex_unlock(&avdd_lock);
		if (ret)
			return dev_err_probe(dev, ret, "PA enable GPIO\n");
		usleep_range(2000, 2500);
	}
	ret = fs_identify(amp);
	fs_release_reset(amp);
	if (ret)
		return dev_err_probe(dev, ret, "FS1599 identification failed\n");
	i2c_set_clientdata(client, amp);
	amps[index] = amp;
	if (powered && !stopped)
		fs_sync();
	dev_info(dev, "RS4 FS1599 ready\n");
	return 0;
}

static void fs_remove(struct i2c_client *client)
{
	struct fs1599 *amp = i2c_get_clientdata(client);

	mutex_lock(&fs_lock);
	fs_off(amp);
	amps[client->addr - 0x34] = NULL;
	release_firmware(amp->fw);
	amp->fw = NULL;
	mutex_unlock(&fs_lock);
}

static const struct of_device_id fs_match[] = {
	{ .compatible = "foursemi,fs15xx" },
	{}
};
MODULE_DEVICE_TABLE(of, fs_match);

static struct i2c_driver fs_driver = {
	.driver = { .name = "rs4-fs1599", .of_match_table = fs_match },
	.probe = fs_probe,
	.remove = fs_remove,
	.shutdown = fs_remove,
};
module_i2c_driver(fs_driver);
MODULE_FIRMWARE(FSM_FW);
MODULE_DESCRIPTION("itel RS4 FourSemi FS1599 speaker amplifiers");
MODULE_LICENSE("GPL");
