// SPDX-License-Identifier: GPL-2.0
/*
 * Passive AW88394 codec registration for Blackview BL8000, Linux 4.19.
 * DAI, reset and IRQ sequence adapted from AW883xx v1.2.0 aw883xx.c.
 * Copyright (c) 2021 MediaTek Inc.
 */

#include <linux/capability.h>
#include <linux/delay.h>
#include <linux/gpio.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/of_gpio.h>
#include <linux/pid.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/soc/mediatek/bl8000-display.h>
#include <sound/control.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#include "aw88394.h"

#define AW_ARM_MS	30000
#define AW_PLAY_MS	35000
#define AW_GUARD_MS	250

/* Called before requesting any line. Linux GPIO base numbers are dynamic. */
static int aw_gpio_number(struct device_node *np, const char *name, u32 line)
{
	struct of_phandle_args args;
	enum of_gpio_flags flags;
	bool valid;
	int ret;

	ret = of_parse_phandle_with_args(np, name, "#gpio-cells", 0, &args);
	if (ret)
		return ret;
	valid = of_device_is_compatible(args.np, "mediatek,mt6877-pinctrl") &&
		args.args_count == 2 && args.args[0] == line && !args.args[1];
	of_node_put(args.np);
	if (!valid)
		return -EINVAL;
	ret = of_get_named_gpio_flags(np, name, 0, &flags);
	if (ret < 0)
		return ret;
	return flags || !gpio_is_valid(ret) ? -EINVAL : ret;
}

static irqreturn_t aw_irq_thread(int irq, void *data)
{
	struct aw_pa *pa = data;

	/* No mutex here. The owner may be synchronizing free_irq(). */
	mod_delayed_work(system_highpri_wq, &pa->monitor, 0);
	return IRQ_HANDLED;
}

static int aw_request_pins(struct aw_pa *pa)
{
	struct device_node *np = pa->client->dev.of_node;
	int rst, intr, irq, ret;

	pa->state = BL_AW_PANEL;
	ret = bl8000_pa_panel_permit();
	if (ret)
		return ret;
	pa->state = BL_AW_PINS;
	rst = aw_gpio_number(np, "reset-gpio", 107);
	if (rst < 0)
		return rst;
	intr = aw_gpio_number(np, "irq-gpio", 19);
	if (intr < 0)
		return intr;
	ret = gpio_request_one(rst, GPIOF_OUT_INIT_LOW, "aw88394-reset");
	if (ret)
		return ret;
	pa->reset_gpio = rst;
	ret = gpio_request_one(intr, GPIOF_IN, "aw88394-irq");
	if (ret)
		return ret;
	pa->irq_gpio = intr;
	irq = gpio_to_irq(intr);
	if (irq <= 0)
		return irq ? irq : -ENXIO;
	ret = request_threaded_irq(irq, NULL, aw_irq_thread,
				   IRQF_TRIGGER_FALLING | IRQF_ONESHOT,
				   "aw88394", pa);
	if (ret)
		return ret;
	pa->irq = irq;
	usleep_range(1000, 1010);
	ret = gpio_direction_output(rst, 1);
	if (ret)
		return ret;
	usleep_range(1000, 1010);
	return 0;
}

/*
 * A failed session is latched until a new explicit arm. Preserve its code
 * through the later ALSA hw_free/shutdown pair. Never wait on a work item
 * that needs this mutex. An error goes straight to physical reset.
 */
static int aw_release_locked(struct aw_pa *pa, int error)
{
	bool live = pa->state == BL_AW_PLAYING;
	int ret = 0, reset;

	pa->dapm_ready = false;
	put_pid(pa->owner);
	pa->owner = NULL;
	if (pa->irq > 0) {
		free_irq(pa->irq, pa);
		pa->irq = 0;
	}
	cancel_delayed_work(&pa->monitor);
	if (gpio_is_valid(pa->irq_gpio)) {
		gpio_free(pa->irq_gpio);
		pa->irq_gpio = -1;
	}
	if (gpio_is_valid(pa->reset_gpio)) {
		if (!error && pa->identified && live)
			ret = aw88394_quiet(pa, true);
		reset = gpio_direction_output(pa->reset_gpio, 0);
		if (reset) {
			/* Keep exclusive ownership pending an explicit retry. */
			gpio_set_value_cansleep(pa->reset_gpio, 0);
			ret = reset;
		} else {
			usleep_range(1000, 1010);
			gpio_free(pa->reset_gpio);
			pa->reset_gpio = -1;
		}
	}
	pa->identified = false;
	pa->tx_enabled = false;
	aw88394_unload(pa);
	if (ret) {
		pa->state = BL_AW_SHUTDOWN;
		pa->error = ret;
	} else if (error) {
		pa->error = error;
	} else if (!pa->error) {
		pa->state = BL_AW_OFF;
	}
	return ret ? ret : error;
}

static int aw_health_locked(struct aw_pa *pa)
{
	int ret;

	if (pa->state != BL_AW_PLAYING)
		return pa->error ? pa->error : -EAGAIN;
	if (time_after_eq(jiffies, pa->deadline)) {
		pa->state = BL_AW_EXPIRED;
		return aw_release_locked(pa, -ETIMEDOUT);
	}
	ret = aw88394_check(pa);
	if (ret) {
		pa->state = BL_AW_MONITOR;
		return aw_release_locked(pa, ret);
	}
	return 0;
}

static int aw_deadline_locked(struct aw_pa *pa)
{
	if (pa->state != BL_AW_ARMED)
		return pa->error ? pa->error : -EACCES;
	if (time_before(jiffies, pa->deadline))
		return 0;
	pa->state = BL_AW_EXPIRED;
	return aw_release_locked(pa, -ETIMEDOUT);
}

static void aw_monitor_work(struct work_struct *work)
{
	struct aw_pa *pa = container_of(to_delayed_work(work),
					struct aw_pa, monitor);
	unsigned long now;

	mutex_lock(&pa->lock);
	if (pa->state == BL_AW_ARMED && !aw_deadline_locked(pa)) {
		now = jiffies;
		queue_delayed_work(system_highpri_wq, &pa->monitor,
				   time_before(now, pa->deadline) ?
				   pa->deadline - now : 0);
	} else if (pa->state == BL_AW_PLAYING && !aw_health_locked(pa)) {
		queue_delayed_work(system_highpri_wq, &pa->monitor,
				   msecs_to_jiffies(AW_GUARD_MS));
	}
	mutex_unlock(&pa->lock);
}

static int aw_arm_locked(struct aw_pa *pa)
{
	int ret;

	if (pa->removing || pa->suspended)
		return -ESHUTDOWN;
	if (pa->owner || pa->playback || pa->feedback || gpio_is_valid(pa->reset_gpio))
		return -EBUSY;
	pa->error = 0;
	ret = aw88394_load(pa);
	if (!ret)
		ret = aw_request_pins(pa);
	if (!ret)
		ret = aw88394_standby(pa);
	if (ret)
		return aw_release_locked(pa, ret);
	pa->owner = get_pid(task_tgid(current));
	pa->state = BL_AW_ARMED;
	pa->deadline = jiffies + msecs_to_jiffies(AW_ARM_MS);
	mod_delayed_work(system_highpri_wq, &pa->monitor,
			 msecs_to_jiffies(AW_ARM_MS));
	return 0;
}

/* In 4.19 digital_mute() on the backend runs before the frontend
 * DAPM stream event and its return value is ignored. Require the same
 * owner to connect the PA after PREPARE, with real clocks running. */
static int aw_connect_locked(struct aw_pa *pa)
{
	int ret;

	if (!pa->playback || !pa->dapm_ready || pa->owner != task_tgid(current))
		return -EACCES;
	ret = aw_deadline_locked(pa);
	if (ret)
		return ret;
	ret = aw88394_play(pa);
	if (ret)
		return aw_release_locked(pa, ret);
	pa->state = BL_AW_PLAYING;
	pa->deadline = jiffies + msecs_to_jiffies(AW_PLAY_MS);
	mod_delayed_work(system_highpri_wq, &pa->monitor, msecs_to_jiffies(AW_GUARD_MS));
	return aw_health_locked(pa);
}

static int aw_dai_fmt(struct snd_soc_dai *dai, unsigned int fmt)
{
	struct aw_pa *pa = snd_soc_dai_get_drvdata(dai);
	unsigned int mask = SND_SOC_DAIFMT_FORMAT_MASK | SND_SOC_DAIFMT_INV_MASK |
			    SND_SOC_DAIFMT_MASTER_MASK;

	if ((fmt & mask) != (SND_SOC_DAIFMT_I2S | SND_SOC_DAIFMT_NB_NF |
			     SND_SOC_DAIFMT_CBS_CFS))
		return -EINVAL;
	mutex_lock(&pa->lock);
	pa->format_set = true;
	mutex_unlock(&pa->lock);
	return 0;
}

static int aw_dai_clock(struct snd_soc_dai *dai, int id, unsigned int freq,
			int dir)
{
	/* Clocks are generated by the AFE. The PA locks to the I2S frame. */
	if (dir != SND_SOC_CLOCK_IN || freq != AW_RATE * 128)
		return -EINVAL;
	return 0;
}

static int aw_hw_params(struct snd_pcm_substream *sub,
			struct snd_pcm_hw_params *params,
			struct snd_soc_dai *dai)
{
	struct aw_pa *pa = snd_soc_dai_get_drvdata(dai);
	int ret;

	if (params_rate(params) != AW_RATE || params_channels(params) != 2 ||
	    params_format(params) != SNDRV_PCM_FORMAT_S32_LE)
		return -EINVAL;
	mutex_lock(&pa->lock);
	if (!pa->format_set || pa->owner != task_tgid(current)) {
		ret = -EINVAL;
	} else if (sub->stream == SNDRV_PCM_STREAM_PLAYBACK) {
		ret = aw_deadline_locked(pa);
		if (!ret && pa->playback && pa->playback != sub)
			ret = -EBUSY;
		if (!ret)
			pa->playback = sub;
	} else {
		ret = aw_health_locked(pa);
		if (!ret && pa->feedback && pa->feedback != sub)
			ret = -EBUSY;
		if (!ret)
			pa->feedback = sub;
	}
	mutex_unlock(&pa->lock);
	return ret;
}

static int aw_prepare(struct snd_pcm_substream *sub, struct snd_soc_dai *dai)
{
	struct aw_pa *pa = snd_soc_dai_get_drvdata(dai);
	int ret;

	mutex_lock(&pa->lock);
	if (sub == pa->playback && pa->state == BL_AW_ARMED)
		ret = aw_deadline_locked(pa);
	else if (sub == pa->playback || sub == pa->feedback)
		ret = aw_health_locked(pa);
	else
		ret = -EACCES;
	mutex_unlock(&pa->lock);
	return ret;
}

static int aw_set_feedback(struct aw_pa *pa, bool enable)
{
	int ret;

	if (!enable && !pa->tx_enabled)
		return 0;
	if (!pa->feedback || pa->state != BL_AW_PLAYING)
		return -EACCES;
	ret = aw88394_feedback(pa, enable);
	if (!ret)
		return 0;
	pa->state = BL_AW_TRANSFER;
	return aw_release_locked(pa, ret);
}

/* In 4.19 this is after DAPM power-up and CPU prepare; never sleep in trigger. */
static int aw_mute_stream(struct snd_soc_dai *dai, int mute, int stream)
{
	struct aw_pa *pa = snd_soc_dai_get_drvdata(dai);
	int ret;

	mutex_lock(&pa->lock);
	if (stream == SNDRV_PCM_STREAM_CAPTURE) {
		ret = aw_set_feedback(pa, !mute);
	} else if (mute) {
		ret = aw_release_locked(pa, 0);
	} else if (!pa->playback) {
		ret = -EACCES;
	} else if (pa->state == BL_AW_PLAYING) {
		ret = aw_health_locked(pa);
	} else {
		ret = aw_deadline_locked(pa);
		pa->dapm_ready = !ret;
	}
	mutex_unlock(&pa->lock);
	return ret;
}

static int aw_hw_free(struct snd_pcm_substream *sub, struct snd_soc_dai *dai)
{
	struct aw_pa *pa = snd_soc_dai_get_drvdata(dai);
	int ret = 0;

	mutex_lock(&pa->lock);
	if (sub == pa->playback) {
		ret = aw_release_locked(pa, 0);
		pa->playback = NULL;
	} else if (sub == pa->feedback) {
		ret = aw_set_feedback(pa, false);
		pa->feedback = NULL;
	}
	mutex_unlock(&pa->lock);
	return ret;
}

static void aw_dai_shutdown(struct snd_pcm_substream *sub,
			    struct snd_soc_dai *dai)
{
	aw_hw_free(sub, dai);
}

static const struct snd_soc_dai_ops aw_ops = {
	.set_fmt = aw_dai_fmt,
	.set_sysclk = aw_dai_clock,
	.hw_params = aw_hw_params,
	.prepare = aw_prepare,
	.mute_stream = aw_mute_stream,
	.hw_free = aw_hw_free,
	.shutdown = aw_dai_shutdown,
};

static struct snd_soc_dai_driver aw_dai = {
	.name = BL8000_AW_DAI_NAME,
	.id = 1,
	.playback = {
		.stream_name = "Speaker_Playback",
		.channels_min = 2,
		.channels_max = 2,
		.rates = SNDRV_PCM_RATE_48000,
		.formats = SNDRV_PCM_FMTBIT_S32_LE,
	},
	.capture = {
		.stream_name = "Speaker_Capture",
		.channels_min = 2,
		.channels_max = 2,
		.rates = SNDRV_PCM_RATE_48000,
		.formats = SNDRV_PCM_FMTBIT_S32_LE,
	},
	.ops = &aw_ops,
};

static const struct snd_soc_dapm_widget aw_widgets[] = {
	SND_SOC_DAPM_AIF_IN("AW88394 AIF_RX", "Speaker_Playback", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_OUTPUT("audio_out"),
	SND_SOC_DAPM_AIF_OUT("AW88394 AIF_TX", "Speaker_Capture", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_INPUT("iv_in"),
};

static const struct snd_soc_dapm_route aw_routes[] = {
	{ "audio_out", NULL, "AW88394 AIF_RX" },
	{ "AW88394 AIF_TX", NULL, "iv_in" },
};

static int aw_state_info(struct snd_kcontrol *kctl,
			 struct snd_ctl_elem_info *info)
{
	info->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	info->count = 1;
	info->value.integer.min = BL_AW_OFF;
	info->value.integer.max = BL_AW_SHUTDOWN;
	return 0;
}

static int aw_state_get(struct snd_kcontrol *kctl,
			struct snd_ctl_elem_value *value)
{
	struct snd_soc_component *component = snd_soc_kcontrol_component(kctl);
	struct aw_pa *pa = snd_soc_component_get_drvdata(component);

	mutex_lock(&pa->lock);
	if (pa->state == BL_AW_ARMED)
		aw_deadline_locked(pa);
	else if (pa->state == BL_AW_PLAYING)
		aw_health_locked(pa);
	value->value.integer.value[0] = pa->state;
	mutex_unlock(&pa->lock);
	return 0;
}

static int aw_session_info(struct snd_kcontrol *k, struct snd_ctl_elem_info *i)
{
	static const char * const names[] = { "Off", "Prepare", "Connect" };

	return snd_ctl_enum_info(i, 1, ARRAY_SIZE(names), names);
}

static int aw_session_get(struct snd_kcontrol *k, struct snd_ctl_elem_value *v)
{
	struct aw_pa *pa = snd_soc_component_get_drvdata(snd_soc_kcontrol_component(k));

	mutex_lock(&pa->lock);
	v->value.enumerated.item[0] = pa->state == BL_AW_PLAYING ? 2 :
				      pa->state == BL_AW_ARMED ? 1 : 0;
	mutex_unlock(&pa->lock);
	return 0;
}

static int aw_session_put(struct snd_kcontrol *k, struct snd_ctl_elem_value *v)
{
	struct aw_pa *pa = snd_soc_component_get_drvdata(snd_soc_kcontrol_component(k));
	unsigned int command = v->value.enumerated.item[0];
	enum bl8000_aw_state before;
	int ret;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	mutex_lock(&pa->lock);
	before = pa->state;
	switch (command) {
	case 0:
		ret = aw_release_locked(pa, 0);
		break;
	case 1:
		ret = aw_arm_locked(pa);
		break;
	case 2:
		ret = aw_connect_locked(pa);
		break;
	default:
		ret = -EINVAL;
	}
	if (!ret)
		ret = before != pa->state;
	mutex_unlock(&pa->lock);
	return ret;
}

static const struct snd_kcontrol_new aw_controls[] = {
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = BL8000_AW_SESSION,
		.info = aw_session_info,
		.get = aw_session_get,
		.put = aw_session_put,
	},
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = BL8000_AW_CTL_NAME,
		.access = SNDRV_CTL_ELEM_ACCESS_READ |
			  SNDRV_CTL_ELEM_ACCESS_VOLATILE,
		.info = aw_state_info,
		.get = aw_state_get,
	},
};

static void aw_component_remove(struct snd_soc_component *component)
{
	struct aw_pa *pa = snd_soc_component_get_drvdata(component);

	mutex_lock(&pa->lock);
	aw_release_locked(pa, 0);
	pa->format_set = false;
	pa->playback = NULL;
	pa->feedback = NULL;
	mutex_unlock(&pa->lock);
}

static const struct snd_soc_component_driver aw_component = {
	.name = "aw883xx",
	.remove = aw_component_remove,
	.controls = aw_controls,
	.num_controls = ARRAY_SIZE(aw_controls),
	.dapm_widgets = aw_widgets,
	.num_dapm_widgets = ARRAY_SIZE(aw_widgets),
	.dapm_routes = aw_routes,
	.num_dapm_routes = ARRAY_SIZE(aw_routes),
	.non_legacy_dai_naming = 1,
};

static bool aw_dt_u32(struct device_node *node, const char *name, u32 expected)
{
	u32 value;

	return !of_property_read_u32(node, name, &value) && value == expected;
}

static bool aw_board(struct i2c_client *client)
{
	struct device_node *np = client->dev.of_node;
	struct device_node *bus, *expected;
	const char *mode;
	bool valid;

	if (!np || client->addr != 0x35 || client->adapter->nr != 6 ||
	    !of_device_is_compatible(np, "mediatek,speaker_amp") ||
	    !of_device_is_available(np) ||
	    !aw_dt_u32(np, "#sound-dai-cells", 0) ||
	    !aw_dt_u32(np, "sound-channel", 0) ||
	    !aw_dt_u32(np, "sync-flag", 0) ||
	    !aw_dt_u32(np, "dc-flag", 0) ||
	    !aw_dt_u32(np, "aw-re-min", 4000) ||
	    !aw_dt_u32(np, "aw-re-max", 30000) ||
	    of_property_read_string(np, "aw-cali-mode", &mode) ||
	    strcmp(mode, "aw_misc"))
		return false;

	expected = of_find_node_by_path("/i2c6@11f00000/aw883xx@35");
	bus = of_get_parent(np);
	valid = np == expected && bus && bus == client->adapter->dev.of_node &&
		of_device_is_compatible(bus, "mediatek,i2c") &&
		aw_dt_u32(bus, "id", 6);
	of_node_put(bus);
	of_node_put(expected);
	return valid;
}

static int aw_probe(struct i2c_client *client)
{
	struct aw_pa *pa;

	if (!aw_board(client))
		return -ENODEV;
	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -EOPNOTSUPP;
	pa = devm_kzalloc(&client->dev, sizeof(*pa), GFP_KERNEL);
	if (!pa)
		return -ENOMEM;
	pa->client = client;
	pa->reset_gpio = -1;
	pa->irq_gpio = -1;
	mutex_init(&pa->lock);
	INIT_DELAYED_WORK(&pa->monitor, aw_monitor_work);
	i2c_set_clientdata(client, pa);

	/* Passive: no panel access, GPIO request, firmware load or bus traffic. */
	return devm_snd_soc_register_component(&client->dev, &aw_component,
					       &aw_dai, 1);
}

static void aw_shutdown(struct i2c_client *client)
{
	struct aw_pa *pa = i2c_get_clientdata(client);

	mutex_lock(&pa->lock);
	pa->removing = true;
	aw_release_locked(pa, 0);
	mutex_unlock(&pa->lock);
	cancel_delayed_work_sync(&pa->monitor);
}

static int aw_remove(struct i2c_client *client)
{
	aw_shutdown(client);
	return 0;
}

static int __maybe_unused aw_suspend(struct device *dev)
{
	struct aw_pa *pa = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&pa->lock);
	pa->suspended = true;
	ret = aw_release_locked(pa, 0);
	if (ret)
		pa->suspended = false;
	mutex_unlock(&pa->lock);
	return ret;
}

static int __maybe_unused aw_resume(struct device *dev)
{
	struct aw_pa *pa = dev_get_drvdata(dev);

	/* Never restart the previous stream. Require the next explicit arm. */
	mutex_lock(&pa->lock);
	pa->suspended = false;
	mutex_unlock(&pa->lock);
	return 0;
}

static SIMPLE_DEV_PM_OPS(aw_pm, aw_suspend, aw_resume);

static const struct of_device_id aw_of_match[] = {
	{ .compatible = "mediatek,speaker_amp" },
	{ }
};
MODULE_DEVICE_TABLE(of, aw_of_match);

static struct i2c_driver aw_driver = {
	.driver = {
		.name = "aw883xx",
		.of_match_table = aw_of_match,
		.pm = &aw_pm,
	},
	.probe_new = aw_probe,
	.remove = aw_remove,
	.shutdown = aw_shutdown,
};

module_i2c_driver(aw_driver);

MODULE_DESCRIPTION("Blackview BL8000 AW88394 smart speaker amplifier");
MODULE_LICENSE("GPL v2");
