// SPDX-License-Identifier: GPL-2.0-only
/*
 * IPQ4019 I2S0 playback (ADSS + STEREO0 + MBOX0 DMA) for NCP-HG100.
 *
 * Ported from the Sony NCP-HG100 GPL release (QSDK linux-4.4
 * sound/soc/qcom/ipq/ipq-{adss,stereo,mbox,cpu-dai,pcm-i2s}.c,
 * Copyright (c) 2015-2017 The Linux Foundation).
 *
 * Prototype scope and differences from the vendor code:
 *  - I2S0 playback only, merged into one driver (ADSS, STEREO0, MBOX0, CPU DAI
 *    and PCM). The sound card is registered by hg100-card.
 *  - The descriptor ring is always owned by the DMA engine (the vendor
 *    "mmap" path); the interrupt handler hands completed descriptors back.
 *  - The period is fixed to 4032 bytes (the descriptor length field is 12
 *    bits wide; the vendor used the same value).
 *  - Clocks are enabled once in hw_params and disabled in hw_free (the vendor
 *    enabled them on every hw_params call without disabling).
 *  - The wait for the last descriptor after DMA stop is done in hw_free with
 *    msleep() instead of mdelay() in the atomic trigger callback.
 */

#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/seq_file.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

/* ADSS global registers (base 0x07700000) */
#define ADSS_GLB_CHIP_CTRL_I2S_REG	0x10
#define GLB_CHIP_CTRL_I2S_INTERFACE_EN	BIT(0)
#define ADSS_GLB_I2S_RST_REG		0x14
#define GLB_I2S_RESET_VAL_4019		0xf
#define ADSS_GLB_CLK_I2S_CTRL_REG	0x18
#define GLB_CLK_I2S_CTRL_TX_BCLK_OE	BIT(28)
#define GLB_CLK_I2S_CTRL_TX_MCLK_OE	BIT(17)
#define ADSS_GLB_AUDIO_MODE_REG		0x30
#define GLB_AUDIO_MODE_XMIT_TDM		BIT(0)
#define GLB_AUDIO_MODE_I2S0_TXD_OE	GENMASK(6, 4)
#define GLB_AUDIO_MODE_I2S0_FS_OE	BIT(7)
#define GLB_AUDIO_MODE_B1K		BIT(28)

/* MBOX registers (MBOX0 base 0x07708000) */
#define MBOX_DMA_POLICY_REG		0x10
#define MBOX_DMA_POLICY_SW_RESET	BIT(31)
#define MBOX_DMA_POLICY_RX_INT_TYPE	BIT(16)
#define MBOX_DMA_POLICY_SRAM_AC_MASK	GENMASK(15, 12)
#define MBOX_DMA_RX_DESC_BASE_REG	0x18
#define MBOX_DMA_RX_CONTROL_REG		0x1c
#define MBOX_DMA_CONTROL_STOP		BIT(0)
#define MBOX_DMA_CONTROL_START		BIT(1)
#define MBOX_INT_STATUS_REG		0x44
#define MBOX_INT_RX_UNDERFLOW		BIT(4)
#define MBOX_INT_RX_DMA_COMPLETE	BIT(10)
#define MBOX_INT_RX_FIFO_UNDERFLOW	BIT(12)
#define MBOX_INT_ENABLE_REG		0x4c
#define MBOX_FIFO_RESET_REG		0x58
#define MBOX_FIFO_RESET_TX_INIT		BIT(0)
#define MBOX_ADDR_MASK			GENMASK(27, 0)

/* STEREO registers (STEREO0 base 0x07709000) */
#define STEREO_CONFIG_REG		0x0
#define STEREO_CONFIG_ENABLE		BIT(21)
#define STEREO_CONFIG_MIC_RESET		BIT(20)
#define STEREO_CONFIG_RESET		BIT(19)
#define STEREO_CONFIG_MIC_WORD_SIZE_32	BIT(16)
#define STEREO_CONFIG_STEREO_MONO_MASK	GENMASK(15, 14)
#define STEREO_CONFIG_DATA_WORD_SIZE	GENMASK(13, 12)
#define STEREO_CONFIG_I2S_WORD_SIZE_32	BIT(11)
#define STEREO_CONFIG_MASTER		BIT(8)

/* MBOX descriptor: 3 control words + 36 SPDIF channel status words */
#define MBOX_DESC_SIZE			(39 * sizeof(u32))
#define DESC_CTRL_OWN			BIT(31)
#define DESC_CTRL_EI			BIT(25)
#define DESC_CTRL_SIZE			GENMASK(23, 12)
#define DESC_CTRL_LENGTH		GENMASK(11, 0)

#define HG100_PERIOD_BYTES		4032
#define HG100_PERIODS_MIN		10	/* vendor MBOX_MIN_DESC_NUM */
#define HG100_PERIODS_MAX		32
#define HG100_BUFFER_BYTES_MAX		(HG100_PERIOD_BYTES * HG100_PERIODS_MAX)
#define HG100_DESC_AREA_BYTES		(MBOX_DESC_SIZE * HG100_PERIODS_MAX)
#define HG100_DMA_AREA_BYTES		(HG100_BUFFER_BYTES_MAX + HG100_DESC_AREA_BYTES)
#define MCLK_MULTI			4	/* vendor: MCLK = 4 x BCLK */


struct hg100_i2s {
	struct device *dev;
	void __iomem *adss;
	void __iomem *mbox;
	void __iomem *stereo;
	struct clk *tx_bclk;
	struct clk *tx_mclk;
	bool clocks_on;
	spinlock_t lock;		/* ADSS register read-modify-write and DMA state */

	/*
	 * DMA area: audio buffer followed by the descriptor ring. It is kept
	 * out of substream->dma_buffer so that the ALSA core does not free it.
	 */
	struct snd_dma_buffer dma_buf;
	void *dma_area;
	dma_addr_t dma_addr;
	u32 *desc;
	dma_addr_t desc_addr;

	struct snd_pcm_substream *substream;
	unsigned int periods;
	unsigned int next_desc;		/* next descriptor the hardware completes */
	unsigned int stop_wait_ms;

	/* statistics for debugfs */
	unsigned long irq_count;
	unsigned long complete_count;
	unsigned long underflow_count;

};

static struct hg100_i2s *hg100_from_dev(struct device *dev)
{
	return dev_get_drvdata(dev);
}

static void hg100_update_bits(struct hg100_i2s *i2s, void __iomem *reg,
			      u32 mask, u32 val)
{
	unsigned long flags;
	u32 cfg;

	spin_lock_irqsave(&i2s->lock, flags);
	cfg = readl(reg);
	cfg = (cfg & ~mask) | (val & mask);
	writel(cfg, reg);
	spin_unlock_irqrestore(&i2s->lock, flags);
}

/* ------------------------------------------------------------ ADSS --- */

static void hg100_adss_init(struct hg100_i2s *i2s)
{
	/* Same order as the vendor ipq_audio_adss_init(). */
	writel(GLB_I2S_RESET_VAL_4019, i2s->adss + ADSS_GLB_I2S_RST_REG);
	mdelay(5);
	writel(0, i2s->adss + ADSS_GLB_I2S_RST_REG);
	mdelay(5);

	hg100_update_bits(i2s, i2s->adss + ADSS_GLB_CHIP_CTRL_I2S_REG,
			  GLB_CHIP_CTRL_I2S_INTERFACE_EN,
			  GLB_CHIP_CTRL_I2S_INTERFACE_EN);
	/* The vendor waits 5 ms for the I2S block to settle. */
	mdelay(5);

	hg100_update_bits(i2s, i2s->adss + ADSS_GLB_AUDIO_MODE_REG,
			  GLB_AUDIO_MODE_B1K, GLB_AUDIO_MODE_B1K);
}

static void hg100_adss_disable(void *data)
{
	struct hg100_i2s *i2s = data;

	hg100_update_bits(i2s, i2s->adss + ADSS_GLB_CHIP_CTRL_I2S_REG,
			  GLB_CHIP_CTRL_I2S_INTERFACE_EN, 0);
}

/* ----------------------------------------------------------- MBOX --- */

static void hg100_mbox_form_ring(struct hg100_i2s *i2s, unsigned int periods)
{
	unsigned int i;

	for (i = 0; i < periods; i++) {
		u32 *d = i2s->desc + i * (MBOX_DESC_SIZE / sizeof(u32));

		memset(d, 0, MBOX_DESC_SIZE);
		/* Every descriptor starts owned by the DMA engine. */
		d[0] = DESC_CTRL_OWN | DESC_CTRL_EI |
		       FIELD_PREP(DESC_CTRL_SIZE, HG100_PERIOD_BYTES) |
		       FIELD_PREP(DESC_CTRL_LENGTH, HG100_PERIOD_BYTES);
		d[1] = (i2s->dma_addr + i * HG100_PERIOD_BYTES) & MBOX_ADDR_MASK;
		d[2] = i2s->desc_addr + ((i + 1) % periods) * MBOX_DESC_SIZE;
	}
	i2s->periods = periods;
	i2s->next_desc = 0;
	/* The descriptors live in coherent memory; order before DMA start. */
	wmb();
}

static void hg100_mbox_prepare(struct hg100_i2s *i2s)
{
	u32 policy;

	writel(MBOX_DMA_CONTROL_STOP, i2s->mbox + MBOX_DMA_RX_CONTROL_REG);

	policy = readl(i2s->mbox + MBOX_DMA_POLICY_REG);
	writel(policy | MBOX_DMA_POLICY_SW_RESET, i2s->mbox + MBOX_DMA_POLICY_REG);
	writel(policy & ~MBOX_DMA_POLICY_SW_RESET, i2s->mbox + MBOX_DMA_POLICY_REG);

	/*
	 * Playback uses the RX side of the DMA engine. Bits 31:28 of the
	 * descriptor and buffer addresses come from the SRAM_AC field.
	 */
	policy = readl(i2s->mbox + MBOX_DMA_POLICY_REG);
	policy &= ~MBOX_DMA_POLICY_SRAM_AC_MASK;
	policy |= MBOX_DMA_POLICY_RX_INT_TYPE |
		  FIELD_PREP(MBOX_DMA_POLICY_SRAM_AC_MASK, i2s->desc_addr >> 28);
	writel(policy, i2s->mbox + MBOX_DMA_POLICY_REG);
	writel(i2s->desc_addr & MBOX_ADDR_MASK,
	       i2s->mbox + MBOX_DMA_RX_DESC_BASE_REG);

	writel(readl(i2s->mbox + MBOX_INT_ENABLE_REG) | MBOX_INT_RX_DMA_COMPLETE,
	       i2s->mbox + MBOX_INT_ENABLE_REG);
}

static irqreturn_t hg100_mbox_irq(int irq, void *data)
{
	struct hg100_i2s *i2s = data;
	struct snd_pcm_substream *substream = NULL;
	u32 status, handled = 0;
	unsigned long flags;

	status = readl(i2s->mbox + MBOX_INT_STATUS_REG);

	spin_lock_irqsave(&i2s->lock, flags);
	i2s->irq_count++;
	if (status & (MBOX_INT_RX_UNDERFLOW | MBOX_INT_RX_FIFO_UNDERFLOW)) {
		handled |= status & (MBOX_INT_RX_UNDERFLOW |
				     MBOX_INT_RX_FIFO_UNDERFLOW);
		i2s->underflow_count++;
	}
	if (status & MBOX_INT_RX_DMA_COMPLETE) {
		handled |= MBOX_INT_RX_DMA_COMPLETE;
		/* Give every completed descriptor back to the hardware. */
		while (i2s->periods) {
			u32 *d = i2s->desc + i2s->next_desc *
				 (MBOX_DESC_SIZE / sizeof(u32));
			u32 ctrl = READ_ONCE(d[0]);

			if (ctrl & DESC_CTRL_OWN)
				break;
			WRITE_ONCE(d[0], ctrl | DESC_CTRL_OWN | DESC_CTRL_EI);
			i2s->next_desc = (i2s->next_desc + 1) % i2s->periods;
			i2s->complete_count++;
		}
		substream = i2s->substream;
	}
	spin_unlock_irqrestore(&i2s->lock, flags);

	if (!handled)
		return IRQ_NONE;

	/* IPQ4019: acknowledge by writing the status with handled bits cleared. */
	writel(status & ~handled, i2s->mbox + MBOX_INT_STATUS_REG);

	if (substream)
		snd_pcm_period_elapsed(substream);
	return IRQ_HANDLED;
}

/* ------------------------------------------------------------- PCM --- */

static const struct snd_pcm_hardware hg100_pcm_hardware = {
	.info = SNDRV_PCM_INFO_MMAP | SNDRV_PCM_INFO_MMAP_VALID |
		SNDRV_PCM_INFO_INTERLEAVED | SNDRV_PCM_INFO_BLOCK_TRANSFER,
	.formats = SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S32_LE,
	.channels_min = 2,
	.channels_max = 2,
	.buffer_bytes_max = HG100_BUFFER_BYTES_MAX,
	.period_bytes_min = HG100_PERIOD_BYTES,
	.period_bytes_max = HG100_PERIOD_BYTES,
	.periods_min = HG100_PERIODS_MIN,
	.periods_max = HG100_PERIODS_MAX,
};

static int hg100_pcm_open(struct snd_soc_component *component,
			  struct snd_pcm_substream *substream)
{
	int ret;

	ret = snd_soc_set_runtime_hwparams(substream, &hg100_pcm_hardware);
	if (ret)
		return ret;
	return snd_pcm_hw_constraint_integer(substream->runtime,
					     SNDRV_PCM_HW_PARAM_PERIODS);
}

static int hg100_pcm_hw_params(struct snd_soc_component *component,
			       struct snd_pcm_substream *substream,
			       struct snd_pcm_hw_params *params)
{
	struct hg100_i2s *i2s = hg100_from_dev(component->dev);
	struct snd_pcm_runtime *runtime = substream->runtime;

	snd_pcm_set_runtime_buffer(substream, &i2s->dma_buf);
	runtime->dma_bytes = params_buffer_bytes(params);

	/* Time for the DMA to finish one descriptor after a stop request. */
	i2s->stop_wait_ms = DIV_ROUND_UP(HG100_PERIOD_BYTES * 1000,
					 params_rate(params) *
					 snd_pcm_format_physical_width(params_format(params)) / 8 *
					 params_channels(params));
	return 0;
}

static int hg100_pcm_hw_free(struct snd_soc_component *component,
			     struct snd_pcm_substream *substream)
{
	struct hg100_i2s *i2s = hg100_from_dev(component->dev);

	/* Let the DMA finish the descriptor it was working on (vendor note). */
	msleep(i2s->stop_wait_ms);
	writel(readl(i2s->mbox + MBOX_INT_ENABLE_REG) & ~MBOX_INT_RX_DMA_COMPLETE,
	       i2s->mbox + MBOX_INT_ENABLE_REG);
	snd_pcm_set_runtime_buffer(substream, NULL);
	return 0;
}

static int hg100_pcm_prepare(struct snd_soc_component *component,
			     struct snd_pcm_substream *substream)
{
	struct hg100_i2s *i2s = hg100_from_dev(component->dev);
	struct snd_pcm_runtime *runtime = substream->runtime;
	unsigned long flags;

	spin_lock_irqsave(&i2s->lock, flags);
	i2s->substream = NULL;
	spin_unlock_irqrestore(&i2s->lock, flags);

	hg100_mbox_form_ring(i2s, runtime->periods);
	hg100_mbox_prepare(i2s);

	spin_lock_irqsave(&i2s->lock, flags);
	i2s->substream = substream;
	spin_unlock_irqrestore(&i2s->lock, flags);
	return 0;
}

static int hg100_pcm_trigger(struct snd_soc_component *component,
			     struct snd_pcm_substream *substream, int cmd)
{
	struct hg100_i2s *i2s = hg100_from_dev(component->dev);

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
		hg100_update_bits(i2s, i2s->stereo + STEREO_CONFIG_REG,
				  STEREO_CONFIG_ENABLE, STEREO_CONFIG_ENABLE);
		writel(MBOX_DMA_CONTROL_START, i2s->mbox + MBOX_DMA_RX_CONTROL_REG);
		return 0;
	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
		hg100_update_bits(i2s, i2s->stereo + STEREO_CONFIG_REG,
				  STEREO_CONFIG_ENABLE, 0);
		writel(MBOX_DMA_CONTROL_STOP, i2s->mbox + MBOX_DMA_RX_CONTROL_REG);
		return 0;
	default:
		return -EINVAL;
	}
}

static snd_pcm_uframes_t hg100_pcm_pointer(struct snd_soc_component *component,
					   struct snd_pcm_substream *substream)
{
	struct hg100_i2s *i2s = hg100_from_dev(component->dev);
	unsigned int next_desc;
	unsigned long flags;

	spin_lock_irqsave(&i2s->lock, flags);
	next_desc = i2s->next_desc;
	spin_unlock_irqrestore(&i2s->lock, flags);

	return bytes_to_frames(substream->runtime, next_desc * HG100_PERIOD_BYTES);
}

static int hg100_pcm_close(struct snd_soc_component *component,
			   struct snd_pcm_substream *substream)
{
	struct hg100_i2s *i2s = hg100_from_dev(component->dev);
	unsigned long flags;

	spin_lock_irqsave(&i2s->lock, flags);
	i2s->substream = NULL;
	i2s->periods = 0;
	spin_unlock_irqrestore(&i2s->lock, flags);
	return 0;
}

static int hg100_pcm_mmap(struct snd_soc_component *component,
			  struct snd_pcm_substream *substream,
			  struct vm_area_struct *vma)
{
	struct snd_pcm_runtime *runtime = substream->runtime;

	return dma_mmap_coherent(component->dev, vma, runtime->dma_area,
				 runtime->dma_addr, runtime->dma_bytes);
}

static int hg100_pcm_construct(struct snd_soc_component *component,
			       struct snd_soc_pcm_runtime *rtd)
{
	struct hg100_i2s *i2s = hg100_from_dev(component->dev);
	struct snd_pcm_substream *substream =
		rtd->pcm->streams[SNDRV_PCM_STREAM_PLAYBACK].substream;
	struct snd_dma_buffer *buf = &i2s->dma_buf;

	if (!substream)
		return 0;

	/*
	 * The descriptor ring and the buffers must share address bits 31:28
	 * (one SRAM_AC field), so allocate them together, like the vendor.
	 */
	i2s->dma_area = dma_alloc_coherent(i2s->dev, HG100_DMA_AREA_BYTES,
					   &i2s->dma_addr, GFP_KERNEL);
	if (!i2s->dma_area)
		return -ENOMEM;
	if ((i2s->dma_addr >> 28) !=
	    ((i2s->dma_addr + HG100_DMA_AREA_BYTES - 1) >> 28)) {
		dev_err(i2s->dev, "DMA area %pad crosses a 256 MB boundary\n",
			&i2s->dma_addr);
		dma_free_coherent(i2s->dev, HG100_DMA_AREA_BYTES, i2s->dma_area,
				  i2s->dma_addr);
		i2s->dma_area = NULL;
		return -ENOMEM;
	}
	i2s->desc = i2s->dma_area + HG100_BUFFER_BYTES_MAX;
	i2s->desc_addr = i2s->dma_addr + HG100_BUFFER_BYTES_MAX;

	buf->dev.type = SNDRV_DMA_TYPE_DEV;
	buf->dev.dev = i2s->dev;
	buf->area = i2s->dma_area;
	buf->addr = i2s->dma_addr;
	buf->bytes = HG100_BUFFER_BYTES_MAX;
	dev_info(i2s->dev, "DMA area %zu bytes at %pad\n",
		 (size_t)HG100_DMA_AREA_BYTES, &i2s->dma_addr);
	return 0;
}

static void hg100_pcm_destruct(struct snd_soc_component *component,
			       struct snd_pcm *pcm)
{
	struct hg100_i2s *i2s = hg100_from_dev(component->dev);

	if (!i2s->dma_area)
		return;
	dma_free_coherent(i2s->dev, HG100_DMA_AREA_BYTES, i2s->dma_area,
			  i2s->dma_addr);
	i2s->dma_area = NULL;
}

static const struct snd_soc_component_driver hg100_i2s_component = {
	.name = "hg100-i2s",
	.open = hg100_pcm_open,
	.close = hg100_pcm_close,
	.hw_params = hg100_pcm_hw_params,
	.hw_free = hg100_pcm_hw_free,
	.prepare = hg100_pcm_prepare,
	.trigger = hg100_pcm_trigger,
	.pointer = hg100_pcm_pointer,
	.mmap = hg100_pcm_mmap,
	.pcm_construct = hg100_pcm_construct,
	.pcm_destruct = hg100_pcm_destruct,
};

/* --------------------------------------------------------- CPU DAI --- */

static int hg100_dai_startup(struct snd_pcm_substream *substream,
			     struct snd_soc_dai *dai)
{
	struct hg100_i2s *i2s = hg100_from_dev(dai->dev);

	hg100_update_bits(i2s, i2s->adss + ADSS_GLB_AUDIO_MODE_REG,
			  GLB_AUDIO_MODE_I2S0_TXD_OE | GLB_AUDIO_MODE_I2S0_FS_OE |
			  GLB_AUDIO_MODE_XMIT_TDM,
			  GLB_AUDIO_MODE_I2S0_TXD_OE | GLB_AUDIO_MODE_I2S0_FS_OE);
	return 0;
}

static void hg100_dai_shutdown(struct snd_pcm_substream *substream,
			       struct snd_soc_dai *dai)
{
	struct hg100_i2s *i2s = hg100_from_dev(dai->dev);

	hg100_update_bits(i2s, i2s->adss + ADSS_GLB_AUDIO_MODE_REG,
			  GLB_AUDIO_MODE_I2S0_TXD_OE | GLB_AUDIO_MODE_I2S0_FS_OE, 0);
}

static int hg100_dai_hw_params(struct snd_pcm_substream *substream,
			       struct snd_pcm_hw_params *params,
			       struct snd_soc_dai *dai)
{
	struct hg100_i2s *i2s = hg100_from_dev(dai->dev);
	unsigned int width = snd_pcm_format_physical_width(params_format(params));
	unsigned long bclk = params_rate(params) * width * params_channels(params);
	unsigned long mclk = bclk * MCLK_MULTI;
	u32 word_size;
	int ret;

	switch (params_format(params)) {
	case SNDRV_PCM_FORMAT_S16_LE:
		word_size = FIELD_PREP(STEREO_CONFIG_DATA_WORD_SIZE, 1);
		break;
	case SNDRV_PCM_FORMAT_S32_LE:
		word_size = FIELD_PREP(STEREO_CONFIG_DATA_WORD_SIZE, 3) |
			    STEREO_CONFIG_I2S_WORD_SIZE_32 |
			    STEREO_CONFIG_MIC_WORD_SIZE_32;
		break;
	default:
		return -EINVAL;
	}

	/* Sequence follows the vendor ipq_audio_hw_params(). */
	hg100_update_bits(i2s, i2s->adss + ADSS_GLB_CLK_I2S_CTRL_REG,
			  GLB_CLK_I2S_CTRL_TX_BCLK_OE | GLB_CLK_I2S_CTRL_TX_MCLK_OE,
			  GLB_CLK_I2S_CTRL_TX_BCLK_OE | GLB_CLK_I2S_CTRL_TX_MCLK_OE);
	hg100_update_bits(i2s, i2s->stereo + STEREO_CONFIG_REG,
			  STEREO_CONFIG_MASTER | STEREO_CONFIG_STEREO_MONO_MASK |
			  STEREO_CONFIG_DATA_WORD_SIZE |
			  STEREO_CONFIG_I2S_WORD_SIZE_32 |
			  STEREO_CONFIG_MIC_WORD_SIZE_32,
			  STEREO_CONFIG_MASTER | word_size);

	hg100_update_bits(i2s, i2s->stereo + STEREO_CONFIG_REG,
			  STEREO_CONFIG_ENABLE | STEREO_CONFIG_RESET |
			  STEREO_CONFIG_MIC_RESET,
			  STEREO_CONFIG_RESET | STEREO_CONFIG_MIC_RESET);
	msleep(5);
	writel(MBOX_FIFO_RESET_TX_INIT, i2s->mbox + MBOX_FIFO_RESET_REG);
	hg100_update_bits(i2s, i2s->stereo + STEREO_CONFIG_REG,
			  STEREO_CONFIG_RESET | STEREO_CONFIG_MIC_RESET, 0);

	ret = clk_set_rate(i2s->tx_mclk, mclk);
	if (!ret)
		ret = clk_set_rate(i2s->tx_bclk, bclk);
	if (ret) {
		dev_err(i2s->dev, "cannot set mclk %lu / bclk %lu: %d\n",
			mclk, bclk, ret);
		return ret;
	}
	if (!i2s->clocks_on) {
		ret = clk_prepare_enable(i2s->tx_mclk);
		if (ret)
			return ret;
		ret = clk_prepare_enable(i2s->tx_bclk);
		if (ret) {
			clk_disable_unprepare(i2s->tx_mclk);
			return ret;
		}
		i2s->clocks_on = true;
	}
	dev_dbg(i2s->dev, "rate %u width %u: bclk %lu mclk %lu\n",
		params_rate(params), width, clk_get_rate(i2s->tx_bclk),
		clk_get_rate(i2s->tx_mclk));
	return 0;
}

static int hg100_dai_hw_free(struct snd_pcm_substream *substream,
			     struct snd_soc_dai *dai)
{
	struct hg100_i2s *i2s = hg100_from_dev(dai->dev);

	if (i2s->clocks_on) {
		clk_disable_unprepare(i2s->tx_bclk);
		clk_disable_unprepare(i2s->tx_mclk);
		i2s->clocks_on = false;
	}
	return 0;
}

static int hg100_dai_set_fmt(struct snd_soc_dai *dai, unsigned int fmt)
{
	/* The SoC drives BCLK and FSYNC in standard I2S format. */
	if ((fmt & SND_SOC_DAIFMT_FORMAT_MASK) != SND_SOC_DAIFMT_I2S ||
	    (fmt & SND_SOC_DAIFMT_CLOCK_PROVIDER_MASK) != SND_SOC_DAIFMT_BP_FP ||
	    (fmt & SND_SOC_DAIFMT_INV_MASK) != SND_SOC_DAIFMT_NB_NF)
		return -EINVAL;
	return 0;
}

static const struct snd_soc_dai_ops hg100_dai_ops = {
	.startup = hg100_dai_startup,
	.shutdown = hg100_dai_shutdown,
	.hw_params = hg100_dai_hw_params,
	.hw_free = hg100_dai_hw_free,
	.set_fmt = hg100_dai_set_fmt,
};

#define HG100_RATES (SNDRV_PCM_RATE_16000 | SNDRV_PCM_RATE_22050 | \
		     SNDRV_PCM_RATE_32000 | SNDRV_PCM_RATE_44100 | \
		     SNDRV_PCM_RATE_48000 | SNDRV_PCM_RATE_88200 | \
		     SNDRV_PCM_RATE_96000)

static struct snd_soc_dai_driver hg100_dai = {
	.name = "hg100-i2s0",
	.playback = {
		.stream_name = "I2S0 Playback",
		.channels_min = 2,
		.channels_max = 2,
		.rates = HG100_RATES,
		.formats = SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S32_LE,
	},
	.ops = &hg100_dai_ops,
};

/* --------------------------------------------------------- debugfs --- */

static int hg100_regs_show(struct seq_file *s, void *data)
{
	struct hg100_i2s *i2s = hg100_from_dev(s->private);
	static const u32 adss_regs[] = { 0x10, 0x14, 0x18, 0x30 };
	static const u32 mbox_regs[] = { 0x08, 0x10, 0x18, 0x1c, 0x44, 0x4c, 0x58 };
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(adss_regs); i++)
		seq_printf(s, "adss   0x%02x: 0x%08x\n", adss_regs[i],
			   readl(i2s->adss + adss_regs[i]));
	for (i = 0; i < ARRAY_SIZE(mbox_regs); i++)
		seq_printf(s, "mbox0  0x%02x: 0x%08x\n", mbox_regs[i],
			   readl(i2s->mbox + mbox_regs[i]));
	seq_printf(s, "stereo 0x00: 0x%08x\n", readl(i2s->stereo + STEREO_CONFIG_REG));
	seq_printf(s, "irq=%lu completed=%lu underflow=%lu next_desc=%u periods=%u\n",
		   i2s->irq_count, i2s->complete_count, i2s->underflow_count,
		   i2s->next_desc, i2s->periods);
	return 0;
}

static void hg100_remove_debugfs(void *dir)
{
	debugfs_remove_recursive(dir);
}

/* ----------------------------------------------------------- probe --- */

static int hg100_i2s_probe(struct platform_device *pdev)
{
	static const char * const bus_clocks[] = {
		"audio_ahb", "audio_ahb_i2s0", "audio_mbox0", "audio_xo",
		"audio_sample",
	};
	struct device *dev = &pdev->dev;
	struct pinctrl_state *audio_pins;
	struct pinctrl *pinctrl;
	struct hg100_i2s *i2s;
	struct dentry *dir;
	unsigned int i;
	int irq, ret;

	i2s = devm_kzalloc(dev, sizeof(*i2s), GFP_KERNEL);
	if (!i2s)
		return -ENOMEM;
	i2s->dev = dev;
	spin_lock_init(&i2s->lock);
	platform_set_drvdata(pdev, i2s);

	i2s->adss = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(i2s->adss))
		return PTR_ERR(i2s->adss);
	i2s->mbox = devm_platform_ioremap_resource(pdev, 1);
	if (IS_ERR(i2s->mbox))
		return PTR_ERR(i2s->mbox);
	i2s->stereo = devm_platform_ioremap_resource(pdev, 2);
	if (IS_ERR(i2s->stereo))
		return PTR_ERR(i2s->stereo);
	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;

	for (i = 0; i < ARRAY_SIZE(bus_clocks); i++) {
		struct clk *clk = devm_clk_get_enabled(dev, bus_clocks[i]);

		if (IS_ERR(clk))
			return dev_err_probe(dev, PTR_ERR(clk), "clock %s\n",
					     bus_clocks[i]);
	}
	i2s->tx_bclk = devm_clk_get(dev, "audio_tx_bclk");
	if (IS_ERR(i2s->tx_bclk))
		return dev_err_probe(dev, PTR_ERR(i2s->tx_bclk), "tx bclk\n");
	i2s->tx_mclk = devm_clk_get(dev, "audio_tx_mclk");
	if (IS_ERR(i2s->tx_mclk))
		return dev_err_probe(dev, PTR_ERR(i2s->tx_mclk), "tx mclk\n");

	pinctrl = devm_pinctrl_get(dev);
	if (IS_ERR(pinctrl))
		return dev_err_probe(dev, PTR_ERR(pinctrl), "pinctrl\n");
	audio_pins = pinctrl_lookup_state(pinctrl, "audio");
	if (IS_ERR(audio_pins))
		return dev_err_probe(dev, PTR_ERR(audio_pins), "audio pins\n");

	ret = dma_coerce_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	hg100_adss_init(i2s);
	ret = devm_add_action_or_reset(dev, hg100_adss_disable, i2s);
	if (ret)
		return ret;

	writel(0, i2s->mbox + MBOX_INT_ENABLE_REG);
	ret = devm_request_irq(dev, irq, hg100_mbox_irq, 0, "hg100-mbox0", i2s);
	if (ret)
		return ret;

	ret = devm_snd_soc_register_component(dev, &hg100_i2s_component,
					      &hg100_dai, 1);
	if (ret)
		return ret;

	/*
	 * The vendor switched the pins after the card was registered; here the
	 * outputs stay disabled (GLB_AUDIO_MODE OE bits) until a stream starts.
	 */
	ret = pinctrl_select_state(pinctrl, audio_pins);
	if (ret)
		return dev_err_probe(dev, ret, "select audio pins\n");

	dir = debugfs_create_dir("hg100-i2s", NULL);
	debugfs_create_devm_seqfile(dev, "regs", dir, hg100_regs_show);
	ret = devm_add_action_or_reset(dev, hg100_remove_debugfs, dir);
	if (ret)
		return ret;

	dev_info(dev, "I2S0 playback ready (irq %d)\n", irq);
	return 0;
}

static struct platform_driver hg100_i2s_driver = {
	.probe = hg100_i2s_probe,
	.driver = {
		.name = "hg100-i2s",
	},
};
module_platform_driver(hg100_i2s_driver);

MODULE_DESCRIPTION("IPQ4019 I2S0 playback for NCP-HG100 (prototype)");
MODULE_LICENSE("GPL");
MODULE_ALIAS("platform:hg100-i2s");
