// SPDX-License-Identifier: GPL-2.0-only
/*
 * IPQ4019 audio clock controller (ADCC) - TX path only.
 *
 * Ported from the Sony NCP-HG100 GPL release (QSDK linux-4.4:
 * drivers/clk/qcom/adcc-ipq4019.c, clk-qcapll.c and the cdiv/muxr ops in
 * clk-rcg2.c, Copyright (c) 2014-2016 The Linux Foundation).
 *
 * This prototype uses only the generic clk_hw API and regmap so that it can
 * be built out of tree against the OpenWrt SDK (the qcom private clock
 * headers are not part of the SDK).
 *
 * Differences from the vendor code (intentional):
 *  - Only the clocks needed for I2S TX are registered.
 *  - recalc_rate divides by the configured dividers (vendor multiplied).
 *  - The PLL is never powered down: the vendor "disable" left the power-down
 *    bit cleared, so the PLL kept running there as well.
 *  - External pad clocks (padmclk/padbclk) are not modelled; this board does
 *    not route MCLK/BCLK inputs.
 *
 * Clocks that consumers need are also registered as clkdev lookups with a
 * NULL dev_id under short names (clkdev limits con_id to 15 characters), so
 * consumers can use clk_get(dev, "audio_tx_bclk") etc. without device tree.
 */

#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/clkdev.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/seq_file.h>

/* Register offsets relative to the ADCC base (0x07700038). */
#define AUDIO_PLL_CONFIG_REG		0x000
#define AUDIO_PLL_MODULATION_REG	0x004
#define AUDIO_PLL_MOD_STEP_REG		0x008
#define CURRENT_AUDIO_PLL_MOD_REG	0x00c
#define AUDIO_PLL_CONFIG1_REG		0x010
#define AUDIO_TXB_CFG_MUXR_REG		0x10c
#define AUDIO_TXB_MISC_REG		0x110
#define AUDIO_TXB_CBCR_REG		0x114
#define AUDIO_TXM_CMD_RCGR_REG		0x128
#define AUDIO_TXM_CFG_RCGR_REG		0x12c
#define AUDIO_TXM_MISC_REG		0x130
#define AUDIO_TXM_CBCR_REG		0x134
#define AUDIO_SAMPLE_CBCR_REG		0x154
#define AUDIO_XO_CBCR_REG		0x194
#define AUDIO_AHB_CBCR_REG		0x1c8
#define AUDIO_AHB_I2S0_CBCR_REG		0x1cc
#define AUDIO_AHB_MBOX0_CBCR_REG	0x1d4
#define ADCC_MAX_REGISTER		0x1d8

/* QCA audio PLL */
#define PLL_CONFIG_REFDIV_MASK		GENMASK(2, 0)
#define PLL_CONFIG_PLLPWD		BIT(5)
#define PLL_CONFIG_POSTDIV_MASK		GENMASK(9, 7)
#define PLL_MOD_START			BIT(0)
#define PLL_MOD_TGT_INT_MASK		GENMASK(9, 1)
#define PLL_MOD_TGT_FRAC_MASK		GENMASK(28, 11)

/* RCG2 command/config registers */
#define RCG_CMD_UPDATE			BIT(0)
#define RCG_CMD_ROOT_OFF		BIT(31)
#define RCG_CFG_SRC_DIV_MASK		GENMASK(4, 0)
#define RCG_CFG_SRC_SEL_MASK		GENMASK(10, 8)
#define RCG_CFG_MODE_MASK		GENMASK(13, 12)
#define RCG_MISC_CDIV_MASK		GENMASK(7, 4)

/* TXB mux + divider */
#define TXB_MUXR_SEL_MASK		GENMASK(10, 8)
#define TXB_MISC_DIV_MASK		GENMASK(9, 1)

/* Branch clock control register */
#define CBCR_CLK_ENABLE			BIT(0)
#define CBCR_CLK_OFF			BIT(31)

/* Parent index (software) and source select value (hardware) are equal. */
enum { SRC_XO = 0, SRC_ADSS_PLL = 1 };
static const char * const xo_adss_pll_parents[] = { "xo", "adss_pll" };

struct adcc_freq {
	unsigned long freq;
	u8 src;
	u16 pre_div;
};

struct adcc_pll_freq {
	unsigned long freq;
	u8 postplldiv;
	u8 refdiv;
	u16 tgt_div_int;
	u32 tgt_div_frac;
};

struct adcc_clk {
	struct clk_hw hw;
	struct regmap *regmap;
	u32 reg;		/* CMD_RCGR / MUXR / CBCR depending on type */
	u32 misc_reg;		/* MISC register of the divider clocks */
	const struct adcc_freq *freq_tbl;
};

#define to_adcc_clk(_hw) container_of(_hw, struct adcc_clk, hw)

static const struct adcc_pll_freq adss_pll_freq_tbl[] = {
	{ 163840000, 1, 5, 40, 0x3D708 },
	{ 180633600, 1, 5, 45, 0xA234 },
	{ 184320000, 1, 5, 46, 0x51E9 },
	{ 196608000, 1, 5, 49, 0x9bA6 },
	{ 197568000, 1, 5, 49, 0x19168 },
	{ }
};

static const struct adcc_freq txm_freq_tbl[] = {
	{ 2048000, SRC_ADSS_PLL, 96 },
	{ 2822400, SRC_ADSS_PLL, 64 },
	{ 4096000, SRC_ADSS_PLL, 48 },
	{ 5644800, SRC_ADSS_PLL, 32 },
	{ 6144000, SRC_ADSS_PLL, 32 },
	{ 8192000, SRC_ADSS_PLL, 24 },
	{ 11289600, SRC_ADSS_PLL, 16 },
	{ 12288000, SRC_ADSS_PLL, 16 },
	{ 14112000, SRC_ADSS_PLL, 14 },
	{ 15360000, SRC_ADSS_PLL, 12 },
	{ 16384000, SRC_ADSS_PLL, 12 },
	{ 20480000, SRC_ADSS_PLL, 8 },
	{ 22579200, SRC_ADSS_PLL, 8 },
	{ 24576000, SRC_ADSS_PLL, 8 },
	{ 30720000, SRC_ADSS_PLL, 6 },
	{ }
};

static const struct adcc_freq txb_freq_tbl[] = {
	{ 512000, SRC_ADSS_PLL, 384 },
	{ 705600, SRC_ADSS_PLL, 256 },
	{ 1024000, SRC_ADSS_PLL, 192 },
	{ 1411200, SRC_ADSS_PLL, 128 },
	{ 1536000, SRC_ADSS_PLL, 128 },
	{ 2048000, SRC_ADSS_PLL, 96 },
	{ 2822400, SRC_ADSS_PLL, 64 },
	{ 3072000, SRC_ADSS_PLL, 64 },
	{ 4096000, SRC_ADSS_PLL, 48 },
	{ 5120000, SRC_ADSS_PLL, 32 },
	{ 5644800, SRC_ADSS_PLL, 32 },
	{ 6144000, SRC_ADSS_PLL, 32 },
	{ 7056000, SRC_ADSS_PLL, 24 },
	{ 7680000, SRC_ADSS_PLL, 24 },
	{ 8192000, SRC_ADSS_PLL, 24 },
	{ 10240000, SRC_ADSS_PLL, 16 },
	{ 11289600, SRC_ADSS_PLL, 16 },
	{ 12288000, SRC_ADSS_PLL, 16 },
	{ 14112000, SRC_ADSS_PLL, 16 },
	{ 15360000, SRC_ADSS_PLL, 12 },
	{ 16384000, SRC_ADSS_PLL, 12 },
	{ 22579200, SRC_ADSS_PLL, 8 },
	{ 24576000, SRC_ADSS_PLL, 8 },
	{ 30720000, SRC_ADSS_PLL, 6 },
	{ }
};

/* Same rule as the vendor clk_rcg2_find_best_freq(): first entry >= rate. */
static const struct adcc_freq *adcc_find_freq(const struct adcc_freq *tbl,
					      unsigned long rate)
{
	for (; tbl->freq; tbl++)
		if (rate <= tbl->freq)
			return tbl;
	return NULL;
}

/* ---------------------------------------------------------------- PLL --- */

static const struct adcc_pll_freq *adss_pll_find_freq(unsigned long rate)
{
	const struct adcc_pll_freq *f;

	for (f = adss_pll_freq_tbl; f->freq; f++)
		if (rate <= f->freq)
			return f;
	return NULL;
}

static int adss_pll_enable(struct clk_hw *hw)
{
	struct adcc_clk *pll = to_adcc_clk(hw);

	return regmap_update_bits(pll->regmap, AUDIO_PLL_CONFIG_REG,
				  PLL_CONFIG_PLLPWD, 0);
}

static void adss_pll_disable(struct clk_hw *hw)
{
	/* Keep the PLL running; see the header comment. */
}

static int adss_pll_is_enabled(struct clk_hw *hw)
{
	struct adcc_clk *pll = to_adcc_clk(hw);
	u32 config;

	if (regmap_read(pll->regmap, AUDIO_PLL_CONFIG_REG, &config))
		return 0;
	return !(config & PLL_CONFIG_PLLPWD);
}

static unsigned long adss_pll_recalc_rate(struct clk_hw *hw,
					  unsigned long parent_rate)
{
	struct adcc_clk *pll = to_adcc_clk(hw);
	const struct adcc_pll_freq *f;
	u32 mod;

	/* Like the vendor driver, identify the rate by its fractional part. */
	if (regmap_read(pll->regmap, AUDIO_PLL_MODULATION_REG, &mod))
		return 0;
	for (f = adss_pll_freq_tbl; f->freq; f++)
		if (FIELD_GET(PLL_MOD_TGT_FRAC_MASK, mod) == f->tgt_div_frac)
			return f->freq;
	return 0;
}

static int adss_pll_determine_rate(struct clk_hw *hw,
				   struct clk_rate_request *req)
{
	const struct adcc_pll_freq *f = adss_pll_find_freq(req->rate);

	if (!f)
		return -EINVAL;
	req->rate = f->freq;
	return 0;
}

static int adss_pll_set_rate(struct clk_hw *hw, unsigned long rate,
			     unsigned long parent_rate)
{
	struct adcc_clk *pll = to_adcc_clk(hw);
	const struct adcc_pll_freq *f = adss_pll_find_freq(rate);

	if (!f)
		return -EINVAL;

	/* Register sequence follows the vendor clk_qcapll_set_rate(). */
	regmap_write(pll->regmap, AUDIO_PLL_CONFIG1_REG, 0xc);
	udelay(2);
	regmap_write(pll->regmap, AUDIO_PLL_CONFIG1_REG, 0xd);

	regmap_update_bits(pll->regmap, AUDIO_PLL_CONFIG_REG,
			   PLL_CONFIG_POSTDIV_MASK | PLL_CONFIG_REFDIV_MASK,
			   FIELD_PREP(PLL_CONFIG_POSTDIV_MASK, f->postplldiv) |
			   FIELD_PREP(PLL_CONFIG_REFDIV_MASK, f->refdiv));
	regmap_update_bits(pll->regmap, AUDIO_PLL_CONFIG_REG,
			   PLL_CONFIG_PLLPWD, 0);

	regmap_update_bits(pll->regmap, AUDIO_PLL_MODULATION_REG,
			   PLL_MOD_TGT_FRAC_MASK | PLL_MOD_TGT_INT_MASK,
			   FIELD_PREP(PLL_MOD_TGT_INT_MASK, f->tgt_div_int) |
			   FIELD_PREP(PLL_MOD_TGT_FRAC_MASK, f->tgt_div_frac));
	regmap_update_bits(pll->regmap, AUDIO_PLL_MODULATION_REG,
			   PLL_MOD_START, 0);

	/* Settling time recommended by the vendor driver. */
	udelay(50);
	return 0;
}

static const struct clk_ops adss_pll_ops = {
	.enable = adss_pll_enable,
	.disable = adss_pll_disable,
	.is_enabled = adss_pll_is_enabled,
	.recalc_rate = adss_pll_recalc_rate,
	.determine_rate = adss_pll_determine_rate,
	.set_rate = adss_pll_set_rate,
};

/* ------------------------------------------------- RCG2 with MISC cdiv --- */

static int cdiv_rcg_update_config(struct adcc_clk *rcg)
{
	u32 cmd;
	int count;

	regmap_update_bits(rcg->regmap, rcg->reg, RCG_CMD_UPDATE, RCG_CMD_UPDATE);
	for (count = 500; count > 0; count--) {
		if (!regmap_read(rcg->regmap, rcg->reg, &cmd) &&
		    !(cmd & RCG_CMD_UPDATE))
			return 0;
		udelay(1);
	}
	pr_warn("%s: rcg did not update its configuration\n",
		clk_hw_get_name(&rcg->hw));
	return -ETIMEDOUT;
}

static int cdiv_rcg_is_enabled(struct clk_hw *hw)
{
	struct adcc_clk *rcg = to_adcc_clk(hw);
	u32 cmd;

	if (regmap_read(rcg->regmap, rcg->reg, &cmd))
		return 0;
	return !(cmd & RCG_CMD_ROOT_OFF);
}

static u8 cdiv_rcg_get_parent(struct clk_hw *hw)
{
	struct adcc_clk *rcg = to_adcc_clk(hw);
	u32 cfg;

	if (regmap_read(rcg->regmap, rcg->reg + 4, &cfg))
		return 0;
	return FIELD_GET(RCG_CFG_SRC_SEL_MASK, cfg) == SRC_ADSS_PLL ?
		SRC_ADSS_PLL : SRC_XO;
}

static int cdiv_rcg_set_parent(struct clk_hw *hw, u8 index)
{
	struct adcc_clk *rcg = to_adcc_clk(hw);

	regmap_update_bits(rcg->regmap, rcg->reg + 4, RCG_CFG_SRC_SEL_MASK,
			   FIELD_PREP(RCG_CFG_SRC_SEL_MASK, index));
	return cdiv_rcg_update_config(rcg);
}

static unsigned long cdiv_rcg_recalc_rate(struct clk_hw *hw,
					  unsigned long parent_rate)
{
	struct adcc_clk *rcg = to_adcc_clk(hw);
	u32 cfg, misc, hid_div, cdiv;
	unsigned long rate = parent_rate;

	if (regmap_read(rcg->regmap, rcg->reg + 4, &cfg) ||
	    regmap_read(rcg->regmap, rcg->misc_reg, &misc))
		return 0;

	/* Half-integer divider: the field holds (2 * divider - 1). */
	hid_div = FIELD_GET(RCG_CFG_SRC_DIV_MASK, cfg);
	if (hid_div)
		rate = mult_frac(rate, 2, hid_div + 1);

	cdiv = FIELD_GET(RCG_MISC_CDIV_MASK, misc);
	return rate / (cdiv + 1);
}

static int cdiv_rcg_determine_rate(struct clk_hw *hw,
				   struct clk_rate_request *req)
{
	struct adcc_clk *rcg = to_adcc_clk(hw);
	const struct adcc_freq *f = adcc_find_freq(rcg->freq_tbl, req->rate);

	if (!f)
		return -EINVAL;
	req->best_parent_hw = clk_hw_get_parent_by_index(hw, f->src);
	req->best_parent_rate = f->freq * f->pre_div;
	req->rate = f->freq;
	return 0;
}

static int cdiv_rcg_configure(struct adcc_clk *rcg, const struct adcc_freq *f)
{
	u32 cfg = 0, first_div = 0, i;

	if (f->pre_div > 16) {
		/*
		 * Split the division between the MISC divider and the RCG
		 * half-integer divider, each limited to 16 (vendor logic).
		 */
		for (i = 2; i <= 16; i++)
			if (f->pre_div % i == 0)
				first_div = i;
		if (!first_div || f->pre_div / first_div > 16)
			return -EINVAL;
		regmap_update_bits(rcg->regmap, rcg->misc_reg, RCG_MISC_CDIV_MASK,
				   FIELD_PREP(RCG_MISC_CDIV_MASK, first_div - 1));
		cfg = 2 * (f->pre_div / first_div) - 1;
	} else {
		/* The vendor driver clears the whole MISC register here. */
		regmap_write(rcg->regmap, rcg->misc_reg, 0);
		cfg = 2 * f->pre_div - 1;
	}

	cfg |= FIELD_PREP(RCG_CFG_SRC_SEL_MASK, f->src);
	regmap_update_bits(rcg->regmap, rcg->reg + 4,
			   RCG_CFG_SRC_DIV_MASK | RCG_CFG_SRC_SEL_MASK |
			   RCG_CFG_MODE_MASK, cfg);
	return cdiv_rcg_update_config(rcg);
}

static int cdiv_rcg_set_rate(struct clk_hw *hw, unsigned long rate,
			     unsigned long parent_rate)
{
	struct adcc_clk *rcg = to_adcc_clk(hw);
	const struct adcc_freq *f = adcc_find_freq(rcg->freq_tbl, rate);

	if (!f)
		return -EINVAL;
	return cdiv_rcg_configure(rcg, f);
}

static int cdiv_rcg_set_rate_and_parent(struct clk_hw *hw, unsigned long rate,
					unsigned long parent_rate, u8 index)
{
	return cdiv_rcg_set_rate(hw, rate, parent_rate);
}

static const struct clk_ops cdiv_rcg_ops = {
	.is_enabled = cdiv_rcg_is_enabled,
	.get_parent = cdiv_rcg_get_parent,
	.set_parent = cdiv_rcg_set_parent,
	.recalc_rate = cdiv_rcg_recalc_rate,
	.determine_rate = cdiv_rcg_determine_rate,
	.set_rate = cdiv_rcg_set_rate,
	.set_rate_and_parent = cdiv_rcg_set_rate_and_parent,
};

/* ----------------------------------------------- MUXR + MISC divider --- */

static u8 muxr_misc_get_parent(struct clk_hw *hw)
{
	struct adcc_clk *mux = to_adcc_clk(hw);
	u32 muxr;

	if (regmap_read(mux->regmap, mux->reg, &muxr))
		return 0;
	return FIELD_GET(TXB_MUXR_SEL_MASK, muxr) == SRC_ADSS_PLL ?
		SRC_ADSS_PLL : SRC_XO;
}

static int muxr_misc_set_parent(struct clk_hw *hw, u8 index)
{
	struct adcc_clk *mux = to_adcc_clk(hw);

	return regmap_update_bits(mux->regmap, mux->reg, TXB_MUXR_SEL_MASK,
				  FIELD_PREP(TXB_MUXR_SEL_MASK, index));
}

static unsigned long muxr_misc_recalc_rate(struct clk_hw *hw,
					   unsigned long parent_rate)
{
	struct adcc_clk *mux = to_adcc_clk(hw);
	u32 misc;

	if (regmap_read(mux->regmap, mux->misc_reg, &misc))
		return 0;
	return parent_rate / (FIELD_GET(TXB_MISC_DIV_MASK, misc) + 1);
}

static int muxr_misc_set_rate(struct clk_hw *hw, unsigned long rate,
			      unsigned long parent_rate)
{
	struct adcc_clk *mux = to_adcc_clk(hw);
	const struct adcc_freq *f = adcc_find_freq(mux->freq_tbl, rate);
	int ret;

	if (!f)
		return -EINVAL;
	ret = regmap_update_bits(mux->regmap, mux->reg, TXB_MUXR_SEL_MASK,
				 FIELD_PREP(TXB_MUXR_SEL_MASK, f->src));
	if (ret)
		return ret;
	return regmap_update_bits(mux->regmap, mux->misc_reg, TXB_MISC_DIV_MASK,
				  FIELD_PREP(TXB_MISC_DIV_MASK, f->pre_div - 1));
}

static int muxr_misc_set_rate_and_parent(struct clk_hw *hw, unsigned long rate,
					 unsigned long parent_rate, u8 index)
{
	return muxr_misc_set_rate(hw, rate, parent_rate);
}

static const struct clk_ops muxr_misc_ops = {
	.get_parent = muxr_misc_get_parent,
	.set_parent = muxr_misc_set_parent,
	.recalc_rate = muxr_misc_recalc_rate,
	.determine_rate = cdiv_rcg_determine_rate,
	.set_rate = muxr_misc_set_rate,
	.set_rate_and_parent = muxr_misc_set_rate_and_parent,
};

/* ------------------------------------------------------------ Branch --- */

static int branch_enable(struct clk_hw *hw)
{
	struct adcc_clk *br = to_adcc_clk(hw);
	u32 cbcr = 0;
	int count;

	regmap_update_bits(br->regmap, br->reg, CBCR_CLK_ENABLE, CBCR_CLK_ENABLE);
	for (count = 200; count > 0; count--) {
		if (!regmap_read(br->regmap, br->reg, &cbcr) &&
		    !(cbcr & CBCR_CLK_OFF))
			return 0;
		udelay(1);
	}
	pr_warn("%s: branch did not turn on (CBCR=0x%08x)\n",
		clk_hw_get_name(hw), cbcr);
	return -EBUSY;
}

static void branch_disable(struct clk_hw *hw)
{
	struct adcc_clk *br = to_adcc_clk(hw);

	regmap_update_bits(br->regmap, br->reg, CBCR_CLK_ENABLE, 0);
}

static int branch_is_enabled(struct clk_hw *hw)
{
	struct adcc_clk *br = to_adcc_clk(hw);
	u32 cbcr;

	if (regmap_read(br->regmap, br->reg, &cbcr))
		return 0;
	return !!(cbcr & CBCR_CLK_ENABLE);
}

static const struct clk_ops branch_ops = {
	.enable = branch_enable,
	.disable = branch_disable,
	.is_enabled = branch_is_enabled,
};

/* ------------------------------------------------------ Clock table --- */

struct adcc_clk_desc {
	const char *name;
	const struct clk_ops *ops;
	const char * const *parents;
	u8 num_parents;
	unsigned long flags;
	u32 reg;
	u32 misc_reg;
	const struct adcc_freq *freq_tbl;
	const char *lookup;	/* clkdev con_id, NULL if not exported */
};

#define PARENT(_name) ((const char * const []){ _name })

/* Parents must come before their children. */
static const struct adcc_clk_desc adcc_clk_descs[] = {
	{ "adss_pll", &adss_pll_ops, PARENT("xo"), 1, 0 },
	{ "txm_clk_src", &cdiv_rcg_ops, xo_adss_pll_parents, 2,
	  CLK_SET_RATE_PARENT, AUDIO_TXM_CMD_RCGR_REG, AUDIO_TXM_MISC_REG,
	  txm_freq_tbl },
	{ "adcc_txm_clk_src", &branch_ops, PARENT("txm_clk_src"), 1,
	  CLK_SET_RATE_PARENT, AUDIO_TXM_CBCR_REG, 0, NULL, "audio_tx_mclk" },
	{ "txb_clk_src", &muxr_misc_ops, xo_adss_pll_parents, 2,
	  CLK_SET_RATE_PARENT, AUDIO_TXB_CFG_MUXR_REG, AUDIO_TXB_MISC_REG,
	  txb_freq_tbl },
	{ "adcc_txb_clk_src", &branch_ops, PARENT("txb_clk_src"), 1,
	  CLK_SET_RATE_PARENT, AUDIO_TXB_CBCR_REG, 0, NULL, "audio_tx_bclk" },
	{ "adcc_xo_src", &branch_ops, PARENT("xo"), 1, 0, AUDIO_XO_CBCR_REG, 0, NULL,
	  "audio_xo" },
	{ "adcc_sample_src", &branch_ops, PARENT("pcnoc_clk_src"), 1, 0,
	  AUDIO_SAMPLE_CBCR_REG, 0, NULL, "audio_sample" },
	{ "adcc_audio_ahb_src", &branch_ops, PARENT("pcnoc_clk_src"), 1, 0,
	  AUDIO_AHB_CBCR_REG, 0, NULL, "audio_ahb" },
	{ "adcc_audio_ahb_i2s0", &branch_ops, PARENT("pcnoc_clk_src"), 1, 0,
	  AUDIO_AHB_I2S0_CBCR_REG, 0, NULL, "audio_ahb_i2s0" },
	{ "adcc_audio_mbox0_src", &branch_ops, PARENT("pcnoc_clk_src"), 1, 0,
	  AUDIO_AHB_MBOX0_CBCR_REG, 0, NULL, "audio_mbox0" },
};

static const u32 adcc_dump_regs[] = {
	AUDIO_PLL_CONFIG_REG, AUDIO_PLL_MODULATION_REG, AUDIO_PLL_CONFIG1_REG,
	AUDIO_TXM_CMD_RCGR_REG, AUDIO_TXM_CFG_RCGR_REG, AUDIO_TXM_MISC_REG,
	AUDIO_TXM_CBCR_REG, AUDIO_TXB_CFG_MUXR_REG, AUDIO_TXB_MISC_REG,
	AUDIO_TXB_CBCR_REG, AUDIO_SAMPLE_CBCR_REG, AUDIO_XO_CBCR_REG,
	AUDIO_AHB_CBCR_REG, AUDIO_AHB_I2S0_CBCR_REG, AUDIO_AHB_MBOX0_CBCR_REG,
};

static int adcc_regs_show(struct seq_file *s, void *data)
{
	struct regmap *regmap = dev_get_drvdata(s->private);
	unsigned int i;
	u32 val;

	for (i = 0; i < ARRAY_SIZE(adcc_dump_regs); i++) {
		if (regmap_read(regmap, adcc_dump_regs[i], &val))
			seq_printf(s, "0x%03x: read error\n", adcc_dump_regs[i]);
		else
			seq_printf(s, "0x%03x: 0x%08x\n", adcc_dump_regs[i], val);
	}
	return 0;
}

static const struct regmap_config adcc_regmap_config = {
	.name = "hg100-adcc",
	.reg_bits = 32,
	.reg_stride = 4,
	.val_bits = 32,
	.max_register = ADCC_MAX_REGISTER,
	.fast_io = true,
};

static void adcc_remove_debugfs(void *dir)
{
	debugfs_remove_recursive(dir);
}

static int hg100_adcc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct dentry *debugfs_dir;
	struct regmap *regmap;
	void __iomem *base;
	struct clk *ahb;
	unsigned int i;
	int ret;

	/* The GCC audio AHB clock gates register access to the whole block. */
	ahb = devm_clk_get_enabled(dev, "ahb");
	if (IS_ERR(ahb))
		return dev_err_probe(dev, PTR_ERR(ahb), "no GCC audio AHB clock\n");

	base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(base))
		return PTR_ERR(base);

	regmap = devm_regmap_init_mmio(dev, base, &adcc_regmap_config);
	if (IS_ERR(regmap))
		return PTR_ERR(regmap);
	platform_set_drvdata(pdev, regmap);

	for (i = 0; i < ARRAY_SIZE(adcc_clk_descs); i++) {
		const struct adcc_clk_desc *desc = &adcc_clk_descs[i];
		struct clk_init_data init = {
			.name = desc->name,
			.ops = desc->ops,
			.parent_names = desc->parents,
			.num_parents = desc->num_parents,
			.flags = desc->flags,
		};
		struct adcc_clk *clk;

		clk = devm_kzalloc(dev, sizeof(*clk), GFP_KERNEL);
		if (!clk)
			return -ENOMEM;
		clk->regmap = regmap;
		clk->reg = desc->reg;
		clk->misc_reg = desc->misc_reg;
		clk->freq_tbl = desc->freq_tbl;
		clk->hw.init = &init;

		ret = devm_clk_hw_register(dev, &clk->hw);
		if (ret)
			return dev_err_probe(dev, ret, "register %s\n", desc->name);
		if (!desc->lookup)
			continue;
		ret = devm_clk_hw_register_clkdev(dev, &clk->hw, desc->lookup, NULL);
		if (ret)
			return dev_err_probe(dev, ret, "clkdev %s\n", desc->lookup);
	}

	/*
	 * debugfs entries are not removed by devm, so keep them in our own
	 * directory and remove it explicitly when the device goes away.
	 */
	debugfs_dir = debugfs_create_dir("hg100-adcc", NULL);
	debugfs_create_devm_seqfile(dev, "regs", debugfs_dir, adcc_regs_show);
	ret = devm_add_action_or_reset(dev, adcc_remove_debugfs, debugfs_dir);
	if (ret)
		return ret;

	dev_info(dev, "registered %zu audio clocks\n", ARRAY_SIZE(adcc_clk_descs));
	return 0;
}

static struct platform_driver hg100_adcc_driver = {
	.probe = hg100_adcc_probe,
	.driver = {
		.name = "hg100-adcc",
	},
};
module_platform_driver(hg100_adcc_driver);

MODULE_DESCRIPTION("IPQ4019 audio clock controller (NCP-HG100 prototype)");
MODULE_LICENSE("GPL");
MODULE_ALIAS("platform:hg100-adcc");
