// SPDX-License-Identifier: GPL-2.0-only
/*
 * NCP-HG100 audio board description without device tree (prototype only).
 *
 * The stock OpenWrt kernel has no device tree overlay support, so this module
 * registers the audio platform devices and the clock/reset links that a DTS
 * would normally describe. It is replaced by DTS nodes when the drivers are
 * moved into the kernel image.
 */

#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/clkdev.h>
#include <linux/dma-mapping.h>
#include <linux/gpio/machine.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/irq.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/pinctrl/machine.h>
#include <linux/platform_device.h>

/* include/dt-bindings/clock/qcom,gcc-ipq4019.h */
#define GCC_AUDIO_AHB_CLK	19

#define GCC_BASE		0x01800000
#define GCC_AUDIO_BCR		0x1b008

#define ADCC_BASE		0x07700038
#define ADCC_SIZE		0x1dc

/* qcom-ipq4019.dtsi audio@7700000, mbox@7708000, stereo@7709000 */
#define ADSS_BASE		0x07700000
#define ADSS_SIZE		0x34
#define MBOX0_BASE		0x07708000
#define STEREO0_BASE		0x07709000
#define ADSS_BLOCK_SIZE		0x1000
#define MBOX0_GIC_SPI		156

static struct clk *gcc_audio_ahb;
static struct clk_lookup *adcc_ahb_lookup;
static struct platform_device *adcc_pdev;
static struct platform_device *i2s_pdev;
static unsigned int mbox0_irq;
static struct i2c_client *codec_client;
static struct platform_device *card_pdev;

/* Vendor DTS rt5628@18 on the QUP I2C adapter (i2c-1). */
#define CODEC_I2C_BUS		1
#define CODEC_I2C_ADDR		0x18

/*
 * ALC1304 control lines, raw levels (the vendor driver ignored the DTS
 * polarity flags): gpio44 high = amplifier on, gpio45 high = muted.
 */
static struct gpiod_lookup_table codec_gpio_table = {
	.dev_id = "1-0018",
	.table = {
		GPIO_LOOKUP("1000000.pinctrl", 44, "amp-enable", GPIO_ACTIVE_HIGH),
		GPIO_LOOKUP("1000000.pinctrl", 45, "amp-mute", GPIO_ACTIVE_HIGH),
		{ }
	},
};

static int register_codec_device(void)
{
	struct i2c_board_info info = {
		I2C_BOARD_INFO("hg100-rt5628", CODEC_I2C_ADDR),
	};
	struct i2c_adapter *adapter;

	adapter = i2c_get_adapter(CODEC_I2C_BUS);
	if (!adapter)
		return -ENODEV;
	gpiod_add_lookup_table(&codec_gpio_table);
	codec_client = i2c_new_client_device(adapter, &info);
	i2c_put_adapter(adapter);
	if (IS_ERR(codec_client)) {
		gpiod_remove_lookup_table(&codec_gpio_table);
		return PTR_ERR(codec_client);
	}
	return 0;
}

static void unregister_codec_device(void)
{
	i2c_unregister_device(codec_client);
	gpiod_remove_lookup_table(&codec_gpio_table);
}

/* Vendor DTS "audio" pinctrl state: I2S0 TX on gpio53/54/57. */
static const struct pinctrl_map i2s_pin_map[] = {
	PIN_MAP_MUX_GROUP("hg100-i2s", "audio", "1000000.pinctrl", "gpio53", "i2s_tx"),
	PIN_MAP_MUX_GROUP("hg100-i2s", "audio", "1000000.pinctrl", "gpio57", "i2s_tx"),
	PIN_MAP_MUX_GROUP("hg100-i2s", "audio", "1000000.pinctrl", "gpio54", "i2s_td"),
};

static unsigned int map_gic_spi(unsigned int spi)
{
	struct of_phandle_args args = {
		.args_count = 3,
		.args = { 0 /* GIC_SPI */, spi, IRQ_TYPE_LEVEL_HIGH },
	};
	unsigned int irq;

	args.np = of_find_compatible_node(NULL, NULL, "qcom,msm-qgic2");
	if (!args.np)
		return 0;
	irq = irq_create_of_mapping(&args);
	of_node_put(args.np);
	return irq;
}

static int register_i2s_device(void)
{
	struct resource res[] = {
		DEFINE_RES_MEM(ADSS_BASE, ADSS_SIZE),
		DEFINE_RES_MEM(MBOX0_BASE, ADSS_BLOCK_SIZE),
		DEFINE_RES_MEM(STEREO0_BASE, ADSS_BLOCK_SIZE),
		DEFINE_RES_IRQ(0),
	};
	struct platform_device_info info = {
		.name = "hg100-i2s",
		.id = PLATFORM_DEVID_NONE,
		.res = res,
		.num_res = ARRAY_SIZE(res),
		.dma_mask = DMA_BIT_MASK(32),
	};
	int ret;

	mbox0_irq = map_gic_spi(MBOX0_GIC_SPI);
	if (!mbox0_irq)
		return -ENXIO;
	res[3].start = res[3].end = mbox0_irq;

	ret = pinctrl_register_mappings(i2s_pin_map, ARRAY_SIZE(i2s_pin_map));
	if (ret)
		goto err_dispose_irq;

	i2s_pdev = platform_device_register_full(&info);
	if (IS_ERR(i2s_pdev)) {
		ret = PTR_ERR(i2s_pdev);
		goto err_unregister_map;
	}
	return 0;

err_unregister_map:
	pinctrl_unregister_mappings(i2s_pin_map);
err_dispose_irq:
	irq_dispose_mapping(mbox0_irq);
	return ret;
}

static void unregister_i2s_device(void)
{
	platform_device_unregister(i2s_pdev);
	pinctrl_unregister_mappings(i2s_pin_map);
	irq_dispose_mapping(mbox0_irq);
}

static struct clk *get_gcc_clock(unsigned int index)
{
	struct of_phandle_args args = { .args_count = 1, .args = { index } };
	struct clk *clk;

	args.np = of_find_compatible_node(NULL, NULL, "qcom,gcc-ipq4019");
	if (!args.np)
		return ERR_PTR(-ENODEV);
	clk = of_clk_get_from_provider(&args);
	of_node_put(args.np);
	return clk;
}

static void log_audio_block_reset(void)
{
	void __iomem *reg = ioremap(GCC_BASE + GCC_AUDIO_BCR, 4);

	if (!reg)
		return;
	/* Read only: bit 0 set means the audio block is held in reset. */
	pr_info("hg100-board: GCC_AUDIO_BCR = 0x%08x\n", readl(reg));
	iounmap(reg);
}

static int __init hg100_board_init(void)
{
	static const struct resource adcc_res[] = {
		DEFINE_RES_MEM(ADCC_BASE, ADCC_SIZE),
	};
	int ret;

	log_audio_block_reset();

	gcc_audio_ahb = get_gcc_clock(GCC_AUDIO_AHB_CLK);
	if (IS_ERR(gcc_audio_ahb)) {
		pr_err("hg100-board: cannot get gcc_audio_ahb_clk\n");
		return PTR_ERR(gcc_audio_ahb);
	}

	/*
	 * Keep the GCC audio AHB clock on while this module is loaded. Turning
	 * it off when hg100-adcc is unloaded triggers "gcc_audio_ahb_clk status
	 * stuck at 'on'" from the GCC driver (the hardware keeps it running).
	 */
	ret = clk_prepare_enable(gcc_audio_ahb);
	if (ret)
		goto err_put_clk;

	adcc_ahb_lookup = clkdev_hw_create(__clk_get_hw(gcc_audio_ahb), "ahb",
					   "hg100-adcc");
	if (!adcc_ahb_lookup) {
		ret = -ENOMEM;
		goto err_disable_clk;
	}

	adcc_pdev = platform_device_register_simple("hg100-adcc",
						    PLATFORM_DEVID_NONE,
						    adcc_res,
						    ARRAY_SIZE(adcc_res));
	if (IS_ERR(adcc_pdev)) {
		ret = PTR_ERR(adcc_pdev);
		goto err_drop_lookup;
	}

	ret = register_i2s_device();
	if (ret) {
		pr_err("hg100-board: cannot register I2S device: %d\n", ret);
		goto err_unregister_adcc;
	}

	ret = register_codec_device();
	if (ret) {
		pr_err("hg100-board: cannot register codec device: %d\n", ret);
		goto err_unregister_i2s;
	}

	card_pdev = platform_device_register_simple("hg100-card", PLATFORM_DEVID_NONE,
						    NULL, 0);
	if (IS_ERR(card_pdev)) {
		ret = PTR_ERR(card_pdev);
		goto err_unregister_codec;
	}

	pr_info("hg100-board: audio devices registered (mbox0 irq %u)\n",
		mbox0_irq);
	return 0;

err_unregister_codec:
	unregister_codec_device();
err_unregister_i2s:
	unregister_i2s_device();
err_unregister_adcc:
	platform_device_unregister(adcc_pdev);
err_drop_lookup:
	clkdev_drop(adcc_ahb_lookup);
err_disable_clk:
	clk_disable_unprepare(gcc_audio_ahb);
err_put_clk:
	clk_put(gcc_audio_ahb);
	return ret;
}

static void __exit hg100_board_exit(void)
{
	platform_device_unregister(card_pdev);
	unregister_codec_device();
	unregister_i2s_device();
	platform_device_unregister(adcc_pdev);
	clkdev_drop(adcc_ahb_lookup);
	clk_disable_unprepare(gcc_audio_ahb);
	clk_put(gcc_audio_ahb);
}

module_init(hg100_board_init);
module_exit(hg100_board_exit);

MODULE_DESCRIPTION("NCP-HG100 audio board devices (prototype, no DT)");
MODULE_LICENSE("GPL");
