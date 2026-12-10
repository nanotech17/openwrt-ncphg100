// SPDX-License-Identifier: GPL-2.0-only
/*
 * Realtek RT5628 (ALC5628) codec with the ALC1304 speaker amplifier on
 * NCP-HG100.
 *
 * Ported from the Sony NCP-HG100 GPL release (linux-4.4
 * sound/soc/codecs/rt5628.c, Bard Liao <bardliao@realtek.com>).
 *
 * Differences from the vendor code:
 *  - snd_soc_codec -> snd_soc_component, gpiod instead of legacy GPIO numbers.
 *  - The amplifier is controlled by one NOPM widget ("Speaker Amp") instead of
 *    a virtual register; it is muted and shut down before the codec powers
 *    down (vendor: after), to reduce pops.
 *  - The PLL is programmed in hw_params from BCLK (vendor slave PLL table) for
 *    44.1 kHz and 48 kHz, so the system clock is always 512 fs. The vendor
 *    left a fixed PLL value from probe and supported 48 kHz only.
 *  - The headphone (speaker path) volume starts attenuated (-30 dB).
 *
 * The amplifier lines are raw levels on this board:
 *   gpio44 "amp-enable": high = amplifier on (low = shutdown)
 *   gpio45 "amp-mute":   high = muted
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/regmap.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>
#include <sound/tlv.h>

#define RT5628_RESET			0x00
#define RT5628_HP_OUT_VOL		0x04
#define RT5628_STEREO_DAC_VOL		0x0c
#define RT5628_SOFT_VOL_CTRL_TIME	0x16
#define RT5628_OUTPUT_MIXER_CTRL	0x1c
#define RT5628_AUDIO_DATA_CTRL		0x34
#define RT5628_DAC_CLK_CTRL		0x38
#define RT5628_PWR_MANAG_ADD1		0x3a
#define RT5628_PWR_MANAG_ADD2		0x3c
#define RT5628_PWR_MANAG_ADD3		0x3e
#define RT5628_GEN_CTRL			0x40
#define RT5628_GLOBAL_CLK_CTRL		0x42
#define RT5628_PLL_CTRL			0x44
#define RT5628_GPIO_PIN_CONFIG		0x48
#define RT5628_GPIO_OUTPUT_PIN_CTRL	0x4a
#define RT5628_MISC1_CTRL		0x5c
#define RT5628_MISC2_CTRL		0x5e
#define RT5628_AVC_CTRL			0x68
#define RT5628_HID_CTRL_INDEX		0x6a
#define RT5628_HID_CTRL_DATA		0x6c
#define RT5628_VENDOR_ID1		0x7c
#define RT5628_VENDOR_ID2		0x7e

#define RT5628_HP_MUTE_LR		0x8080
#define RT5628_PWR2_PLL			BIT(12)
#define RT5628_PWR2_VREF		BIT(13)
#define RT5628_PWR3_MAIN_BIAS		BIT(15)
#define RT5628_SDP_SLAVE_MODE		BIT(15)
#define RT5628_SDP_BCLK_INV		BIT(7)
#define RT5628_SDP_DL_24		(2 << 2)
#define RT5628_SYSCLK_FROM_PLL		BIT(15)
#define RT5628_PLL_FROM_BCLK		BIT(14)
#define RT5628_DAC_CLK_512FS		0x2000	/* vendor coeff_div for 44.1k/48k */

/* Start quiet: 20 steps of 1.5 dB attenuation on both channels. */
#define RT5628_HP_VOL_DEFAULT		0x1414

struct rt5628 {
	struct regmap *regmap;
	struct gpio_desc *amp_enable;
	struct gpio_desc *amp_mute;
};

/* Vendor probe-time register values (init_data[] in the vendor driver). */
static const struct reg_sequence rt5628_init_seq[] = {
	{ RT5628_HP_OUT_VOL,		0x0000 },
	{ RT5628_STEREO_DAC_VOL,	0x5252 },	/* DAC 0 dB, to HP mixers only */
	{ RT5628_SOFT_VOL_CTRL_TIME,	0x000a },
	{ RT5628_OUTPUT_MIXER_CTRL,	0x8304 },
	{ RT5628_PWR_MANAG_ADD1,	0xc130 },
	{ RT5628_PWR_MANAG_ADD2,	0x7ff8 },
	{ RT5628_PWR_MANAG_ADD3,	0xf6f0 },
	{ RT5628_GLOBAL_CLK_CTRL,	0xc000 },
	{ RT5628_PLL_CTRL,		0x12b0 },
};

/* Vendor codec_slave_pll_div[]: BCLK in -> 512 fs out. */
static const struct {
	unsigned int bclk;
	unsigned int sysclk;
	u16 pll;
} rt5628_bclk_pll[] = {
	{ 1411200, 22579200, 0x3ea0 },	/* 44.1k, 16 bit slots */
	{ 1536000, 24576000, 0x3ea0 },	/* 48k, 16 bit slots */
	{ 2822400, 22579200, 0x1ea0 },	/* 44.1k, 32 bit slots */
	{ 3072000, 24576000, 0x1ea0 },	/* 48k, 32 bit slots */
};

static void rt5628_amp_set(struct rt5628 *rt5628, bool on)
{
	if (on) {
		gpiod_set_value_cansleep(rt5628->amp_enable, 1);
		gpiod_set_value_cansleep(rt5628->amp_mute, 0);
	} else {
		gpiod_set_value_cansleep(rt5628->amp_mute, 1);
		gpiod_set_value_cansleep(rt5628->amp_enable, 0);
	}
}

/* Vendor hp_depop_mode2(): power the output stage, then wait 300 ms. */
static void rt5628_depop(struct snd_soc_component *component)
{
	snd_soc_component_update_bits(component, RT5628_PWR_MANAG_ADD3, 0x8000, 0x8000);
	snd_soc_component_update_bits(component, RT5628_HP_OUT_VOL,
				      RT5628_HP_MUTE_LR, RT5628_HP_MUTE_LR);
	snd_soc_component_update_bits(component, RT5628_PWR_MANAG_ADD1, 0x0130, 0x0130);
	snd_soc_component_update_bits(component, RT5628_PWR_MANAG_ADD2, 0x7ff8, 0x7ff8);
	snd_soc_component_update_bits(component, RT5628_PWR_MANAG_ADD3, 0x0600, 0x0600);
	snd_soc_component_update_bits(component, RT5628_MISC2_CTRL, 0x03e0, 0x03e0);
	msleep(300);
}

static int rt5628_amp_event(struct snd_soc_dapm_widget *w,
			    struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct rt5628 *rt5628 = snd_soc_component_get_drvdata(component);

	switch (event) {
	case SND_SOC_DAPM_POST_PMU:
		rt5628_depop(component);
		snd_soc_component_update_bits(component, RT5628_HP_OUT_VOL,
					      RT5628_HP_MUTE_LR, 0);
		rt5628_amp_set(rt5628, true);
		dev_dbg(component->dev, "amplifier on\n");
		break;
	case SND_SOC_DAPM_PRE_PMD:
		rt5628_amp_set(rt5628, false);
		snd_soc_component_update_bits(component, RT5628_HP_OUT_VOL,
					      RT5628_HP_MUTE_LR, RT5628_HP_MUTE_LR);
		snd_soc_component_update_bits(component, RT5628_PWR_MANAG_ADD1,
					      0x0030, 0);
		dev_dbg(component->dev, "amplifier off\n");
		break;
	}
	return 0;
}

static const char * const rt5628_hpl_src[] = { "VMID", "HP Left Mixer" };
static const char * const rt5628_hpr_src[] = { "VMID", "HP Right Mixer" };
static SOC_ENUM_SINGLE_DECL(rt5628_hpl_enum, RT5628_OUTPUT_MIXER_CTRL, 9, rt5628_hpl_src);
static SOC_ENUM_SINGLE_DECL(rt5628_hpr_enum, RT5628_OUTPUT_MIXER_CTRL, 8, rt5628_hpr_src);

static const struct snd_kcontrol_new rt5628_hpl_mux =
	SOC_DAPM_ENUM("Route", rt5628_hpl_enum);
static const struct snd_kcontrol_new rt5628_hpr_mux =
	SOC_DAPM_ENUM("Route", rt5628_hpr_enum);

static const struct snd_kcontrol_new rt5628_left_hp_mixer[] = {
	SOC_DAPM_SINGLE("Left PCM Playback Switch", RT5628_STEREO_DAC_VOL, 15, 1, 1),
};

static const struct snd_kcontrol_new rt5628_right_hp_mixer[] = {
	SOC_DAPM_SINGLE("Right PCM Playback Switch", RT5628_STEREO_DAC_VOL, 7, 1, 1),
};

/* Headphone output (feeds the ALC1304): -46.5 dB .. 0 dB in 1.5 dB steps. */
static const DECLARE_TLV_DB_SCALE(rt5628_speaker_tlv, -4650, 150, 0);

/*
 * Only the output volume is exposed. The output mute bits are driven by the
 * amplifier event, and the DAC volume (vendor "PCMIN") stays at the vendor
 * 0 dB value because its gain range is not documented.
 */
static const struct snd_kcontrol_new rt5628_controls[] = {
	SOC_DOUBLE_TLV("Speaker Playback Volume", RT5628_HP_OUT_VOL, 8, 0, 31, 1,
		       rt5628_speaker_tlv),
};

static const struct snd_soc_dapm_widget rt5628_widgets[] = {
	SND_SOC_DAPM_AIF_IN("AIF1RX", "AIF1 Playback", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_DAC("Left DAC", NULL, RT5628_PWR_MANAG_ADD2, 9, 0),
	SND_SOC_DAPM_DAC("Right DAC", NULL, RT5628_PWR_MANAG_ADD2, 8, 0),
	SND_SOC_DAPM_MIXER("Left HP Mixer", RT5628_PWR_MANAG_ADD2, 5, 0,
			   rt5628_left_hp_mixer, ARRAY_SIZE(rt5628_left_hp_mixer)),
	SND_SOC_DAPM_MIXER("Right HP Mixer", RT5628_PWR_MANAG_ADD2, 4, 0,
			   rt5628_right_hp_mixer, ARRAY_SIZE(rt5628_right_hp_mixer)),
	SND_SOC_DAPM_MUX("HPL Mux Out", SND_SOC_NOPM, 0, 0, &rt5628_hpl_mux),
	SND_SOC_DAPM_MUX("HPR Mux Out", SND_SOC_NOPM, 0, 0, &rt5628_hpr_mux),
	SND_SOC_DAPM_PGA_E("Speaker Amp", SND_SOC_NOPM, 0, 0, NULL, 0,
			   rt5628_amp_event,
			   SND_SOC_DAPM_POST_PMU | SND_SOC_DAPM_PRE_PMD),
	SND_SOC_DAPM_OUTPUT("SPK"),
};

static const struct snd_soc_dapm_route rt5628_routes[] = {
	{ "Left DAC", NULL, "AIF1RX" },
	{ "Right DAC", NULL, "AIF1RX" },
	{ "Left HP Mixer", "Left PCM Playback Switch", "Left DAC" },
	{ "Right HP Mixer", "Right PCM Playback Switch", "Right DAC" },
	{ "HPL Mux Out", "HP Left Mixer", "Left HP Mixer" },
	{ "HPR Mux Out", "HP Right Mixer", "Right HP Mixer" },
	{ "Speaker Amp", NULL, "HPL Mux Out" },
	{ "Speaker Amp", NULL, "HPR Mux Out" },
	{ "SPK", NULL, "Speaker Amp" },
};

static int rt5628_set_dai_fmt(struct snd_soc_dai *dai, unsigned int fmt)
{
	struct snd_soc_component *component = dai->component;
	u16 iface;

	/* The SoC provides BCLK/FSYNC; the codec runs its PLL from BCLK. */
	if ((fmt & SND_SOC_DAIFMT_CLOCK_PROVIDER_MASK) != SND_SOC_DAIFMT_BC_FC)
		return -EINVAL;
	iface = RT5628_SDP_SLAVE_MODE;

	switch (fmt & SND_SOC_DAIFMT_FORMAT_MASK) {
	case SND_SOC_DAIFMT_I2S:
		break;
	case SND_SOC_DAIFMT_LEFT_J:
		iface |= 0x1;
		break;
	default:
		return -EINVAL;
	}

	switch (fmt & SND_SOC_DAIFMT_INV_MASK) {
	case SND_SOC_DAIFMT_NB_NF:
		break;
	case SND_SOC_DAIFMT_IB_NF:
		iface |= RT5628_SDP_BCLK_INV;
		break;
	default:
		return -EINVAL;
	}

	return snd_soc_component_write(component, RT5628_AUDIO_DATA_CTRL, iface);
}

static int rt5628_hw_params(struct snd_pcm_substream *substream,
			    struct snd_pcm_hw_params *params,
			    struct snd_soc_dai *dai)
{
	struct snd_soc_component *component = dai->component;
	unsigned int width = snd_pcm_format_physical_width(params_format(params));
	unsigned int bclk = params_rate(params) * width * params_channels(params);
	unsigned int data_len;
	unsigned int i;

	switch (params_format(params)) {
	case SNDRV_PCM_FORMAT_S16_LE:
		data_len = 0;
		break;
	case SNDRV_PCM_FORMAT_S32_LE:
		data_len = RT5628_SDP_DL_24;	/* vendor: top 24 bits of 32 */
		break;
	default:
		return -EINVAL;
	}

	for (i = 0; i < ARRAY_SIZE(rt5628_bclk_pll); i++)
		if (rt5628_bclk_pll[i].bclk == bclk &&
		    rt5628_bclk_pll[i].sysclk == 512 * params_rate(params))
			break;
	if (i == ARRAY_SIZE(rt5628_bclk_pll)) {
		dev_err(component->dev, "no PLL setting for BCLK %u\n", bclk);
		return -EINVAL;
	}

	snd_soc_component_update_bits(component, RT5628_AUDIO_DATA_CTRL, 0x000c,
				      data_len);
	/* Same order as the vendor rt5628_set_dai_pll() slave branch. */
	snd_soc_component_write(component, RT5628_GLOBAL_CLK_CTRL,
				RT5628_PLL_FROM_BCLK);
	snd_soc_component_write(component, RT5628_PLL_CTRL, rt5628_bclk_pll[i].pll);
	snd_soc_component_update_bits(component, RT5628_PWR_MANAG_ADD2,
				      RT5628_PWR2_PLL, RT5628_PWR2_PLL);
	snd_soc_component_update_bits(component, RT5628_GLOBAL_CLK_CTRL,
				      RT5628_SYSCLK_FROM_PLL, RT5628_SYSCLK_FROM_PLL);
	snd_soc_component_write(component, RT5628_DAC_CLK_CTRL, RT5628_DAC_CLK_512FS);

	dev_dbg(component->dev, "rate %u width %u bclk %u pll 0x%04x\n",
		params_rate(params), width, bclk, rt5628_bclk_pll[i].pll);
	return 0;
}

static int rt5628_set_bias_level(struct snd_soc_component *component,
				 enum snd_soc_bias_level level)
{
	/* Vendor: only the OFF level changes registers. */
	if (level == SND_SOC_BIAS_OFF) {
		snd_soc_component_update_bits(component, RT5628_HP_OUT_VOL,
					      RT5628_HP_MUTE_LR, RT5628_HP_MUTE_LR);
		snd_soc_component_update_bits(component, RT5628_PWR_MANAG_ADD3, 0x8600, 0);
		snd_soc_component_update_bits(component, RT5628_PWR_MANAG_ADD2, 0x7ff8, 0);
		snd_soc_component_update_bits(component, RT5628_PWR_MANAG_ADD1, 0x0100, 0);
	}
	return 0;
}

static int rt5628_component_probe(struct snd_soc_component *component)
{
	struct rt5628 *rt5628 = snd_soc_component_get_drvdata(component);
	int ret;

	/* Vendor order: depop, init registers, then bias off. */
	rt5628_depop(component);
	ret = regmap_multi_reg_write(rt5628->regmap, rt5628_init_seq,
				     ARRAY_SIZE(rt5628_init_seq));
	if (ret)
		return ret;
	snd_soc_component_update_bits(component, RT5628_HP_OUT_VOL, 0x1f1f,
				      RT5628_HP_VOL_DEFAULT);
	return rt5628_set_bias_level(component, SND_SOC_BIAS_OFF);
}

static const struct snd_soc_dai_ops rt5628_dai_ops = {
	.hw_params = rt5628_hw_params,
	.set_fmt = rt5628_set_dai_fmt,
};

static struct snd_soc_dai_driver rt5628_dai = {
	.name = "rt5628-aif1",
	.playback = {
		.stream_name = "AIF1 Playback",
		.channels_min = 2,
		.channels_max = 2,
		.rates = SNDRV_PCM_RATE_44100 | SNDRV_PCM_RATE_48000,
		.formats = SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S32_LE,
	},
	.ops = &rt5628_dai_ops,
};

static const struct snd_soc_component_driver rt5628_component = {
	.probe = rt5628_component_probe,
	.set_bias_level = rt5628_set_bias_level,
	.controls = rt5628_controls,
	.num_controls = ARRAY_SIZE(rt5628_controls),
	.dapm_widgets = rt5628_widgets,
	.num_dapm_widgets = ARRAY_SIZE(rt5628_widgets),
	.dapm_routes = rt5628_routes,
	.num_dapm_routes = ARRAY_SIZE(rt5628_routes),
	.endianness = 1,
};

static bool rt5628_volatile_reg(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case RT5628_RESET:
	case RT5628_HID_CTRL_INDEX:
	case RT5628_HID_CTRL_DATA:
	case RT5628_VENDOR_ID1:
	case RT5628_VENDOR_ID2:
		return true;
	default:
		return false;
	}
}

static bool rt5628_readable_reg(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case RT5628_RESET:
	case RT5628_HP_OUT_VOL:
	case RT5628_STEREO_DAC_VOL:
	case RT5628_SOFT_VOL_CTRL_TIME:
	case RT5628_OUTPUT_MIXER_CTRL:
	case RT5628_AUDIO_DATA_CTRL:
	case RT5628_DAC_CLK_CTRL:
	case RT5628_PWR_MANAG_ADD1:
	case RT5628_PWR_MANAG_ADD2:
	case RT5628_PWR_MANAG_ADD3:
	case RT5628_GEN_CTRL:
	case RT5628_GLOBAL_CLK_CTRL:
	case RT5628_PLL_CTRL:
	case RT5628_GPIO_PIN_CONFIG:
	case RT5628_GPIO_OUTPUT_PIN_CTRL:
	case RT5628_MISC1_CTRL:
	case RT5628_MISC2_CTRL:
	case RT5628_AVC_CTRL:
	case RT5628_HID_CTRL_INDEX:
	case RT5628_HID_CTRL_DATA:
	case RT5628_VENDOR_ID1:
	case RT5628_VENDOR_ID2:
		return true;
	default:
		return false;
	}
}

/*
 * No reg_defaults: the cache is filled from the hardware after the reset
 * write in probe, so it never holds values the chip does not have.
 */
static const struct regmap_config rt5628_regmap = {
	.reg_bits = 8,
	.val_bits = 16,
	.reg_stride = 2,
	.max_register = RT5628_VENDOR_ID2,
	.use_single_read = true,
	.use_single_write = true,
	.volatile_reg = rt5628_volatile_reg,
	.readable_reg = rt5628_readable_reg,
	.cache_type = REGCACHE_MAPLE,
};

static void rt5628_amp_off(void *data)
{
	rt5628_amp_set(data, false);
}

static int rt5628_i2c_probe(struct i2c_client *i2c)
{
	struct device *dev = &i2c->dev;
	struct rt5628 *rt5628;
	unsigned int id;
	int ret;

	rt5628 = devm_kzalloc(dev, sizeof(*rt5628), GFP_KERNEL);
	if (!rt5628)
		return -ENOMEM;
	i2c_set_clientdata(i2c, rt5628);

	/* Request the amplifier lines in the safe state: shut down and muted. */
	rt5628->amp_enable = devm_gpiod_get(dev, "amp-enable", GPIOD_OUT_LOW);
	if (IS_ERR(rt5628->amp_enable))
		return dev_err_probe(dev, PTR_ERR(rt5628->amp_enable), "amp-enable\n");
	rt5628->amp_mute = devm_gpiod_get(dev, "amp-mute", GPIOD_OUT_HIGH);
	if (IS_ERR(rt5628->amp_mute))
		return dev_err_probe(dev, PTR_ERR(rt5628->amp_mute), "amp-mute\n");
	ret = devm_add_action_or_reset(dev, rt5628_amp_off, rt5628);
	if (ret)
		return ret;

	rt5628->regmap = devm_regmap_init_i2c(i2c, &rt5628_regmap);
	if (IS_ERR(rt5628->regmap))
		return PTR_ERR(rt5628->regmap);

	ret = regmap_read(rt5628->regmap, RT5628_VENDOR_ID1, &id);
	if (ret)
		return dev_err_probe(dev, ret, "cannot read vendor ID\n");
	if (id != 0x10ec)
		return dev_err_probe(dev, -ENODEV, "vendor ID 0x%04x is not RT5628\n", id);

	/* Vendor: reset, then main bias and VREF on. */
	regmap_write(rt5628->regmap, RT5628_RESET, 0);
	regmap_write(rt5628->regmap, RT5628_PWR_MANAG_ADD3, RT5628_PWR3_MAIN_BIAS);
	regmap_write(rt5628->regmap, RT5628_PWR_MANAG_ADD2, RT5628_PWR2_VREF);

	return devm_snd_soc_register_component(dev, &rt5628_component, &rt5628_dai, 1);
}

static const struct i2c_device_id rt5628_i2c_id[] = {
	{ "hg100-rt5628" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, rt5628_i2c_id);

static struct i2c_driver rt5628_i2c_driver = {
	.driver = {
		.name = "hg100-rt5628",
	},
	.probe = rt5628_i2c_probe,
	.id_table = rt5628_i2c_id,
};
module_i2c_driver(rt5628_i2c_driver);

MODULE_DESCRIPTION("RT5628 codec and ALC1304 amplifier for NCP-HG100 (prototype)");
MODULE_LICENSE("GPL");
