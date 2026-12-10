// SPDX-License-Identifier: GPL-2.0-only
/*
 * NCP-HG100 sound card: I2S0 of the IPQ4019 (hg100-i2s) to the RT5628 codec
 * (hg100-rt5628), the speaker path of the vendor machine driver
 * (sound/soc/qcom/ipq/ipq.c, "IPQ Media1").
 *
 * Unload this module first; it releases the codec and I2S modules.
 */

#include <linux/module.h>
#include <linux/platform_device.h>
#include <sound/soc.h>

static char *codec = "rt5628";
module_param(codec, charp, 0444);
MODULE_PARM_DESC(codec, "codec on I2S0: rt5628 (speaker) or dummy (no sound)");

/*
 * "Speaker Playback Volume" is 0..31 in 1.5 dB steps from -46.5 dB. The limit
 * keeps the speaker at or below a level that was checked by listening:
 * 19 = -18 dB (2026-12-02).
 */
static unsigned int speaker_max = 19;
module_param(speaker_max, uint, 0444);
MODULE_PARM_DESC(speaker_max, "highest Speaker Playback Volume step (0-31, 19 = -18 dB)");

struct hg100_card {
	struct snd_soc_card card;
	struct snd_soc_dai_link dai_link;
	struct snd_soc_dai_link_component cpu;
	struct snd_soc_dai_link_component codec;
};

static int hg100_card_late_probe(struct snd_soc_card *card)
{
	int ret;

	if (strcmp(codec, "rt5628"))
		return 0;
	ret = snd_soc_limit_volume(card, "Speaker Playback Volume", speaker_max);
	if (ret)
		dev_err(card->dev, "cannot limit speaker volume: %d\n", ret);
	return ret;
}

static int hg100_card_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct hg100_card *priv;

	if (speaker_max > 31)
		return dev_err_probe(dev, -EINVAL, "speaker_max %u > 31\n", speaker_max);

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->cpu.dai_name = "hg100-i2s0";
	if (!strcmp(codec, "rt5628")) {
		/* i2c-1 address 0x18 (vendor codec_name "rt5628.1-0018") */
		priv->codec.name = "hg100-rt5628.1-0018";
		priv->codec.dai_name = "rt5628-aif1";
	} else if (!strcmp(codec, "dummy")) {
		priv->codec.name = "snd-soc-dummy";
		priv->codec.dai_name = "snd-soc-dummy-dai";
	} else {
		return dev_err_probe(dev, -EINVAL, "unknown codec '%s'\n", codec);
	}

	priv->dai_link.name = "I2S0";
	priv->dai_link.stream_name = "I2S0";
	priv->dai_link.cpus = &priv->cpu;
	priv->dai_link.num_cpus = 1;
	priv->dai_link.codecs = &priv->codec;
	priv->dai_link.num_codecs = 1;
	/* From the codec's side (vendor CBS_CFS); ASoC flips it for the CPU DAI. */
	priv->dai_link.dai_fmt = SND_SOC_DAIFMT_I2S | SND_SOC_DAIFMT_NB_NF |
				 SND_SOC_DAIFMT_BC_FC;
	priv->dai_link.playback_only = 1;

	priv->card.name = "hg100";
	priv->card.owner = THIS_MODULE;
	priv->card.dev = dev;
	priv->card.dai_link = &priv->dai_link;
	priv->card.num_links = 1;
	priv->card.late_probe = hg100_card_late_probe;

	return devm_snd_soc_register_card(dev, &priv->card);
}

static struct platform_driver hg100_card_driver = {
	.probe = hg100_card_probe,
	.driver = {
		.name = "hg100-card",
	},
};
module_platform_driver(hg100_card_driver);

MODULE_DESCRIPTION("NCP-HG100 sound card (prototype)");
MODULE_LICENSE("GPL");
MODULE_ALIAS("platform:hg100-card");
