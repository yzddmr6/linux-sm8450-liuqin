// SPDX-License-Identifier: GPL-2.0-only
/*
 * Parade PS5169 USB Type-C DP/USB3 redriver
 *
 * 寄存器映射、EQ 表与模式切换时序取自 vendor
 * drivers/usb/misc/ssusb-redriver-ps5169.c，
 * 事件机改为 mainline 的 typec_switch / typec_mux。
 */

#include <linux/delay.h>
#include <linux/gpio.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/pm.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/usb/typec_altmode.h>
#include <linux/usb/typec_dp.h>
#include <linux/usb/typec_mux.h>

/* DP EQ：0x52 bit6:4、0x5e bit2:0 */
#define PS5169_DP_EQ0_REG		0x52
#define PS5169_DP_EQ0_MASK		0x70
#define PS5169_DP_EQ1_REG		0x5e
#define PS5169_DP_EQ1_MASK		0x07
#define PS5169_DP_EQ_DEFAULT		0

static const struct ps5169_dp_eq {
	unsigned int eq0;
	unsigned int eq1;
} dp_eq[] = {
	{0x00, 0x04}, /* 2dB */
	{0x10, 0x05}, /* 5.5dB */
	{0x20, 0x06}, /* 6.5dB */
	{0x30, 0x06}, /* 7.5dB */
	{0x40, 0x06}, /* 8dB */
	{0x50, 0x07}, /* 8.5dB */
	{0x60, 0x07}, /* 9.5dB */
	{0x70, 0x07}, /* 10dB */
};

/* DP gain：0x5c bit4，1 表示 -0.9dB */
#define PS5169_DP_GAIN_REG		0x5c
#define PS5169_DP_GAIN_MASK		BIT(4)
#define PS5169_DP_GAIN_DEFAULT		0

/* USB TX EQ：0x50 bit6:4、0x5d bit6:4、0x54 bit7:4 */
#define PS5169_USB_TX_EQ0_REG		0x50
#define PS5169_USB_TX_EQ0_MASK		0x70
#define PS5169_USB_TX_EQ1_REG		0x5d
#define PS5169_USB_TX_EQ1_MASK		0x70
#define PS5169_USB_TX_EQ2_REG		0x54
#define PS5169_USB_TX_EQ2_MASK		0xf0
#define PS5169_USB_TX_EQ_DEFAULT	1

static const struct ps5169_usb_tx_eq {
	unsigned int eq0;
	unsigned int eq1;
	unsigned int eq2;
} usb_tx_eq[] = {
	{0x00, 0x40, 0x00}, /* 2dB */
	{0x10, 0x50, 0x10}, /* 5.5dB */
	{0x20, 0x60, 0x10}, /* 6.5dB */
	{0x30, 0x60, 0x50}, /* 7.5dB */
	{0x40, 0x60, 0xc0}, /* 8dB */
	{0x50, 0x70, 0x50}, /* 8.5dB */
	{0x60, 0x70, 0xf0}, /* 9.5dB */
	{0x70, 0x70, 0xf0}, /* 10dB */
};

/* USB TX gain：0x5c bit0 */
#define PS5169_USB_TX_GAIN_REG		0x5c
#define PS5169_USB_TX_GAIN_MASK		BIT(0)
#define PS5169_USB_TX_GAIN_DEFAULT	0

/* USB RX EQ：0x51 bit6:4、0x77 bit7:4、0x54 bit3:0、0x78 bit7:5/0 */
#define PS5169_USB_RX_EQ0_REG		0x51
#define PS5169_USB_RX_EQ0_MASK		0x70
#define PS5169_USB_RX_EQ1_REG		0x77
#define PS5169_USB_RX_EQ1_MASK		0xf0
#define PS5169_USB_RX_EQ2_REG		0x54
#define PS5169_USB_RX_EQ2_MASK		0x0f
#define PS5169_USB_RX_EQ3_REG		0x78
#define PS5169_USB_RX_EQ3_MASK		0xe1
#define PS5169_USB_RX_EQ_DEFAULT	0

static const struct ps5169_usb_rx_eq {
	unsigned int eq0;
	unsigned int eq1;
	unsigned int eq2;
	unsigned int eq3;
} usb_rx_eq[] = {
	{0x86, 0x00, 0x00, 0x20}, /* 5.2dB */
	{0x96, 0x00, 0x01, 0x20}, /* 6dB */
	{0xa6, 0x50, 0x01, 0x40}, /* 7dB */
	{0xb6, 0x50, 0x05, 0x40}, /* 8dB */
	{0xc6, 0xb0, 0x0c, 0x80}, /* 8.8dB */
	{0xd6, 0xf0, 0x05, 0x80}, /* 9.6dB */
	{0xe6, 0xf0, 0x0f, 0x80}, /* 10.4dB */
	{0xf6, 0x30, 0x0f, 0xa1}, /* 11.2dB */
};

/* USB RX gain：0x5c bit2 */
#define PS5169_USB_RX_GAIN_REG		0x5c
#define PS5169_USB_RX_GAIN_MASK		BIT(2)
#define PS5169_USB_RX_GAIN_DEFAULT	0

/* 模式配置寄存器 */
#define PS5169_CONFIG_REG		0x40
#define PS5169_PD_ACTIVE		BIT(7)
#define PS5169_USB3_EN			BIT(6)
#define PS5169_DP_EN			BIT(5)
#define PS5169_FLIPPED			BIT(4)
#define PS5169_EMODE			BIT(3)

/* 软复位 / 初始化 */
#define PS5169_RESET_REG		0x9d
#define PS5169_RESET_BIT		BIT(7)
#define PS5169_U1_RXDET_REG		0x04
#define PS5169_U1_RXDET_VAL		0x44

/* AUX / HPD */
#define PS5169_AUX_REG			0xa0
#define PS5169_AUX_DISABLE		BIT(1)
#define PS5169_HPD_REG			0xa1
#define PS5169_HPD_HIGH			BIT(2)

/* USB RX 50 欧端接（LFPS 微调） */
#define PS5169_USB_RX1_LFPS_REG	0x8d
#define PS5169_USB_RX2_LFPS_REG	0x90
#define PS5169_USB_RX_LFPS_50OHM	BIT(0)

/* 芯片 ID */
#define PS5169_CHIP_ID_REG		0xac
#define PS5169_CHIP_ID			0x6987

enum ps5169_opmode {
	PS5169_OP_SAFE,
	PS5169_OP_USB,
	PS5169_OP_DP,
	PS5169_OP_USB_DP,
};

struct ps5169 {
	struct device *dev;
	struct i2c_client *client;
	struct regmap *regmap;
	struct regulator *vdd;

	struct gpio_desc *enable_gpio[2];
	int enable_gpio_cnt;
	struct gpio_desc *orientation_gpio;

	struct typec_switch_dev *sw;
	struct typec_mux_dev *mux;

	struct mutex lock; /* 串行化 switch/mux 与 PM 访问 */

	unsigned long mode;
	enum typec_orientation orientation;
	enum ps5169_opmode opmode;
	bool powered;

	u32 dp_eq;
	u32 dp_gain;
	u32 usb_tx_eq;
	u32 usb_tx_gain;
	u32 usb_rx_eq;
	u32 usb_rx_gain;
};

static const struct regmap_config ps5169_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = 0xff,
};

static int ps5169_write_bits(struct ps5169 *priv, unsigned int reg,
			     unsigned int val, unsigned int mask)
{
	return regmap_update_bits(priv->regmap, reg, mask, val);
}

/* 使能引脚上电/掉电 */
static void ps5169_power_off(struct ps5169 *priv)
{
	int i;

	if (!priv->powered)
		return;

	for (i = priv->enable_gpio_cnt - 1; i >= 0; i--)
		gpiod_set_value_cansleep(priv->enable_gpio[i], 0);

	if (priv->vdd)
		regulator_disable(priv->vdd);

	priv->powered = false;
}

static int ps5169_power_on(struct ps5169 *priv)
{
	int i, ret;

	if (priv->powered)
		return 0;

	if (priv->vdd) {
		ret = regulator_enable(priv->vdd);
		if (ret)
			return ret;
	}

	for (i = 0; i < priv->enable_gpio_cnt; i++)
		gpiod_set_value_cansleep(priv->enable_gpio[i], 1);

	/* 使能后等待芯片内部上电 */
	msleep(10);
	priv->powered = true;

	return 0;
}

/* 读取 orientation GPIO：高电平表示 CC2（flipped） */
static enum typec_orientation ps5169_get_orientation(struct ps5169 *priv)
{
	int val;

	if (!priv->orientation_gpio)
		return priv->orientation;

	val = gpiod_get_value_cansleep(priv->orientation_gpio);
	if (val < 0)
		return priv->orientation;

	return val ? TYPEC_ORIENTATION_REVERSE : TYPEC_ORIENTATION_NORMAL;
}

static int ps5169_config_eq(struct ps5169 *priv)
{
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(dp_eq); i++) {
		if (i != priv->dp_eq)
			continue;
		ret = ps5169_write_bits(priv, PS5169_DP_EQ0_REG,
					dp_eq[i].eq0, PS5169_DP_EQ0_MASK);
		if (ret)
			return ret;
		ret = ps5169_write_bits(priv, PS5169_DP_EQ1_REG,
					dp_eq[i].eq1, PS5169_DP_EQ1_MASK);
		if (ret)
			return ret;
	}

	ret = ps5169_write_bits(priv, PS5169_DP_GAIN_REG,
				priv->dp_gain, PS5169_DP_GAIN_MASK);
	if (ret)
		return ret;

	for (i = 0; i < ARRAY_SIZE(usb_rx_eq); i++) {
		if (i != priv->usb_rx_eq)
			continue;
		ret = ps5169_write_bits(priv, PS5169_USB_RX_EQ0_REG,
					usb_rx_eq[i].eq0, PS5169_USB_RX_EQ0_MASK);
		if (ret)
			return ret;
		ret = ps5169_write_bits(priv, PS5169_USB_RX_EQ1_REG,
					usb_rx_eq[i].eq1, PS5169_USB_RX_EQ1_MASK);
		if (ret)
			return ret;
		ret = ps5169_write_bits(priv, PS5169_USB_RX_EQ2_REG,
					usb_rx_eq[i].eq2, PS5169_USB_RX_EQ2_MASK);
		if (ret)
			return ret;
		ret = ps5169_write_bits(priv, PS5169_USB_RX_EQ3_REG,
					usb_rx_eq[i].eq3, PS5169_USB_RX_EQ3_MASK);
		if (ret)
			return ret;
	}

	ret = ps5169_write_bits(priv, PS5169_USB_RX_GAIN_REG,
				priv->usb_rx_gain, PS5169_USB_RX_GAIN_MASK);
	if (ret)
		return ret;

	for (i = 0; i < ARRAY_SIZE(usb_tx_eq); i++) {
		if (i != priv->usb_tx_eq)
			continue;
		ret = ps5169_write_bits(priv, PS5169_USB_TX_EQ0_REG,
					usb_tx_eq[i].eq0, PS5169_USB_TX_EQ0_MASK);
		if (ret)
			return ret;
		ret = ps5169_write_bits(priv, PS5169_USB_TX_EQ1_REG,
					usb_tx_eq[i].eq1, PS5169_USB_TX_EQ1_MASK);
		if (ret)
			return ret;
		ret = ps5169_write_bits(priv, PS5169_USB_TX_EQ2_REG,
					usb_tx_eq[i].eq2, PS5169_USB_TX_EQ2_MASK);
		if (ret)
			return ret;
	}

	return ps5169_write_bits(priv, PS5169_USB_TX_GAIN_REG,
				 priv->usb_tx_gain, PS5169_USB_TX_GAIN_MASK);
}

/*
 * 芯片初始化：软复位 -> 自动省电 -> 关闭 U1 RX_Det -> 关闭 AUX -> EQ。
 * vendor 的 config-seq 来自 DT，这里内置同芯片系列的默认序列。
 */
static int ps5169_chip_init(struct ps5169 *priv)
{
	int ret;

	ret = regmap_write(priv->regmap, PS5169_RESET_REG, PS5169_RESET_BIT);
	if (ret)
		return ret;
	msleep(10);
	ret = regmap_write(priv->regmap, PS5169_RESET_REG, 0);
	if (ret)
		return ret;

	ret = regmap_write(priv->regmap, PS5169_CONFIG_REG, PS5169_PD_ACTIVE);
	if (ret)
		return ret;

	ret = regmap_write(priv->regmap, PS5169_U1_RXDET_REG,
			   PS5169_U1_RXDET_VAL);
	if (ret)
		return ret;

	ret = regmap_write(priv->regmap, PS5169_AUX_REG,
			   PS5169_AUX_DISABLE);
	if (ret)
		return ret;

	return ps5169_config_eq(priv);
}

/* 只写模式寄存器，不做复位（用于 orientation 变化） */
static int ps5169_write_mode(struct ps5169 *priv, enum ps5169_opmode opmode)
{
	unsigned int val = PS5169_PD_ACTIVE;
	unsigned int mask = PS5169_PD_ACTIVE | PS5169_USB3_EN |
			    PS5169_DP_EN | PS5169_FLIPPED;
	enum typec_orientation orientation;
	int ret;

	orientation = ps5169_get_orientation(priv);
	priv->orientation = orientation;

	switch (opmode) {
	case PS5169_OP_SAFE:
		break;
	case PS5169_OP_USB:
		val |= PS5169_USB3_EN;
		break;
	case PS5169_OP_DP:
		val |= PS5169_DP_EN;
		break;
	case PS5169_OP_USB_DP:
		val |= PS5169_USB3_EN | PS5169_DP_EN;
		break;
	}

	if (opmode != PS5169_OP_SAFE &&
	    orientation == TYPEC_ORIENTATION_REVERSE)
		val |= PS5169_FLIPPED;

	ret = ps5169_write_bits(priv, PS5169_CONFIG_REG, val, mask);
	if (ret)
		return ret;

	if (opmode == PS5169_OP_USB || opmode == PS5169_OP_USB_DP) {
		ret = ps5169_write_bits(priv, PS5169_USB_RX1_LFPS_REG,
					PS5169_USB_RX_LFPS_50OHM,
					PS5169_USB_RX_LFPS_50OHM);
		if (ret)
			return ret;
		ret = ps5169_write_bits(priv, PS5169_USB_RX2_LFPS_REG,
					PS5169_USB_RX_LFPS_50OHM,
					PS5169_USB_RX_LFPS_50OHM);
		if (ret)
			return ret;
	} else {
		ret = ps5169_write_bits(priv, PS5169_USB_RX1_LFPS_REG, 0,
					PS5169_USB_RX_LFPS_50OHM);
		if (ret)
			return ret;
		ret = ps5169_write_bits(priv, PS5169_USB_RX2_LFPS_REG, 0,
					PS5169_USB_RX_LFPS_50OHM);
		if (ret)
			return ret;
	}

	if (opmode == PS5169_OP_DP || opmode == PS5169_OP_USB_DP) {
		ret = regmap_write(priv->regmap, PS5169_AUX_REG, 0);
		if (ret)
			return ret;
		ret = regmap_write(priv->regmap, PS5169_HPD_REG,
				   PS5169_HPD_HIGH);
		if (ret)
			return ret;
	} else {
		ret = regmap_write(priv->regmap, PS5169_AUX_REG,
				   PS5169_AUX_DISABLE);
		if (ret)
			return ret;
		ret = regmap_write(priv->regmap, PS5169_HPD_REG, 0);
		if (ret)
			return ret;
	}

	priv->opmode = opmode;

	return 0;
}

static int ps5169_mux_set(struct typec_mux_dev *mux,
			  struct typec_mux_state *state)
{
	struct ps5169 *priv = typec_mux_get_drvdata(mux);
	enum ps5169_opmode opmode;
	bool reinit;
	int ret;

	if (state->mode >= TYPEC_STATE_MODAL &&
	    (!state->alt || state->alt->svid != USB_TYPEC_DP_SID))
		return -EINVAL;

	switch (state->mode) {
	case TYPEC_STATE_SAFE:
		opmode = PS5169_OP_SAFE;
		break;
	case TYPEC_STATE_USB:
		opmode = PS5169_OP_USB;
		break;
	case TYPEC_DP_STATE_C:
	case TYPEC_DP_STATE_E:
		opmode = PS5169_OP_DP;
		break;
	case TYPEC_DP_STATE_D:
		opmode = PS5169_OP_USB_DP;
		break;
	default:
		return -EOPNOTSUPP;
	}

	mutex_lock(&priv->lock);

	/* 与 vendor 一致：每次进入 USB/DP 模式都重新初始化芯片 */
	reinit = (opmode != PS5169_OP_SAFE) &&
		 (priv->mode != state->mode || priv->opmode != opmode);

	ret = ps5169_power_on(priv);
	if (!ret && reinit)
		ret = ps5169_chip_init(priv);
	if (!ret)
		ret = ps5169_write_mode(priv, opmode);
	if (!ret)
		priv->mode = state->mode;

	mutex_unlock(&priv->lock);

	return ret;
}

static int ps5169_switch_set(struct typec_switch_dev *sw,
			     enum typec_orientation orientation)
{
	struct ps5169 *priv = typec_switch_get_drvdata(sw);
	int ret = 0;

	mutex_lock(&priv->lock);

	if (priv->orientation != orientation) {
		priv->orientation = orientation;
		/* 已上电时立即按新极性重写配置，不复位芯片 */
		if (priv->powered)
			ret = ps5169_write_mode(priv, priv->opmode);
	}

	mutex_unlock(&priv->lock);

	return ret;
}

static int ps5169_get_enable_gpios(struct ps5169 *priv)
{
	struct device *dev = priv->dev;
	struct device_node *np = dev->of_node;
	struct gpio_descs *descs;
	int gpio, ret, i;

	descs = devm_gpiod_get_array_optional(dev, "enable", GPIOD_OUT_LOW);
	if (IS_ERR(descs))
		return dev_err_probe(dev, PTR_ERR(descs),
				     "failed to get enable-gpios\n");

	if (descs && descs->ndescs) {
		priv->enable_gpio_cnt = min_t(int, descs->ndescs, 2);
		for (i = 0; i < priv->enable_gpio_cnt; i++)
			priv->enable_gpio[i] = descs->desc[i];
		return 0;
	}

	/* 兼容 vendor 属性 mi,ps5169-enable = <&tlmm 58 0> */
	if (!np || !of_find_property(np, "mi,ps5169-enable", NULL))
		return 0;

	gpio = of_get_named_gpio(np, "mi,ps5169-enable", 0);
	if (gpio < 0) {
		dev_warn(dev, "invalid mi,ps5169-enable: %d\n", gpio);
		return 0;
	}

	ret = devm_gpio_request_one(dev, gpio, GPIOF_OUT_INIT_LOW,
				    "ps5169-enable");
	if (ret) {
		dev_warn(dev, "failed to request enable gpio: %d\n", ret);
		return 0;
	}

	priv->enable_gpio[0] = gpio_to_desc(gpio);
	if (!priv->enable_gpio[0])
		return -EINVAL;

	priv->enable_gpio_cnt = 1;

	return 0;
}

static void ps5169_get_orientation_gpio(struct ps5169 *priv)
{
	struct device *dev = priv->dev;
	struct device_node *np = dev->of_node;
	struct gpio_desc *desc;
	int gpio, ret;

	desc = devm_gpiod_get_optional(dev, "orientation", GPIOD_IN);
	if (IS_ERR(desc)) {
		dev_warn(dev, "failed to get orientation-gpios: %ld\n",
			 PTR_ERR(desc));
		desc = NULL;
	}

	if (!desc && np && of_find_property(np, "qcom,cc_orientatoin", NULL)) {
		gpio = of_get_named_gpio(np, "qcom,cc_orientatoin", 0);
		if (gpio < 0) {
			dev_warn(dev, "invalid qcom,cc_orientatoin\n");
			return;
		}
		ret = devm_gpio_request_one(dev, gpio, GPIOF_IN,
					    "ps5169-orientation");
		if (ret) {
			dev_warn(dev, "failed to request orientation gpio\n");
			return;
		}
		desc = gpio_to_desc(gpio);
	}

	priv->orientation_gpio = desc;
}

static int ps5169_read_chip_id(struct ps5169 *priv)
{
	u8 buf[2];
	int ret;

	ret = regmap_raw_read(priv->regmap, PS5169_CHIP_ID_REG, buf,
			      sizeof(buf));
	if (ret)
		return ret;

	return (buf[0] | (buf[1] << 8)) == PS5169_CHIP_ID ? 0 : -ENODEV;
}

static int ps5169_read_eq_property(struct ps5169 *priv, const char *name,
				   u32 *val, u32 max, u32 default_val)
{
	int ret;

	*val = default_val;
	if (!device_property_present(priv->dev, name))
		return 0;

	ret = device_property_read_u32(priv->dev, name, val);
	if (ret)
		return ret;

	if (*val > max) {
		dev_err(priv->dev, "%s=%u exceeds max %u\n", name, *val, max);
		return -EINVAL;
	}

	return 0;
}

static int ps5169_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct typec_switch_desc sw_desc = { };
	struct typec_mux_desc mux_desc = { };
	struct ps5169 *priv;
	int ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->dev = dev;
	priv->client = client;
	mutex_init(&priv->lock);
	priv->mode = TYPEC_STATE_SAFE;
	priv->orientation = TYPEC_ORIENTATION_NONE;
	priv->opmode = PS5169_OP_SAFE;

	i2c_set_clientdata(client, priv);

	priv->vdd = devm_regulator_get_optional(dev, "vdd");
	if (IS_ERR(priv->vdd)) {
		if (PTR_ERR(priv->vdd) != -ENODEV)
			return dev_err_probe(dev, PTR_ERR(priv->vdd),
					     "failed to get vdd supply\n");
		priv->vdd = NULL;
	}

	ret = ps5169_get_enable_gpios(priv);
	if (ret)
		return ret;

	ps5169_get_orientation_gpio(priv);

	priv->regmap = devm_regmap_init_i2c(client, &ps5169_regmap_config);
	if (IS_ERR(priv->regmap))
		return dev_err_probe(dev, PTR_ERR(priv->regmap),
				     "failed to init regmap\n");

	ret = ps5169_read_eq_property(priv, "parade,dp-eq-level", &priv->dp_eq,
				      ARRAY_SIZE(dp_eq) - 1,
				      PS5169_DP_EQ_DEFAULT);
	if (ret)
		return ret;

	ret = ps5169_read_eq_property(priv, "parade,usb-tx-eq-level",
				      &priv->usb_tx_eq,
				      ARRAY_SIZE(usb_tx_eq) - 1,
				      PS5169_USB_TX_EQ_DEFAULT);
	if (ret)
		return ret;

	ret = ps5169_read_eq_property(priv, "parade,usb-rx-eq-level",
				      &priv->usb_rx_eq,
				      ARRAY_SIZE(usb_rx_eq) - 1,
				      PS5169_USB_RX_EQ_DEFAULT);
	if (ret)
		return ret;

	priv->dp_gain = PS5169_DP_GAIN_DEFAULT;
	priv->usb_tx_gain = PS5169_USB_TX_GAIN_DEFAULT;
	priv->usb_rx_gain = PS5169_USB_RX_GAIN_DEFAULT;

	ret = ps5169_power_on(priv);
	if (ret)
		return dev_err_probe(dev, ret, "failed to power on\n");

	ret = ps5169_read_chip_id(priv);
	if (ret) {
		dev_err_probe(dev, ret, "chip ID mismatch (reg 0x%02x)\n",
			      PS5169_CHIP_ID_REG);
		goto err_power_off;
	}

	ret = ps5169_chip_init(priv);
	if (ret) {
		dev_err_probe(dev, ret, "chip init failed\n");
		goto err_power_off;
	}

	ret = ps5169_write_mode(priv, PS5169_OP_SAFE);
	if (ret) {
		dev_err_probe(dev, ret, "failed to set safe mode\n");
		goto err_power_off;
	}

	sw_desc.drvdata = priv;
	sw_desc.fwnode = dev_fwnode(dev);
	sw_desc.set = ps5169_switch_set;

	priv->sw = typec_switch_register(dev, &sw_desc);
	if (IS_ERR(priv->sw)) {
		ret = dev_err_probe(dev, PTR_ERR(priv->sw),
				    "failed to register typec switch\n");
		goto err_power_off;
	}

	mux_desc.drvdata = priv;
	mux_desc.fwnode = dev_fwnode(dev);
	mux_desc.set = ps5169_mux_set;

	priv->mux = typec_mux_register(dev, &mux_desc);
	if (IS_ERR(priv->mux)) {
		ret = dev_err_probe(dev, PTR_ERR(priv->mux),
				    "failed to register typec mux\n");
		goto err_unregister_switch;
	}

	dev_info(dev, "PS5169 redriver registered\n");

	return 0;

err_unregister_switch:
	typec_switch_unregister(priv->sw);
err_power_off:
	ps5169_power_off(priv);

	return ret;
}

static void ps5169_remove(struct i2c_client *client)
{
	struct ps5169 *priv = i2c_get_clientdata(client);

	typec_mux_unregister(priv->mux);
	typec_switch_unregister(priv->sw);

	mutex_lock(&priv->lock);
	ps5169_power_off(priv);
	mutex_unlock(&priv->lock);
}

static int ps5169_suspend(struct device *dev)
{
	struct ps5169 *priv = dev_get_drvdata(dev);

	mutex_lock(&priv->lock);
	ps5169_power_off(priv);
	mutex_unlock(&priv->lock);

	return 0;
}

static int ps5169_resume(struct device *dev)
{
	struct ps5169 *priv = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&priv->lock);

	ret = ps5169_power_on(priv);
	if (ret)
		goto out;

	ret = ps5169_chip_init(priv);
	if (ret)
		goto out;

	ret = ps5169_write_mode(priv, priv->opmode);

out:
	mutex_unlock(&priv->lock);

	return ret;
}

static const struct dev_pm_ops ps5169_pm_ops = {
	SET_SYSTEM_SLEEP_PM_OPS(ps5169_suspend, ps5169_resume)
};

static const struct of_device_id ps5169_of_match[] = {
	{ .compatible = "mi,ps5169" },
	{ .compatible = "parade,ps5169" },
	{ }
};
MODULE_DEVICE_TABLE(of, ps5169_of_match);

static const struct i2c_device_id ps5169_i2c_id[] = {
	{ "ps5169", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, ps5169_i2c_id);

static struct i2c_driver ps5169_driver = {
	.driver = {
		.name = "ps5169",
		.of_match_table = ps5169_of_match,
		.pm = &ps5169_pm_ops,
	},
	.probe = ps5169_probe,
	.remove = ps5169_remove,
	.id_table = ps5169_i2c_id,
};

module_i2c_driver(ps5169_driver);

MODULE_DESCRIPTION("Parade PS5169 Type-C DP/USB3 redriver driver");
MODULE_LICENSE("GPL");
