/* SPDX-License-Identifier: GPL-2.0-only */
/* Funciones sueltas de Linux que piden los drivers de amplificador. */
#include <linux/module.h>
#include <linux/regmap.h>
#include <sound/control.h>
#include <sound/soc.h>

/* sound/soc/soc-ops.c: rango de un volumen o interruptor */
int snd_soc_info_volsw(struct snd_kcontrol *kcontrol, struct snd_ctl_elem_info *uinfo)
{
	struct soc_mixer_control *mc = (struct soc_mixer_control *)kcontrol->private_value;
	int max = mc->max - mc->min;

	if (mc->platform_max && mc->platform_max < max)
		max = mc->platform_max;
	uinfo->type = max == 1 && !strstr(kcontrol->id.name, " Volume") ? SNDRV_CTL_ELEM_TYPE_BOOLEAN :
									   SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = mc->reg == mc->rreg && mc->shift == mc->rshift ? 1 : 2;
	uinfo->value.integer.min = 0;
	uinfo->value.integer.max = max;
	return 0;
}

/* Los dispositivos se crean sin IRQ (el aviso de averia va por GPIO): nunca se llega aqui con una. */
int devm_regmap_add_irq_chip(struct device *dev, struct regmap *map, int irq, int irq_flags, int irq_base,
			     const struct regmap_irq_chip *chip, struct regmap_irq_chip_data **data)
{
	return -EOPNOTSUPP;
}
int regmap_irq_get_virq(struct regmap_irq_chip_data *data, int irq) { return -EINVAL; }
