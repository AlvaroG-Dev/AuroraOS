// aurora-etc: lleva a /etc los cambios de una actualizacion sin perder nada del usuario.
//
//   aurora-etc status     que haria (no escribe)
//   aurora-etc apply      lo hace (copia de seguridad previa)
//   aurora-etc rollback   deshace el ultimo apply (lo editado despues se respeta)
//
// Compara tres versiones de cada fichero:
//   nueva   /usr/share/aurora/etc/F        la que trae el sistema (va en el paquete firmado)
//   base    /data/update/etc-base/F        la que traia cuando se fusiono por ultima vez
//   actual  /etc/F                         la que hay ahora
// Reglas:
//   - no existe y nunca la hubo        -> se crea
//   - no existe pero la hubo           -> la borro el usuario: no se vuelve a crear
//   - actual == base                   -> el usuario no la ha tocado: se actualiza
//   - actual != base                   -> solo se anaden o cambian lineas que el usuario NO ha
//                                         tocado; sus lineas ganan siempre y nunca se borra ninguna
//   - distinta y sin base conocida     -> no se toca; la propuesta queda en etc-new/
//   - passwd y group                   -> solo se anaden cuentas y grupos de sistema que falten
//   - un fichero que el sistema deja de traer se queda donde esta
//
// Es C y no un script porque el sistema instalado no trae Python ni Perl (son paquetes opcionales).
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define KEEP 5                 // copias de seguridad que se conservan
#define MAX_CELLS (64u << 20)  // tope de la tabla de comparacion (lineas x lineas)

static const char *root = "", *state = "/data/update";
static char etc[PATH_MAX], newd[PATH_MAX], based[PATH_MAX], backd[PATH_MAX], propd[PATH_MAX];

// Propios de cada equipo o generados: no se tocan aunque vinieran en el paquete.
static const char *const never[] = {"shadow", "gshadow", "fstab", "resolv.conf", "hostname",
                                    "machine-id", "localtime", "timezone", "ld.so.cache", "mtab",
                                    "sudo-nopasswd", "aurora/sandbox", "aurora-installer"};

static void *must(void *p) {
	if (!p) {
		fprintf(stderr, "[etc] sin memoria\n");
		exit(1);
	}
	return p;
}

static void say(const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	fputs("[etc] ", stdout);
	vprintf(fmt, ap);
	putchar('\n');
	va_end(ap);
}

static char *path(const char *dir, const char *rel) {
	char *p;
	if (asprintf(&p, "%s/%s", dir, rel) < 0)
		must(NULL);
	return p;
}

// ---- ficheros ----
struct data {
	char *p;
	size_t n;
	int link; // enlace simbolico: p es su destino
	int ok;   // existe
};

static struct data slurp(const char *p) {
	struct data d = {0};
	struct stat st;
	if (lstat(p, &st))
		return d;
	if (S_ISLNK(st.st_mode)) {
		d.p = must(calloc(1, PATH_MAX));
		ssize_t n = readlink(p, d.p, PATH_MAX - 1);
		if (n < 0)
			return d;
		d.n = n;
		d.link = d.ok = 1;
		return d;
	}
	int fd = open(p, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		// Existe y no se puede leer: seguir seria decidir a ciegas.
		fprintf(stderr, "[etc] no se puede leer %s: %s\n", p, strerror(errno));
		exit(1);
	}
	size_t cap = 0;
	for (;;) {
		if (d.n + 1 >= cap)
			d.p = must(realloc(d.p, cap = cap ? cap * 2 : 8192));
		ssize_t r = read(fd, d.p + d.n, cap - d.n - 1);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			fprintf(stderr, "[etc] no se puede leer %s: %s\n", p, strerror(errno));
			exit(1);
		}
		if (!r)
			break;
		d.n += r;
	}
	d.p[d.n] = 0;
	close(fd);
	d.ok = 1;
	return d;
}

static int same(struct data a, struct data b) {
	return a.ok == b.ok && (!a.ok || (a.link == b.link && a.n == b.n && !memcmp(a.p, b.p, a.n)));
}

static int mkdirs(const char *file) { // las carpetas que contienen `file`
	char *p = must(strdup(file));
	int r = 0;
	for (char *s = p + 1; (s = strchr(s, '/')); s++) {
		*s = 0;
		if (mkdir(p, 0755) && errno != EEXIST)
			r = -1;
		*s = '/';
	}
	free(p);
	return r;
}

// Sustituye p de forma atomica, con el modo y dueno de `like`. 0 si OK.
static int put(const char *p, struct data d, const char *like) {
	char *tmp;
	int e;
	if (mkdirs(p))
		return -1;
	if (asprintf(&tmp, "%s.aurora-etc", p) < 0)
		must(NULL);
	unlink(tmp);
	if (d.link) {
		if (symlink(d.p, tmp))
			goto bad;
	} else {
		struct stat st;
		int has = like && !stat(like, &st);
		int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
		if (fd < 0)
			goto bad;
		for (size_t o = 0; o < d.n;) {
			ssize_t w = write(fd, d.p + o, d.n - o);
			if (w < 0 && errno == EINTR)
				continue;
			if (w <= 0) {
				e = w ? errno : ENOSPC;
				close(fd);
				errno = e;
				goto bad;
			}
			o += w;
		}
		if ((has && geteuid() == 0 && fchown(fd, st.st_uid, st.st_gid)) ||
		    fchmod(fd, has ? st.st_mode & 07777 : 0644) || fsync(fd)) {
			e = errno;
			close(fd);
			errno = e;
			goto bad;
		}
		if (close(fd))
			goto bad;
	}
	if (rename(tmp, p))
		goto bad;
	free(tmp);
	return 0;
bad:
	e = errno;
	unlink(tmp);
	free(tmp);
	errno = e;
	return -1;
}

static int rm_cb(const char *p, const struct stat *st, int f, struct FTW *w) {
	(void)st, (void)f, (void)w;
	return remove(p);
}
static void rm_rf(const char *p) { nftw(p, rm_cb, 16, FTW_DEPTH | FTW_PHYS); }

// ---- lineas ----
struct line {
	const char *p;
	size_t n; // con su \n, si lo tiene
};
struct text {
	struct line *l;
	int n, cap;
};

static void add(struct text *t, struct line l) {
	if (t->n == t->cap)
		t->l = must(realloc(t->l, (t->cap = t->cap ? t->cap * 2 : 64) * sizeof(*t->l)));
	t->l[t->n++] = l;
}

static int split(struct data d, struct text *t) { // 0 si es texto
	*t = (struct text){0};
	if (!d.ok || d.link || memchr(d.p, 0, d.n))
		return -1;
	for (size_t o = 0; o < d.n;) {
		char *e = memchr(d.p + o, '\n', d.n - o);
		size_t n = e ? (size_t)(e - d.p) + 1 - o : d.n - o;
		add(t, (struct line){d.p + o, n});
		o += n;
	}
	return 0;
}

static struct data join(const struct text *t) {
	struct data d = {.ok = 1};
	for (int i = 0; i < t->n; i++)
		d.n += t->l[i].n;
	char *w = d.p = must(malloc(d.n + 1));
	for (int i = 0; i < t->n; i++)
		w = mempcpy(w, t->l[i].p, t->l[i].n);
	*w = 0;
	return d;
}

static int eq(struct line a, struct line b) { return a.n == b.n && !memcmp(a.p, b.p, a.n); }

static struct line with_nl(struct line l) {
	if (l.n && l.p[l.n - 1] == '\n')
		return l;
	char *p = must(malloc(l.n + 1));
	memcpy(p, l.p, l.n);
	p[l.n] = '\n';
	return (struct line){p, l.n + 1};
}

// Clave de "clave=valor" o "clave valor"; n = 0 si la linea no es un ajuste.
static struct line key(struct line l) {
	size_t i = 0, s;
	while (i < l.n && isspace((unsigned char)l.p[i]))
		i++;
	s = i;
	if (i == l.n || !(isalpha((unsigned char)l.p[i]) || l.p[i] == '_'))
		return (struct line){0};
	while (i < l.n && (isalnum((unsigned char)l.p[i]) || strchr("_.:-", l.p[i]) || (l.p[i] & 0x80)))
		i++;
	if (i == l.n || !(l.p[i] == '=' || isspace((unsigned char)l.p[i])))
		return (struct line){0};
	return (struct line){l.p + s, i - s};
}

// Empareja las lineas comunes de a y b (subsecuencia comun mas larga): m[i] = linea de b, o -1.
static int match(const struct text *a, const struct text *b, int *m) {
	int s = 0, ea = a->n, eb = b->n;
	for (int i = 0; i < a->n; i++)
		m[i] = -1;
	for (; s < ea && s < eb && eq(a->l[s], b->l[s]); s++)
		m[s] = s;
	while (ea > s && eb > s && eq(a->l[ea - 1], b->l[eb - 1]))
		ea--, eb--, m[ea] = eb;
	size_t na = ea - s, nb = eb - s, w = nb + 1;
	if (!na || !nb)
		return 0;
	if ((na + 1) * w > MAX_CELLS)
		return -1;
	int *t = must(calloc((na + 1) * w, sizeof(*t)));
	for (size_t i = na; i-- > 0;)
		for (size_t j = nb; j-- > 0;)
			t[i * w + j] = eq(a->l[s + i], b->l[s + j]) ? t[(i + 1) * w + j + 1] + 1
			             : t[(i + 1) * w + j] > t[i * w + j + 1] ? t[(i + 1) * w + j] : t[i * w + j + 1];
	for (size_t i = 0, j = 0; i < na && j < nb;)
		if (eq(a->l[s + i], b->l[s + j]))
			m[s + i] = s + j, i++, j++;
		else if (t[(i + 1) * w + j] >= t[i * w + j + 1])
			i++;
		else
			j++;
	free(t);
	return 0;
}

// ---- fusion ----
struct edit {
	int a, b;              // sustituye las lineas [a, b) del usuario
	const struct line *l;  // por estas
	int n, order;
};

static int by_end(const void *x, const void *y) { // de abajo arriba; en un mismo punto, la ultima antes
	const struct edit *p = x, *q = y;
	return p->a != q->a ? q->a - p->a : p->b != q->b ? q->b - p->b : q->order - p->order;
}

static int find_key(const struct line *l, int n, struct line k) {
	for (int i = 0; i < n; i++) {
		struct line c = key(l[i]);
		if (c.n && eq(c, k))
			return i;
	}
	return -1;
}

static int all_settings(const struct line *l, int n) { // todo clave=valor, sin claves repetidas
	for (int i = 0; i < n; i++) {
		struct line k = key(l[i]);
		if (!k.n || find_key(l, i, k) >= 0)
			return 0;
	}
	return 1;
}

// Aplica base->nueva sobre la del usuario. Devuelve los cambios hechos, o -1 si no se puede comparar.
static int merge3(const struct text *base, const struct text *new, const struct text *cur, struct text *out,
                  int *skipped) {
	int *pos = must(calloc(base->n + 1, sizeof(int))), *nm = must(calloc(base->n + 1, sizeof(int)));
	int done = 0, ne = 0;
	struct edit *ed = must(calloc(new->n + 1, sizeof(*ed)));
	*skipped = 0;
	if (match(base, cur, pos) || match(base, new, nm))
		return -1;
	// Ajustes que ha puesto el usuario: las claves de las lineas suyas que no estaban en la base.
	char *kept = must(calloc(cur->n + 1, 1));
	for (int i = 0; i < base->n; i++)
		if (pos[i] >= 0)
			kept[pos[i]] = 1;
	struct text mine = {0};
	for (int i = 0; i < cur->n; i++)
		if (!kept[i] && key(cur->l[i]).n)
			add(&mine, cur->l[i]);

	for (int i1 = 0, j1 = 0; i1 < base->n || j1 < new->n;) {
		if (i1 < base->n && nm[i1] == j1) { // igual en las dos
			i1++, j1++;
			continue;
		}
		int i2 = i1, j2;
		while (i2 < base->n && nm[i2] < 0)
			i2++;
		j2 = i2 < base->n ? nm[i2] : new->n;
		const struct line *old = base->l + i1, *ln = new->l + j1;
		int no = i2 - i1, nl = j2 - j1;
		int before = i1 > 0 && pos[i1 - 1] >= 0 ? pos[i1 - 1] + 1 : -1;
		int from = i1;
		i1 = i2, j1 = j2;

		if (!nl) { // nunca se quitan lineas de un fichero que el usuario edita
			++*skipped;
			continue;
		}
		if (no && all_settings(old, no) && all_settings(ln, nl)) { // ajuste a ajuste, no el bloque entero
			int p = before;
			for (int k = 0; k < nl; k++) {
				struct line kk = key(ln[k]);
				int o = find_key(old, no, kk), b = o < 0 ? -1 : from + o;
				if (b >= 0 && eq(base->l[b], ln[k])) {
					if (pos[b] >= 0)
						p = pos[b] + 1;
				} else if (find_key(mine.l, mine.n, kk) >= 0) {
					++*skipped;
					p = find_key(cur->l, cur->n, kk) + 1;
				} else if (b >= 0 && pos[b] >= 0) {
					ed[ne] = (struct edit){pos[b], pos[b] + 1, ln + k, 1, ne}, ne++;
					p = pos[b] + 1;
					done++;
				} else if (b < 0 && p >= 0) {
					ed[ne] = (struct edit){p, p, ln + k, 1, ne}, ne++;
					done++;
				} else {
					++*skipped;
				}
			}
			for (int k = 0; k < no; k++)
				*skipped += find_key(ln, nl, key(old[k])) < 0;
			continue;
		}
		int clash = nl < no; // sustituir por menos lineas tambien seria quitar
		for (int k = 0; k < nl && !clash; k++) // el usuario ya decidio ese ajuste
			clash = key(ln[k]).n && find_key(mine.l, mine.n, key(ln[k])) >= 0;
		if (no) {
			for (int k = 0; k < no && !clash; k++)
				clash = pos[from + k] < 0 || pos[from + k] != pos[from] + k;
			if (!clash)
				ed[ne] = (struct edit){pos[from], pos[from] + no, ln, nl, ne}, ne++;
		} else if (!clash) {
			int p = before >= 0 ? before : from < base->n && pos[from] >= 0 ? pos[from] : !base->n ? cur->n : -1;
			int have = 1;
			for (int k = 0; k < nl && have; k++) {
				have = 0;
				for (int c = 0; c < cur->n && !have; c++)
					have = eq(cur->l[c], ln[k]);
			}
			clash = p < 0;
			if (!clash && have)
				continue;
			if (!clash)
				ed[ne] = (struct edit){p, p, ln, nl, ne}, ne++;
		}
		if (clash)
			++*skipped;
		else
			done++;
	}

	*out = (struct text){0};
	for (int i = 0; i < cur->n; i++)
		add(out, cur->l[i]);
	qsort(ed, ne, sizeof(*ed), by_end);
	for (int e = 0; e < ne; e++) {
		int a = ed[e].a, b = ed[e].b, n = ed[e].n, tail = out->n - b;
		if (a == out->n && out->n)
			out->l[out->n - 1] = with_nl(out->l[out->n - 1]);
		for (int k = 0; k < n; k++) // sitio para las nuevas
			add(out, (struct line){0});
		out->n -= n;
		memmove(out->l + a + n, out->l + b, tail * sizeof(*out->l));
		memcpy(out->l + a, ed[e].l, n * sizeof(*out->l));
		out->n = a + n + tail;
		if (tail)
			out->l[a + n - 1] = with_nl(out->l[a + n - 1]);
	}
	return done;
}

// passwd/group: anade las entradas de sistema (numero < 1000) que falten.
static struct line field(struct line l, int f) {
	const char *p = l.p, *e = l.p + l.n;
	if (l.n && e[-1] == '\n')
		e--;
	for (; f; f--) {
		p = memchr(p, ':', e - p);
		if (!p)
			return (struct line){0};
		p++;
	}
	const char *q = memchr(p, ':', e - p);
	return (struct line){p, (q ? q : e) - p};
}

static int accounts(const char *name, const struct text *new, const struct text *cur, struct text *out, char **added) {
	int group = !strcmp(name, "group"), n = 0;
	struct line video = {"", 0};
	size_t len;
	FILE *f = must(open_memstream(added, &len));
	*out = (struct text){0};
	for (int i = 0; i < cur->n; i++) {
		add(out, cur->l[i]);
		if (group && eq(field(cur->l[i], 0), (struct line){"video", 5}))
			video = field(cur->l[i], 3);
	}
	for (int i = 0; i < new->n; i++) {
		struct line nm = field(new->l[i], 0), id = field(new->l[i], 2), l = new->l[i];
		int used = 0, exists = 0, num = 0;
		if (!field(l, 3).p || !id.n || !nm.n || nm.p[0] == '#')
			continue;
		for (size_t k = 0; k < id.n && num >= 0; k++)
			num = isdigit((unsigned char)id.p[k]) && num < 100000 ? num * 10 + id.p[k] - '0' : -1;
		if (num < 0 || num >= 1000)
			continue;
		for (int k = 0; k < cur->n; k++) {
			exists |= eq(field(cur->l[k], 0), nm);
			used |= eq(field(cur->l[k], 2), id);
		}
		if (exists)
			continue;
		if (used) {
			say("%s: no anado %.*s, su numero %.*s ya esta en uso", name, (int)nm.n, nm.p, (int)id.n, id.p);
			continue;
		}
		if (group) { // sin los miembros de la ISO; audio, para quien ya este en video
			struct line m = eq(nm, (struct line){"audio", 5}) && video.p ? video : (struct line){"", 0};
			char *s;
			int c = asprintf(&s, "%.*s%.*s\n", (int)(field(l, 3).p - l.p), l.p, (int)m.n, m.p);
			if (c < 0)
				must(NULL);
			l = (struct line){s, c};
		}
		if (out->n)
			out->l[out->n - 1] = with_nl(out->l[out->n - 1]);
		add(out, with_nl(l));
		fprintf(f, "%s%.*s", n++ ? ", " : "", (int)nm.n, nm.p);
	}
	fclose(f);
	return n;
}

// ---- plan ----
struct step {
	const char *rel;
	struct data data; // contenido para /etc; !ok si no se escribe
	char *why;
	int prop;         // dejar la version del sistema en etc-new/
	int failed;
};
static struct step *steps;
static char **seen;
static int nsteps, nseen;

static void step(const char *rel, struct data d, int prop, const char *fmt, ...) {
	va_list ap;
	steps = must(realloc(steps, (nsteps + 1) * sizeof(*steps)));
	struct step *s = &steps[nsteps++];
	*s = (struct step){.rel = rel, .data = d, .prop = prop};
	va_start(ap, fmt);
	if (vasprintf(&s->why, fmt, ap) < 0)
		must(NULL);
	va_end(ap);
}

static int ends(const char *s, const char *e) {
	size_t a = strlen(s), b = strlen(e);
	return a >= b && !strcmp(s + a - b, e);
}

static void walk(const char *dir, const char *rel) {
	DIR *d = opendir(dir);
	struct dirent *e;
	if (!d)
		return;
	while ((e = readdir(d))) {
		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || strchr(e->d_name, '\n'))
			continue;
		char *p = path(dir, e->d_name), *r = *rel ? path(rel, e->d_name) : must(strdup(e->d_name));
		struct stat l, st;
		int skip = lstat(p, &l) != 0;
		if (!skip && S_ISDIR(l.st_mode))
			walk(p, r), skip = 1;
		else if (!skip && S_ISLNK(l.st_mode) && !stat(p, &st) && S_ISDIR(st.st_mode))
			skip = 1; // enlace a una carpeta
		for (size_t i = 0; i < sizeof(never) / sizeof(*never); i++)
			skip |= !strcmp(r, never[i]);
		if (!skip && !ends(r, ".aurora-etc") && !ends(r, ".aurora-new")) {
			seen = must(realloc(seen, (nseen + 1) * sizeof(*seen)));
			seen[nseen++] = r;
		}
		free(p);
	}
	closedir(d);
}

static int by_name(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static struct data get(const char *dir, const char *rel) {
	char *p = path(dir, rel);
	struct data d = slurp(p);
	free(p);
	return d;
}

static void plan(void) {
	const struct data none = {0};
	walk(newd, "");
	qsort(seen, nseen, sizeof(*seen), by_name);
	for (int i = 0; i < nseen; i++) {
		const char *rel = seen[i];
		struct data new = get(newd, rel), cur = get(etc, rel), base = get(based, rel);
		struct text tb, tn, tc, out;
		if (same(cur, new))
			continue;
		if (!strcmp(rel, "passwd") || !strcmp(rel, "group")) {
			char *names;
			if (!split(new, &tn) && !split(cur, &tc) && tc.n && accounts(rel, &tn, &tc, &out, &names))
				step(rel, join(&out), 0, "anado %s", names);
			continue;
		}
		if (!cur.ok) { // si hay base, lo borro el usuario
			if (!base.ok)
				step(rel, new, 0, "fichero nuevo");
			continue;
		}
		if (same(base, new)) // nada nuevo desde la ultima vez: lo que difiere es del usuario
			continue;
		if (!base.ok) {
			step(rel, none, 1, "distinto y sin version de referencia: no lo toco");
			continue;
		}
		if (same(cur, base)) {
			step(rel, new, 0, "actualizado (no lo habias cambiado)");
			continue;
		}
		int skipped = 0, done = -1;
		if (!split(base, &tb) && !split(new, &tn) && !split(cur, &tc))
			done = merge3(&tb, &tn, &tc, &out, &skipped);
		if (done < 0) {
			step(rel, none, 1, "lo has cambiado y no se puede fusionar: no lo toco");
			continue;
		}
		char extra[80] = "";
		if (skipped)
			snprintf(extra, sizeof(extra), "; %d sin aplicar para respetar lo tuyo", skipped);
		struct data d = join(&out);
		if (done && !same(d, cur))
			step(rel, d, skipped > 0, "%d cambios anadidos a tu version%s", done, extra);
		else
			step(rel, none, 1, "conservo tu version%s", extra);
	}
}

// ---- ordenes ----
static int backup(const char *from, const char *bk, const char *sub, const char *rel) { // 1 si existia
	char *src = path(from, rel), *d = path(bk, sub), *dst = path(d, rel);
	struct data c = slurp(src);
	if (c.ok && put(dst, c, src)) {
		fprintf(stderr, "[etc] no se pudo guardar copia de %s: %s; /etc no se toca\n", src, strerror(errno));
		exit(1);
	}
	free(src), free(d), free(dst);
	return c.ok;
}

static int listing(char ***v) { // copias completas, de la mas antigua a la mas nueva
	DIR *d = opendir(backd);
	struct dirent *e;
	int n = 0;
	*v = NULL;
	while (d && (e = readdir(d)))
		if (e->d_name[0] != '.') {
			*v = must(realloc(*v, (n + 1) * sizeof(**v)));
			(*v)[n++] = must(strdup(e->d_name));
		}
	if (d)
		closedir(d);
	if (n)
		qsort(*v, n, sizeof(**v), by_name);
	return n;
}

static int cmd_apply(int dry) {
	int writes = 0, nb = 0, bad = 0, ld = 0;
	if (access(newd, R_OK))
		return 0;
	plan();
	if (dry) {
		for (int i = 0; i < nsteps; i++)
			say("/etc/%s: %s", steps[i].rel, steps[i].why);
		if (!nsteps)
			say("/etc al dia");
		return 0;
	}
	char *probe = path(based, "x");
	if (mkdirs(probe) || access(based, W_OK)) {
		say("sin sitio donde guardar la referencia (%s): /etc no se toca", strerror(errno));
		return 0;
	}
	free(probe);
	chmod(state, 0755);
	char *stale = must(calloc(nseen + 1, 1)); // referencias que cambian
	for (int i = 0; i < nseen; i++)
		nb += stale[i] = !same(get(based, seen[i]), get(newd, seen[i]));
	for (int i = 0; i < nsteps; i++)
		writes += steps[i].data.ok;
	if (writes || nb) {
		// Primero la copia completa y su diario; hasta que estan en disco no cambia nada.
		char stamp[32], *bk, *log;
		size_t len;
		time_t now = time(NULL);
		struct data j = {.ok = 1};
		mkdir(backd, 0700);
		chmod(backd, 0700);
		strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", localtime(&now));
		bk = path(backd, stamp);
		while (mkdir(bk, 0700)) {
			if (errno != EEXIST) {
				fprintf(stderr, "[etc] %s: %s; /etc no se toca\n", bk, strerror(errno));
				return 1;
			}
			if (asprintf(&bk, "%sx", bk) < 0)
				must(NULL);
		}
		FILE *f = must(open_memstream(&j.p, &len));
		for (int i = 0; i < nsteps; i++) {
			if (!steps[i].data.ok)
				continue;
			char *d = path(bk, "put"), *w = path(d, steps[i].rel); // lo que se escribe, para el rollback
			if (put(w, steps[i].data, NULL)) {
				fprintf(stderr, "[etc] %s: %s; /etc no se toca\n", w, strerror(errno));
				return 1;
			}
			free(d), free(w);
			fprintf(f, "F%d%s\n", backup(etc, bk, "etc", steps[i].rel), steps[i].rel);
		}
		for (int i = 0; i < nseen; i++)
			if (stale[i])
				fprintf(f, "B%d%s\n", backup(based, bk, "base", seen[i]), seen[i]);
		fclose(f);
		j.n = len;
		log = path(bk, "journal");
		if (put(log, j, NULL)) {
			fprintf(stderr, "[etc] %s: %s; /etc no se toca\n", log, strerror(errno));
			return 1;
		}
		sync();
	}
	for (int i = 0; i < nsteps; i++) {
		struct step *s = &steps[i];
		char *dst = path(etc, s->rel), *src = path(newd, s->rel), *pr = path(propd, s->rel);
		int kept = s->prop && !put(pr, slurp(src), NULL);
		if (s->data.ok) {
			if (put(dst, s->data, !access(dst, F_OK) ? dst : src)) {
				s->failed = bad = 1;
				say("/etc/%s: no se pudo escribir (%s): queda como estaba", s->rel, strerror(errno));
				goto next;
			}
			ld |= !strcmp(s->rel, "ld.so.conf") || !strncmp(s->rel, "ld.so.conf.d/", 13);
		}
		say("/etc/%s: %s%s%s%s", s->rel, s->why, kept ? " (version del sistema en " : "", kept ? pr : "", kept ? ")" : "");
	next:
		free(dst), free(src), free(pr);
	}
	for (int i = 0; i < nseen; i++) {
		int fail = 0;
		for (int k = 0; k < nsteps; k++)
			fail |= steps[k].failed && !strcmp(steps[k].rel, seen[i]);
		if (!stale[i] || fail)
			continue;
		char *p = path(based, seen[i]);
		if (put(p, get(newd, seen[i]), NULL))
			bad = 1;
		free(p);
	}
	if (ld && !*root && system("ldconfig 2>/dev/null"))
		say("ldconfig fallo");
	char **v;
	int n = listing(&v);
	for (int i = 0; i < n - KEEP; i++)
		rm_rf(path(backd, v[i]));
	sync();
	return bad;
}

static int cmd_rollback(void) {
	char **v, *bk = NULL, *line;
	struct data j = {0};
	for (int n = listing(&v); n-- > 0 && !j.ok;) {
		bk = path(backd, v[n]);
		j = get(bk, "journal"); // sin diario, la copia no se llego a completar
	}
	if (!j.ok)
		return 0;
	char *was = path(bk, "etc"), *wrote = path(bk, "put"), *wbase = path(bk, "base");
	int bad = 0;
	for (char *s = j.p; (line = strsep(&s, "\n"));) {
		if (strlen(line) < 3)
			continue;
		int file = line[0] == 'F', had = line[1] == '1';
		const char *rel = line + 2;
		char *p = path(file ? etc : based, rel), *src = path(file ? was : wbase, rel);
		if (file && !same(slurp(p), get(wrote, rel))) {
			say("/etc/%s: cambiado despues de actualizar, lo dejo como esta", rel);
			continue;
		}
		int r = had ? put(p, slurp(src), src) : unlink(p) && errno != ENOENT;
		if (r) {
			say("%s: no se pudo restaurar (%s)", p, strerror(errno));
			bad = 1;
		} else if (file) {
			say("/etc/%s: restaurado", rel);
		}
	}
	if (!bad)
		rm_rf(bk);
	sync();
	return bad;
}

int main(int argc, char **argv) {
	const char *e, *c = argc == 2 ? argv[1] : "";
	if ((e = getenv("AURORA_UPDATE_ROOT")))
		root = e;
	if ((e = getenv("AURORA_UPDATE_STATE")))
		state = e;
	snprintf(etc, sizeof(etc), "%s/etc", root);
	snprintf(newd, sizeof(newd), "%s/usr/share/aurora/etc", root);
	snprintf(based, sizeof(based), "%s/etc-base", state);
	snprintf(backd, sizeof(backd), "%s/etc-backup", state);
	snprintf(propd, sizeof(propd), "%s/etc-new", state);
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (!strcmp(c, "status") || !strcmp(c, "apply"))
		return cmd_apply(*c == 's');
	if (!strcmp(c, "rollback"))
		return cmd_rollback();
	fprintf(stderr, "uso: aurora-etc status|apply|rollback\n");
	return 2;
}
