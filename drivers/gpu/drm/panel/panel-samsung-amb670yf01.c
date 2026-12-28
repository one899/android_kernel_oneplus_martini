// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung AMB670YF01 6.70" 1440x3216 10-bit LTPO AMOLED DSI command-mode panel
 * with DSC 1.1.
 *
 * Found on the OPPO Find X3 Pro (oppo,peem00 / project 20031, SM8350).
 * Command sequence and timings transcribed from dtbo[04] (dtsi 0x4e3f / 20031),
 * node qcom,mdss_dsi_samsung_amb670yf01_dsc_cmd (timing@wqhd_sdc_120).
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>

#include <drm/display/drm_dsc.h>
#include <drm/display/drm_dsc_helper.h>
#include <drm/display/martini_dsi.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>

#include <video/mipi_display.h>
#include "martini-ssc-lcd.h"

#define AMB670YF01_DCS_WRITE_PPS		0x9e
#define AMB670YF01_DCS_COMPRESSION_MODE		0x9d
#define AMB670YF01_DCS_ACCESS_KEY		0xf0
#define AMB670YF01_DCS_FREQ_SELECT		0x60
#define AMB670YF01_DCS_GAMMA_UPDATE		0xf7

struct amb670yf01 {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct drm_dsc_config dsc;
	struct gpio_desc *reset_gpio;
	struct gpio_desc *vout_gpio;
	struct regulator_bulk_data *supplies;
	struct mutex bl_lock;
	bool bl_ready;
	bool need_display_on;
};

static const struct regulator_bulk_data amb670yf01_supplies[] = {
	{ .supply = "vddio" },
	{ .supply = "vdd" },
};

static inline struct amb670yf01 *to_amb670yf01(struct drm_panel *panel)
{
	return container_of(panel, struct amb670yf01, panel);
}

/* qcom,mdss-dsi-reset-sequence = <1 10>, <0 1>, <1 10> (active-low GPIO) */
static void amb670yf01_reset(struct amb670yf01 *ctx)
{
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(10000, 11000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(1000, 2000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(10000, 11000);
}

static void amb670yf01_send_pps(struct mipi_dsi_multi_context *dsi_ctx,
				const struct drm_dsc_config *dsc)
{
	struct drm_dsc_picture_parameter_set pps;
	u8 buf[1 + sizeof(pps)];

	drm_dsc_pps_payload_pack(&pps, dsc);
	buf[0] = AMB670YF01_DCS_WRITE_PPS;
	memcpy(&buf[1], &pps, sizeof(pps));

	mipi_dsi_dcs_write_buffer_multi(dsi_ctx, buf, sizeof(buf));
}

static int amb670yf01_on(struct amb670yf01 *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	amb670yf01_send_pps(&dsi_ctx, &ctx->dsc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, AMB670YF01_DCS_COMPRESSION_MODE, 0x01);
	mipi_dsi_dcs_exit_sleep_mode_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 6);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x00, 0x22, 0xb9);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb9, 0xa1, 0xb1);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x00, 0x3a, 0xb9);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb9, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x00, 0x26, 0xb9);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb9, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf7, 0x0f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x00, 0x24, 0xb9);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb9, 0x21);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x00, 0x38, 0xb9);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb9, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x00, 0x2a, 0xb9);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb9, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf7, 0x0f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);
	mipi_dsi_msleep(&dsi_ctx, 121);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x00, 0x16, 0xf2);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf2, 0x1b, 0x50);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbd, 0x21, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x60, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x00, 0x10, 0xbd);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xbd, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf7, 0x0f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf2, 0x00, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x35, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb9, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x2a, 0x00, 0x00, 0x05, 0x9f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x2b, 0x00, 0x00, 0x0c, 0x8f);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc3, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x00, 0x2b, 0xf6);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf6, 0x60, 0x63, 0x69);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf7, 0x0f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x00, 0x46, 0xf4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf4, 0x08);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x00, 0x18, 0xb1);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb1, 0x05);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x00, 0x0d, 0x63);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x63, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x00, 0x0c, 0x63);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x63, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x53, 0x28);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf7, 0x0f);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x55, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x00, 0x52, 0x1f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1f, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x00, 0x54, 0x1f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1f, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0xa5, 0xa5);

	return dsi_ctx.accum_err;
}

static int amb670yf01_prepare(struct drm_panel *panel)
{
	struct amb670yf01 *ctx = to_amb670yf01(panel);
	int ret;

	ret = regulator_bulk_enable(ARRAY_SIZE(amb670yf01_supplies), ctx->supplies);
	if (ret < 0)
		return ret;

	if (ctx->vout_gpio)
		gpiod_set_value_cansleep(ctx->vout_gpio, 1);

	amb670yf01_reset(ctx);

	ret = amb670yf01_on(ctx);
	if (ret < 0) {
		dev_err(&ctx->dsi->dev, "AMB670YF01 init failed: %d\n", ret);
		gpiod_set_value_cansleep(ctx->reset_gpio, 1);
		if (ctx->vout_gpio)
			gpiod_set_value_cansleep(ctx->vout_gpio, 0);
		regulator_bulk_disable(ARRAY_SIZE(amb670yf01_supplies), ctx->supplies);
		return ret;
	}

	return 0;
}

static int amb670yf01_enable(struct drm_panel *panel)
{
	struct amb670yf01 *ctx = to_amb670yf01(panel);
	struct drm_dsc_picture_parameter_set pps;
	struct mipi_dsi_device *dsi = ctx->dsi;
	const struct mipi_dsi_msg msg = {
		.channel = dsi->channel,
		.type = MIPI_DSI_PICTURE_PARAMETER_SET,
		.flags = MIPI_DSI_MSG_USE_LPM,
		.tx_buf = &pps,
		.tx_len = sizeof(pps),
	};
	ssize_t ret;

	drm_dsc_pps_payload_pack(&pps, dsi->dsc);
	ret = dsi->host->ops->transfer(dsi->host, &msg);
	if (ret < 0)
		return dev_err_probe(&dsi->dev, ret, "AMB670YF01 LP PPS failed\n");

	mutex_lock(&ctx->bl_lock);
	ctx->bl_ready = true;
	ctx->need_display_on = true;
	mutex_unlock(&ctx->bl_lock);

	return 0;
}

static int amb670yf01_disable(struct drm_panel *panel)
{
	struct amb670yf01 *ctx = to_amb670yf01(panel);
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	mutex_lock(&ctx->bl_lock);
	ctx->bl_ready = false;
	martini_lcd_power_status(0);
	mutex_unlock(&ctx->bl_lock);

	mipi_dsi_dcs_set_display_off_multi(&dsi_ctx);
	msleep(20);
	mipi_dsi_dcs_enter_sleep_mode_multi(&dsi_ctx);
	msleep(120);

	return 0;
}

static int amb670yf01_unprepare(struct drm_panel *panel)
{
	struct amb670yf01 *ctx = to_amb670yf01(panel);

	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	if (ctx->vout_gpio)
		gpiod_set_value_cansleep(ctx->vout_gpio, 0);
	regulator_bulk_disable(ARRAY_SIZE(amb670yf01_supplies), ctx->supplies);

	return 0;
}

/* timing@wqhd_sdc_120 from project 20031 dtbo[04]: 1440x3216 @ 120 Hz */
static const struct drm_display_mode amb670yf01_mode_120hz = {
	.clock = (1440 + 88 + 8 + 57) * (3216 + 8 + 8 + 8) * 120 / 1000,
	.hdisplay = 1440,
	.hsync_start = 1440 + 88,
	.hsync_end = 1440 + 88 + 8,
	.htotal = 1440 + 88 + 8 + 57,
	.vdisplay = 3216,
	.vsync_start = 3216 + 8,
	.vsync_end = 3216 + 8 + 8,
	.vtotal = 3216 + 8 + 8 + 8,
	.width_mm = 70,
	.height_mm = 156,
	.type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED,
};

/* timing@wqhd_sdc_60 from project 20031 dtbo[04]: 1440x3216 @ 60 Hz */
static const struct drm_display_mode amb670yf01_mode_60hz = {
	.clock = (1440 + 88 + 8 + 56) * (3216 + 8 + 8 + 8) * 60 / 1000,
	.hdisplay = 1440,
	.hsync_start = 1440 + 88,
	.hsync_end = 1440 + 88 + 8,
	.htotal = 1440 + 88 + 8 + 56,
	.vdisplay = 3216,
	.vsync_start = 3216 + 8,
	.vsync_end = 3216 + 8 + 8,
	.vtotal = 3216 + 8 + 8 + 8,
	.width_mm = 70,
	.height_mm = 156,
	.type = DRM_MODE_TYPE_DRIVER,
};

static int amb670yf01_get_modes(struct drm_panel *panel,
				struct drm_connector *connector)
{
	int count = 0;

	count += drm_connector_helper_get_modes_fixed(connector, &amb670yf01_mode_120hz);
	count += drm_connector_helper_get_modes_fixed(connector, &amb670yf01_mode_60hz);
	return count;
}

static const struct drm_panel_funcs amb670yf01_panel_funcs = {
	.prepare = amb670yf01_prepare,
	.enable = amb670yf01_enable,
	.disable = amb670yf01_disable,
	.unprepare = amb670yf01_unprepare,
	.get_modes = amb670yf01_get_modes,
};

static int amb670yf01_bl_update_status(struct backlight_device *bl)
{
	struct mipi_dsi_device *dsi = bl_get_data(bl);
	struct amb670yf01 *ctx = mipi_dsi_get_drvdata(dsi);
	u16 brightness = backlight_get_brightness(bl);
	int ret = 0;

	mutex_lock(&ctx->bl_lock);
	if (!ctx->bl_ready || (!brightness && ctx->need_display_on))
		goto out;

	if (ctx->need_display_on) {
		ret = mipi_dsi_dcs_set_display_on(dsi);
		if (ret) {
			dev_err(&dsi->dev, "AMB670YF01 display_on failed: %d\n", ret);
			goto out;
		}
		ctx->need_display_on = false;
		martini_lcd_power_status(2);
	}

	ret = mipi_dsi_dcs_set_display_brightness_large(dsi, brightness);
	if (!ret)
		martini_lcd_brightness_changed(brightness);
out:
	mutex_unlock(&ctx->bl_lock);
	return ret;
}

static const struct backlight_ops amb670yf01_bl_ops = {
	.update_status = amb670yf01_bl_update_status,
};

static int amb670yf01_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct amb670yf01 *ctx;
	const struct backlight_properties bl_props = {
		.type = BACKLIGHT_RAW,
		.brightness = 1600,
		.max_brightness = 4095,
	};
	int ret;

	ctx = devm_drm_panel_alloc(dev, struct amb670yf01, panel,
				   &amb670yf01_panel_funcs,
				   DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	ret = devm_regulator_bulk_get_const(dev, ARRAY_SIZE(amb670yf01_supplies),
					    amb670yf01_supplies, &ctx->supplies);
	if (ret < 0)
		return ret;

	ctx->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio),
				     "Failed to get reset-gpios\n");

	ctx->vout_gpio = devm_gpiod_get_optional(dev, "vout", GPIOD_OUT_LOW);
	if (IS_ERR(ctx->vout_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->vout_gpio),
				     "Failed to get vout-gpios\n");

	ctx->dsi = dsi;
	mutex_init(&ctx->bl_lock);
	mipi_dsi_set_drvdata(dsi, ctx);

	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_MODE_NO_EOT_PACKET |
			  MIPI_DSI_CLOCK_NON_CONTINUOUS |
			  MIPI_DSI_MODE_DSC_ALL_SLICES_IN_PKT;

	ctx->panel.prepare_prev_first = true;
	ctx->panel.backlight = devm_backlight_device_register(dev, "panel0-backlight",
							      dev, dsi,
							      &amb670yf01_bl_ops,
							      &bl_props);
	if (IS_ERR(ctx->panel.backlight))
		return dev_err_probe(dev, PTR_ERR(ctx->panel.backlight),
				     "Failed to create backlight\n");

	/* DSC 1.1, two 720x24 slices per line, 10 bpc, 8 bpp */
	dsi->dsc = &ctx->dsc;
	ctx->dsc.dsc_version_major = 1;
	ctx->dsc.dsc_version_minor = 1;
	ctx->dsc.slice_height = 24;
	ctx->dsc.slice_width = 720;
	ctx->dsc.slice_count = 1440 / ctx->dsc.slice_width;
	ctx->dsc.bits_per_component = 10;
	ctx->dsc.bits_per_pixel = 8 << 4;
	ctx->dsc.block_pred_enable = true;

	ret = msm_dsi_martini_register_panel(dsi->host, &ctx->panel, NULL);
	if (ret)
		dev_warn(dev, "martini_dsi panel register failed: %d\n", ret);

	drm_panel_add(&ctx->panel);

	ret = mipi_dsi_attach(dsi);
	if (ret < 0) {
		drm_panel_remove(&ctx->panel);
		return dev_err_probe(dev, ret, "Failed to attach to DSI host\n");
	}

	return 0;
}

static void amb670yf01_remove(struct mipi_dsi_device *dsi)
{
	struct amb670yf01 *ctx = mipi_dsi_get_drvdata(dsi);

	mipi_dsi_detach(dsi);
	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id amb670yf01_of_match[] = {
	{ .compatible = "samsung,amb670yf01" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, amb670yf01_of_match);

static struct mipi_dsi_driver amb670yf01_driver = {
	.probe = amb670yf01_probe,
	.remove = amb670yf01_remove,
	.driver = {
		.name = "panel-samsung-amb670yf01",
		.of_match_table = amb670yf01_of_match,
	},
};
module_mipi_dsi_driver(amb670yf01_driver);

MODULE_DESCRIPTION("Samsung AMB670YF01 1440x3216 10-bit DSC CMD panel driver (OPPO Find X3 Pro)");
MODULE_LICENSE("GPL");
