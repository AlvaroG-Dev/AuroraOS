// SPDX-License-Identifier: GPL-2.0-only
/*
 * Puente ALSA -> Centro de control de AuroraOS.
 *
 * Cada tarjeta de sonido que se registra (snd_card_register) se anade a kernel/audio_ctl.c con un
 * mezclador cuyo volumen y silencio son controles ALSA normales del tipo mixer:
 *   - Si existe "Master Playback Volume" se usa solo ese.
 *   - Si no, se aplica a todos los que existan: Speaker, Headphone, PCM, Front, Line Out, Digital.
 *   - Si tampoco (USB: el nombre lo pone el fabricante), cualquier "... Playback Volume/Switch" de
 *     salida, sin contar los de microfono/monitor.
 * El silencio es "Master Playback Switch" (o los switches de las mismas salidas).
 * Al registrar la tarjeta se desactiva el silencio de las salidas y, si el volumen esta a 0, se
 * sube a un nivel audible (alsactl no existe en AuroraOS, el estado inicial manda el codec).
 * Las entradas ("Capture Switch"/"Capture Volume", "Mic Capture ...") se activan igual; el realce
 * ("Mic Boost") se queda como lo deja el codec.
 * Las tarjetas sin controles de reproduccion (HDMI) no se publican.
 */
#include <linux/module.h>
#include <linux/slab.h>
#include <sound/core.h>
#include <sound/control.h>
#include <sound/asound.h>
#include <linux/rwsem.h>

/* Copia de kernel/audio_ctl.h (el kernel usa <stdint.h>, que los .kur no tienen). */
typedef struct ksnd_mixer_ops {
	int (*get_volume)(void *ctx);
	int (*set_volume)(void *ctx, int pct);
	int (*get_mute)(void *ctx);
	int (*set_mute)(void *ctx, int mute);
} ksnd_mixer_ops_t;
int ksnd_register(const char *name, const ksnd_mixer_ops_t *ops, void *ctx);
void ksnd_unregister(int id);

#define BR_MAX_CARDS 32
#define BR_DEFAULT_PCT 75
#define BR_CAPTURE_PCT 60

static const char *const master_vol[] = { "Master Playback Volume", NULL };
static const char *const out_vol[] = { "Speaker Playback Volume", "Headphone Playback Volume",
	"PCM Playback Volume", "Front Playback Volume", "Line Out Playback Volume",
	"Digital Playback Volume", "Bass Speaker Playback Volume", NULL };
static const char *const master_sw[] = { "Master Playback Switch", NULL };
static const char *const out_sw[] = { "Speaker Playback Switch", "Headphone Playback Switch",
	"PCM Playback Switch", "Front Playback Switch", "Line Out Playback Switch",
	"Digital Playback Switch", "Bass Speaker Playback Switch", NULL };

struct br_card {
	struct snd_card *card;
	int id;
};

static struct br_card br_cards[BR_MAX_CARDS];
static DEFINE_MUTEX(br_lock);

static struct snd_kcontrol *br_find(struct snd_card *card, const char *name)
{
	return snd_ctl_find_id_mixer(card, name);
}

static int br_pick_any(struct snd_card *card, const char *suffix, bool capture,
		       struct snd_kcontrol **out, int max)
{
	static const char *const skip[] = { "Mic", "Capture", "Monitor", "Sidetone", "Loopback", "Input" };
	size_t sl = strlen(suffix);
	struct snd_kcontrol *k;
	int n = 0, i;

	down_read(&card->controls_rwsem);
	list_for_each_entry(k, &card->controls, list) {
		size_t l = strnlen(k->id.name, sizeof(k->id.name));

		if (k->id.iface != SNDRV_CTL_ELEM_IFACE_MIXER || l < sl ||
		    strncmp(k->id.name + l - sl, suffix, sl))
			continue;
		for (i = capture ? (int)ARRAY_SIZE(skip) : 0; i < (int)ARRAY_SIZE(skip); i++)
			if (strstr(k->id.name, skip[i]))
				break;
		if (i == (int)ARRAY_SIZE(skip) && n < max)
			out[n++] = k;
	}
	up_read(&card->controls_rwsem);
	return n;
}

/* Lee la primera lista que tenga algun control; devuelve cuantos hay en *n. */
static int br_pick(struct snd_card *card, const char *const *m, const char *const *o,
		   struct snd_kcontrol **out, int max)
{
	int n = 0, i;

	for (i = 0; m[i] && n < max; i++) {
		struct snd_kcontrol *k = br_find(card, m[i]);

		if (k)
			out[n++] = k;
	}
	if (n)
		return n;
	for (i = 0; o[i] && n < max; i++) {
		struct snd_kcontrol *k = br_find(card, o[i]);

		if (k)
			out[n++] = k;
	}
	if (n)
		return n;
	return br_pick_any(card, strstr(m[0], "Volume") ? " Playback Volume" : " Playback Switch",
			   false, out, max);
}

static int br_info(struct snd_kcontrol *k, struct snd_ctl_elem_info *info)
{
	memset(info, 0, sizeof(*info));
	info->id = k->id;
	return k->info ? k->info(k, info) : -ENXIO;
}

/* Valor de un control de volumen en 0..100 (media de canales), o <0. */
static int br_vol_get(struct snd_kcontrol *k)
{
	struct snd_ctl_elem_info *info;
	struct snd_ctl_elem_value *val;
	int r = -ENXIO, i;
	long min, max, sum = 0;

	info = kzalloc(sizeof(*info), GFP_KERNEL);
	val = kzalloc(sizeof(*val), GFP_KERNEL);
	if (!info || !val)
		goto out;
	if (br_info(k, info) < 0 || info->type != SNDRV_CTL_ELEM_TYPE_INTEGER || !info->count)
		goto out;
	min = info->value.integer.min;
	max = info->value.integer.max;
	if (max <= min)
		goto out;
	val->id = k->id;
	if (!k->get || k->get(k, val) < 0)
		goto out;
	for (i = 0; i < (int)info->count && i < 128; i++)
		sum += val->value.integer.value[i];
	sum /= (long)info->count;
	r = (int)(((sum - min) * 100 + (max - min) / 2) / (max - min));
	if (r < 0)
		r = 0;
	if (r > 100)
		r = 100;
out:
	kfree(info);
	kfree(val);
	return r;
}

static int br_vol_set(struct snd_card *card, struct snd_kcontrol *k, int pct)
{
	struct snd_ctl_elem_info *info;
	struct snd_ctl_elem_value *val;
	int r = -ENXIO, i;
	long min, max, v;

	info = kzalloc(sizeof(*info), GFP_KERNEL);
	val = kzalloc(sizeof(*val), GFP_KERNEL);
	if (!info || !val)
		goto out;
	if (br_info(k, info) < 0 || info->type != SNDRV_CTL_ELEM_TYPE_INTEGER || !info->count)
		goto out;
	min = info->value.integer.min;
	max = info->value.integer.max;
	if (max <= min)
		goto out;
	v = min + ((max - min) * pct + 50) / 100;
	val->id = k->id;
	if (!k->get || k->get(k, val) < 0)
		memset(&val->value, 0, sizeof(val->value));
	for (i = 0; i < (int)info->count && i < 128; i++)
		val->value.integer.value[i] = v;
	if (!k->put)
		goto out;
	r = k->put(k, val);
	if (r > 0) {
		snd_ctl_notify(card, SNDRV_CTL_EVENT_MASK_VALUE, &k->id);
		r = 0;
	}
out:
	kfree(info);
	kfree(val);
	return r;
}

/* Interruptor: 1 = sonido activo. */
static int br_sw_set(struct snd_card *card, struct snd_kcontrol *k, int on)
{
	struct snd_ctl_elem_info *info;
	struct snd_ctl_elem_value *val;
	int r = -ENXIO, i;

	info = kzalloc(sizeof(*info), GFP_KERNEL);
	val = kzalloc(sizeof(*val), GFP_KERNEL);
	if (!info || !val)
		goto out;
	if (br_info(k, info) < 0 || info->type != SNDRV_CTL_ELEM_TYPE_BOOLEAN || !info->count)
		goto out;
	val->id = k->id;
	if (!k->get || k->get(k, val) < 0)
		memset(&val->value, 0, sizeof(val->value));
	for (i = 0; i < (int)info->count && i < 128; i++)
		val->value.integer.value[i] = !!on;
	if (!k->put)
		goto out;
	r = k->put(k, val);
	if (r > 0) {
		snd_ctl_notify(card, SNDRV_CTL_EVENT_MASK_VALUE, &k->id);
		r = 0;
	}
out:
	kfree(info);
	kfree(val);
	return r;
}

static int br_sw_get(struct snd_kcontrol *k)
{
	struct snd_ctl_elem_value *val = kzalloc(sizeof(*val), GFP_KERNEL);
	int r = -ENXIO;

	if (!val)
		return -ENOMEM;
	val->id = k->id;
	if (k->get && k->get(k, val) >= 0)
		r = val->value.integer.value[0] ? 1 : 0;
	kfree(val);
	return r;
}

static int br_get_volume(void *ctx)
{
	struct snd_card *card = ctx;
	struct snd_kcontrol *k[8];
	int n = br_pick(card, master_vol, out_vol, k, 8), i, best = -1;

	if (!n)
		return -1;
	for (i = 0; i < n; i++) {
		int v = br_vol_get(k[i]);

		if (v > best)
			best = v;
	}
	return best;
}

static int br_set_volume(void *ctx, int pct)
{
	struct snd_card *card = ctx;
	struct snd_kcontrol *k[8];
	int n = br_pick(card, master_vol, out_vol, k, 8), i, ok = 0;

	for (i = 0; i < n; i++)
		if (!br_vol_set(card, k[i], pct))
			ok++;
	return ok ? 0 : -ENXIO;
}

static int br_get_mute(void *ctx)
{
	struct snd_card *card = ctx;
	struct snd_kcontrol *k[8];
	int n = br_pick(card, master_sw, out_sw, k, 8), i, any_on = 0, have = 0;

	for (i = 0; i < n; i++) {
		int v = br_sw_get(k[i]);

		if (v < 0)
			continue;
		have = 1;
		if (v)
			any_on = 1;
	}
	if (!have)
		return -1;
	return any_on ? 0 : 1;
}

static int br_set_mute(void *ctx, int mute)
{
	struct snd_card *card = ctx;
	struct snd_kcontrol *k[8];
	int n = br_pick(card, master_sw, out_sw, k, 8), i, ok = 0;

	for (i = 0; i < n; i++)
		if (!br_sw_set(card, k[i], !mute))
			ok++;
	return ok ? 0 : -ENXIO;
}

static const ksnd_mixer_ops_t br_ops = {
	.get_volume = br_get_volume,
	.set_volume = br_set_volume,
	.get_mute = br_get_mute,
	.set_mute = br_set_mute,
};

/* Valores iniciales audibles: salidas sin silencio y, si el nivel es 0, al 75 %. */
static void br_defaults(struct snd_card *card)
{
	struct snd_kcontrol *k[8];
	int n, i;

	/* se activan TODOS los interruptores de salida (Master y salidas individuales) */
	for (i = 0; master_sw[i]; i++) {
		struct snd_kcontrol *s = br_find(card, master_sw[i]);

		if (s)
			br_sw_set(card, s, 1);
	}
	for (i = 0; out_sw[i]; i++) {
		struct snd_kcontrol *s = br_find(card, out_sw[i]);

		if (s)
			br_sw_set(card, s, 1);
	}
	n = br_pick(card, master_sw, out_sw, k, 8);
	for (i = 0; i < n; i++)
		br_sw_set(card, k[i], 1);
	n = br_pick(card, master_vol, out_vol, k, 8);
	for (i = 0; i < n; i++)
		if (br_vol_get(k[i]) <= 0)
			br_vol_set(card, k[i], BR_DEFAULT_PCT);
	/* si hay Master, las salidas individuales tambien se dejan audibles */
	if (br_find(card, "Master Playback Volume")) {
		for (i = 0; out_vol[i]; i++) {
			struct snd_kcontrol *s = br_find(card, out_vol[i]);

			if (s && br_vol_get(s) <= 0)
				br_vol_set(card, s, BR_DEFAULT_PCT);
		}
	}
}

/* Entradas: ALSA las deja en silencio y a 0; sin esto un microfono solo graba ceros. */
static void br_capture_defaults(struct snd_card *card)
{
	struct snd_kcontrol *k[16];
	int n, i;

	n = br_pick_any(card, "Capture Switch", true, k, ARRAY_SIZE(k));
	for (i = 0; i < n; i++)
		br_sw_set(card, k[i], 1);
	n = br_pick_any(card, "Capture Volume", true, k, ARRAY_SIZE(k));
	for (i = 0; i < n; i++)
		if (br_vol_get(k[i]) == 0)
			br_vol_set(card, k[i], BR_CAPTURE_PCT);
}

void lkpi_snd_bridge_card_added(struct snd_card *card)
{
	struct snd_kcontrol *k[8];
	int idx = card->number, id;

	if (idx < 0 || idx >= BR_MAX_CARDS)
		return;
	br_capture_defaults(card);
	if (!br_pick(card, master_vol, out_vol, k, 8))
		return; /* sin controles de reproduccion (HDMI, captura) */
	mutex_lock(&br_lock);
	if (br_cards[idx].card == card) {
		mutex_unlock(&br_lock);
		return;
	}
	mutex_unlock(&br_lock);
	br_defaults(card);
	id = ksnd_register(*card->shortname ? card->shortname : "alsa", &br_ops, card);
	if (id < 0)
		return;
	mutex_lock(&br_lock);
	br_cards[idx].card = card;
	br_cards[idx].id = id;
	mutex_unlock(&br_lock);
}

void lkpi_snd_bridge_card_removed(struct snd_card *card)
{
	int idx, id = -1;

	if (!card)
		return;
	idx = card->number;
	if (idx < 0 || idx >= BR_MAX_CARDS)
		return;
	mutex_lock(&br_lock);
	if (br_cards[idx].card == card) {
		id = br_cards[idx].id;
		br_cards[idx].card = NULL;
	}
	mutex_unlock(&br_lock);
	if (id >= 0)
		ksnd_unregister(id);
}
