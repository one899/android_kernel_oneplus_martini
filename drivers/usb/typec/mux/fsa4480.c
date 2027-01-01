// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2021-2022 Linaro Ltd.
 * Copyright (C) 2018-2020 The Linux Foundation
 */

#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/input.h>
#include <linux/i2c.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/regmap.h>
#include <linux/usb/typec_dp.h>
#include <linux/usb/typec_mux.h>
#include <linux/regulator/consumer.h>

#define FSA4480_DEVICE_ID	0x00
 #define FSA4480_DEVICE_ID_VENDOR_ID	GENMASK(7, 6)
 #define FSA4480_DEVICE_ID_VERSION_ID	GENMASK(5, 3)
 #define FSA4480_DEVICE_ID_REV_ID	GENMASK(2, 0)
#define FSA4480_SWITCH_ENABLE	0x04
#define FSA4480_SWITCH_SELECT	0x05
#define FSA4480_SWITCH_STATUS0	0x06
#define FSA4480_SWITCH_STATUS1	0x07
#define FSA4480_JACK_STATUS	0x17
#define FSA4480_SLOW_L		0x08
#define FSA4480_SLOW_R		0x09
#define FSA4480_SLOW_MIC	0x0a
#define FSA4480_SLOW_SENSE	0x0b
#define FSA4480_SLOW_GND	0x0c
#define FSA4480_DELAY_L_R	0x0d
#define FSA4480_DELAY_L_MIC	0x0e
#define FSA4480_DELAY_L_SENSE	0x0f
#define FSA4480_DELAY_L_AGND	0x10
#define FSA4480_FUNCTION_ENABLE	0x12
#define FSA4480_RESET		0x1e
#define FSA4480_MAX_REGISTER	0x1f

#define FSA4480_ENABLE_DEVICE	BIT(7)
#define FSA4480_ENABLE_SBU	GENMASK(6, 5)
#define FSA4480_ENABLE_USB	GENMASK(4, 3)
#define FSA4480_ENABLE_SENSE	BIT(2)
#define FSA4480_ENABLE_MIC	BIT(1)
#define FSA4480_ENABLE_AGND	BIT(0)

#define FSA4480_SEL_SBU_REVERSE	GENMASK(6, 5)
#define FSA4480_SEL_USB		GENMASK(4, 3)
#define FSA4480_SEL_SENSE	BIT(2)
#define FSA4480_SEL_MIC		BIT(1)
#define FSA4480_SEL_AGND	BIT(0)

#define FSA4480_ENABLE_AUTO_JACK_DETECT	BIT(0)

struct fsa4480 {
	struct i2c_client *client;

	/* used to serialize concurrent change requests */
	struct mutex lock;

	struct typec_switch_dev *sw;
	struct typec_mux_dev *mux;

	struct regmap *regmap;

	enum typec_orientation orientation;
	unsigned long mode;
	unsigned int svid;

	u8 cur_enable;
	bool swap_sbu_lanes;
	struct input_dev *jack_input;
	bool jack_reported;
};

static struct fsa4480 *g_fsa4480;

static const struct regmap_config fsa4480_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = FSA4480_MAX_REGISTER,
	/* Accesses only done under fsa4480->lock */
	.disable_locking = true,
};

static void fsa4480_report_jack(struct fsa4480 *fsa, bool inserted, bool with_mic)
{
	if (!fsa->jack_input)
		return;
	if (fsa->jack_reported == inserted)
		return;
	input_report_switch(fsa->jack_input, SW_HEADPHONE_INSERT, inserted ? 1 : 0);
	input_report_switch(fsa->jack_input, SW_MICROPHONE_INSERT, (inserted && with_mic) ? 1 : 0);
	input_sync(fsa->jack_input);
	fsa->jack_reported = inserted;
	dev_info(&fsa->client->dev, "fsa4480_report_jack: inserted=%d mic=%d\n",
		 inserted, with_mic);
}

static int fsa4480_set(struct fsa4480 *fsa)
{
	bool reverse = (fsa->orientation == TYPEC_ORIENTATION_REVERSE);
	u8 enable = FSA4480_ENABLE_DEVICE;
	u8 sel = 0;

	if (fsa->swap_sbu_lanes)
		reverse = !reverse;

	/* USB Mode */
	if (fsa->mode < TYPEC_STATE_MODAL ||
	    (!fsa->svid && (fsa->mode == TYPEC_MODE_USB2 ||
			    fsa->mode == TYPEC_MODE_USB3))) {
		enable |= FSA4480_ENABLE_USB;
		sel = FSA4480_SEL_USB;
	} else if (fsa->svid) {
		switch (fsa->mode) {
		/* DP Only */
		case TYPEC_DP_STATE_C:
		case TYPEC_DP_STATE_E:
			enable |= FSA4480_ENABLE_SBU;
			if (reverse)
				sel = FSA4480_SEL_SBU_REVERSE;
			break;

		/* DP + USB */
		case TYPEC_DP_STATE_D:
		case TYPEC_DP_STATE_F:
			enable |= FSA4480_ENABLE_USB | FSA4480_ENABLE_SBU;
			sel = FSA4480_SEL_USB;
			if (reverse)
				sel |= FSA4480_SEL_SBU_REVERSE;
			break;

		default:
			return -EOPNOTSUPP;
		}
	} else if (fsa->mode == TYPEC_MODE_AUDIO) {
		/* Audio Accessory Mode, setup to auto Jack Detection */
		enable |= FSA4480_ENABLE_USB | FSA4480_ENABLE_AGND;
	} else
		return -EOPNOTSUPP;

	if (fsa->cur_enable & FSA4480_ENABLE_SBU) {
		/* Disable SBU output while re-configuring the switch */
		regmap_write(fsa->regmap, FSA4480_SWITCH_ENABLE,
			     fsa->cur_enable & ~FSA4480_ENABLE_SBU);

		/* 35us to allow the SBU switch to turn off */
		usleep_range(35, 1000);
	}

	regmap_write(fsa->regmap, FSA4480_SWITCH_SELECT, sel);
	regmap_write(fsa->regmap, FSA4480_SWITCH_ENABLE, enable);

	/* Start AUDIO JACK DETECTION to setup MIC, AGND & Sense muxes */
	if (enable & FSA4480_ENABLE_AGND) {
		unsigned int r04 = 0, r05 = 0, st0 = 0, st1 = 0, jst = 0;
		regmap_write(fsa->regmap, FSA4480_FUNCTION_ENABLE,
			     FSA4480_ENABLE_AUTO_JACK_DETECT);
		msleep(60);
		regmap_read(fsa->regmap, FSA4480_SWITCH_ENABLE, &r04);
		regmap_read(fsa->regmap, FSA4480_SWITCH_SELECT, &r05);
		regmap_read(fsa->regmap, FSA4480_SWITCH_STATUS0, &st0);
		regmap_read(fsa->regmap, FSA4480_SWITCH_STATUS1, &st1);
		regmap_read(fsa->regmap, FSA4480_JACK_STATUS, &jst);
		dev_info(&fsa->client->dev,
			 "fsa4480_set AUDIO(auto): orient=%d r04=0x%02x r05=0x%02x st0=0x%02x st1=0x%02x jack=0x%02x\n",
			 fsa->orientation, r04, r05, st0, st1, jst);
		/* Report 4-pole headset when 4-pole detected (jack=0x08/0x04) or default to headset */
		fsa4480_report_jack(fsa, true, (jst != 0x02));
	} else if (fsa->jack_reported) {
		fsa4480_report_jack(fsa, false, false);
	}

	if (enable & FSA4480_ENABLE_SBU) {
		/* 15us to allow the SBU switch to turn on again */
		usleep_range(15, 1000);
	}

	fsa->cur_enable = enable;

	return 0;
}

int fsa4480_swap_gnd_mic(void);
int fsa4480_swap_gnd_mic(void)
{
	struct fsa4480 *fsa = g_fsa4480;
	unsigned int cur_sel = 0, st0 = 0, st1 = 0;
	u8 new_sel;

	if (!fsa || !fsa->regmap)
		return -ENODEV;

	mutex_lock(&fsa->lock);
	if (fsa->mode != TYPEC_MODE_AUDIO) {
		mutex_unlock(&fsa->lock);
		return -EINVAL;
	}

	regmap_read(fsa->regmap, FSA4480_SWITCH_SELECT, &cur_sel);
	new_sel = (cur_sel & ~(FSA4480_SEL_USB | FSA4480_SEL_SBU_REVERSE)) ^
		  (FSA4480_SEL_SENSE | FSA4480_SEL_MIC | FSA4480_SEL_AGND);
	regmap_write(fsa->regmap, FSA4480_SWITCH_SELECT, new_sel);
	regmap_write(fsa->regmap, FSA4480_SWITCH_ENABLE,
		     FSA4480_ENABLE_DEVICE | FSA4480_ENABLE_USB |
		     FSA4480_ENABLE_SENSE | FSA4480_ENABLE_MIC |
		     FSA4480_ENABLE_AGND);
	usleep_range(5000, 5500);
	regmap_read(fsa->regmap, FSA4480_SWITCH_STATUS0, &st0);
	regmap_read(fsa->regmap, FSA4480_SWITCH_STATUS1, &st1);
	dev_info(&fsa->client->dev,
		 "fsa4480_swap_gnd_mic: sel 0x%02x->0x%02x st0=0x%02x st1=0x%02x\n",
		 cur_sel, new_sel, st0, st1);
	mutex_unlock(&fsa->lock);
	return 0;
}
EXPORT_SYMBOL_GPL(fsa4480_swap_gnd_mic);

static ssize_t fsa_ctrl_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct fsa4480 *fsa = dev_get_drvdata(dev);
	unsigned int r04 = 0, r05 = 0, st0 = 0, st1 = 0, r12 = 0, jst = 0;

	mutex_lock(&fsa->lock);
	regmap_read(fsa->regmap, FSA4480_SWITCH_ENABLE, &r04);
	regmap_read(fsa->regmap, FSA4480_SWITCH_SELECT, &r05);
	regmap_read(fsa->regmap, FSA4480_SWITCH_STATUS0, &st0);
	regmap_read(fsa->regmap, FSA4480_SWITCH_STATUS1, &st1);
	regmap_read(fsa->regmap, FSA4480_FUNCTION_ENABLE, &r12);
	regmap_read(fsa->regmap, FSA4480_JACK_STATUS, &jst);
	mutex_unlock(&fsa->lock);
	return sysfs_emit(buf, "mode=%lu orient=%d r04=0x%02x r05=0x%02x st0=0x%02x st1=0x%02x r12=0x%02x jack=0x%02x\n",
			  fsa->mode, fsa->orientation, r04, r05, st0, st1, r12, jst);
}

static ssize_t fsa_ctrl_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
	struct fsa4480 *fsa = dev_get_drvdata(dev);

	if (sysfs_streq(buf, "swap")) {
		fsa4480_swap_gnd_mic();
	} else if (sysfs_streq(buf, "auto")) {
		mutex_lock(&fsa->lock);
		regmap_write(fsa->regmap, FSA4480_SWITCH_SELECT, 0x00);
		regmap_write(fsa->regmap, FSA4480_SWITCH_ENABLE,
			     FSA4480_ENABLE_DEVICE | FSA4480_ENABLE_USB | FSA4480_ENABLE_AGND);
		regmap_write(fsa->regmap, FSA4480_FUNCTION_ENABLE, FSA4480_ENABLE_AUTO_JACK_DETECT);
		mutex_unlock(&fsa->lock);
	} else if (sysfs_streq(buf, "sel0") || sysfs_streq(buf, "sel7")) {
		u8 sel = sysfs_streq(buf, "sel7") ? 0x07 : 0x00;
		mutex_lock(&fsa->lock);
		regmap_write(fsa->regmap, FSA4480_SWITCH_SELECT, sel);
		regmap_write(fsa->regmap, FSA4480_SWITCH_ENABLE, 0x9f);
		mutex_unlock(&fsa->lock);
	}
	return count;
}
static DEVICE_ATTR_RW(fsa_ctrl);

static int fsa4480_switch_set(struct typec_switch_dev *sw,
			      enum typec_orientation orientation)
{
	struct fsa4480 *fsa = typec_switch_get_drvdata(sw);
	int ret = 0;

	mutex_lock(&fsa->lock);

	if (fsa->orientation != orientation) {
		fsa->orientation = orientation;

		ret = fsa4480_set(fsa);
	}

	mutex_unlock(&fsa->lock);

	return ret;
}

static int fsa4480_mux_set(struct typec_mux_dev *mux, struct typec_mux_state *state)
{
	struct fsa4480 *fsa = typec_mux_get_drvdata(mux);
	int ret = 0;

	mutex_lock(&fsa->lock);

	if (fsa->mode != state->mode) {
		fsa->mode = state->mode;

		if (state->alt)
			fsa->svid = state->alt->svid;
		else
			fsa->svid = 0; // No SVID

		ret = fsa4480_set(fsa);
	}

	mutex_unlock(&fsa->lock);

	return ret;
}

enum {
	NORMAL_LANE_MAPPING,
	INVERT_LANE_MAPPING,
};

#define DATA_LANES_COUNT	2

static const int supported_data_lane_mapping[][DATA_LANES_COUNT] = {
	[NORMAL_LANE_MAPPING] = { 0, 1 },
	[INVERT_LANE_MAPPING] = { 1, 0 },
};

static int fsa4480_parse_data_lanes_mapping(struct fsa4480 *fsa)
{
	struct fwnode_handle *ep;
	u32 data_lanes[DATA_LANES_COUNT];
	int ret, i, j;

	ep = fwnode_graph_get_next_endpoint(dev_fwnode(&fsa->client->dev), NULL);
	if (!ep)
		return 0;

	ret = fwnode_property_read_u32_array(ep, "data-lanes", data_lanes, DATA_LANES_COUNT);
	if (ret == -EINVAL)
		/* Property isn't here, consider default mapping */
		goto out_done;
	if (ret) {
		dev_err(&fsa->client->dev, "invalid data-lanes property: %d\n", ret);
		goto out_error;
	}

	for (i = 0; i < ARRAY_SIZE(supported_data_lane_mapping); i++) {
		for (j = 0; j < DATA_LANES_COUNT; j++) {
			if (data_lanes[j] != supported_data_lane_mapping[i][j])
				break;
		}

		if (j == DATA_LANES_COUNT)
			break;
	}

	switch (i) {
	case NORMAL_LANE_MAPPING:
		break;
	case INVERT_LANE_MAPPING:
		fsa->swap_sbu_lanes = true;
		break;
	default:
		dev_err(&fsa->client->dev, "invalid data-lanes mapping\n");
		ret = -EINVAL;
		goto out_error;
	}

out_done:
	ret = 0;

out_error:
	fwnode_handle_put(ep);

	return ret;
}

static int fsa4480_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct typec_switch_desc sw_desc = { };
	struct typec_mux_desc mux_desc = { };
	struct fsa4480 *fsa;
	int val = 0;
	int ret;

	fsa = devm_kzalloc(dev, sizeof(*fsa), GFP_KERNEL);
	if (!fsa)
		return -ENOMEM;

	fsa->client = client;
	mutex_init(&fsa->lock);

	ret = fsa4480_parse_data_lanes_mapping(fsa);
	if (ret)
		return ret;

	fsa->regmap = devm_regmap_init_i2c(client, &fsa4480_regmap_config);
	if (IS_ERR(fsa->regmap))
		return dev_err_probe(dev, PTR_ERR(fsa->regmap), "failed to initialize regmap\n");

	ret = devm_regulator_get_enable_optional(dev, "vcc");
	if (ret && ret != -ENODEV)
		return dev_err_probe(dev, ret, "Failed to get regulator\n");

	ret = regmap_read(fsa->regmap, FSA4480_DEVICE_ID, &val);
	if (ret)
		return dev_err_probe(dev, -ENODEV, "FSA4480 not found\n");

	dev_info(dev, "Found FSA4480 id=0x%02x v%lu.%lu (Vendor ID = %lu)\n", val,
		FIELD_GET(FSA4480_DEVICE_ID_VERSION_ID, val),
		FIELD_GET(FSA4480_DEVICE_ID_REV_ID, val),
		FIELD_GET(FSA4480_DEVICE_ID_VENDOR_ID, val));

	/* Safe mode */
	fsa->cur_enable = FSA4480_ENABLE_DEVICE | FSA4480_ENABLE_USB;
	fsa->mode = TYPEC_STATE_SAFE;
	fsa->orientation = TYPEC_ORIENTATION_NONE;

	/* set default settings */
	regmap_write(fsa->regmap, FSA4480_SLOW_L, 0x00);
	regmap_write(fsa->regmap, FSA4480_SLOW_R, 0x00);
	regmap_write(fsa->regmap, FSA4480_SLOW_MIC, 0x00);
	regmap_write(fsa->regmap, FSA4480_SLOW_SENSE, 0x00);
	regmap_write(fsa->regmap, FSA4480_SLOW_GND, 0x00);
	regmap_write(fsa->regmap, FSA4480_DELAY_L_R, 0x00);
	regmap_write(fsa->regmap, FSA4480_DELAY_L_MIC, 0x00);
	regmap_write(fsa->regmap, FSA4480_DELAY_L_SENSE, 0x00);
	regmap_write(fsa->regmap, FSA4480_DELAY_L_AGND, 0x09);
	regmap_write(fsa->regmap, FSA4480_SWITCH_SELECT, FSA4480_SEL_USB);
	regmap_write(fsa->regmap, FSA4480_SWITCH_ENABLE, fsa->cur_enable);

	sw_desc.drvdata = fsa;
	sw_desc.fwnode = dev_fwnode(dev);
	sw_desc.set = fsa4480_switch_set;

	fsa->sw = typec_switch_register(dev, &sw_desc);
	if (IS_ERR(fsa->sw))
		return dev_err_probe(dev, PTR_ERR(fsa->sw), "failed to register typec switch\n");

	mux_desc.drvdata = fsa;
	mux_desc.fwnode = dev_fwnode(dev);
	mux_desc.set = fsa4480_mux_set;

	fsa->mux = typec_mux_register(dev, &mux_desc);
	if (IS_ERR(fsa->mux)) {
		typec_switch_unregister(fsa->sw);
		return dev_err_probe(dev, PTR_ERR(fsa->mux), "failed to register typec mux\n");
	}

	i2c_set_clientdata(client, fsa);
	g_fsa4480 = fsa;
	device_create_file(dev, &dev_attr_fsa_ctrl);
	fsa->jack_input = devm_input_allocate_device(dev);
	if (fsa->jack_input) {
		fsa->jack_input->name = "martini-usbc-headset-jack";
		fsa->jack_input->phys = "fsa4480/input0";
		fsa->jack_input->id.bustype = BUS_I2C;
		input_set_capability(fsa->jack_input, EV_SW, SW_HEADPHONE_INSERT);
		input_set_capability(fsa->jack_input, EV_SW, SW_MICROPHONE_INSERT);
		if (input_register_device(fsa->jack_input)) {
			dev_warn(dev, "failed to register headset jack input device\n");
			fsa->jack_input = NULL;
		}
	}
	return 0;
}

static void fsa4480_remove(struct i2c_client *client)
{
	struct fsa4480 *fsa = i2c_get_clientdata(client);
	device_remove_file(&client->dev, &dev_attr_fsa_ctrl);
	if (g_fsa4480 == fsa)
		g_fsa4480 = NULL;

	typec_mux_unregister(fsa->mux);
	typec_switch_unregister(fsa->sw);
}

static const struct i2c_device_id fsa4480_table[] = {
	{ "fsa4480" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, fsa4480_table);

static const struct of_device_id fsa4480_of_table[] = {
	{ .compatible = "fcs,fsa4480" },
	{ }
};
MODULE_DEVICE_TABLE(of, fsa4480_of_table);

static struct i2c_driver fsa4480_driver = {
	.driver = {
		.name = "fsa4480",
		.of_match_table = fsa4480_of_table,
	},
	.probe		= fsa4480_probe,
	.remove		= fsa4480_remove,
	.id_table	= fsa4480_table,
};
module_i2c_driver(fsa4480_driver);

MODULE_DESCRIPTION("ON Semiconductor FSA4480 driver");
MODULE_LICENSE("GPL v2");
