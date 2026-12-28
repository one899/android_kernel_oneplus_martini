// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung AMS643YE01 6.43" 1080x2400 AMOLED DSI command-mode panel with DSC.
 *
 * Found on the Realme GT 5G (realme,cupid20627 / RMX2202, SM8350).
 * Command sequence and timings transcribed from dtbo[02] (dtsi 0x5093 / 20627),
 * node qcom,mdss_dsi_cupid20627_samsung_1080_2400_dsc_cmd_120hz.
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

#define AMS643YE01_DCS_WRITE_PPS		0x9e
#define AMS643YE01_DCS_COMPRESSION_MODE		0x9d
#define AMS643YE01_DCS_ACCESS_KEY		0xf0
#define AMS643YE01_DCS_FREQ_SELECT		0x60
#define AMS643YE01_DCS_GAMMA_UPDATE		0xf7

#define AMS643YE01_FREQ_60HZ			0x00
#define AMS643YE01_FREQ_120HZ			0x08

struct ams643ye01 {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct drm_dsc_config dsc;
	struct gpio_desc *reset_gpio;
	struct gpio_desc *vout_gpio;
	struct regulator_bulk_data *supplies;
	struct mutex bl_lock;
	bool bl_ready;
	bool need_display_on;
	bool refresh_120hz;
};

static const struct regulator_bulk_data ams643ye01_supplies[] = {
	{ .supply = "vddio" },
	{ .supply = "vdd" },
};

static inline struct ams643ye01 *to_ams643ye01(struct drm_panel *panel)
{
	return container_of(panel, struct ams643ye01, panel);
}

static void ams643ye01_reset(struct ams643ye01 *ctx)
{
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(1000, 2000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(10000, 11000);
}

static void ams643ye01_send_pps(struct mipi_dsi_multi_context *dsi_ctx,
				const struct drm_dsc_config *dsc)
{
	struct drm_dsc_picture_parameter_set pps;
	u8 buf[1 + sizeof(pps)];

	drm_dsc_pps_payload_pack(&pps, dsc);
	buf[0] = AMS643YE01_DCS_WRITE_PPS;
	memcpy(&buf[1], &pps, sizeof(pps));

	mipi_dsi_dcs_write_buffer_multi(dsi_ctx, buf, sizeof(buf));
}

static int ams643ye01_on(struct ams643ye01 *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };
	const u8 freq_cmd[] = {
		AMS643YE01_DCS_FREQ_SELECT,
		ctx->refresh_120hz ? AMS643YE01_FREQ_120HZ : AMS643YE01_FREQ_60HZ,
		0x00,
	};

	ams643ye01_send_pps(&dsi_ctx, &ctx->dsc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc2, 0x14);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, AMS643YE01_DCS_COMPRESSION_MODE, 0x01);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, AMS643YE01_DCS_ACCESS_KEY, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe5, 0x15);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xed, 0x44, 0x4c, 0x20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, AMS643YE01_DCS_ACCESS_KEY, 0xa5, 0xa5);

	mipi_dsi_dcs_exit_sleep_mode_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 120);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, AMS643YE01_DCS_ACCESS_KEY, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x2e, 0xf2);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf2, 0x55);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, AMS643YE01_DCS_ACCESS_KEY, 0xa5, 0xa5);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x2a, 0x00, 0x00, 0x04, 0x37);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x2b, 0x00, 0x00, 0x09, 0x5f);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, AMS643YE01_DCS_ACCESS_KEY, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x27, 0xf2);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf2, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, AMS643YE01_DCS_ACCESS_KEY, 0xa5, 0xa5);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, AMS643YE01_DCS_ACCESS_KEY, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x5d, 0x86);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x62, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x2b, 0x62);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x62,
				     0xe0, 0x00, 0x06, 0x13, 0xd3, 0x03, 0x07,
				     0x0b, 0xee, 0x16, 0xfa, 0xe2, 0xf7, 0x00,
				     0xe4, 0xe9, 0xe6, 0x03, 0xff, 0xff, 0xff);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, AMS643YE01_DCS_ACCESS_KEY, 0xa5, 0xa5);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, AMS643YE01_DCS_ACCESS_KEY, 0x5a, 0x5a);
	mipi_dsi_dcs_write_buffer_multi(&dsi_ctx, freq_cmd, sizeof(freq_cmd));
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, AMS643YE01_DCS_GAMMA_UPDATE, 0x0f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, AMS643YE01_DCS_ACCESS_KEY, 0xa5, 0xa5);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_SET_TEAR_ON, 0x00);

	return dsi_ctx.accum_err;
}

static int ams643ye01_prepare(struct drm_panel *panel)
{
	struct ams643ye01 *ctx = to_ams643ye01(panel);
	int ret;

	ret = regulator_bulk_enable(ARRAY_SIZE(ams643ye01_supplies), ctx->supplies);
	if (ret < 0)
		return ret;

	if (ctx->vout_gpio)
		gpiod_set_value_cansleep(ctx->vout_gpio, 1);

	ams643ye01_reset(ctx);

	ret = ams643ye01_on(ctx);
	if (ret < 0) {
		dev_err(&ctx->dsi->dev, "AMS643YE01 init failed: %d\n", ret);
		gpiod_set_value_cansleep(ctx->reset_gpio, 1);
		if (ctx->vout_gpio)
			gpiod_set_value_cansleep(ctx->vout_gpio, 0);
		regulator_bulk_disable(ARRAY_SIZE(ams643ye01_supplies), ctx->supplies);
		return ret;
	}

	return 0;
}

static int ams643ye01_enable(struct drm_panel *panel)
{
	struct ams643ye01 *ctx = to_ams643ye01(panel);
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
		return dev_err_probe(&dsi->dev, ret, "AMS643YE01 LP PPS failed\n");

	mutex_lock(&ctx->bl_lock);
	ctx->bl_ready = true;
	ctx->need_display_on = true;
	mutex_unlock(&ctx->bl_lock);

	return 0;
}

static int ams643ye01_disable(struct drm_panel *panel)
{
	struct ams643ye01 *ctx = to_ams643ye01(panel);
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

static int ams643ye01_unprepare(struct drm_panel *panel)
{
	struct ams643ye01 *ctx = to_ams643ye01(panel);

	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	if (ctx->vout_gpio)
		gpiod_set_value_cansleep(ctx->vout_gpio, 0);
	regulator_bulk_disable(ARRAY_SIZE(ams643ye01_supplies), ctx->supplies);

	return 0;
}

/* timing@0 from cupid20627 dtbo[02]: 1080x2400 @ 120 Hz */
static const struct drm_display_mode ams643ye01_mode_120hz = {
	.clock = (1080 + 50 + 10 + 40) * (2400 + 21 + 2 + 9) * 120 / 1000,
	.hdisplay = 1080,
	.hsync_start = 1080 + 50,
	.hsync_end = 1080 + 50 + 10,
	.htotal = 1080 + 50 + 10 + 40,
	.vdisplay = 2400,
	.vsync_start = 2400 + 21,
	.vsync_end = 2400 + 21 + 2,
	.vtotal = 2400 + 21 + 2 + 9,
	.width_mm = 67,
	.height_mm = 149,
	.type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED,
};

/* timing@1 from cupid20627 dtbo[02]: 1080x2400 @ 60 Hz */
static const struct drm_display_mode ams643ye01_mode_60hz = {
	.clock = (1080 + 6 + 2 + 6) * (2400 + 20 + 20 + 20) * 60 / 1000,
	.hdisplay = 1080,
	.hsync_start = 1080 + 6,
	.hsync_end = 1080 + 6 + 2,
	.htotal = 1080 + 6 + 2 + 6,
	.vdisplay = 2400,
	.vsync_start = 2400 + 20,
	.vsync_end = 2400 + 20 + 20,
	.vtotal = 2400 + 20 + 20 + 20,
	.width_mm = 67,
	.height_mm = 149,
	.type = DRM_MODE_TYPE_DRIVER,
};

static int ams643ye01_get_modes(struct drm_panel *panel,
				struct drm_connector *connector)
{
	int count = 0;

	count += drm_connector_helper_get_modes_fixed(connector, &ams643ye01_mode_120hz);
	count += drm_connector_helper_get_modes_fixed(connector, &ams643ye01_mode_60hz);
	return count;
}

static const struct drm_panel_funcs ams643ye01_panel_funcs = {
	.prepare = ams643ye01_prepare,
	.enable = ams643ye01_enable,
	.disable = ams643ye01_disable,
	.unprepare = ams643ye01_unprepare,
	.get_modes = ams643ye01_get_modes,
};

static int ams643ye01_bl_update_status(struct backlight_device *bl)
{
	struct mipi_dsi_device *dsi = bl_get_data(bl);
	struct ams643ye01 *ctx = mipi_dsi_get_drvdata(dsi);
	u16 brightness = backlight_get_brightness(bl);
	int ret = 0;

	mutex_lock(&ctx->bl_lock);
	if (!ctx->bl_ready || (!brightness && ctx->need_display_on))
		goto out;

	if (ctx->need_display_on) {
		ret = mipi_dsi_dcs_set_display_on(dsi);
		if (ret) {
			dev_err(&dsi->dev, "AMS643YE01 display_on failed: %d\n", ret);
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

static const struct backlight_ops ams643ye01_bl_ops = {
	.update_status = ams643ye01_bl_update_status,
};

static int ams643ye01_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct ams643ye01 *ctx;
	const struct backlight_properties bl_props = {
		.type = BACKLIGHT_RAW,
		.brightness = 1200,
		.max_brightness = 2784,
	};
	int ret;

	ctx = devm_drm_panel_alloc(dev, struct ams643ye01, panel,
				   &ams643ye01_panel_funcs,
				   DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	ret = devm_regulator_bulk_get_const(dev, ARRAY_SIZE(ams643ye01_supplies),
					    ams643ye01_supplies, &ctx->supplies);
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
	ctx->refresh_120hz = true;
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
							      &ams643ye01_bl_ops,
							      &bl_props);
	if (IS_ERR(ctx->panel.backlight))
		return dev_err_probe(dev, PTR_ERR(ctx->panel.backlight),
				     "Failed to create backlight\n");

	/* DSC 1.1, two 540x30 slices per line, 8 bpc, 8 bpp */
	dsi->dsc = &ctx->dsc;
	ctx->dsc.dsc_version_major = 1;
	ctx->dsc.dsc_version_minor = 1;
	ctx->dsc.slice_height = 30;
	ctx->dsc.slice_width = 540;
	ctx->dsc.slice_count = 1080 / ctx->dsc.slice_width;
	ctx->dsc.bits_per_component = 8;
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

static void ams643ye01_remove(struct mipi_dsi_device *dsi)
{
	struct ams643ye01 *ctx = mipi_dsi_get_drvdata(dsi);

	mipi_dsi_detach(dsi);
	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id ams643ye01_of_match[] = {
	{ .compatible = "samsung,ams643ye01" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, ams643ye01_of_match);

static struct mipi_dsi_driver ams643ye01_driver = {
	.probe = ams643ye01_probe,
	.remove = ams643ye01_remove,
	.driver = {
		.name = "panel-samsung-ams643ye01",
		.of_match_table = ams643ye01_of_match,
	},
};
module_mipi_dsi_driver(ams643ye01_driver);

MODULE_DESCRIPTION("Samsung AMS643YE01 1080x2400 DSC CMD panel driver (Realme GT)");
MODULE_LICENSE("GPL");
