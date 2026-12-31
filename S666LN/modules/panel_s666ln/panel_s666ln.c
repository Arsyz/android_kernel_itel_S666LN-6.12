// SPDX-License-Identifier: GPL-2.0
/* itel RS4: DPT/CTC FT8057S and LCE/HKC TD4160, 720x1612 video mode.
 * Timings and sequences derived from the two RS4 ramdisk panel modules.
 */
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_graph.h>
#include <linux/property.h>
#include <drm/drm_connector.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_panel.h>
#include <drivers/gpu/drm/mediatek/mediatek_v2/mtk_panel_ext.h>

extern int tran_panel_i2c_write_bytes(unsigned char addr, unsigned char value);
extern int tran_call_tp_cmd_handle(int cmd, int *arg);

enum packet_type { DCS, GEN, DELAY };
#include "commands.h"

struct rs4_panel {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct gpio_desc *reset, *pos, *neg;
	bool ft, powered;
};

#define to_rs4(p) container_of(p, struct rs4_panel, panel)

#define MODE(clk, hs, he, ht, vs, ve, vt) { \
	.clock = clk, .hdisplay = 720, .hsync_start = hs, .hsync_end = he, \
	.htotal = ht, .vdisplay = 1612, .vsync_start = vs, .vsync_end = ve, \
	.vtotal = vt }

static const struct drm_display_mode ft_modes[] = {
	MODE(193483, 788, 792, 808, 3957, 3963, 3991),
	MODE(193435, 788, 792, 808, 2626, 2632, 2660),
	MODE(193726, 788, 792, 808, 1964, 1970, 1998),
};
static const struct drm_display_mode td_modes[] = {
	MODE(168099, 744, 748, 768, 3612, 3616, 3648),
	MODE(167823, 744, 748, 768, 2392, 2396, 2428),
	MODE(168468, 744, 748, 768, 1792, 1796, 1828),
};

static int rs4_modes(struct drm_panel *panel, struct drm_connector *conn)
{
	const struct drm_display_mode *modes = to_rs4(panel)->ft ? ft_modes : td_modes;
	struct drm_display_mode *mode;
	int i;

	for (i = 0; i < ARRAY_SIZE(ft_modes); i++) {
		mode = drm_mode_duplicate(conn->dev, &modes[i]);
		if (!mode)
			return -ENOMEM;
		mode->type = DRM_MODE_TYPE_DRIVER;
		if (!i)
			mode->type |= DRM_MODE_TYPE_PREFERRED;
		drm_mode_set_name(mode);
		drm_mode_probed_add(conn, mode);
	}
	conn->display_info.width_mm = 67;
	conn->display_info.height_mm = 152;
	return i;
}

static int rs4_send(struct rs4_panel *ctx, const u8 *seq, size_t size)
{
	while (size >= 2) {
		u8 type = *seq++, len = *seq++;
		ssize_t ret;

		size -= 2;
		if (type == DELAY) {
			usleep_range(len * 1000, len * 1000 + 500);
			continue;
		}
		if (!len || len > size || type > GEN)
			return -EINVAL;
		if (type == DCS)
			ret = mipi_dsi_dcs_write_buffer(ctx->dsi, seq, len);
		else
			ret = mipi_dsi_generic_write(ctx->dsi, seq, len);
		if (ret < 0)
			return ret;
		seq += len;
		size -= len;
	}
	return size ? -EINVAL : 0;
}

static void rs4_power_off(struct rs4_panel *ctx)
{
	if (!ctx->ft)
		gpiod_set_value_cansleep(ctx->reset, 0);
	usleep_range(5000, 5500);
	gpiod_set_value_cansleep(ctx->neg, 0);
	usleep_range(5000, 5500);
	gpiod_set_value_cansleep(ctx->pos, 0);
	ctx->powered = false;
}

static int rs4_prepare(struct drm_panel *panel)
{
	struct rs4_panel *ctx = to_rs4(panel);
	int ret;

	if (!ctx->powered) {
		if (ctx->ft) {
			gpiod_set_value_cansleep(ctx->reset, 0);
			usleep_range(5000, 5500);
		}
		gpiod_set_value_cansleep(ctx->pos, 1);
		usleep_range(5000, 5500);
		gpiod_set_value_cansleep(ctx->neg, 1);
		usleep_range(3000, 3500);
		ret = tran_panel_i2c_write_bytes(0, 0x14);
		if (ret != 2)
			goto fail;
		usleep_range(1000, 1500);
		ret = tran_panel_i2c_write_bytes(1, 0x14);
		if (ret != 2)
			goto fail;
		usleep_range(10000, 10500);
		ctx->powered = true;
	}
	gpiod_set_value_cansleep(ctx->reset, 1);
	usleep_range(5000, 5500);
	if (!ctx->ft)
		usleep_range(10000, 10500);
	gpiod_set_value_cansleep(ctx->reset, 0);
	if (ctx->ft)
		usleep_range(3000, 3500);
	else
		usleep_range(10000, 10500);
	gpiod_set_value_cansleep(ctx->reset, 1);
	if (ctx->ft) {
		usleep_range(12000, 12500);
		ret = rs4_send(ctx, ft8057s_on, sizeof(ft8057s_on));
	} else {
		usleep_range(15000, 15500);
		ret = rs4_send(ctx, td4160_on, sizeof(td4160_on));
	}
	if (!ret)
		return 0;
fail:
	rs4_power_off(ctx);
	return ret < 0 ? ret : -EIO;
}

static int rs4_unprepare(struct drm_panel *panel)
{
	struct rs4_panel *ctx = to_rs4(panel);
	int ret;

	if (ctx->ft)
		ret = rs4_send(ctx, ft8057s_off, sizeof(ft8057s_off));
	else
		ret = rs4_send(ctx, td4160_off, sizeof(td4160_off));
	if (ret)
		return ret;
	if (!tran_call_tp_cmd_handle(0x3eb, NULL))
		rs4_power_off(ctx);
	return 0;
}

static const struct drm_panel_funcs rs4_funcs = {
	.prepare = rs4_prepare,
	.unprepare = rs4_unprepare,
	.get_modes = rs4_modes,
};

/* FT8057S splits brightness 8+4; TD4160 uses the standard 4+8 layout. */
static int ft_backlight(void *dsi, dcs_write_gce cb, void *handle, unsigned int level)
{
	u8 cmd[] = { 0x51, level >> 4, level & 0xf };

	if (!cb)
		return -EINVAL;
	cb(dsi, handle, cmd, sizeof(cmd));
	return 0;
}

static int td_backlight(void *dsi, dcs_write_gce cb, void *handle, unsigned int level)
{
	u8 cmd[] = { 0x51, (level >> 8) & 0xf, level & 0xff };

	if (!cb)
		return -EINVAL;
	cb(dsi, handle, cmd, sizeof(cmd));
	return 0;
}

static int rs4_reset(struct drm_panel *panel, int on)
{
	gpiod_set_value_cansleep(to_rs4(panel)->reset, on);
	return 0;
}

/* All three modes share the same link parameters; only VFP changes. */
static int rs4_param_set(struct drm_panel *panel, struct drm_connector *conn,
			 unsigned int mode)
{
	return mode >= ARRAY_SIZE(ft_modes);
}

static struct mtk_panel_funcs ft_funcs = {
	.set_backlight_cmdq = ft_backlight,
	.reset = rs4_reset,
	.ext_param_set = rs4_param_set,
};
static struct mtk_panel_funcs td_funcs = {
	.set_backlight_cmdq = td_backlight,
	.reset = rs4_reset,
	.ext_param_set = rs4_param_set,
};

static int rs4_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct device_node *host, *ep, *remote;
	struct mtk_panel_params *params;
	struct rs4_panel *ctx;
	int ret;

	/* LK selects one of the two panel endpoints in the RS4 overlay. */
	host = of_get_parent(dev->of_node);
	if (!host)
		return -ENODEV;
	ep = of_graph_get_next_endpoint(host, NULL);
	of_node_put(host);
	if (!ep)
		return -ENODEV;
	remote = of_graph_get_remote_port_parent(ep);
	of_node_put(ep);
	if (remote != dev->of_node) {
		of_node_put(remote);
		return -ENODEV;
	}
	of_node_put(remote);

	ctx = devm_drm_panel_alloc(dev, struct rs4_panel, panel, &rs4_funcs,
				   DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);
	params = devm_kzalloc(dev, sizeof(*params), GFP_KERNEL);
	if (!ctx || !params)
		return -ENOMEM;
	ctx->dsi = dsi;
	ctx->ft = device_get_match_data(dev) == ft_modes;
	mipi_dsi_set_drvdata(dsi, ctx);
	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_VIDEO_BURST;

	ctx->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->reset))
		return PTR_ERR(ctx->reset);
	ctx->pos = devm_gpiod_get_index(dev, "bias", 0, GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->pos))
		return PTR_ERR(ctx->pos);
	ctx->neg = devm_gpiod_get_index(dev, "bias", 1, GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->neg))
		return PTR_ERR(ctx->neg);

	params->pll_clk = ctx->ft ? 655 : 563;
	params->data_rate = 2 * params->pll_clk;
	params->physical_width_um = 67930;
	params->physical_height_um = 152092;
	params->cust_esd_check = 1;
	params->esd_check_enable = 1;
	params->lcm_esd_check_table[0].cmd = 0x0a;
	params->lcm_esd_check_table[0].count = 1;
	params->lcm_esd_check_table[0].para_list[0] = 0x9c;

	/* Preserve the bootloader's live display until the first power cycle. */
	ctx->powered = true;
	ctx->panel.prepared = true;
	ctx->panel.enabled = true;
	drm_panel_add(&ctx->panel);
	ret = mipi_dsi_attach(dsi);
	if (ret)
		goto remove;
	ret = mtk_panel_ext_create(dev, params, ctx->ft ? &ft_funcs : &td_funcs,
				   &ctx->panel);
	if (!ret)
		return 0;
	mipi_dsi_detach(dsi);
remove:
	drm_panel_remove(&ctx->panel);
	return ret;
}

static void rs4_remove(struct mipi_dsi_device *dsi)
{
	struct rs4_panel *ctx = mipi_dsi_get_drvdata(dsi);
	struct mtk_panel_ctx *ext = find_panel_ctx(&ctx->panel);

	if (ext) {
		mtk_panel_detach(ext);
		mtk_panel_remove(ext);
	}
	mipi_dsi_detach(dsi);
	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id rs4_of_match[] = {
	{ .compatible = "ft8057s,hdp,dsi,vdo,dpt,ctc,120hz,s666ln", .data = ft_modes },
	{ .compatible = "td4160,hdp,dsi,vdo,lce,hkc,120hz,s666ln", .data = td_modes },
	{}
};
MODULE_DEVICE_TABLE(of, rs4_of_match);

static struct mipi_dsi_driver rs4_driver = {
	.probe = rs4_probe,
	.remove = rs4_remove,
	.driver = {
		.name = "panel-s666ln",
		.of_match_table = rs4_of_match,
	},
};
module_mipi_dsi_driver(rs4_driver);
MODULE_DESCRIPTION("itel RS4 FT8057S / TD4160 LCD");
MODULE_LICENSE("GPL");
