// SPDX-License-Identifier: GPL-2.0-only
/*
 * Phase 1 test: enable the I2S TX clocks at the requested rates and report
 * the rates the clock framework computes. Unloading the module turns the
 * clocks off again.
 *
 *   insmod hg100-clktest.ko bclk=1536000 mclk=12288000
 */

#include <linux/clk.h>
#include <linux/module.h>

static unsigned long bclk = 1536000;	/* 48 kHz x 16 bit x 2 ch */
module_param(bclk, ulong, 0444);
static unsigned long mclk = 12288000;	/* 256 x 48 kHz */
module_param(mclk, ulong, 0444);

static const char * const bus_clock_names[] = {
	"audio_ahb", "audio_ahb_i2s0", "audio_mbox0", "audio_xo", "audio_sample",
};

static struct clk *bus_clocks[ARRAY_SIZE(bus_clock_names)];
static struct clk *tx_mclk;
static struct clk *tx_bclk;

static void put_all(void)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(bus_clocks); i++)
		if (!IS_ERR_OR_NULL(bus_clocks[i]))
			clk_put(bus_clocks[i]);
	if (!IS_ERR_OR_NULL(tx_mclk))
		clk_put(tx_mclk);
	if (!IS_ERR_OR_NULL(tx_bclk))
		clk_put(tx_bclk);
}

static int __init clktest_init(void)
{
	unsigned int i, enabled = 0;
	int ret;

	for (i = 0; i < ARRAY_SIZE(bus_clock_names); i++) {
		bus_clocks[i] = clk_get_sys(NULL, bus_clock_names[i]);
		if (IS_ERR(bus_clocks[i])) {
			ret = PTR_ERR(bus_clocks[i]);
			pr_err("clktest: get %s: %d\n", bus_clock_names[i], ret);
			goto err_put;
		}
	}
	tx_mclk = clk_get_sys(NULL, "audio_tx_mclk");
	tx_bclk = clk_get_sys(NULL, "audio_tx_bclk");
	if (IS_ERR(tx_mclk) || IS_ERR(tx_bclk)) {
		ret = -ENODEV;
		goto err_put;
	}

	for (i = 0; i < ARRAY_SIZE(bus_clocks); i++, enabled++) {
		ret = clk_prepare_enable(bus_clocks[i]);
		if (ret) {
			pr_err("clktest: enable %s: %d\n", bus_clock_names[i], ret);
			goto err_disable;
		}
	}

	ret = clk_set_rate(tx_mclk, mclk);
	if (!ret)
		ret = clk_set_rate(tx_bclk, bclk);
	if (ret) {
		pr_err("clktest: set_rate: %d\n", ret);
		goto err_disable;
	}

	ret = clk_prepare_enable(tx_mclk);
	if (ret) {
		pr_err("clktest: enable tx mclk: %d\n", ret);
		goto err_disable;
	}
	ret = clk_prepare_enable(tx_bclk);
	if (ret) {
		pr_err("clktest: enable tx bclk: %d\n", ret);
		clk_disable_unprepare(tx_mclk);
		goto err_disable;
	}

	pr_info("clktest: requested mclk=%lu bclk=%lu -> mclk=%lu bclk=%lu\n",
		mclk, bclk, clk_get_rate(tx_mclk), clk_get_rate(tx_bclk));
	return 0;

err_disable:
	while (enabled--)
		clk_disable_unprepare(bus_clocks[enabled]);
err_put:
	put_all();
	return ret;
}

static void __exit clktest_exit(void)
{
	unsigned int i;

	clk_disable_unprepare(tx_bclk);
	clk_disable_unprepare(tx_mclk);
	for (i = ARRAY_SIZE(bus_clocks); i > 0; i--)
		clk_disable_unprepare(bus_clocks[i - 1]);
	put_all();
	pr_info("clktest: clocks released\n");
}

module_init(clktest_init);
module_exit(clktest_exit);

MODULE_DESCRIPTION("NCP-HG100 audio clock test (prototype)");
MODULE_LICENSE("GPL");
