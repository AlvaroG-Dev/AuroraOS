#define _GNU_SOURCE
// user/aurora-portal/aurora-portal.c
//
// El escritorio de Aurora visto desde las apps de Linux. Un solo proceso de sesión
// (lo arranca D-Bus la primera vez que alguien lo necesita) que da:
//
//   org.freedesktop.impl.portal.desktop.aurora   lo que xdg-desktop-portal reparte:
//       FileChooser   -> /usr/bin/selector (el mismo diálogo que las apps nativas)
//       AppChooser    -> selector, "Abrir con..."
//       Access        -> pregunta con el diálogo de Aurora
//       Notification  -> notificaciones de Aurora
//       Settings      -> claro/oscuro y color de acento, en vivo
//   org.freedesktop.Notifications                 libnotify, Chrome, Electron...
//   org.freedesktop.FileManager1                  "Mostrar en la carpeta" -> Archivos
//
// Se compila en el host con scripts/build-aurora-portal.sh.
#include <fcntl.h>
#include <gio/gdesktopappinfo.h>
#include <gio/gio.h>
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include <xcb/xcb.h>

// atoi pide la glibc 2.38 y dentro de Flatpak puede haber una más vieja.
#define NUM(t) ((int)g_ascii_strtoll(t, NULL, 10))
#define ASYS_THEME_GET 0x1070
#define ASYS_NOTIFY 0x107A
#define IMPL "org.freedesktop.impl.portal."
#define DESKTOP_PATH "/org/freedesktop/portal/desktop"
#define SEP "\x1f"

static const char xml[] =
    "<node>"
    "<interface name='" IMPL "Request'><method name='Close'/></interface>"
    "<interface name='" IMPL "FileChooser'>"
#define CHOOSER(n) "<method name='" n "'><arg type='o' direction='in'/><arg type='s' direction='in'/>" \
    "<arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='a{sv}' direction='in'/>" \
    "<arg type='u' direction='out'/><arg type='a{sv}' direction='out'/></method>"
    CHOOSER("OpenFile") CHOOSER("SaveFile") CHOOSER("SaveFiles")
    "</interface>"
    "<interface name='" IMPL "AppChooser'>"
    "<method name='ChooseApplication'><arg type='o' direction='in'/><arg type='s' direction='in'/>"
    "<arg type='s' direction='in'/><arg type='as' direction='in'/><arg type='a{sv}' direction='in'/>"
    "<arg type='u' direction='out'/><arg type='a{sv}' direction='out'/></method>"
    "<method name='UpdateChoices'><arg type='o' direction='in'/><arg type='as' direction='in'/></method>"
    "</interface>"
    "<interface name='" IMPL "Access'><method name='AccessDialog'><arg type='o' direction='in'/>"
    "<arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='s' direction='in'/>"
    "<arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='a{sv}' direction='in'/>"
    "<arg type='u' direction='out'/><arg type='a{sv}' direction='out'/></method></interface>"
    "<interface name='" IMPL "Notification'>"
    "<method name='AddNotification'><arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='a{sv}' direction='in'/></method>"
    "<method name='RemoveNotification'><arg type='s' direction='in'/><arg type='s' direction='in'/></method>"
    "<signal name='ActionInvoked'><arg type='s'/><arg type='s'/><arg type='s'/><arg type='av'/></signal></interface>"
    "<interface name='" IMPL "Settings'>"
    "<method name='ReadAll'><arg type='as' direction='in'/><arg type='a{sa{sv}}' direction='out'/></method>"
    "<method name='Read'><arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='v' direction='out'/></method>"
    "<signal name='SettingChanged'><arg type='s'/><arg type='s'/><arg type='v'/></signal>"
    "<property name='version' type='u' access='read'/></interface>"
    "<interface name='org.freedesktop.Notifications'>"
    "<method name='Notify'><arg type='s' direction='in'/><arg type='u' direction='in'/><arg type='s' direction='in'/>"
    "<arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='as' direction='in'/>"
    "<arg type='a{sv}' direction='in'/><arg type='i' direction='in'/><arg type='u' direction='out'/></method>"
    "<method name='CloseNotification'><arg type='u' direction='in'/></method>"
    "<method name='GetCapabilities'><arg type='as' direction='out'/></method>"
    "<method name='GetServerInformation'><arg type='s' direction='out'/><arg type='s' direction='out'/>"
    "<arg type='s' direction='out'/><arg type='s' direction='out'/></method>"
    "<signal name='NotificationClosed'><arg type='u'/><arg type='u'/></signal>"
    "<signal name='ActionInvoked'><arg type='u'/><arg type='s'/></signal></interface>"
    "<interface name='org.freedesktop.FileManager1'>"
    "<method name='ShowFolders'><arg type='as' direction='in'/><arg type='s' direction='in'/></method>"
    "<method name='ShowItems'><arg type='as' direction='in'/><arg type='s' direction='in'/></method>"
    "<method name='ShowItemProperties'><arg type='as' direction='in'/><arg type='s' direction='in'/></method>"
    "</interface></node>";

static GDBusNodeInfo *g_node;
static GDBusConnection *g_bus;
static int g_light = -1;

// ---- La ventana que pide el diálogo ----
// Las de Wayland llegan como "wayland:aurora:<id>" (xdg-foreign de aurora-wayland);
// las de X11 como "x11:<XID>", con el id en la propiedad _AURORA_WINDOW.
static int parent_window(const char *s) {
  if (g_str_has_prefix(s, "wayland:"))
    return g_str_has_prefix(s + 8, "aurora:") ? NUM(s + 15) : -1;
  if (!g_str_has_prefix(s, "x11:"))
    return -1;
  xcb_window_t w = (xcb_window_t)g_ascii_strtoull(s + 4, NULL, 16);
  const char *dpy = g_getenv("DISPLAY");
  xcb_connection_t *c = xcb_connect(dpy && dpy[0] ? dpy : ":0", NULL);
  int id = -1;
  if (!xcb_connection_has_error(c)) {
    static const char name[] = "_AURORA_WINDOW";
    xcb_intern_atom_reply_t *a = xcb_intern_atom_reply(c, xcb_intern_atom(c, 0, sizeof(name) - 1, name), NULL);
    while (a && w && id < 0) { // el XID puede ser de una ventana interior: se sube
      xcb_get_property_reply_t *p =
          xcb_get_property_reply(c, xcb_get_property(c, 0, w, a->atom, XCB_ATOM_CARDINAL, 0, 1), NULL);
      if (p && xcb_get_property_value_length(p) >= 4)
        id = (int)*(uint32_t *)xcb_get_property_value(p);
      free(p);
      xcb_query_tree_reply_t *t = xcb_query_tree_reply(c, xcb_query_tree(c, w), NULL);
      w = t && t->parent != t->root ? t->parent : 0;
      free(t);
    }
    free(a);
  }
  xcb_disconnect(c);
  return id;
}

// ---- Petición en curso: un `selector` abierto ----
typedef struct request request;
typedef void (*done_fn)(request *r, int status, GPtrArray *out, GVariantBuilder *res);
struct request {
  GDBusMethodInvocation *inv;
  GSubprocess *proc;
  GByteArray *in;
  guint reg;
  char *handle;
  done_fn done;
  GVariant *filters, *files; // según el diálogo
  char **apps;
};

static void rec(request *r, const char *k, const char *v) {
  g_byte_array_append(r->in, (const guint8 *)k, (guint)strlen(k));
  g_byte_array_append(r->in, (const guint8 *)"=", 1);
  g_byte_array_append(r->in, (const guint8 *)v, (guint)strlen(v) + 1);
}
static void rec_int(request *r, const char *k, int v) {
  char b[16];
  g_snprintf(b, sizeof(b), "%d", v);
  rec(r, k, b);
}
// Etiquetas con tecla rápida de GTK ("_Abrir") sin el subrayado.
static char *label(const char *v) {
  GString *s = g_string_new(NULL);
  for (; *v; v++)
    if (*v != '_' || *++v == '_')
      g_string_append_c(s, *v);
    else if (!*v)
      break;
    else
      v--;
  return g_string_free(s, FALSE);
}
static void rec_label(request *r, const char *k, const char *v) {
  char *l = label(v);
  rec(r, k, l);
  g_free(l);
}

static void request_reply(request *r, guint code, GVariantBuilder *res) {
  g_dbus_method_invocation_return_value(r->inv, g_variant_new("(ua{sv})", code, res));
  if (r->reg)
    g_dbus_connection_unregister_object(g_bus, r->reg);
  g_clear_object(&r->proc);
  g_clear_pointer(&r->filters, g_variant_unref);
  g_clear_pointer(&r->files, g_variant_unref);
  g_strfreev(r->apps);
  g_byte_array_unref(r->in);
  g_free(r->handle);
  g_free(r);
}

static void request_done(GObject *o, GAsyncResult *ar, gpointer data) {
  request *r = data;
  GBytes *out = NULL;
  GVariantBuilder res;
  g_variant_builder_init(&res, G_VARIANT_TYPE_VARDICT);
  gboolean ok = g_subprocess_communicate_finish(G_SUBPROCESS(o), ar, &out, NULL, NULL);
  int st = ok && g_subprocess_get_if_exited(r->proc) ? g_subprocess_get_exit_status(r->proc) : 2;
  GPtrArray *a = g_ptr_array_new_with_free_func(g_free);
  if (out) {
    gsize n;
    const char *p = g_bytes_get_data(out, &n), *e = p ? p + n : p;
    while (p && p < e) {
      gsize l = strnlen(p, (gsize)(e - p));
      g_ptr_array_add(a, g_strndup(p, l));
      p += l + 1;
    }
    g_bytes_unref(out);
  }
  if (st == 0)
    r->done(r, st, a, &res);
  g_ptr_array_unref(a);
  request_reply(r, st == 0 ? 0 : st == 1 ? 1 : 2, &res);
}

static void request_call(GDBusConnection *c, const char *s, const char *p, const char *i, const char *m,
                         GVariant *args, GDBusMethodInvocation *inv, gpointer data) {
  (void)c; (void)s; (void)p; (void)i; (void)m; (void)args;
  request *r = data;
  if (r->proc)
    g_subprocess_force_exit(r->proc);
  g_dbus_method_invocation_return_value(inv, NULL);
}

static request *request_new(GDBusMethodInvocation *inv, const char *handle, const char *parent, done_fn done) {
  request *r = g_new0(request, 1);
  r->inv = inv;
  r->in = g_byte_array_new();
  r->handle = g_strdup(handle);
  r->done = done;
  int w = parent_window(parent);
  if (w >= 0)
    rec_int(r, "parent", w);
  return r;
}

static void request_run(request *r) {
  static const GDBusInterfaceVTable vt = {request_call, NULL, NULL, {0}};
  const char *exe = g_getenv("AURORA_SELECTOR");
  GError *e = NULL;
  r->proc = g_subprocess_new(G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE, &e,
                             exe ? exe : "/usr/bin/selector", NULL);
  if (!r->proc) {
    g_warning("selector: %s", e->message);
    g_error_free(e);
    GVariantBuilder res;
    g_variant_builder_init(&res, G_VARIANT_TYPE_VARDICT);
    request_reply(r, 2, &res);
    return;
  }
  r->reg = g_dbus_connection_register_object(g_bus, r->handle, g_dbus_node_info_lookup_interface(g_node, IMPL "Request"),
                                             &vt, r, NULL, NULL);
  GBytes *in = g_bytes_new(r->in->data, r->in->len);
  g_subprocess_communicate_async(r->proc, in, NULL, request_done, r);
  g_bytes_unref(in);
}

// ---- FileChooser ----
// Tipo MIME -> comodines, con la base de datos de tipos del sistema.
static void mime_globs(GString *out, const char *mime) {
  static char **lines;
  if (!lines) {
    char *t = NULL;
    g_file_get_contents("/usr/share/mime/globs2", &t, NULL, NULL);
    lines = g_strsplit(t ? t : "", "\n", -1);
    g_free(t);
  }
  // Primero los del propio tipo (el primero es la extensión al guardar) y después los
  // de sus derivados (image/apng también es image/png).
  for (int pass = 0; pass < 2; pass++)
    for (char **l = lines; *l; l++) { // peso:tipo:comodín[:opciones]
      char **f = **l == '#' ? NULL : g_strsplit(*l, ":", 4);
      if (f && f[0] && f[1] && f[2] && !strcmp(f[1], mime) == !pass && g_content_type_is_a(f[1], mime))
        g_string_append_printf(out, "%s%s", out->len ? ";" : "", f[2]);
      g_strfreev(f);
    }
}

static void rec_filter(request *r, GVariant *f) { // (sa(us))
  char *name;
  GVariantIter *it;
  guint32 kind;
  const char *pat;
  g_variant_get(f, "(sa(us))", &name, &it);
  GString *globs = g_string_new(NULL);
  while (g_variant_iter_next(it, "(u&s)", &kind, &pat)) {
    if (kind == 1 && (!strcmp(pat, "application/octet-stream") || !strcmp(pat, "*/*")))
      g_string_append(globs, globs->len ? ";*" : "*");
    else if (kind == 1)
      mime_globs(globs, pat);
    else
      g_string_append_printf(globs, "%s%s", globs->len ? ";" : "", pat);
  }
  g_variant_iter_free(it);
  char *v = g_strdup_printf("%s" SEP "%s", g_strstrip(name), globs->str);
  g_free(name);
  rec(r, "filter", v);
  g_free(v);
  g_string_free(globs, TRUE);
}

static void file_done(request *r, int st, GPtrArray *a, GVariantBuilder *res) {
  (void)st;
  GVariantBuilder uris, choices;
  g_variant_builder_init(&uris, G_VARIANT_TYPE("as"));
  g_variant_builder_init(&choices, G_VARIANT_TYPE("a(ss)"));
  for (guint i = 0; i < a->len; i++) {
    char *s = a->pdata[i], *v = strchr(s, '=');
    if (!v)
      continue;
    *v++ = 0;
    if (!strcmp(s, "file") && r->files) { // SaveFiles: cada nombre, en la carpeta elegida
      GVariantIter it;
      GVariant *fv;
      g_variant_iter_init(&it, r->files);
      while ((fv = g_variant_iter_next_value(&it))) {
        char *base = g_path_get_basename(g_variant_get_bytestring(fv)), *p = g_build_filename(v, base, NULL);
        const char *dot = strrchr(base, '.');
        int stem = dot && dot != base ? (int)(dot - base) : (int)strlen(base);
        for (int k = 1; g_file_test(p, G_FILE_TEST_EXISTS); k++) { // nunca encima de otro
          char *alt = g_strdup_printf("%.*s (%d)%s", stem, base, k, base + stem);
          g_free(p);
          p = g_build_filename(v, alt, NULL);
          g_free(alt);
        }
        g_variant_builder_add_value(&uris, g_variant_new_take_string(g_filename_to_uri(p, NULL, NULL)));
        g_free(p);
        g_free(base);
        g_variant_unref(fv);
      }
    } else if (!strcmp(s, "file")) {
      char *u = g_filename_to_uri(v, NULL, NULL);
      if (u)
        g_variant_builder_add_value(&uris, g_variant_new_take_string(u));
    } else if (!strcmp(s, "filter") && r->filters && NUM(v) < (int)g_variant_n_children(r->filters)) {
      GVariant *f = g_variant_get_child_value(r->filters, (gsize)NUM(v));
      g_variant_builder_add(res, "{sv}", "current_filter", f);
      g_variant_unref(f);
    } else if (!strcmp(s, "choice")) {
      char *val = strstr(v, SEP);
      if (val) {
        *val = 0;
        g_variant_builder_add(&choices, "(ss)", v, val + 1);
      }
    }
  }
  g_variant_builder_add(res, "{sv}", "uris", g_variant_builder_end(&uris));
  g_variant_builder_add(res, "{sv}", "choices", g_variant_builder_end(&choices));
  g_variant_builder_add(res, "{sv}", "writable", g_variant_new_boolean(TRUE));
}

static void file_chooser(const char *method, GVariant *args, GDBusMethodInvocation *inv) {
  const char *handle, *app, *parent, *title, *s;
  GVariant *opt, *v;
  gboolean b;
  g_variant_get(args, "(&o&s&s&s@a{sv})", &handle, &app, &parent, &title, &opt);
  request *r = request_new(inv, handle, parent, file_done);
  rec(r, "title", title);
  if (g_variant_lookup(opt, "accept_label", "&s", &s))
    rec_label(r, "accept", s);
  if (g_variant_lookup(opt, "modal", "b", &b))
    rec_int(r, "modal", b);
  if (!strcmp(method, "SaveFiles")) {
    rec_int(r, "folder", 1);
    r->files = g_variant_lookup_value(opt, "files", G_VARIANT_TYPE("aay"));
  } else if (!strcmp(method, "SaveFile")) {
    rec_int(r, "save", 1);
  } else {
    if (g_variant_lookup(opt, "multiple", "b", &b))
      rec_int(r, "multi", b);
    if (g_variant_lookup(opt, "directory", "b", &b))
      rec_int(r, "folder", b);
  }
  // Carpeta y nombre de partida: los de la app o la última carpeta que usó.
  char *dir = NULL, *name = NULL;
  if ((v = g_variant_lookup_value(opt, "current_file", G_VARIANT_TYPE_BYTESTRING))) {
    const char *p = g_variant_get_bytestring(v);
    if (p[0]) {
      dir = g_path_get_dirname(p);
      name = g_path_get_basename(p);
    }
    g_variant_unref(v);
  }
  if ((v = g_variant_lookup_value(opt, "current_folder", G_VARIANT_TYPE_BYTESTRING))) {
    if (g_variant_get_bytestring(v)[0]) {
      g_free(dir);
      dir = g_strdup(g_variant_get_bytestring(v));
    }
    g_variant_unref(v);
  }
  if (g_variant_lookup(opt, "current_name", "&s", &s) && s[0]) {
    g_free(name);
    name = g_strdup(s);
  }
  if (dir)
    rec(r, "dir", dir);
  if (name)
    rec(r, "name", name);
  g_free(dir);
  g_free(name);

  r->filters = g_variant_lookup_value(opt, "filters", G_VARIANT_TYPE("a(sa(us))"));
  GVariant *cur = g_variant_lookup_value(opt, "current_filter", G_VARIANT_TYPE("(sa(us))"));
  if (cur && (!r->filters || !g_variant_n_children(r->filters))) {
    g_clear_pointer(&r->filters, g_variant_unref);
    r->filters = g_variant_ref_sink(g_variant_new_array(NULL, &cur, 1));
  }
  for (gsize i = 0; r->filters && i < g_variant_n_children(r->filters); i++) {
    GVariant *f = g_variant_get_child_value(r->filters, i);
    rec_filter(r, f);
    if (cur && g_variant_equal(cur, f))
      rec_int(r, "current", (int)i);
    g_variant_unref(f);
  }
  g_clear_pointer(&cur, g_variant_unref);
  if ((v = g_variant_lookup_value(opt, "choices", G_VARIANT_TYPE("a(ssa(ss)s)")))) {
    GVariantIter it, *oi;
    const char *id, *text, *def, *oid, *ol;
    g_variant_iter_init(&it, v);
    while (g_variant_iter_next(&it, "(&s&sa(ss)&s)", &id, &text, &oi, &def)) {
      char *l = label(text);
      char *t = g_strdup_printf("%s" SEP "%s" SEP "%s", id, l, def);
      rec(r, "choice", t);
      g_free(t);
      g_free(l);
      while (g_variant_iter_next(oi, "(&s&s)", &oid, &ol)) {
        t = g_strdup_printf("%s" SEP "%s", oid, ol);
        rec(r, "opt", t);
        g_free(t);
      }
      g_variant_iter_free(oi);
    }
    g_variant_unref(v);
  }
  g_variant_unref(opt);
  request_run(r);
}

// ---- AppChooser y Access ----
static void app_done(request *r, int st, GPtrArray *a, GVariantBuilder *res) {
  (void)st;
  const char *s = a->len ? a->pdata[0] : "";
  guint i = g_str_has_prefix(s, "item=") ? (guint)NUM(s + 5) : G_MAXUINT;
  if (i < g_strv_length(r->apps))
    g_variant_builder_add(res, "{sv}", "choice", g_variant_new_string(r->apps[i]));
}

static void app_chooser(GVariant *args, GDBusMethodInvocation *inv) {
  const char *handle, *app, *parent, *s;
  GVariant *opt;
  char **ids;
  g_variant_get(args, "(&o&s&s^as@a{sv})", &handle, &app, &parent, &ids, &opt);
  request *r = request_new(inv, handle, parent, app_done);
  rec(r, "kind", "list");
  rec(r, "title", "Abrir con");
  char *name = NULL;
  if (g_variant_lookup(opt, "filename", "&s", &s))
    name = g_path_get_basename(s);
  else if (g_variant_lookup(opt, "uri", "&s", &s))
    name = g_strdup(s);
  char *t = name ? g_strdup_printf("¿Con qué programa se abre %s?", name) : g_strdup("Elige un programa");
  rec(r, "text", t);
  g_free(t);
  g_free(name);
  r->apps = ids;
  for (char **i = ids; *i; i++) {
    char *d = g_str_has_suffix(*i, ".desktop") ? g_strdup(*i) : g_strconcat(*i, ".desktop", NULL);
    GDesktopAppInfo *ai = g_desktop_app_info_new(d);
    rec(r, "item", ai ? g_app_info_get_display_name(G_APP_INFO(ai)) : *i);
    g_clear_object(&ai);
    g_free(d);
  }
  g_variant_unref(opt);
  request_run(r);
}

static void access_done(request *r, int st, GPtrArray *a, GVariantBuilder *res) { (void)r; (void)st; (void)a; (void)res; }

static void access_dialog(GVariant *args, GDBusMethodInvocation *inv) {
  const char *handle, *app, *parent, *title, *sub, *body, *s;
  GVariant *opt;
  g_variant_get(args, "(&o&s&s&s&s&s@a{sv})", &handle, &app, &parent, &title, &sub, &body, &opt);
  request *r = request_new(inv, handle, parent, access_done);
  rec(r, "kind", "ask");
  rec(r, "title", title);
  char *t = g_strdup_printf("%s%s%s", sub, sub[0] && body[0] ? " " : "", body);
  rec(r, "text", t);
  g_free(t);
  rec_label(r, "accept", g_variant_lookup(opt, "grant_label", "&s", &s) ? s : "Permitir");
  rec_label(r, "cancel", g_variant_lookup(opt, "deny_label", "&s", &s) ? s : "No permitir");
  g_variant_unref(opt);
  request_run(r);
}

// ---- Notificaciones ----
// El kernel corta el título a 63 bytes y el texto a 127: aquí, sin partir letras.
static char *clip(const char *s, gsize max) {
  const char *e = s + strnlen(s, max);
  if (*e)
    e = g_utf8_find_prev_char(s, e + 1);
  return g_strndup(s, (gsize)(e - s));
}

// El texto puede traer marcas (<b>, <a href>) y entidades: fuera.
static char *plain(const char *s) {
  GString *o = g_string_new(NULL);
  static const char *const ent[][2] = {{"&amp;", "&"}, {"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""}, {"&apos;", "'"}};
  while (*s) {
    const char *gt = *s == '<' && (g_ascii_isalpha(s[1]) || s[1] == '/') ? strchr(s, '>') : NULL;
    if (gt) {
      s = gt + 1;
      continue;
    }
    guint i;
    for (i = 0; i < G_N_ELEMENTS(ent); i++)
      if (g_str_has_prefix(s, ent[i][0]))
        break;
    if (i < G_N_ELEMENTS(ent)) {
      g_string_append(o, ent[i][1]);
      s += strlen(ent[i][0]);
    } else
      g_string_append_c(o, *s++);
  }
  return g_string_free(o, FALSE);
}

typedef struct { char *title, *body, *app; } note;

static void note_show(note *n, const char *bmp) {
  char *t = clip(n->title, 63), *b = clip(n->body, 127), *a = clip(n->app, 31);
  if (syscall(ASYS_NOTIFY, t, b, bmp, a[0] ? a : NULL, 0) < 0)
    g_message("aviso: %s | %s | %s | %s", a, t, b, bmp ? bmp : "");
  g_free(t);
  g_free(b);
  g_free(a);
  g_free(n->title);
  g_free(n->body);
  g_free(n->app);
  g_free(n);
}

static void note_icon_ready(GObject *o, GAsyncResult *ar, gpointer data) {
  char *out = NULL;
  g_subprocess_communicate_utf8_finish(G_SUBPROCESS(o), ar, &out, NULL, NULL);
  if (out)
    g_strstrip(out);
  note_show(data, out && out[0] == '/' ? out : NULL);
  g_free(out);
  g_object_unref(o);
}

// Muestra un aviso. `icon` es un nombre del tema o una ruta; aurora-wayland --icono lo
// convierte (y guarda) en el BMP que usa el compositor.
static void notify(const char *app, const char *icon, const char *id, const char *title, const char *body) {
  note *n = g_new0(note, 1);
  n->app = g_strdup(app);
  n->title = plain(title);
  n->body = plain(body);
  GSubprocess *p = NULL;
  if (g_str_has_prefix(icon, "file://"))
    icon += 7;
  if (icon[0] || id[0]) {
    char *sum = g_compute_checksum_for_string(G_CHECKSUM_MD5, icon[0] ? icon : id, -1);
    char *key = g_strdup_printf("aviso-%.12s", sum);
    p = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL,
                         "/usr/bin/aurora-wayland", "--icono", key, icon[0] ? icon : id, id[0] ? id : NULL, NULL);
    g_free(key);
    g_free(sum);
  }
  if (p)
    g_subprocess_communicate_utf8_async(p, NULL, NULL, note_icon_ready, n);
  else
    note_show(n, NULL);
}

static char *app_name(const char *id) {
  char *d = g_strconcat(id, ".desktop", NULL);
  GDesktopAppInfo *ai = id[0] ? g_desktop_app_info_new(d) : NULL;
  char *n = g_strdup(ai ? g_app_info_get_display_name(G_APP_INFO(ai)) : id);
  g_clear_object(&ai);
  g_free(d);
  return n;
}

static void notifications_call(const char *m, GVariant *args, GDBusMethodInvocation *inv) {
  static guint32 next;
  if (!strcmp(m, "Notify")) {
    const char *app, *icon, *title, *body, *s = "";
    guint32 id;
    GVariant *hints;
    g_variant_get(args, "(&su&s&s&sas@a{sv}i)", &app, &id, &icon, &title, &body, NULL, &hints, NULL);
    char *desk = g_strdup(g_variant_lookup(hints, "desktop-entry", "&s", &s) ? s : "");
    if (g_variant_lookup(hints, "image-path", "&s", &s) || g_variant_lookup(hints, "image_path", "&s", &s))
      icon = s;
    notify(app, icon, desk, title, body);
    g_free(desk);
    g_dbus_method_invocation_return_value(inv, g_variant_new("(u)", id ? id : ++next));
    g_variant_unref(hints);
  } else if (!strcmp(m, "GetCapabilities")) {
    const char *caps[] = {"body", "icon-static", NULL};
    g_dbus_method_invocation_return_value(inv, g_variant_new("(^as)", caps));
  } else if (!strcmp(m, "GetServerInformation")) {
    g_dbus_method_invocation_return_value(inv, g_variant_new("(ssss)", "AuroraOS", "AuroraOS", "1.0", "1.2"));
  } else { // CloseNotification: se van solas
    guint32 id;
    g_variant_get(args, "(u)", &id);
    g_dbus_connection_emit_signal(g_bus, NULL, "/org/freedesktop/Notifications", "org.freedesktop.Notifications",
                                  "NotificationClosed", g_variant_new("(uu)", id, 3u), NULL);
    g_dbus_method_invocation_return_value(inv, NULL);
  }
}

static void portal_notification(const char *m, GVariant *args, GDBusMethodInvocation *inv) {
  if (!strcmp(m, "AddNotification")) {
    const char *app, *id, *title = "", *body = "", *icon = "";
    GVariant *n, *iv;
    g_variant_get(args, "(&s&s@a{sv})", &app, &id, &n);
    g_variant_lookup(n, "title", "&s", &title);
    g_variant_lookup(n, "body", "&s", &body);
    char **names = NULL;
    if ((iv = g_variant_lookup_value(n, "icon", G_VARIANT_TYPE("(sv)")))) { // ('themed', <['a','b']>)
      const char *k;
      GVariant *v;
      g_variant_get(iv, "(&sv)", &k, &v);
      if (!strcmp(k, "themed") && g_variant_is_of_type(v, G_VARIANT_TYPE("as")))
        names = g_variant_dup_strv(v, NULL);
      if (names && names[0])
        icon = names[0];
      g_variant_unref(v);
      g_variant_unref(iv);
    }
    char *an = app_name(app);
    notify(an, icon, app, title, body);
    g_free(an);
    g_strfreev(names);
    g_variant_unref(n);
  }
  g_dbus_method_invocation_return_value(inv, NULL);
}

// ---- Ajustes: claro/oscuro en vivo ----
static const struct { const char *ns, *key; } g_keys[] = {
    {"org.freedesktop.appearance", "color-scheme"},     {"org.freedesktop.appearance", "accent-color"},
    {"org.freedesktop.appearance", "contrast"},         {"org.gnome.desktop.interface", "color-scheme"},
    {"org.gnome.desktop.interface", "gtk-theme"},       {"org.gnome.desktop.interface", "icon-theme"},
    // La ventana ya lleva los botones de Aurora: que GTK4 y libadwaita no pongan otros.
    {"org.gnome.desktop.wm.preferences", "button-layout"}};

static GVariant *setting(guint i) {
  int light = g_light == 1;
  switch (i) {
  case 0: return g_variant_new_uint32(light ? 2 : 1);
  case 1: return g_variant_new("(ddd)", 0x3B / 255.0, 0x8F / 255.0, 0xEA / 255.0);
  case 2: return g_variant_new_uint32(0);
  case 3: return g_variant_new_string(light ? "prefer-light" : "prefer-dark");
  case 4: return g_variant_new_string(light ? "Aurora-light" : "Aurora");
  case 5: return g_variant_new_string("Adwaita");
  default: return g_variant_new_string(":");
  }
}

static gboolean theme_tick(gpointer data) {
  long v = syscall(ASYS_THEME_GET);
  int light = v < 0 ? g_getenv("AURORA_PORTAL_LIGHT") != NULL : (int)(v & 1);
  if (light == g_light)
    return G_SOURCE_CONTINUE;
  g_light = light;
  for (guint i = 0; !data && i < 5; i++)
    if (i == 0 || i > 2)
      g_dbus_connection_emit_signal(g_bus, NULL, DESKTOP_PATH, IMPL "Settings", "SettingChanged",
                                    g_variant_new("(ssv)", g_keys[i].ns, g_keys[i].key, setting(i)), NULL);
  return G_SOURCE_CONTINUE;
}

static gboolean ns_wanted(const char *ns, char **want) {
  if (!want[0])
    return TRUE;
  for (; *want; want++) {
    gsize n = strlen(*want);
    if (!n || !strcmp(*want, ns) || ((*want)[n - 1] == '*' && !strncmp(*want, ns, n - 1)))
      return TRUE;
  }
  return FALSE;
}

static void settings_call(const char *m, GVariant *args, GDBusMethodInvocation *inv) {
  if (!strcmp(m, "Read")) {
    const char *ns, *key;
    g_variant_get(args, "(&s&s)", &ns, &key);
    for (guint i = 0; i < G_N_ELEMENTS(g_keys); i++)
      if (!strcmp(ns, g_keys[i].ns) && !strcmp(key, g_keys[i].key)) {
        g_dbus_method_invocation_return_value(inv, g_variant_new("(v)", setting(i)));
        return;
      }
    g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.portal.Error.NotFound", "Ajuste desconocido");
    return;
  }
  char **want;
  g_variant_get(args, "(^as)", &want);
  GVariantBuilder all;
  g_variant_builder_init(&all, G_VARIANT_TYPE("a{sa{sv}}"));
  for (guint i = 0; i < G_N_ELEMENTS(g_keys);) {
    const char *ns = g_keys[i].ns;
    GVariantBuilder one;
    g_variant_builder_init(&one, G_VARIANT_TYPE_VARDICT);
    for (; i < G_N_ELEMENTS(g_keys) && !strcmp(ns, g_keys[i].ns); i++)
      g_variant_builder_add(&one, "{sv}", g_keys[i].key, setting(i));
    if (ns_wanted(ns, want))
      g_variant_builder_add(&all, "{sa{sv}}", ns, &one);
    else
      g_variant_builder_clear(&one);
  }
  g_strfreev(want);
  g_dbus_method_invocation_return_value(inv, g_variant_new("(a{sa{sv}})", &all));
}

static GVariant *get_prop(GDBusConnection *c, const char *s, const char *p, const char *i, const char *n,
                          GError **e, gpointer d) {
  (void)c; (void)s; (void)p; (void)i; (void)n; (void)e; (void)d;
  return g_variant_new_uint32(1);
}

// ---- FileManager1: Archivos ----
static void file_manager(const char *m, GVariant *args, GDBusMethodInvocation *inv) {
  char **uris;
  g_variant_get(args, "(^ass)", &uris, NULL);
  GHashTable *seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  for (char **u = uris; *u; u++) {
    char *p = g_filename_from_uri(*u, NULL, NULL);
    char *d = p && strcmp(m, "ShowFolders") ? g_path_get_dirname(p) : g_strdup(p);
    g_free(p);
    if (!d || g_hash_table_contains(seen, d)) {
      g_free(d);
      continue;
    }
    const char *exe = g_getenv("AURORA_ARCHIVOS");
    char *argv[] = {(char *)(exe ? exe : "/usr/bin/archivos"), d, NULL};
    GError *e = NULL;
    if (!g_spawn_async(NULL, argv, NULL, G_SPAWN_DEFAULT, NULL, NULL, NULL, &e)) {
      g_warning("archivos: %s", e->message);
      g_error_free(e);
    }
    g_hash_table_add(seen, d);
  }
  g_hash_table_unref(seen);
  g_strfreev(uris);
  g_dbus_method_invocation_return_value(inv, NULL);
}

static void call(GDBusConnection *c, const char *sender, const char *path, const char *iface, const char *m,
                 GVariant *args, GDBusMethodInvocation *inv, gpointer data) {
  (void)c; (void)sender; (void)path; (void)data;
  const char *k = strrchr(iface, '.') + 1;
  if (!strcmp(k, "FileChooser")) file_chooser(m, args, inv);
  else if (!strcmp(m, "ChooseApplication")) app_chooser(args, inv);
  else if (!strcmp(k, "Access")) access_dialog(args, inv);
  else if (!strcmp(k, "Notification")) portal_notification(m, args, inv);
  else if (!strcmp(k, "Settings")) settings_call(m, args, inv);
  else if (!strcmp(k, "Notifications")) notifications_call(m, args, inv);
  else if (!strcmp(k, "FileManager1")) file_manager(m, args, inv);
  else g_dbus_method_invocation_return_value(inv, NULL); // UpdateChoices
}

// ---- aurora-portal --selector dentro de una caja de arena (Flatpak) ----
// Ahí no está /usr/bin/selector: la misma petición se hace al portal por D-Bus.
typedef struct { GMainLoop *loop; guint32 code; GVariant *res; } sandbox_ans;
static void sandbox_response(GDBusConnection *b, const char *snd, const char *path, const char *ifc, const char *sig,
                             GVariant *args, gpointer p) {
  (void)b; (void)snd; (void)path; (void)ifc; (void)sig;
  sandbox_ans *a = p;
  g_variant_get(args, "(u@a{sv})", &a->code, &a->res);
  g_main_loop_quit(a->loop);
}

static int sandbox_selector(const char *p, const char *end) {
  GVariantBuilder o, fb, cb, ob;
  GPtrArray *filters = g_ptr_array_new();
  const char *title = "", *parent = "", *dir = NULL, *name = NULL, *cid = NULL, *clab = NULL;
  char *cval = NULL;
  gboolean save = FALSE, nc = FALSE;
  int cur = -1;
  g_variant_builder_init(&o, G_VARIANT_TYPE_VARDICT);
  g_variant_builder_init(&fb, G_VARIANT_TYPE("a(sa(us))"));
  g_variant_builder_init(&cb, G_VARIANT_TYPE("a(ssa(ss)s)"));
#define CHOICE_END()                                                                          \
  do {                                                                                        \
    if (cid)                                                                                  \
      g_variant_builder_add(&cb, "(ss@a(ss)s)", cid, clab, g_variant_builder_end(&ob), cval); \
    cid = NULL;                                                                               \
  } while (0)
  for (; p < end; p += strlen(p) + 1) {
    const char *v = strchr(p, '=');
    if (!v++)
      continue;
    char **f = g_strsplit(v, "\x1f", 3); // se queda hasta el final del proceso
    if (g_str_has_prefix(p, "title=")) title = v;
    else if (g_str_has_prefix(p, "parent=")) parent = g_str_has_prefix(v, "x11:") ? v : "";
    else if (g_str_has_prefix(p, "accept=") && *v) g_variant_builder_add(&o, "{sv}", "accept_label", g_variant_new_string(v));
    else if (g_str_has_prefix(p, "dir=")) dir = v;
    else if (g_str_has_prefix(p, "name=")) name = v;
    else if (!strcmp(p, "save=1")) save = TRUE;
    else if (!strcmp(p, "multi=1")) g_variant_builder_add(&o, "{sv}", "multiple", g_variant_new_boolean(TRUE));
    else if (!strcmp(p, "folder=1")) g_variant_builder_add(&o, "{sv}", "directory", g_variant_new_boolean(TRUE));
    else if (g_str_has_prefix(p, "current=")) cur = NUM(v);
    else if (g_str_has_prefix(p, "filter=") && f[0] && f[1]) {
      GVariantBuilder g;
      char **pat = g_strsplit(f[1], ";", -1);
      g_variant_builder_init(&g, G_VARIANT_TYPE("a(us)"));
      for (int i = 0; pat[i]; i++)
        if (*pat[i])
          g_variant_builder_add(&g, "(us)", 0u, pat[i]);
      GVariant *one = g_variant_ref_sink(g_variant_new("(s@a(us))", *f[0] ? f[0] : f[1], g_variant_builder_end(&g)));
      g_ptr_array_add(filters, one);
      g_variant_builder_add_value(&fb, one);
    } else if (g_str_has_prefix(p, "choice=") && f[0] && f[1] && f[2]) {
      CHOICE_END();
      cid = f[0], clab = f[1], cval = f[2];
      nc = TRUE;
      g_variant_builder_init(&ob, G_VARIANT_TYPE("a(ss)"));
    } else if (g_str_has_prefix(p, "opt=") && cid && f[0] && f[1])
      g_variant_builder_add(&ob, "(ss)", f[0], f[1]);
  }
  CHOICE_END();
  GVariant *fv = g_variant_ref_sink(g_variant_builder_end(&fb)), *cv = g_variant_ref_sink(g_variant_builder_end(&cb));
  if (filters->len)
    g_variant_builder_add(&o, "{sv}", "filters", fv);
  if (cur >= 0 && (guint)cur < filters->len)
    g_variant_builder_add(&o, "{sv}", "current_filter", filters->pdata[cur]);
  if (nc)
    g_variant_builder_add(&o, "{sv}", "choices", cv);
  if (dir)
    g_variant_builder_add(&o, "{sv}", "current_folder", g_variant_new_bytestring(dir));
  if (save && name)
    g_variant_builder_add(&o, "{sv}", "current_name", g_variant_new_string(name));

  GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
  if (!bus)
    return 2;
  sandbox_ans a = {g_main_loop_new(NULL, FALSE), 2, NULL};
  char *token = g_strdup_printf("aurora%d", (int)getpid()), *me = g_strdup(g_dbus_connection_get_unique_name(bus) + 1);
  char *handle = g_strdup_printf("/org/freedesktop/portal/desktop/request/%s/%s", g_strdelimit(me, ".", '_'), token);
  g_variant_builder_add(&o, "{sv}", "handle_token", g_variant_new_string(token));
  g_dbus_connection_signal_subscribe(bus, "org.freedesktop.portal.Desktop", "org.freedesktop.portal.Request", "Response", handle,
                                     NULL, G_DBUS_SIGNAL_FLAGS_NONE, sandbox_response, &a, NULL);
  GVariant *r = g_dbus_connection_call_sync(bus, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
                                            "org.freedesktop.portal.FileChooser", save ? "SaveFile" : "OpenFile",
                                            g_variant_new("(ssa{sv})", parent, title, &o), NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL);
  if (!r)
    return 2;
  g_main_loop_run(a.loop);
  if (a.code)
    return a.code == 1 ? 1 : 2;
  char **uris = NULL;
  GVariant *v;
  g_variant_lookup(a.res, "uris", "^as", &uris);
  for (int i = 0; uris && uris[i]; i++) {
    char *path = g_filename_from_uri(uris[i], NULL, NULL);
    if (path)
      printf("file=%s", path), putchar(0);
  }
  if ((v = g_variant_lookup_value(a.res, "current_filter", G_VARIANT_TYPE("(sa(us))"))))
    for (guint i = 0; i < filters->len; i++)
      if (g_variant_equal(v, filters->pdata[i])) {
        printf("filter=%u", i), putchar(0);
        break;
      }
  GVariantIter *it;
  const char *id, *val;
  if (g_variant_lookup(a.res, "choices", "a(ss)", &it))
    while (g_variant_iter_next(it, "(&s&s)", &id, &val))
      printf("choice=%s\x1f%s", id, val), putchar(0);
  return 0;
}

// aurora-portal --selector: el selector para quien no habla D-Bus (Tk, Java, Wine). La misma
// petición que /usr/bin/selector, pero la ventana madre puede ser de X11: parent=x11:<hex>.
// Con --fin la petición acaba en fin=1 y escribe al final exit=<código> (un programa de Windows no ve cómo acaba uno de aquí).
static int run_selector(gboolean end) {
  GString *in = g_string_new(NULL), *out = g_string_new(NULL);
  char b[4096];
  for (int i = 0; end && i < 2; i++) // Wine da sus sockets sin bloqueo
    fcntl(i, F_SETFL, fcntl(i, F_GETFL) & ~O_NONBLOCK);
  static const char last[] = "fin=1"; // con su cero: la petición acaba aquí
  for (ssize_t n; (n = read(0, b, sizeof(b))) > 0;) {
    g_string_append_len(in, b, n);
    if (end && in->len >= sizeof(last) && !memcmp(in->str + in->len - sizeof(last), last, sizeof(last))) {
      g_string_truncate(in, in->len - sizeof(last));
      break;
    }
  }
  g_string_append_c(in, 0);
  if (g_file_test("/.flatpak-info", G_FILE_TEST_EXISTS)) {
    int code = sandbox_selector(in->str, in->str + in->len - 1);
    if (end)
      printf("exit=%d", code), putchar(0);
    return code;
  }
  for (char *p = in->str; p < in->str + in->len - 1; p += strlen(p) + 1) {
    int w = g_str_has_prefix(p, "parent=x11:") ? parent_window(p + 7) : -1;
    if (w >= 0)
      g_string_append_printf(out, "parent=%d", w);
    else if (!*p || g_str_has_prefix(p, "parent=x11:"))
      continue;
    else
      g_string_append(out, p);
    g_string_append_c(out, 0);
  }
  int fd = memfd_create("peticion", MFD_CLOEXEC);
  if (fd < 0 || write(fd, out->str, out->len) != (ssize_t)out->len || lseek(fd, 0, SEEK_SET) || dup2(fd, 0) < 0)
    return 2;
  const char *exe = g_getenv("AURORA_SELECTOR");
  pid_t pid = end ? fork() : 0;
  if (pid == 0) {
    execl(exe ? exe : "/usr/bin/selector", "selector", (char *)NULL);
    _exit(2);
  }
  int st = 0;
  if (pid < 0 || waitpid(pid, &st, 0) < 0)
    return 2;
  int code = WIFEXITED(st) ? WEXITSTATUS(st) : 2;
  printf("exit=%d", code);
  putchar(0);
  return code;
}

int main(int argc, char **argv) {
  if (argc > 1 && !strcmp(argv[1], "--selector"))
    return run_selector(argc > 2 && !strcmp(argv[2], "--fin"));
  static const GDBusInterfaceVTable vt = {call, get_prop, NULL, {0}};
  static const char *const obj[][2] = {
      {DESKTOP_PATH, IMPL "FileChooser"},  {DESKTOP_PATH, IMPL "AppChooser"},
      {DESKTOP_PATH, IMPL "Access"},       {DESKTOP_PATH, IMPL "Notification"},
      {DESKTOP_PATH, IMPL "Settings"},     {"/org/freedesktop/Notifications", "org.freedesktop.Notifications"},
      {"/org/freedesktop/FileManager1", "org.freedesktop.FileManager1"}};
  static const char *const names[] = {IMPL "desktop.aurora", "org.freedesktop.Notifications",
                                      "org.freedesktop.FileManager1"};
  GError *e = NULL;
  setlocale(LC_ALL, "");
  // Ni portales ni vfs para uno mismo: esperaría a quien le está llamando.
  g_setenv("GIO_USE_VFS", "local", TRUE);
  g_setenv("GTK_USE_PORTAL", "0", TRUE);
  g_bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &e);
  if (!g_bus)
    g_error("aurora-portal: %s", e->message);
  g_node = g_dbus_node_info_new_for_xml(xml, &e);
  if (!g_node)
    g_error("aurora-portal: %s", e->message);
  theme_tick(GINT_TO_POINTER(1)); // la primera lectura, sin avisar a nadie
  for (guint i = 0; i < G_N_ELEMENTS(obj); i++)
    if (!g_dbus_connection_register_object(g_bus, obj[i][0], g_dbus_node_info_lookup_interface(g_node, obj[i][1]),
                                           &vt, NULL, NULL, &e))
      g_error("aurora-portal: %s", e->message);
  for (guint i = 0; i < G_N_ELEMENTS(names); i++)
    g_bus_own_name_on_connection(g_bus, names[i], G_BUS_NAME_OWNER_FLAGS_NONE, NULL, NULL, NULL, NULL);
  g_timeout_add_seconds(1, theme_tick, NULL);
  g_main_loop_run(g_main_loop_new(NULL, FALSE));
  return 0;
}
