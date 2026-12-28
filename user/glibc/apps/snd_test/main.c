// snd_test: prueba de ALSA (/dev/snd) sin libasound. Lista tarjetas y controles, y reproduce 1 s de
// tono por la primera tarjeta con salida PCM. Escribe "SND-TEST: ..." para el log serie.
//   snd_test            -> tarjetas, controles y tono
//   snd_test list       -> solo tarjetas y controles
//   snd_test tono F HZ  -> escribe en F un .wav de 1 s (16 bits, estereo, 48 kHz)
//   snd_test nivel F    -> nivel por segundo y pico de un .wav grabado asi
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <sound/asound.h>

static void mask_any(struct snd_mask *m) { memset(m, 0xff, sizeof(*m)); }
static struct snd_mask *pm(struct snd_pcm_hw_params *p, int v) { return &p->masks[v - SNDRV_PCM_HW_PARAM_FIRST_MASK]; }
static struct snd_interval *pi(struct snd_pcm_hw_params *p, int v) { return &p->intervals[v - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL]; }
static void set_mask(struct snd_pcm_hw_params *p, int v, unsigned bit) {
	struct snd_mask *m = pm(p, v);
	memset(m, 0, sizeof(*m));
	m->bits[bit >> 5] = 1u << (bit & 31);
}
static void set_int(struct snd_pcm_hw_params *p, int v, unsigned val) {
	struct snd_interval *i = pi(p, v);
	i->min = i->max = val;
	i->integer = 1;
}

static int list_cards(int *first_pcm_card, int *first_pcm_dev) {
	int n = 0;
	*first_pcm_card = -1;
	for (int c = 0; c < 8; c++) {
		char path[64];
		snprintf(path, sizeof(path), "/dev/snd/controlC%d", c);
		int fd = open(path, O_RDWR);
		if (fd < 0)
			continue;
		struct snd_ctl_card_info ci;
		memset(&ci, 0, sizeof(ci));
		if (ioctl(fd, SNDRV_CTL_IOCTL_CARD_INFO, &ci) < 0) {
			printf("SND-TEST: card %d: CARD_INFO fallo errno=%d\n", c, errno);
			close(fd);
			continue;
		}
		printf("SND-TEST: card %d id=%s driver=%s name=\"%s\" long=\"%s\"\n", c, ci.id, ci.driver, ci.name, ci.longname);
		n++;
		struct snd_ctl_elem_list el;
		memset(&el, 0, sizeof(el));
		if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_LIST, &el) == 0 && el.count) {
			struct snd_ctl_elem_id *ids = calloc(el.count, sizeof(*ids));
			el.space = el.count;
			el.pids = ids;
			if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_LIST, &el) == 0) {
				printf("SND-TEST: card %d: %u controles\n", c, el.used);
				for (unsigned i = 0; i < el.used && i < 64; i++)
					printf("SND-TEST:   ctl %u '%s'\n", ids[i].numid, ids[i].name);
			}
			free(ids);
		}
		int dev = -1;
		while (ioctl(fd, SNDRV_CTL_IOCTL_PCM_NEXT_DEVICE, &dev) == 0 && dev >= 0) {
			struct snd_pcm_info pi_;
			memset(&pi_, 0, sizeof(pi_));
			pi_.device = dev;
			pi_.stream = SNDRV_PCM_STREAM_PLAYBACK;
			if (ioctl(fd, SNDRV_CTL_IOCTL_PCM_INFO, &pi_) == 0) {
				printf("SND-TEST: card %d pcm %d playback \"%s\"\n", c, dev, pi_.name);
				if (*first_pcm_card < 0) {
					*first_pcm_card = c;
					*first_pcm_dev = dev;
				}
			}
		}
		close(fd);
	}
	return n;
}

static int play_tone(int card, int dev) {
	char path[64];
	snprintf(path, sizeof(path), "/dev/snd/pcmC%dD%dp", card, dev);
	int fd = open(path, O_RDWR);
	if (fd < 0) {
		printf("SND-TEST: open %s fallo errno=%d\n", path, errno);
		return -1;
	}
	struct snd_pcm_hw_params hp;
	memset(&hp, 0, sizeof(hp));
	for (int v = SNDRV_PCM_HW_PARAM_FIRST_MASK; v <= SNDRV_PCM_HW_PARAM_LAST_MASK; v++)
		mask_any(pm(&hp, v));
	for (int v = SNDRV_PCM_HW_PARAM_FIRST_INTERVAL; v <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL; v++) {
		struct snd_interval *i = pi(&hp, v);
		i->min = 0;
		i->max = ~0u;
	}
	hp.rmask = ~0u;
	set_mask(&hp, SNDRV_PCM_HW_PARAM_ACCESS, SNDRV_PCM_ACCESS_RW_INTERLEAVED);
	set_mask(&hp, SNDRV_PCM_HW_PARAM_FORMAT, SNDRV_PCM_FORMAT_S16_LE);
	set_mask(&hp, SNDRV_PCM_HW_PARAM_SUBFORMAT, SNDRV_PCM_SUBFORMAT_STD);
	set_int(&hp, SNDRV_PCM_HW_PARAM_CHANNELS, 2);
	set_int(&hp, SNDRV_PCM_HW_PARAM_RATE, 48000);
	// periodos de ~21 ms y bufer de ~170 ms (como alsa-lib); si el dispositivo no los admite, lo que elija el nucleo
	struct snd_pcm_hw_params hp2 = hp;
	pi(&hp2, SNDRV_PCM_HW_PARAM_PERIOD_SIZE)->min = 1024;
	pi(&hp2, SNDRV_PCM_HW_PARAM_BUFFER_SIZE)->min = 8192;
	if (ioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &hp2) == 0) {
		hp = hp2;
	} else if (ioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &hp) < 0) {
		printf("SND-TEST: HW_PARAMS fallo errno=%d\n", errno);
		close(fd);
		return -1;
	}
	unsigned period = pi(&hp, SNDRV_PCM_HW_PARAM_PERIOD_SIZE)->min, buffer = pi(&hp, SNDRV_PCM_HW_PARAM_BUFFER_SIZE)->min;
	printf("SND-TEST: pcm %s: S16_LE 2ch 48000 period=%u buffer=%u\n", path, period, buffer);
	struct snd_pcm_sw_params sp;
	memset(&sp, 0, sizeof(sp));
	sp.tstamp_mode = SNDRV_PCM_TSTAMP_NONE;
	sp.period_step = 1;
	sp.avail_min = period;
	sp.start_threshold = buffer / 2;
	sp.stop_threshold = buffer;
	sp.boundary = buffer;
	while (sp.boundary * 2 <= 0x7fffffffUL - buffer)
		sp.boundary *= 2;
	if (ioctl(fd, SNDRV_PCM_IOCTL_SW_PARAMS, &sp) < 0)
		printf("SND-TEST: SW_PARAMS errno=%d\n", errno);
	if (ioctl(fd, SNDRV_PCM_IOCTL_PREPARE) < 0) {
		printf("SND-TEST: PREPARE fallo errno=%d\n", errno);
		close(fd);
		return -1;
	}
	// 1 s redondeado a periodos enteros, como aplay: drain solo espera periodos completos
	const long N = period ? (48000 + period - 1) / period * period : 48000;
	int16_t *buf = malloc(N * 4);
	for (long i = 0; i < N; i++) {
		int16_t s = (int16_t)(12000.0 * sin(2 * 3.14159265358979 * 440.0 * i / 48000.0));
		buf[2 * i] = buf[2 * i + 1] = s;
	}
	long done = 0;
	while (done < N) {
		long r = write(fd, buf + 2 * done, (N - done) * 4);
		if (r < 0) {
			if (errno == EPIPE) {
				ioctl(fd, SNDRV_PCM_IOCTL_PREPARE);
				continue;
			}
			printf("SND-TEST: write fallo errno=%d tras %ld tramas\n", errno, done);
			break;
		}
		done += r / 4;
	}
	struct snd_pcm_status st;
	memset(&st, 0, sizeof(st));
	ioctl(fd, SNDRV_PCM_IOCTL_STATUS, &st);
	printf("SND-TEST: escritas %ld tramas, estado=%d hw_ptr=%lu\n", done, (int)st.state, (unsigned long)st.hw_ptr);
	int dr = ioctl(fd, SNDRV_PCM_IOCTL_DRAIN);
	printf("SND-TEST: drain=%d errno=%d\n", dr, dr < 0 ? errno : 0);
	close(fd);
	free(buf);
	return done >= N && dr == 0 ? 0 : -1;
}

static int write_tone(const char *file, double hz) {
	const uint32_t rate = 48000, n = rate * 4;
	uint32_t h[11] = {0x46464952, 36 + n, 0x45564157, 0x20746d66, 16, 1 | 2 << 16, rate, rate * 4, 4 | 16 << 16, 0x61746164, n};
	FILE *f = fopen(file, "wb");
	if (!f || fwrite(h, sizeof(h), 1, f) != 1) {
		perror(file);
		return 1;
	}
	for (uint32_t i = 0; i < rate; i++) {
		int16_t v = 9000 * sin(2 * M_PI * hz * i / rate), s[2] = {v, v};
		fwrite(s, sizeof(s), 1, f);
	}
	return fclose(f) ? 1 : 0;
}

static int show_level(const char *file) {
	static const char *const side[] = {"izq", "der"};
	FILE *f = fopen(file, "rb");
	int16_t s[2];
	if (!f) {
		printf("   sin grabacion: %s\n", strerror(errno));
		return 1;
	}
	for (int c = 0; c < 2; c++) {
		double sum = 0, sq = 0;
		long n = 0, in = 0;
		int peak = 0;
		printf("   %s: nivel por segundo (%%)", side[c]);
		fseek(f, 44, SEEK_SET);
		for (int more = 1; more;) {
			more = fread(s, sizeof(s), 1, f) == 1;
			if (more) {
				sum += s[c], sq += (double)s[c] * s[c], in++, n++;
				peak = abs(s[c]) > peak ? abs(s[c]) : peak;
			}
			if (in == 48000 || (!more && in > 4800)) {
				double m = sum / in;
				printf(" %.2f", sqrt(fmax(sq / in - m * m, 0)) / 327.68);
				sum = sq = in = 0;
			}
		}
		printf(", pico %.1f, %ld muestras\n", peak / 327.68, n);
	}
	fclose(f);
	return 0;
}

int main(int argc, char **argv) {
	if (argc == 4 && !strcmp(argv[1], "tono"))
		return write_tone(argv[2], atof(argv[3]));
	if (argc == 3 && !strcmp(argv[1], "nivel"))
		return show_level(argv[2]);
	int card = -1, dev = 0;
	int n = list_cards(&card, &dev);
	printf("SND-TEST: %d tarjetas\n", n);
	if (argc >= 2 && !strcmp(argv[1], "list"))
		return n ? 0 : 1;
	if (card < 0) {
		printf("SND-TEST: sin PCM de reproduccion\n");
		return 1;
	}
	int r = play_tone(card, dev);
	printf("SND-TEST: %s\n", r == 0 ? "OK" : "FALLO");
	return r ? 1 : 0;
}
