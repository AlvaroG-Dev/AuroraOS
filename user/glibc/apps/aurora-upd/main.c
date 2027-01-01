// aurora-upd: la parte de aurora-update que toca muchos ficheros, en un solo proceso (en bash eran tres o
// cuatro procesos por fichero y una copia de todo lo reemplazado).
//
//   aurora-upd save    RAIZ VIEJO COPIA TODO DEL     guarda lo que se va a cambiar. Los ficheros, con un
//                      enlace duro en VIEJO (mismo disco que la raiz): ni se leen ni ocupan mas.
//                      COPIA/existing y COPIA/added: lo que habia y lo que sera nuevo. Si ya existen, se
//                      anade solo lo que no estuviera (VIEJO sigue siendo la version de partida).
//   aurora-upd apply   RAIZ NUEVO TODO DEL           pone lo preparado en NUEVO: dueño y permisos del
//                      manifiesto y rename (cada fichero es el viejo o el nuevo, nunca a medias)
//   aurora-upd restore RAIZ VIEJO COPIA              deshace apply. Se puede repetir si se corta.
//   aurora-upd idle    ORDEN...                      ejecuta ORDEN con CPU y disco de minima prioridad
//
// TODO: lineas del manifiesto (tipo, sha256|destino, modo, uid:gid, ruta). DEL: tipo, ruta.
// RAIZ vacia = /. Con RAIZ (pruebas en el host) no se cambia el dueño.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

static int fallos;
static const char *root;

static void falla(const char *que, const char *p) {
  fprintf(stderr, "[upd] %s %s: %s\n", que, p, strerror(errno));
  fallos++;
}

static FILE *abre(const char *dir, const char *n, const char *m) {
  char p[PATH_MAX];
  snprintf(p, sizeof(p), "%s%s%s", dir, *n ? "/" : "", n);
  FILE *f = fopen(p, m);
  if (!f) {
    falla("no se puede abrir", p);
    exit(1);
  }
  return f;
}

static void cierra(FILE *f) {
  if (fflush(f) || fsync(fileno(f)))
    falla("no se puede escribir", "la copia");
  fclose(f);
}

// Siguiente linea sin '\n'; 0 al acabar.
static int linea(FILE *f, char **b, size_t *cap) {
  ssize_t n = getline(b, cap, f);
  if (n <= 0)
    return 0;
  if ((*b)[n - 1] == '\n')
    (*b)[n - 1] = 0;
  return 1;
}

static int campos(char *l, char **c, int n) {
  int i = 0;
  while (i < n && l)
    c[i++] = strsep(&l, "\t");
  return i == n;
}

// Crea los directorios que falten por encima de p.
static void padres(char *p, mode_t m) {
  for (char *s = strchr(p + 1, '/'); s; s = strchr(s + 1, '/')) {
    *s = 0;
    mkdir(p, m);
    *s = '/';
  }
}

static int copia(const char *de, const char *a, const struct stat *st) {
  static char buf[1 << 18];
  int i = open(de, O_RDONLY | O_CLOEXEC);
  if (i < 0)
    return -1;
  unlink(a);
  int o = open(a, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600), r = o < 0 ? -1 : 0;
  while (!r) {
    ssize_t n = read(i, buf, sizeof(buf));
    if (n <= 0) {
      r = n < 0 ? -1 : 0;
      break;
    }
    for (ssize_t k = 0; k < n && !r;) {
      ssize_t w = write(o, buf + k, n - k);
      if (w < 0)
        r = -1;
      else
        k += w;
    }
  }
  if (!r && ((!*root && fchown(o, st->st_uid, st->st_gid)) || fchmod(o, st->st_mode & 07777)))
    r = -1;
  int e = errno;
  close(i);
  if (o >= 0)
    close(o);
  if (r)
    unlink(a);
  errno = e;
  return r;
}

// Enlace duro; si no se puede (otro disco, demasiados enlaces), copia.
static int enlaza(const char *de, const char *a, const struct stat *st) {
  unlink(a);
  return link(de, a) ? copia(de, a, st) : 0;
}

static int enlace_simbolico(const char *de, const char *a) {
  char t[PATH_MAX];
  ssize_t n = readlink(de, t, sizeof(t) - 1);
  if (n < 0)
    return -1;
  t[n] = 0;
  unlink(a);
  return symlink(t, a);
}

// Rutas ya anotadas en la copia (la de una actualizacion anterior que aun no se ha probado).
static char **ya;
static size_t nya;
static int cmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static void lee_ya(const char *cop, const char *n) {
  char p[PATH_MAX], *l = NULL;
  size_t cap = 0;
  snprintf(p, sizeof(p), "%s/%s", cop, n);
  FILE *f = fopen(p, "r");
  if (!f)
    return;
  while (linea(f, &l, &cap)) {
    ya = realloc(ya, (nya + 1) * sizeof(*ya));
    if (!ya || !(ya[nya++] = strdup(l)))
      exit(1);
  }
  fclose(f);
}

static void guarda(const char *viejo, const char *r, FILE *hay, FILE *nuevo) {
  char p[PATH_MAX], q[PATH_MAX];
  struct stat st;
  if (nya && bsearch(&r, ya, nya, sizeof(*ya), cmp))
    return;
  snprintf(p, sizeof(p), "%s/%s", root, r);
  snprintf(q, sizeof(q), "%s/%s", viejo, r);
  if (lstat(p, &st)) {
    if (errno != ENOENT && errno != ENOTDIR)
      falla("no se puede leer", p);
    fprintf(nuevo, "%s\n", r);
    return;
  }
  padres(q, 0700);
  int e = 0;
  if (S_ISDIR(st.st_mode)) {
    if (mkdir(q, 0700) && errno != EEXIST)
      e = -1;
    else if ((!*root && chown(q, st.st_uid, st.st_gid)) || chmod(q, st.st_mode & 07777))
      e = -1;
  } else if (S_ISLNK(st.st_mode))
    e = enlace_simbolico(p, q);
  else if (S_ISREG(st.st_mode))
    e = enlaza(p, q, &st);
  else
    return; // no es nuestro
  if (e)
    falla("no se puede guardar", p);
  fprintf(hay, "%s\n", r);
}

static int save(const char *viejo, const char *cop, const char *todo, const char *del) {
  char *l = NULL, *c[5];
  size_t cap = 0;
  lee_ya(cop, "existing");
  lee_ya(cop, "added");
  if (nya)
    qsort(ya, nya, sizeof(*ya), cmp);
  FILE *hay = abre(cop, "existing", "a"), *nuevo = abre(cop, "added", "a");
  FILE *f = abre(todo, "", "r");
  while (linea(f, &l, &cap))
    if (campos(l, c, 5))
      guarda(viejo, c[4], hay, nuevo);
  fclose(f);
  f = abre(del, "", "r");
  while (linea(f, &l, &cap))
    if (campos(l, c, 2))
      guarda(viejo, c[1], hay, nuevo);
  fclose(f);
  cierra(hay);
  cierra(nuevo);
  return fallos != 0;
}

static int dueno(const char *p, const char *o) {
  unsigned u, g;
  if (*root)
    return 0;
  return sscanf(o, "%u:%u", &u, &g) == 2 ? lchown(p, u, g) : (errno = EINVAL, -1);
}

// Una entrada del manifiesto. 1 = su sitio lo ocupa un directorio (se reintenta tras los borrados).
static int pon(const char *nuevo, char **c, int ultima) {
  char p[PATH_MAX], n[PATH_MAX], t[PATH_MAX];
  struct stat st;
  mode_t m = strtoul(c[2], NULL, 8) & 07777;
  snprintf(p, sizeof(p), "%s/%s", root, c[4]);
  snprintf(t, sizeof(t), "%s/%s.aurora-new", root, c[4]);
  padres(p, 0755);
  if (*c[0] == 'd') {
    if (stat(p, &st) || !S_ISDIR(st.st_mode)) {
      unlink(p);
      if (mkdir(p, 0755)) {
        falla("no se puede crear", p);
        return 0;
      }
    }
    if (dueno(p, c[3]) || chmod(p, m))
      falla("no se puede cambiar", p);
    return 0;
  }
  const char *de = t;
  if (*c[0] == 'l') {
    unlink(t);
    if (symlink(c[1], t)) {
      falla("no se puede crear", p);
      return 0;
    }
  } else if (*c[0] == 'f') {
    snprintf(n, sizeof(n), "%s/%s", nuevo, c[4]);
    de = n;
    if (dueno(n, c[3]) || chmod(n, m)) {
      falla("no esta preparado", n);
      return 0;
    }
  } else
    return 0;
  int r = rename(de, p);
  if (r && errno == EXDEV && !lstat(n, &st)) {
    r = copia(n, t, &st) ? -1 : rename(t, p);
  }
  if (r && errno == EISDIR) {
    if (!ultima)
      return 1;
    r = rmdir(p) ? -1 : rename(de, p);
  }
  if (r)
    falla("no se puede poner", p);
  return 0;
}

static int apply(const char *nuevo, const char *todo, const char *del) {
  char *l = NULL, *c[5], p[PATH_MAX];
  size_t cap = 0;
  char **luego = NULL;
  size_t nl = 0;
  FILE *f = abre(todo, "", "r");
  while (linea(f, &l, &cap)) {
    char *copia_l = strdup(l);
    if (campos(l, c, 5) && pon(nuevo, c, 0)) {
      luego = realloc(luego, (nl + 1) * sizeof(*luego));
      if (!luego || !copia_l)
        exit(1);
      luego[nl++] = copia_l;
    } else
      free(copia_l);
  }
  fclose(f);
  // Borrados: las rutas vienen ordenadas, al reves los directorios quedan vacios antes de su turno.
  char **b = NULL;
  size_t nb = 0;
  f = abre(del, "", "r");
  while (linea(f, &l, &cap)) {
    b = realloc(b, (nb + 1) * sizeof(*b));
    if (!b || !(b[nb++] = strdup(l)))
      exit(1);
  }
  fclose(f);
  while (nb--)
    if (campos(b[nb], c, 2)) {
      struct stat st;
      snprintf(p, sizeof(p), "%s/%s", root, c[1]);
      if (lstat(p, &st))
        continue;
      if (S_ISDIR(st.st_mode))
        rmdir(p); // con ficheros de otros dentro, se queda
      else if (unlink(p))
        falla("no se puede borrar", p);
    }
  for (size_t i = 0; i < nl; i++)
    if (campos(luego[i], c, 5))
      pon(nuevo, c, 1);
  return fallos != 0;
}

static int restore(const char *viejo, const char *cop) {
  char *l = NULL, p[PATH_MAX], q[PATH_MAX], t[PATH_MAX];
  size_t cap = 0, nb = 0;
  char **b = NULL;
  struct stat so, sn;
  FILE *f = abre(cop, "added", "r");
  while (linea(f, &l, &cap)) {
    b = realloc(b, (nb + 1) * sizeof(*b));
    if (!b || !(b[nb++] = strdup(l)))
      exit(1);
  }
  fclose(f);
  while (nb--) {
    snprintf(p, sizeof(p), "%s/%s", root, b[nb]);
    if (!lstat(p, &sn) && (S_ISDIR(sn.st_mode) ? rmdir(p) && errno != ENOTEMPTY : unlink(p)))
      falla("no se puede borrar", p);
  }
  f = abre(cop, "existing", "r");
  while (linea(f, &l, &cap)) {
    snprintf(p, sizeof(p), "%s/%s", root, l);
    snprintf(q, sizeof(q), "%s/%s", viejo, l);
    snprintf(t, sizeof(t), "%s/%s.aurora-new", root, l);
    if (lstat(q, &so)) {
      falla("falta en la copia", q);
      continue;
    }
    padres(p, 0755);
    if (S_ISDIR(so.st_mode)) {
      if (lstat(p, &sn) || !S_ISDIR(sn.st_mode)) {
        unlink(p);
        mkdir(p, 0755);
      }
      if ((!*root && chown(p, so.st_uid, so.st_gid)) || chmod(p, so.st_mode & 07777))
        falla("no se puede restaurar", p);
      continue;
    }
    // Ya es el mismo fichero (no se llego a cambiar): rename entre dos nombres suyos no hace nada.
    if (!lstat(p, &sn)) {
      if (sn.st_ino == so.st_ino && sn.st_dev == so.st_dev)
        continue;
      if (S_ISDIR(sn.st_mode))
        rmdir(p);
    }
    if ((S_ISLNK(so.st_mode) ? enlace_simbolico(q, t) : enlaza(q, t, &so)) || rename(t, p))
      falla("no se puede restaurar", p);
  }
  fclose(f);
  return fallos != 0;
}

int main(int argc, char **argv) {
  const char *o = argc > 1 ? argv[1] : "";
  if (!strcmp(o, "idle") && argc > 2) {
    if (nice(19) == -1)
      errno = 0;
    syscall(SYS_ioprio_set, 1 /* este proceso */, 0, 3 << 13 /* IDLE */);
    execvp(argv[2], argv + 2);
    perror(argv[2]);
    return 127;
  }
  root = argc > 2 ? argv[2] : "";
  umask(022);
  if (!strcmp(o, "save") && argc == 7)
    return save(argv[3], argv[4], argv[5], argv[6]);
  if (!strcmp(o, "apply") && argc == 6)
    return apply(argv[3], argv[4], argv[5]);
  if (!strcmp(o, "restore") && argc == 5)
    return restore(argv[3], argv[4]);
  fprintf(stderr, "uso: aurora-upd save|apply|restore|idle ... (lo usa aurora-update)\n");
  return 2;
}
