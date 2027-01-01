// user/lib/aurora_filedialog.h — el selector de archivos de Aurora.
//
// Lo usan las apps nativas (aui_file_dialog) y, a través de /usr/bin/selector y del
// portal (user/aurora-portal), todas las apps de Linux. Lo incluye aurora_dialogs.h.
//
//   aui_fd_req_t r;  aui_fd_init(&r);  r.save = 1;  r.name = "foto.png";  ...
//   if (aui_file_dialog_ex(&r)) for (i = 0; i < r.nout; i++) r.out[i] ...
//
// Abrir o guardar, varios archivos (Ctrl/Mayús + clic o las casillas), elegir
// carpeta, tipos de archivo, opciones de la app y crear carpetas. Se adapta a la
// pantalla: nunca es más alto que la zona útil.
#pragma once

#define AUI_FD_MAXFILTER 128
#define AUI_FD_MAXCHOICE 6
#define AUI_FD_MAXOPT 64

typedef struct {
  char *name;  // "Imágenes"
  char *globs; // "*.png;*.jpg" ("" o "*" = todos)
} aui_fd_filter_t;

typedef struct {
  char *id, *label;
  int nopt; // 0 = casilla: value "true" / "false"
  char *opt_id[AUI_FD_MAXOPT], *opt_label[AUI_FD_MAXOPT];
  char value[128]; // id de la opción elegida
} aui_fd_choice_t;

typedef struct {
  int save;    // guardar (pide nombre y avisa antes de reemplazar)
  int folder;  // se elige una carpeta
  int both;    // vale un archivo o una carpeta
  int multi;   // se puede elegir más de uno
  int parent;  // ventana sobre la que sale (id, también de otro proceso) o -1
  int modal;
  const char *title, *accept, *start_dir, *name;
  aui_fd_filter_t filter[AUI_FD_MAXFILTER];
  int nfilter, cur_filter;
  aui_fd_choice_t choice[AUI_FD_MAXCHOICE];
  int nchoice;
  char **out; // rutas completas elegidas
  int nout;
} aui_fd_req_t;

typedef struct {
  char *name;
  int is_dir, marked, hidden;
  int64_t size, mtime;
} aui_fd_ent_t;

typedef struct {
  aui_fd_ent_t *all; // carpeta entera
  int nall, cap;
  int *vis; // índices que se enseñan (filtro, ocultos, orden)
  int nvis;
  char dir[1024];
  int show_hidden, sort, desc; // sort: 0 nombre, 1 fecha, 2 tamaño
  aui_fd_req_t *rq;
} aui_fd_list_t;

struct aui_dirent64 {
  uint64_t d_ino;
  int64_t d_off;
  unsigned short d_reclen;
  unsigned char d_type;
  char d_name[];
};

static inline void aui_fd_init(aui_fd_req_t *r) {
  memset(r, 0, sizeof(*r));
  r->parent = -1;
  r->modal = 1;
}

static inline int aui__lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

static inline int aui__ncmp(const char *x, const char *y) {
  for (;; x++, y++) {
    int cx = aui__lower((unsigned char)*x), cy = aui__lower((unsigned char)*y);
    if (cx != cy || !cx)
      return cx - cy;
  }
}

// Comodines * ? y [abc] sin distinguir mayúsculas; `p` acaba en `pe`.
static inline int aui__glob(const char *p, const char *pe, const char *s) {
  while (p < pe) {
    if (*p == '*') {
      while (p < pe && *p == '*')
        p++;
      if (p == pe)
        return 1;
      for (; *s; s++)
        if (aui__glob(p, pe, s))
          return 1;
      return 0;
    }
    if (!*s)
      return 0;
    int c = aui__lower((unsigned char)*s);
    if (*p == '[') {
      const char *q = p + 1;
      int neg = q < pe && (*q == '!' || *q == '^'), ok = 0;
      q += neg;
      for (const char *q0 = q; q < pe && (*q != ']' || q == q0); q++) {
        int a = aui__lower((unsigned char)*q), b = a;
        if (q + 2 < pe && q[1] == '-' && q[2] != ']') {
          b = aui__lower((unsigned char)q[2]);
          q += 2;
        }
        ok |= c >= a && c <= b;
      }
      if (ok == neg)
        return 0;
      p = q < pe ? q + 1 : pe;
    } else {
      if (*p != '?' && aui__lower((unsigned char)*p) != c)
        return 0;
      p++;
    }
    s++;
  }
  return !*s;
}

static inline int aui__fd_match(const aui_fd_filter_t *f, const char *name) {
  const char *g = f->globs;
  if (!g || !*g)
    return 1;
  while (*g) {
    const char *e = g;
    while (*e && *e != ';')
      e++;
    if (e > g && aui__glob(g, e, name))
      return 1;
    g = *e ? e + 1 : e;
  }
  return 0;
}

// Extensión que pone un filtro al guardar: la del primer patrón "*.ext" (".ext").
static inline int aui__fd_ext(const aui_fd_filter_t *f, char *out, int cap) {
  const char *g = f->globs;
  int n = 0;
  if (!g || g[0] != '*' || g[1] != '.')
    return 0;
  for (g++; *g && *g != ';' && n < cap - 1; g++) {
    if (*g == '[' && g[1] && g[2] && g[3] == ']') { // [Pp] de GTK
      out[n++] = (char)aui__lower((unsigned char)g[1]);
      g += 3;
    } else if (*g == '*' || *g == '?' || *g == '[') {
      return 0;
    } else {
      out[n++] = *g;
    }
  }
  out[n] = 0;
  return n > 1;
}

static inline void aui__join(char *out, size_t cap, const char *dir, const char *name) {
  snprintf(out, cap, strcmp(dir, "/") ? "%s/%s" : "%s%s", dir, name);
}

static inline int aui__stat(const char *path, stat_t *st) {
  return syscall(SYS_FSTATAT, (uint64_t)(int64_t)AT_FDCWD, (uint64_t)path, (uint64_t)st, 0, 0) == 0;
}
static inline int aui__is_dir(const char *path) {
  stat_t st;
  return aui__stat(path, &st) && (st.st_mode & 0170000) == 0040000;
}

static aui_fd_list_t *aui__fd_sorting;
static inline int aui__fd_cmp(const void *pa, const void *pb) {
  const aui_fd_list_t *l = aui__fd_sorting;
  const aui_fd_ent_t *a = &l->all[*(const int *)pa], *b = &l->all[*(const int *)pb];
  if (a->is_dir != b->is_dir)
    return b->is_dir - a->is_dir;
  int64_t d = l->sort == 1 ? a->mtime - b->mtime : l->sort == 2 ? a->size - b->size : 0;
  int r = d ? (d > 0 ? 1 : -1) : aui__ncmp(a->name, b->name);
  return l->desc ? -r : r;
}

// Rehace lo que se ve: filtro elegido, ocultos y orden.
static inline void aui__fd_view(aui_fd_list_t *l) {
  const aui_fd_req_t *r = l->rq;
  const aui_fd_filter_t *f = r->nfilter && !r->folder ? &r->filter[r->cur_filter] : NULL;
  l->nvis = 0;
  for (int i = 0; i < l->nall; i++) {
    aui_fd_ent_t *e = &l->all[i];
    if ((e->hidden && !l->show_hidden) || (!e->is_dir && r->folder) ||
        (!e->is_dir && f && !aui__fd_match(f, e->name))) {
      e->marked = 0;
      continue;
    }
    l->vis[l->nvis++] = i;
  }
  aui__fd_sorting = l;
  qsort(l->vis, (size_t)l->nvis, sizeof(int), aui__fd_cmp);
}

static inline void aui__fd_free(aui_fd_list_t *l) {
  for (int i = 0; i < l->nall; i++)
    free(l->all[i].name);
  free(l->all);
  free(l->vis);
  l->all = NULL;
  l->vis = NULL;
  l->nall = l->nvis = l->cap = 0;
}

// Entra en `dir`. Si no se puede leer devuelve 0 y todo sigue como estaba.
static inline int aui__fd_enter(aui_fd_list_t *l, const char *dir) {
  char path[1024];
  snprintf(path, sizeof(path), "%s", dir);
  int fd = (int)syscall(SYS_OPENAT, (uint64_t)(int64_t)AT_FDCWD, (uint64_t)path,
                        (uint64_t)(O_RDONLY | 0x10000), 0, 0);
  if (fd < 0)
    return 0;
  aui_fd_list_t n = {0};
  static char buf[32768];
  for (;;) {
    long got = syscall(SYS_GETDENTS64, (uint64_t)fd, (uint64_t)buf, sizeof(buf), 0, 0);
    if (got <= 0)
      break;
    for (long off = 0; off < got;) {
      struct aui_dirent64 *d = (struct aui_dirent64 *)(buf + off);
      off += d->d_reclen;
      if (!strcmp(d->d_name, ".") || !strcmp(d->d_name, ".."))
        continue;
      if (n.nall == n.cap) {
        int c = n.cap ? n.cap * 2 : 256;
        aui_fd_ent_t *a = (aui_fd_ent_t *)realloc(n.all, (size_t)c * sizeof(*a));
        if (!a)
          break;
        n.all = a;
        n.cap = c;
      }
      aui_fd_ent_t *e = &n.all[n.nall];
      memset(e, 0, sizeof(*e));
      size_t len = strlen(d->d_name);
      e->name = (char *)malloc(len + 1);
      if (!e->name)
        break;
      memcpy(e->name, d->d_name, len + 1);
      e->hidden = d->d_name[0] == '.';
      e->is_dir = d->d_type == 4;
      e->size = -1;
      n.nall++;
      char full[1400];
      aui__join(full, sizeof(full), path, d->d_name);
      stat_t st;
      if (aui__stat(full, &st)) {
        e->is_dir = (st.st_mode & 0170000) == 0040000;
        e->size = st.st_size;
        e->mtime = st.st_mtime_sec;
      }
    }
  }
  close(fd);
  n.vis = (int *)malloc((size_t)(n.nall + 1) * sizeof(int));
  if (!n.vis) {
    aui__fd_free(&n);
    return 0;
  }
  aui__fd_free(l);
  l->all = n.all;
  l->nall = n.nall;
  l->cap = n.cap;
  l->vis = n.vis;
  snprintf(l->dir, sizeof(l->dir), "%s", path);
  aui__fd_view(l);
  return 1;
}

static inline void aui__fmt_size(int64_t sz, char *o, int cap) {
  static const char *const u[] = {"B", "KB", "MB", "GB", "TB"};
  int k = 0;
  int64_t v = sz * 10;
  while (v >= 10240 && k < 4) {
    v /= 1024;
    k++;
  }
  if (sz < 0) snprintf(o, (size_t)cap, "-");
  else if (k && v < 100) snprintf(o, (size_t)cap, "%ld,%ld %s", (long)(v / 10), (long)(v % 10), u[k]);
  else snprintf(o, (size_t)cap, "%ld %s", (long)(v / 10), u[k]);
}

static inline const char *aui__fd_icon(const aui_fd_ent_t *e) {
  static const char *const t[][2] = {
      {"image", "*.png;*.jpg;*.jpeg;*.gif;*.bmp;*.webp;*.svg;*.ppm;*.tif;*.tiff;*.heic;*.ico"},
      {"audio", "*.mp3;*.ogg;*.wav;*.flac;*.opus;*.m4a;*.aac"},
      {"video", "*.mp4;*.mkv;*.webm;*.avi;*.mov;*.m4v"},
      {"package", "*.zip;*.tar;*.gz;*.xz;*.bz2;*.zst;*.7z;*.rar;*.deb;*.iso"},
      {"exec", "*.exe;*.msi;*.appimage;*.run"}};
  if (e->is_dir)
    return "folder";
  for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
    aui_fd_filter_t f = {NULL, (char *)t[i][1]};
    if (aui__fd_match(&f, e->name))
      return t[i][0];
  }
  return "file";
}

static inline void aui__fd_out(aui_fd_req_t *r, const char *path) {
  char **o = (char **)realloc(r->out, (size_t)(r->nout + 1) * sizeof(char *));
  size_t n = strlen(path) + 1;
  char *c = (char *)malloc(n);
  if (!o || !c)
    return;
  memcpy(c, path, n);
  r->out = o;
  r->out[r->nout++] = c;
}

// Lo que se pulsa. Filas de la lista: AUI_FD_ROW + índice visible.
enum {
  AUI_FD_NONE = -1, AUI_FD_UP = 1, AUI_FD_NEWDIR, AUI_FD_HIDDEN, AUI_FD_CANCEL, AUI_FD_OK,
  AUI_FD_FILTER, AUI_FD_SORT = 10, AUI_FD_CHOICE = 20, AUI_FD_PLACE = 40, AUI_FD_LISTOPT = 100,
  AUI_FD_ROW = 1000
};

typedef struct { char path[300]; const char *label, *icon; } aui_fd_place_t;

static inline int aui__fd_places(aui_fd_place_t *pl, int max) {
  const char *home = getenv("HOME");
  if (!home || !home[0])
    home = "/";
  static const char *const cand[][3] = {
      {"", "Inicio", "sim-user-home"}, {"Escritorio", "Escritorio", "sim-video-display"},
      {"Documentos", "Documentos", "sim-x-office-document"}, {"Descargas", "Descargas", "sim-folder-download"},
      {"Imágenes", "Imágenes", "sim-image-x-generic"}, {"Imagenes", "Imágenes", "sim-image-x-generic"},
      {"Música", "Música", "sim-audio-volume-high"}, {"Vídeos", "Vídeos", "sim-applications-multimedia"}};
  int n = 0;
  for (unsigned i = 0; i < sizeof(cand) / sizeof(cand[0]) && n < max - 1; i++) {
    if (!cand[i][0][0])
      snprintf(pl[n].path, sizeof(pl[n].path), "%s", home);
    else
      aui__join(pl[n].path, sizeof(pl[n].path), home, cand[i][0]);
    if (!aui__is_dir(pl[n].path))
      continue;
    pl[n].label = cand[i][1];
    pl[n++].icon = cand[i][2];
  }
  if (n < max - 1 && aui__is_dir("/media")) {
    snprintf(pl[n].path, sizeof(pl[n].path), "/media");
    pl[n].label = "Unidades USB";
    pl[n++].icon = "sim-drive-removable-media";
  }
  snprintf(pl[n].path, sizeof(pl[n].path), "/");
  pl[n].label = "Equipo";
  pl[n++].icon = "sim-computer";
  return n;
}

static inline void aui__check(aui_canvas_t *c, const aui_pal_t *P, int x, int y, int s, int on) {
  aui_fill_round(c, x, y, s, s, 5, on ? aui_dlg_accent : P->dim);
  if (on)
    aic_draw(c, "sim-object-select", x + 2, y + 2, s - 4, 0xFFFFFFFF);
  else
    aui_fill_round(c, x + 1, y + 1, s - 2, s - 2, 4, P->panel);
}

// Botón que abre una lista: texto y flecha.
static inline void aui__combo(aui_canvas_t *c, const aui_pal_t *P, int x, int y, int w, int h,
                              const char *s, int hover, const font_aa_t *fr) {
  aui_fill_round(c, x, y, w, h, 9, hover ? P->hover : P->field);
  aui_text_box(c, x + 12, y, w - 42, h, s, P->text, fr, 0);
  aic_draw(c, "sim-pan-down", x + w - 24, y + (h - 14) / 2, 14, P->dim);
}

// Cambia el filtro al guardar: la extensión del nombre pasa a ser la del tipo nuevo.
static inline void aui__fd_rename(aui_fd_req_t *r, int old, char *nm, int cap) {
  char a[32], b[32];
  int n = (int)strlen(nm);
  if (!r->save || !n || !aui__fd_ext(&r->filter[r->cur_filter], b, sizeof(b)) ||
      aui__fd_match(&r->filter[r->cur_filter], nm))
    return;
  if (aui__fd_ext(&r->filter[old], a, sizeof(a)) && aui__fd_match(&r->filter[old], nm)) {
    char *dot = strrchr(nm, '.');
    if (dot && dot != nm)
      *dot = 0;
  }
  n = (int)strlen(nm);
  snprintf(nm + n, (size_t)(cap - n), "%s", b);
}

// Devuelve 1 si hay elección (r->out / r->nout, r->cur_filter y r->choice[].value).
static inline int aui_file_dialog_ex(aui_fd_req_t *r) {
  const font_aa_t *fr = font_system_ui();
  if (!fr)
    return 0;
  uint32_t scr = sys_screen_size();
  int sw = (int)(scr >> 16), sh = (int)(scr & 0xFFFF);
  if (sw < 640 || sh < 480) {
    sw = 1024;
    sh = 768;
  }
  // Zona útil: sin la barra de menús (28) ni el Dock (96).
  int W = sw - 80 < 860 ? sw - 80 : 860;
  int ch = sh - 28 - 96 - AUI_TITLEBAR_H - 20;
  if (ch > 600)
    ch = 600;
  const int SIDE = 176, ROW = 32, LIST_Y = 58 + 28, LIST_X = SIDE + 16, LIST_W = W - LIST_X - 16;
  const int bw = 112, bh = 36, by = ch - 16 - bh;
  const int choice_y = by - 8 - r->nchoice * 38, name_y = choice_y - 6 - 38;
  const int list_end = r->folder ? choice_y - 8 : name_y - 10;
  const int vis = (list_end - LIST_Y - 8) / ROW > 3 ? (list_end - LIST_Y - 8) / ROW : 3;
  const int LIST_H = list_end - LIST_Y > vis * ROW + 8 ? list_end - LIST_Y : vis * ROW + 8;
  const int date_w = LIST_W >= 520 ? 120 : 0, size_w = r->folder ? 0 : 84;
  uint32_t *px = (uint32_t *)malloc((size_t)W * (size_t)ch * 4);
  if (!px)
    return 0;
  const char *title = r->title && r->title[0] ? r->title
                      : r->folder ? "Elegir carpeta" : r->save ? "Guardar como" : "Abrir";
  int win = aui__create_fixed_window(W, ch + AUI_TITLEBAR_H, title);
  if (win < 0) {
    free(px);
    return 0;
  }
  if (r->parent >= 0)
    sys_win_set_parent(win, r->parent, r->modal);
  aui_canvas_t cv = {px, W, ch};
  aui_fd_place_t pl[12];
  int npl = aui__fd_places(pl, 12);
  while (npl > 1 && 14 + npl * 36 > ch - 48)
    npl--;
  if (r->cur_filter < 0 || r->cur_filter >= r->nfilter)
    r->cur_filter = 0;

  static aui_fd_list_t l;
  memset(&l, 0, sizeof(l));
  l.rq = r;
  if (!(r->start_dir && r->start_dir[0] && aui__fd_enter(&l, r->start_dir)) && !aui__fd_enter(&l, pl[0].path))
    aui__fd_enter(&l, "/");
  char nm[256];
  snprintf(nm, sizeof(nm), "%s", r->name ? r->name : "");
  aui_field_t f = {nm, (int)sizeof(nm), (int)strlen(nm), 0};
  f.sel_all = f.len > 0 && r->save;
  int sel = -1, anchor = -1, scroll = 0, dirty = 1, result = 0, hover = -1, pressed = -1;
  int esc_pending = 0, caret = 1, last_row = -1;
  // Lista desplegada: -1 ninguna, -2 filtros, i >= 0 opción i.
  int dd = -1, dd_x = 0, dd_y = 0, dd_w = 0, dd_n = 0, dd_vis = 0, dd_scroll = 0;
  uint64_t blink = aui__now_ms(), last_click = 0;
  uint32_t theme_seen = sys_theme_get();
  const int bx[2] = {W - 16 - 2 * bw - 10, W - 16 - bw};
  const char *labs[2] = {"Cancelar", r->accept && r->accept[0] ? r->accept
                                     : r->folder ? "Elegir" : r->save ? "Guardar" : "Abrir"};
  const int top_y = 12, top_h = 34, nd_x = W - 16 - top_h;
  const int fil_w = bx[0] - LIST_X - 12 < 280 ? bx[0] - LIST_X - 12 : 280;
  const int cho_w = 240;
  const int hid_y = ch - 44;

  for (;;) {
    int nmark = 0;
    for (int i = 0; i < l.nvis; i++)
      nmark += l.all[l.vis[i]].marked;
    if (dirty) {
      const aui_pal_t *P = (theme_seen & 1) ? &AUI_PAL_LIGHT : &AUI_PAL_DARK;
      aui_fill(&cv, 0, 0, W, ch, P->bg);
      aui_fill(&cv, 0, 0, SIDE, ch, P->panel);
      for (int i = 0; i < npl; i++) {
        int on = !strcmp(pl[i].path, l.dir), y = 14 + i * 36;
        if (on || hover == AUI_FD_PLACE + i)
          aui_fill_round(&cv, 10, y, SIDE - 20, 34, 9, on ? aui_mix(P->panel, aui_dlg_accent, 70) : P->hover);
        aic_draw(&cv, pl[i].icon, 20, y + 9, 16, on ? aui_dlg_accent : P->dim);
        aui_text_box(&cv, 46, y, SIDE - 62, 34, pl[i].label, P->text, fr, 0);
      }
      aui__check(&cv, P, 20, hid_y + 7, 18, l.show_hidden);
      aui_text_box(&cv, 46, hid_y, SIDE - 56, 32, "Ver ocultos", P->dim, fr, 0);
      // Subir, ruta y carpeta nueva.
      aui_fill_round(&cv, LIST_X, top_y, top_h, top_h, 9, hover == AUI_FD_UP ? P->hover : P->field);
      aic_draw(&cv, "sim-go-up", LIST_X + 8, top_y + 8, 18, P->text);
      int path_w = nd_x - 8 - (LIST_X + top_h + 8);
      aui_fill_round(&cv, LIST_X + top_h + 8, top_y, path_w, top_h, 9, P->field);
      const char *s = l.dir;
      while (*s && ui_text_width(fr, s) > path_w - 24) { // se quita por carpetas enteras
        const char *n = strchr(s + 1, '/');
        if (!n)
          break;
        s = n;
      }
      aui_text_box(&cv, LIST_X + top_h + 20, top_y, path_w - 24, top_h, s, P->text, fr, 0);
      aui_fill_round(&cv, nd_x, top_y, top_h, top_h, 9, hover == AUI_FD_NEWDIR ? P->hover : P->field);
      aic_draw(&cv, "sim-folder-new", nd_x + 8, top_y + 8, 18, P->text);
      // Cabecera: un clic ordena.
      static const char *const head[3] = {"Nombre", "Modificado", "Tamaño"};
      int hx[3] = {LIST_X + 46, LIST_X + LIST_W - 24 - size_w - date_w, LIST_X + LIST_W - 24 - size_w};
      for (int i = 0; i < 3; i++) {
        if ((i == 1 && !date_w) || (i == 2 && !size_w))
          continue;
        uint32_t col = l.sort == i || hover == AUI_FD_SORT + i ? P->text : P->dim;
        aui_text_box(&cv, hx[i], LIST_Y - 28, 84, 24, head[i], col, fr, i == 2);
        if (l.sort == i)
          aic_draw(&cv, l.desc ? "sim-pan-down" : "sim-pan-up",
                   i == 2 ? hx[i] + 80 - ui_text_width(fr, head[i]) - 12 : hx[i] + ui_text_width(fr, head[i]) + 5,
                   LIST_Y - 22, 12, P->dim);
      }
      // Lista.
      aui_fill_round(&cv, LIST_X, LIST_Y, LIST_W, LIST_H, 10, P->panel);
      for (int i = 0; i < vis && scroll + i < l.nvis; i++) {
        int idx = scroll + i, ry = LIST_Y + 4 + i * ROW, tx = LIST_X + 46;
        aui_fd_ent_t *e = &l.all[l.vis[idx]];
        if (idx == sel || e->marked)
          aui_fill_round(&cv, LIST_X + 6, ry + 1, LIST_W - 22, ROW - 2, 8, aui_mix(P->panel, aui_dlg_accent, 90));
        else if (hover == AUI_FD_ROW + idx)
          aui_fill_round(&cv, LIST_X + 6, ry + 1, LIST_W - 22, ROW - 2, 8, P->hover);
        if (r->multi && (!e->is_dir || r->folder || r->both) && (nmark > 1 || e->marked || hover == AUI_FD_ROW + idx))
          aui__check(&cv, P, LIST_X + 14, ry + 7, 18, e->marked);
        else
          aic_draw(&cv, aui__fd_icon(e), LIST_X + 14, ry + (ROW - 20) / 2, 20, 0);
        aui_text_box(&cv, tx, ry, LIST_W - 46 - 30 - size_w - date_w, ROW, e->name, P->text, fr, 0);
        if (date_w && e->mtime > 0) {
          char d[40];
          time_t t = (time_t)e->mtime;
          struct tm *tm = localtime(&t);
          if (tm) {
            snprintf(d, sizeof(d), "%02d/%02d/%04d", tm->tm_mday, tm->tm_mon + 1, tm->tm_year + 1900);
            aui_text_box(&cv, hx[1], ry, date_w - 8, ROW, d, P->dim, fr, 0);
          }
        }
        if (!e->is_dir && size_w) {
          char sz[24];
          aui__fmt_size(e->size, sz, sizeof(sz));
          aui_text_box(&cv, hx[2], ry, size_w, ROW, sz, P->dim, fr, 1);
        }
      }
      aui_scrollbar(&cv, LIST_X + LIST_W - 10, LIST_Y + 6, LIST_H - 12, l.nvis, vis, scroll,
                    aui_mix(P->line, P->dim, 90));
      if (!l.nvis)
        aui_text_centered(&cv, LIST_X, LIST_Y, LIST_W, LIST_H,
                          !l.nall ? "Carpeta vacía" : r->folder ? "No hay carpetas dentro" : "Nada de este tipo aquí", P->dim, fr);
      if (!r->folder) {
        aui_text_box(&cv, LIST_X, name_y, 70, 38, "Nombre", P->dim, fr, 0);
        if (nmark > 1) {
          char t[48];
          snprintf(t, sizeof(t), "%d archivos elegidos", nmark);
          aui_fill_round(&cv, LIST_X + 74, name_y, LIST_W - 74, 38, 8, P->field);
          aui_text_box(&cv, LIST_X + 86, name_y, LIST_W - 98, 38, t, P->text, fr, 0);
        } else
          aui_field_draw(&cv, P, LIST_X + 74, name_y, LIST_W - 74, 38, &f, fr, caret);
      }
      for (int i = 0; i < r->nchoice; i++) {
        aui_fd_choice_t *c = &r->choice[i];
        int y = choice_y + i * 38;
        if (!c->nopt) {
          aui__check(&cv, P, LIST_X + 2, y + 8, 18, !strcmp(c->value, "true"));
          aui_text_box(&cv, LIST_X + 30, y, LIST_W - 30, 34, c->label, P->text, fr, 0);
        } else {
          const char *v = "";
          for (int k = 0; k < c->nopt; k++)
            if (!strcmp(c->opt_id[k], c->value))
              v = c->opt_label[k];
          aui_text_box(&cv, LIST_X, y, LIST_W - cho_w - 12, 34, c->label, P->dim, fr, 0);
          aui__combo(&cv, P, LIST_X + LIST_W - cho_w, y, cho_w, 34, v, hover == AUI_FD_CHOICE + i, fr);
        }
      }
      if (r->nfilter && !r->folder)
        aui__combo(&cv, P, LIST_X, by, fil_w, bh, r->filter[r->cur_filter].name, hover == AUI_FD_FILTER, fr);
      for (int i = 0; i < 2; i++)
        aui_button(&cv, P, bx[i], by, bw, bh, labs[i], i == 1, hover == AUI_FD_CANCEL + i,
                   pressed == AUI_FD_CANCEL + i, fr);
      if (dd != -1) {
        int h = dd_vis * 30 + 12;
        aui_fill_round(&cv, dd_x - 1, dd_y - 1, dd_w + 2, h + 2, 11, P->line);
        aui_fill_round(&cv, dd_x, dd_y, dd_w, h, 10, P->panel);
        for (int i = 0; i < dd_vis; i++) {
          int k = dd_scroll + i, y = dd_y + 6 + i * 30;
          int on = dd == -2 ? k == r->cur_filter : !strcmp(r->choice[dd].opt_id[k], r->choice[dd].value);
          if (hover == AUI_FD_LISTOPT + k)
            aui_fill_round(&cv, dd_x + 6, y, dd_w - 12, 30, 7, P->hover);
          aui_text_box(&cv, dd_x + 16, y, dd_w - 50, 30,
                       dd == -2 ? r->filter[k].name : r->choice[dd].opt_label[k], P->text, fr, 0);
          if (on)
            aic_draw(&cv, "sim-object-select", dd_x + dd_w - 32, y + 8, 14, aui_dlg_accent);
        }
        aui_scrollbar(&cv, dd_x + dd_w - 9, dd_y + 6, h - 12, dd_n, dd_vis, dd_scroll, aui_mix(P->line, P->dim, 90));
      }
      sys_win_blit(win, 0, 0, W, ch, 0, 0, W, px);
      dirty = 0;
    }

    winsrv_event_t ev;
    if (sys_win_poll_event(win, &ev, 0) <= 0) {
      uint32_t th = sys_theme_get();
      if (th != theme_seen) {
        theme_seen = th;
        dirty = 1;
      }
      uint64_t now = aui__now_ms();
      if (now - blink > 500 && !r->folder) {
        blink = now;
        caret = !caret;
        dirty = 1;
      }
      if (esc_pending == 1) { // Esc suelta: cierra la lista abierta o cancela
        esc_pending = 0;
        if (dd == -1)
          break;
        dd = -1;
        dirty = 1;
      }
      struct pollfd pfd = {-1, 0, 0};
      poll(&pfd, 1, 30);
      continue;
    }

    int accept = 0, enter_row = -1, act = AUI_FD_NONE;
    char go[1400] = "";
    if (ev.type == WINSRV_EV_MENU && aui_menu_key(ev.x)) {
      ev.type = WINSRV_EV_TTY_INPUT;
      ev.x = aui_menu_key(ev.x);
    }
    if (ev.type == WINSRV_EV_CLOSE) {
      break;
    } else if (ev.type == WINSRV_EV_MOUSE) {
      int btn = (int)(ev.data & 0xFF), released = (ev.data >> 8) & 1, motion = (int)((ev.data >> 9) & 1);
      int ctrl = (ev.data >> 10) & 1, shift = (ev.data >> 11) & 1;
      int x = ev.x, y = ev.y, hit = AUI_FD_NONE, row = -1;
#define AUI__IN(X, Y, WW, HH) (x >= (X) && x < (X) + (WW) && y >= (Y) && y < (Y) + (HH))
      if (dd != -1) {
        if (AUI__IN(dd_x, dd_y + 6, dd_w, dd_vis * 30))
          hit = AUI_FD_LISTOPT + dd_scroll + (y - dd_y - 6) / 30;
      } else if (AUI__IN(LIST_X, top_y, top_h, top_h)) hit = AUI_FD_UP;
      else if (AUI__IN(nd_x, top_y, top_h, top_h)) hit = AUI_FD_NEWDIR;
      else if (AUI__IN(10, hid_y, SIDE - 20, 32)) hit = AUI_FD_HIDDEN;
      else if (x < SIDE && y >= 14 && (y - 14) / 36 < npl) hit = AUI_FD_PLACE + (y - 14) / 36;
      else if (AUI__IN(bx[0], by, bw, bh)) hit = AUI_FD_CANCEL;
      else if (AUI__IN(bx[1], by, bw, bh)) hit = AUI_FD_OK;
      else if (r->nfilter && !r->folder && AUI__IN(LIST_X, by, fil_w, bh)) hit = AUI_FD_FILTER;
      else if (r->nchoice && AUI__IN(LIST_X, choice_y, LIST_W, r->nchoice * 38)) hit = AUI_FD_CHOICE + (y - choice_y) / 38;
      else if (AUI__IN(LIST_X, LIST_Y - 28, LIST_W, 26))
        hit = AUI_FD_SORT + (size_w && x >= LIST_X + LIST_W - 24 - size_w ? 2
                             : date_w && x >= LIST_X + LIST_W - 24 - size_w - date_w ? 1 : 0);
      else if (AUI__IN(LIST_X, LIST_Y + 4, LIST_W, vis * ROW) && scroll + (y - LIST_Y - 4) / ROW < l.nvis) {
        row = scroll + (y - LIST_Y - 4) / ROW;
        hit = AUI_FD_ROW + row;
      }
      if (btn == 64 || btn == 65) { // rueda
        int *sc = dd != -1 ? &dd_scroll : &scroll, max = dd != -1 ? dd_n - dd_vis : l.nvis - vis;
        *sc += btn == 64 ? -3 : 3;
        if (*sc > max) *sc = max;
        if (*sc < 0) *sc = 0;
        dirty = 1;
        continue;
      }
      if (motion || btn != 0) {
        if (hit != hover) {
          hover = hit;
          dirty = 1;
        }
        continue;
      }
      dirty = 1;
      if (!released) {
        pressed = hit;
        if (dd != -1 && hit == AUI_FD_NONE) { // clic fuera de la lista abierta
          dd = -1;
          pressed = AUI_FD_NONE;
        } else if (row >= 0) {
          aui_fd_ent_t *e = &l.all[l.vis[row]];
          int pick = !e->is_dir || r->folder || r->both; // algo que se puede elegir
          int box = r->multi && pick && x < LIST_X + 40;
          uint64_t now = aui__now_ms();
          int dbl = row == last_row && now - last_click < 450 && !box && !ctrl && !shift;
          last_row = row;
          last_click = now;
          if (r->multi && pick && shift && anchor >= 0 && anchor < l.nvis) {
            for (int i = 0; i < l.nvis; i++) {
              aui_fd_ent_t *q = &l.all[l.vis[i]];
              q->marked = (!q->is_dir || r->folder || r->both) && i >= (anchor < row ? anchor : row) &&
                          i <= (anchor < row ? row : anchor);
            }
          } else if (r->multi && pick && (ctrl || box)) {
            e->marked = !e->marked;
            anchor = row;
          } else {
            for (int i = 0; i < l.nvis; i++)
              l.all[l.vis[i]].marked = 0;
            e->marked = r->multi && pick;
            anchor = row;
          }
          sel = row;
          if (r->multi && pick && !e->marked)
            sel = -1;
          if (!e->is_dir) {
            snprintf(nm, sizeof(nm), "%s", sel >= 0 ? e->name : "");
            f.len = (int)strlen(nm);
            f.sel_all = 0;
          }
          if (dbl) {
            if (e->is_dir)
              enter_row = row;
            else
              accept = 1;
          }
        } else if (AUI__IN(LIST_X, LIST_Y, LIST_W, LIST_H) && dd == -1) { // hueco: nada elegido
          sel = -1;
          for (int i = 0; i < l.nall; i++)
            l.all[i].marked = 0;
        }
      } else {
        if (hit == pressed)
          act = hit;
        pressed = -1;
      }
#undef AUI__IN
    } else if (ev.type == WINSRV_EV_TTY_INPUT) {
      int c = ev.x;
      dirty = 1;
      if (esc_pending) {
        if (esc_pending == 1 && (c == '[' || c == 'O')) {
          esc_pending = 2;
          continue;
        }
        if (esc_pending == 2) {
          esc_pending = 0;
          if (c == 'A' && sel > 0) sel--;
          else if (c == 'B' && sel < l.nvis - 1) sel++;
          if (sel >= 0 && sel < l.nvis) {
            if (sel < scroll) scroll = sel;
            if (sel >= scroll + vis) scroll = sel - vis + 1;
            aui_fd_ent_t *e = &l.all[l.vis[sel]];
            for (int i = 0; i < l.nall; i++)
              l.all[i].marked = 0;
            e->marked = r->multi && (!e->is_dir || r->folder || r->both);
            anchor = sel;
            if (!e->is_dir) {
              snprintf(nm, sizeof(nm), "%s", e->name);
              f.len = (int)strlen(nm);
              f.sel_all = 0;
            }
          }
          continue;
        }
        break; // Esc suelta seguida de otra tecla
      }
      if (c == 0x1B) {
        esc_pending = 1;
      } else if (c == '\r' || c == '\n') {
        if (sel >= 0 && sel < l.nvis && l.all[l.vis[sel]].is_dir && nmark <= 1)
          enter_row = sel;
        else
          accept = 1;
      } else if ((c == 8 || c == 0x7F) && (nm[0] == 0 || r->folder)) {
        act = AUI_FD_UP;
      } else if (c == 1 && r->multi) { // Ctrl+A: todos
        for (int i = 0; i < l.nvis; i++)
          l.all[l.vis[i]].marked = !l.all[l.vis[i]].is_dir || r->folder || r->both;
      } else if (!r->folder) {
        for (int i = 0; i < l.nall; i++)
          l.all[i].marked = 0;
        aui_field_key(&f, c);
        sel = -1;
        if (!r->save && nm[0]) // teclear lleva a la primera coincidencia
          for (int i = 0; i < l.nvis; i++) {
            const char *e = l.all[l.vis[i]].name;
            int k = 0;
            while (k < f.len && e[k] && aui__lower((unsigned char)e[k]) == aui__lower((unsigned char)nm[k]))
              k++;
            if (k == f.len) {
              sel = i;
              if (i < scroll || i >= scroll + vis)
                scroll = i;
              break;
            }
          }
        caret = 1;
        blink = aui__now_ms();
      }
    } else if (ev.type == WINSRV_EV_FOCUS || ev.type == WINSRV_EV_BLUR) {
      pressed = -1;
      dirty = 1;
    }

    // ---- Lo pulsado ----
    if (act == AUI_FD_CANCEL)
      break;
    if (act == AUI_FD_OK)
      accept = 1;
    else if (act == AUI_FD_UP && strcmp(l.dir, "/")) {
      snprintf(go, sizeof(go), "%s", l.dir);
      char *sl = strrchr(go, '/');
      if (sl)
        sl[sl == go] = 0;
    } else if (act >= AUI_FD_PLACE && act < AUI_FD_PLACE + npl) {
      snprintf(go, sizeof(go), "%s", pl[act - AUI_FD_PLACE].path);
    } else if (act == AUI_FD_HIDDEN || (act >= AUI_FD_SORT && act < AUI_FD_SORT + 3)) {
      if (act == AUI_FD_HIDDEN)
        l.show_hidden = !l.show_hidden;
      else if (l.sort == act - AUI_FD_SORT)
        l.desc = !l.desc;
      else {
        l.sort = act - AUI_FD_SORT;
        l.desc = l.sort != 0; // lo último y lo más grande, primero
      }
      aui__fd_view(&l);
      sel = -1;
      scroll = 0;
    } else if (act == AUI_FD_NEWDIR) {
      char dn[200] = "";
      if (aui_prompt("Carpeta nueva", "Nombre de la carpeta", "Carpeta nueva", "Crear", dn, sizeof(dn)) && dn[0]) {
        aui__join(go, sizeof(go), l.dir, dn);
        if (strchr(dn, '/') || (syscall(SYS_MKDIRAT, (uint64_t)(int64_t)AT_FDCWD, (uint64_t)go, 0755, 0, 0) != 0 &&
                                !aui__is_dir(go))) {
          aui_error("No se pudo crear la carpeta", "Aquí no tienes permiso para escribir, o el nombre no vale.");
          go[0] = 0;
        }
      }
      dirty = 1;
    } else if (act == AUI_FD_FILTER || (act >= AUI_FD_CHOICE && act < AUI_FD_CHOICE + r->nchoice)) {
      aui_fd_choice_t *c = act == AUI_FD_FILTER ? NULL : &r->choice[act - AUI_FD_CHOICE];
      if (c && !c->nopt) {
        snprintf(c->value, sizeof(c->value), "%s", strcmp(c->value, "true") ? "true" : "false");
      } else {
        dd = c ? act - AUI_FD_CHOICE : -2;
        dd_n = c ? c->nopt : r->nfilter;
        int cy = c ? choice_y + dd * 38 : by, cur = c ? 0 : r->cur_filter;
        dd_vis = (cy - 24) / 30;
        if (dd_vis > dd_n) dd_vis = dd_n;
        if (dd_vis > 12) dd_vis = 12;
        dd_w = c ? cho_w : fil_w;
        for (int k = 0; k < dd_n; k++) {
          int w = ui_text_width(fr, c ? c->opt_label[k] : r->filter[k].name) + 56;
          if (w > dd_w) dd_w = w;
          if (c && !strcmp(c->opt_id[k], c->value)) cur = k;
        }
        if (dd_w > LIST_W) dd_w = LIST_W;
        dd_x = c ? LIST_X + LIST_W - dd_w : LIST_X;
        dd_y = cy - dd_vis * 30 - 12 - 4;
        dd_scroll = cur >= dd_vis ? cur - dd_vis + 1 : 0;
      }
    } else if (act >= AUI_FD_LISTOPT && act < AUI_FD_LISTOPT + dd_n && dd != -1) {
      int k = act - AUI_FD_LISTOPT;
      if (dd == -2) {
        int old = r->cur_filter;
        r->cur_filter = k;
        aui__fd_rename(r, old, nm, sizeof(nm));
        f.len = (int)strlen(nm);
        f.sel_all = 0;
        aui__fd_view(&l);
        sel = -1;
        scroll = 0;
      } else
        snprintf(r->choice[dd].value, sizeof(r->choice[dd].value), "%s", r->choice[dd].opt_id[k]);
      dd = -1;
      hover = -1;
    }

    if (enter_row >= 0)
      aui__join(go, sizeof(go), l.dir, l.all[l.vis[enter_row]].name);
    if (accept && !r->folder && nmark <= 1 && nm[0]) {
      char full[1400];
      const char *home = getenv("HOME");
      if (nm[0] == '/')
        snprintf(full, sizeof(full), "%s", nm);
      else if (nm[0] == '~' && nm[1] == '/' && home)
        snprintf(full, sizeof(full), "%s%s", home, nm + 1);
      else
        aui__join(full, sizeof(full), l.dir, nm);
      if (aui__is_dir(full)) { // es una carpeta: entrar
        snprintf(go, sizeof(go), "%s", full);
        accept = 0;
        nm[0] = 0;
        f.len = 0;
      } else {
        stat_t st;
        char ext[32];
        if (r->save && r->nfilter && !strchr(nm[0] == '/' ? strrchr(nm, '/') : nm, '.') &&
            aui__fd_ext(&r->filter[r->cur_filter], ext, sizeof(ext))) {
          size_t n = strlen(full);
          snprintf(full + n, sizeof(full) - n, "%s", ext);
        }
        int ex = aui__stat(full, &st);
        if (!r->save && !ex && sel >= 0 && sel < l.nvis) { // se tecleó solo el principio
          aui__join(full, sizeof(full), l.dir, l.all[l.vis[sel]].name);
          ex = aui__stat(full, &st);
        }
        if (!r->save && !ex) {
          aui_error("No se encuentra el archivo", "Elige un archivo de la lista.");
        } else if (r->save && nm[0] == '/' && !ex) {
          char up[1400];
          snprintf(up, sizeof(up), "%s", full);
          char *sl = strrchr(up, '/');
          sl[sl == up] = 0;
          if (aui__is_dir(up)) {
            aui__fd_out(r, full);
            result = 1;
          } else
            aui_error("Esa carpeta no existe", "Revisa la ruta o elige una carpeta de la lista.");
        } else if (!r->save || !ex ||
                   aui_confirm_warning("¿Reemplazar el archivo?",
                                       "Ya existe un archivo con ese nombre. Si lo reemplazas, se perderá su contenido.",
                                       "Reemplazar")) {
          aui__fd_out(r, full);
          result = 1;
        }
        if (result)
          break;
      }
      dirty = 1;
    } else if (accept) {
      char full[1400];
      for (int i = 0; i < l.nvis; i++)
        if (l.all[l.vis[i]].marked && (r->folder || r->both || !l.all[l.vis[i]].is_dir)) {
          aui__join(full, sizeof(full), l.dir, l.all[l.vis[i]].name);
          aui__fd_out(r, full);
        }
      if (!r->nout && (r->folder || r->both)) { // la carpeta señalada o, si no, en la que se está
        if (sel >= 0 && sel < l.nvis)
          aui__join(full, sizeof(full), l.dir, l.all[l.vis[sel]].name);
        else
          snprintf(full, sizeof(full), "%s", l.dir);
        aui__fd_out(r, full);
      } else if (!r->nout && sel >= 0 && sel < l.nvis && l.all[l.vis[sel]].is_dir) {
        aui__join(go, sizeof(go), l.dir, l.all[l.vis[sel]].name);
      }
      if (r->nout) {
        result = 1;
        break;
      }
      dirty = 1;
    }
    if (go[0]) {
      if (aui__fd_enter(&l, go)) {
        sel = anchor = -1;
        scroll = 0;
        if (!r->save) {
          nm[0] = 0;
          f.len = 0;
        }
      } else
        aui_error("No se puede abrir la carpeta", "No tienes permiso para verla o ya no existe.");
      dirty = 1;
    }
  }
  sys_win_destroy(win);
  aui__fd_free(&l);
  free(px);
  return result;
}

// Forma corta de las apps nativas: Abrir (save=0) o Guardar como (save=1) un archivo.
// `start_dir` es la carpeta inicial, `name` el nombre propuesto. En `out` queda la
// ruta completa. Devuelve 1 si hay elección, 0 si se cancela.
static inline int aui_file_dialog(int save, const char *title, const char *start_dir,
                                  const char *name, char *out, int cap) {
  static aui_fd_req_t r;
  aui_fd_init(&r);
  r.save = save;
  r.title = title;
  r.start_dir = start_dir;
  r.name = name;
  if (!aui_file_dialog_ex(&r))
    return 0;
  snprintf(out, (size_t)cap, "%s", r.out[0]);
  for (int i = 0; i < r.nout; i++)
    free(r.out[i]);
  free(r.out);
  return 1;
}
