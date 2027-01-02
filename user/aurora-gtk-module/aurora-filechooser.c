// El selector de archivos de Aurora en las apps GTK3 y GTK2 (se compila una vez para cada una).
//
// GTK 3 ya sabe pedir los diálogos al escritorio (xdg-desktop-portal), pero solo en
// GtkFileChooserNative y solo si se enciende para todo (GTK_USE_PORTAL, que además se
// lleva la impresión y los ajustes). Aquí se hace en la propia clase
// GtkFileChooserDialog: cualquier app que lo muestre, también a través de
// GtkFileChooserNative, GtkFileChooserButton o una subclase, recibe el de Aurora sin
// saberlo. Las llamadas de la app (nombre, carpeta, filtros, opciones) se traducen a la
// petición y las respuestas salen por las funciones de siempre (get_filename...).
//
// Los controles que la app mete en el diálogo y el selector no sabe representar salen
// después, en una ventana de opciones con el propio control de la app. El diálogo de GTK
// solo se enseña si no hay portal.
#include <dlfcn.h>
#include <gio/gio.h>
#include <gtk/gtk.h>
#include <string.h>

void aurora_filechooser_init(void);

#define GTK2 (GTK_MAJOR_VERSION == 2)
#if GTK2
#define IN_DESTRUCTION(w) ((GTK_OBJECT_FLAGS(w) & GTK_IN_DESTRUCTION) != 0)
#else
#define IN_DESTRUCTION(w) gtk_widget_in_destruction(w)
#endif

// Tabla de la interfaz GtkFileChooser (gtkfilechooserprivate.h de GTK 3.24 y 2.24, las
// últimas de cada serie): no cambia desde la 3.22. Solo se nombran las que se usan.
typedef struct {
  GTypeInterface base;
  gboolean (*set_current_folder)(GtkFileChooser *, GFile *, GError **);
  GFile *(*get_current_folder)(GtkFileChooser *);
  void (*set_current_name)(GtkFileChooser *, const char *);
#if !GTK2
  char *(*get_current_name)(GtkFileChooser *);
#endif
  gboolean (*select_file)(GtkFileChooser *, GFile *, GError **);
  void (*unselect_file)(GtkFileChooser *, GFile *);
  void (*select_all)(GtkFileChooser *);
  void (*unselect_all)(GtkFileChooser *);
  GSList *(*get_files)(GtkFileChooser *);
  gpointer otras[8]; // preview, file_system, filtros (3), accesos directos (3)
  gpointer signals[5];
#if !GTK2
  void (*add_choice)(GtkFileChooser *, const char *, const char *, const char **, const char **);
  void (*remove_choice)(GtkFileChooser *, const char *);
  void (*set_choice)(GtkFileChooser *, const char *, const char *);
  const char *(*get_choice)(GtkFileChooser *, const char *);
#endif
} fc_iface;

typedef struct {
  char *id, *label, *value;
  char **opts, **labels;
  GtkWidget *w; // control de la app del que sale (NULL: gtk_file_chooser_add_choice)
} fc_choice;

typedef struct {
  GtkFileChooserDialog *dlg; // NULL si la app ya lo destruyó
  GSList *result;            // GFile elegidos (NULL: aún no hay respuesta)
  GFile *folder, *file;      // lo que puso la app
  char *name;
  GPtrArray *choices;
  gboolean busy;    // el selector de Aurora está abierto
  gboolean answered;
  gboolean calling; // falta la respuesta a la llamada: aún no se puede liberar
  GdkWindow *exported;
  int accept, cancel, answer; // respuestas de GtkDialog
  char *handle;
  guint sub;
  GPtrArray *filters; // GtkFileFilter en el orden de la petición
  GDBusConnection *bus;
  gboolean later;   // los controles de la app salen después, en su ventana
  int actions[8];   // respuestas de los botones de aceptar cuando hay varios
  char *act_label[8];
  int nact;
} fc_state;

static fc_iface g_orig;
static void (*g_orig_show)(GtkWidget *);
static GQuark g_quark;

#if GTK2
// GTK 2 no deja leer los filtros: esto es GtkFileFilter tal como está en gtkfilefilter.c
// de la 2.24, la última que habrá.
typedef struct {
  int type; // 0 patrón, 1 tipo MIME, 2 imágenes, 3 función de la app
  GtkFileFilterFlags needed;
  union { char *text; GSList *formats; } u;
} f2_rule;
typedef struct { GtkObject parent; char *name; GSList *rules; } f2_filter;
static GVariant *gtk_file_filter_to_gvariant(GtkFileFilter *f) {
  GVariantBuilder b;
  f2_filter *k = (f2_filter *)f;
  g_variant_builder_init(&b, G_VARIANT_TYPE("a(us)"));
  for (GSList *i = k->rules; i; i = i->next) {
    f2_rule *r = i->data;
    if (r->type == 0 || r->type == 1)
      g_variant_builder_add(&b, "(us)", (guint32)r->type, r->u.text);
    else if (r->type == 2)
      g_variant_builder_add(&b, "(us)", 1u, "image/*");
    else
      g_variant_builder_add(&b, "(us)", 0u, "*");
  }
  return g_variant_new("(s@a(us))", k->name ? k->name : "", g_variant_builder_end(&b));
}
#define gtk_dialog_get_header_bar(d) ((void)(d), (GtkWidget *)NULL)
#define GTK_IS_GRID(w) ((void)(w), FALSE)
#endif

static void choice_free(gpointer p) {
  fc_choice *c = p;
  g_free(c->id);
  g_free(c->label);
  g_free(c->value);
  g_strfreev(c->opts);
  g_strfreev(c->labels);
  g_free(c);
}

static void request_close(fc_state *s) {
  if (s->handle && s->bus)
    g_dbus_connection_call(s->bus, "org.freedesktop.portal.Desktop", s->handle, "org.freedesktop.portal.Request",
                           "Close", NULL, NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
}

static void request_end(fc_state *s) {
  if (s->sub)
    g_dbus_connection_signal_unsubscribe(s->bus, s->sub);
  s->sub = 0;
  g_clear_pointer(&s->handle, g_free);
  g_clear_pointer(&s->filters, g_ptr_array_unref);
  if (s->exported) {
    void (*un)(GdkWindow *) = (void (*)(GdkWindow *))dlsym(RTLD_DEFAULT, "gdk_wayland_window_unexport_handle");
    if (un && !gdk_window_is_destroyed(s->exported))
      un(s->exported);
    g_clear_object(&s->exported);
  }
  s->busy = FALSE;
}

static void state_free(fc_state *s) {
  g_slist_free_full(s->result, g_object_unref);
  g_clear_object(&s->folder);
  g_clear_object(&s->file);
  g_free(s->name);
  g_ptr_array_unref(s->choices);
  for (int i = 0; i < s->nact; i++)
    g_free(s->act_label[i]);
  g_clear_object(&s->bus);
  g_free(s);
}

// El diálogo se destruye: con una petición en marcha se cierra el selector, y el estado
// se libera cuando ya nadie puede usarlo.
static void state_gone(gpointer p) {
  fc_state *s = p;
  s->dlg = NULL;
  if (s->busy) {
    request_close(s);
    if (s->calling || !s->sub) // lo libera call_done o wayland_handle
      return;
    request_end(s);
  }
  state_free(s);
}

static fc_state *state(GtkFileChooser *c) {
  fc_state *s = g_object_get_qdata(G_OBJECT(c), g_quark);
  if (!s) {
    s = g_new0(fc_state, 1);
    s->dlg = GTK_FILE_CHOOSER_DIALOG(c);
    s->choices = g_ptr_array_new_with_free_func(choice_free);
    g_object_set_qdata_full(G_OBJECT(c), g_quark, s, state_gone);
  }
  return s;
}

static void forget(fc_state *s) { // la app cambia algo: lo elegido ya no vale
  g_slist_free_full(s->result, g_object_unref);
  s->result = NULL;
  s->answered = FALSE;
}

// ---- Funciones de GtkFileChooser ----
static gboolean my_set_current_folder(GtkFileChooser *c, GFile *f, GError **e) {
  fc_state *s = state(c);
  forget(s);
  g_set_object(&s->folder, f);
  return g_orig.set_current_folder(c, f, e);
}
static GFile *my_get_current_folder(GtkFileChooser *c) {
  fc_state *s = state(c);
  if (s->result)
    return g_file_get_parent(s->result->data);
  return s->folder ? g_object_ref(s->folder) : g_orig.get_current_folder(c);
}
static void my_set_current_name(GtkFileChooser *c, const char *n) {
  fc_state *s = state(c);
  forget(s);
  g_free(s->name);
  s->name = g_strdup(n);
  g_orig.set_current_name(c, n);
}
#if !GTK2
static char *my_get_current_name(GtkFileChooser *c) {
  fc_state *s = state(c);
  if (s->result)
    return g_file_get_basename(s->result->data);
  return s->name && !gtk_widget_get_visible(GTK_WIDGET(c)) ? g_strdup(s->name) : g_orig.get_current_name(c);
}
#endif
static gboolean my_select_file(GtkFileChooser *c, GFile *f, GError **e) {
  fc_state *s = state(c);
  forget(s);
  g_set_object(&s->file, f);
  return g_orig.select_file(c, f, e);
}
static void my_unselect_file(GtkFileChooser *c, GFile *f) {
  fc_state *s = state(c);
  forget(s);
  g_clear_object(&s->file);
  g_orig.unselect_file(c, f);
}
static void my_unselect_all(GtkFileChooser *c) {
  fc_state *s = state(c);
  forget(s);
  g_clear_object(&s->file);
  g_orig.unselect_all(c);
}
static GSList *my_get_files(GtkFileChooser *c) {
  fc_state *s = state(c);
  if (s->answered)
    return g_slist_copy_deep(s->result, (GCopyFunc)g_object_ref, NULL);
  return g_orig.get_files(c);
}
#if !GTK2
static fc_choice *find_choice(fc_state *s, const char *id) {
  for (guint i = 0; i < s->choices->len; i++) {
    fc_choice *c = s->choices->pdata[i];
    if (!c->w && !strcmp(c->id, id))
      return c;
  }
  return NULL;
}
static void my_add_choice(GtkFileChooser *c, const char *id, const char *label, const char **o, const char **l) {
  fc_choice *n = g_new0(fc_choice, 1);
  n->id = g_strdup(id);
  n->label = g_strdup(label);
  n->opts = g_strdupv((char **)o);
  n->labels = g_strdupv((char **)l);
  n->value = g_strdup(o && o[0] ? o[0] : "false");
  g_ptr_array_add(state(c)->choices, n);
  g_orig.add_choice(c, id, label, o, l);
}
static void my_remove_choice(GtkFileChooser *c, const char *id) {
  fc_state *s = state(c);
  fc_choice *f = find_choice(s, id);
  if (f)
    g_ptr_array_remove(s->choices, f);
  g_orig.remove_choice(c, id);
}
static void my_set_choice(GtkFileChooser *c, const char *id, const char *v) {
  fc_choice *f = find_choice(state(c), id);
  if (f) {
    g_free(f->value);
    f->value = g_strdup(v);
  }
  g_orig.set_choice(c, id, v);
}
static const char *my_get_choice(GtkFileChooser *c, const char *id) {
  fc_state *s = state(c);
  fc_choice *f = s->answered ? find_choice(s, id) : NULL;
  return f ? f->value : g_orig.get_choice(c, id);
}
#endif

// ---- Controles propios de la app (gtk_file_chooser_set_extra_widget) ----
// Casillas, listas desplegables y listas simples pasan al selector como opciones.
#if GTK2
static int text_column(GtkTreeModel *m) { // la primera columna de texto
  for (int i = 0; m && i < gtk_tree_model_get_n_columns(m); i++)
    if (gtk_tree_model_get_column_type(m, i) == G_TYPE_STRING)
      return i;
  return -1;
}
#define TEXT_COLUMN(layout, model) text_column(model)
#else
static int text_column(GtkCellLayout *l) {
  GList *cells = gtk_cell_layout_get_cells(l);
  int col = -1;
  for (GList *i = cells; i && col < 0; i = i->next)
    if (GTK_IS_CELL_RENDERER_TEXT(i->data))
      col = gtk_cell_area_attribute_get_column(gtk_cell_layout_get_area(l), i->data, "text");
  g_list_free(cells);
  return col;
}
#define TEXT_COLUMN(layout, model) text_column(GTK_CELL_LAYOUT(layout))
#endif

static gboolean from_model(fc_choice *c, GtkTreeModel *m, int col) {
  GtkTreeIter it;
  GPtrArray *o = g_ptr_array_new(), *l = g_ptr_array_new();
  gboolean ok = m && col >= 0 && gtk_tree_model_get_column_type(m, col) == G_TYPE_STRING;
  for (gboolean more = ok && gtk_tree_model_get_iter_first(m, &it); more; more = gtk_tree_model_iter_next(m, &it)) {
    char *t = NULL;
    gtk_tree_model_get(m, &it, col, &t, -1);
    g_ptr_array_add(l, t ? t : g_strdup(""));
    g_ptr_array_add(o, g_strdup_printf("%u", o->len));
    ok = ok && !gtk_tree_model_iter_has_child(m, &it);
  }
  ok = ok && o->len > 0 && o->len <= 64;
  g_ptr_array_add(o, NULL);
  g_ptr_array_add(l, NULL);
  c->opts = (char **)g_ptr_array_free(o, FALSE);
  c->labels = (char **)g_ptr_array_free(l, FALSE);
  return ok;
}

static gboolean walk(fc_state *s, GtkWidget *w, char **label) {
  if (!gtk_widget_get_visible(w))
    return TRUE;
  if (GTK_IS_LABEL(w)) {
    g_free(*label);
    *label = g_strdup(gtk_label_get_text(GTK_LABEL(w)));
    return TRUE;
  }
  if (GTK_IS_SEPARATOR(w) || GTK_IS_IMAGE(w))
    return TRUE;
  fc_choice *c = NULL;
  gboolean ok = TRUE;
  if (GTK_IS_CHECK_BUTTON(w) && !GTK_IS_RADIO_BUTTON(w)) {
    const char *t = gtk_button_get_label(GTK_BUTTON(w));
    GtkWidget *in = gtk_bin_get_child(GTK_BIN(w));
    if (!t && GTK_IS_LABEL(in))
      t = gtk_label_get_text(GTK_LABEL(in));
    c = g_new0(fc_choice, 1);
    c->label = g_strdup(t ? t : *label ? *label : "");
    c->value = g_strdup(gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(w)) ? "true" : "false");
  } else if (GTK_IS_COMBO_BOX(w) && !GTK_IS_ENTRY(gtk_bin_get_child(GTK_BIN(w)))) {
    c = g_new0(fc_choice, 1);
    c->label = g_strdup(*label ? *label : "");
    c->value = g_strdup_printf("%d", MAX(0, gtk_combo_box_get_active(GTK_COMBO_BOX(w))));
    ok = from_model(c, gtk_combo_box_get_model(GTK_COMBO_BOX(w)), TEXT_COLUMN(w, gtk_combo_box_get_model(GTK_COMBO_BOX(w))));
  } else if (GTK_IS_TREE_VIEW(w)) {
    GtkTreeSelection *sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(w));
    GtkTreeViewColumn *tc = gtk_tree_view_get_column(GTK_TREE_VIEW(w), 0);
    GtkTreeIter it;
    int at = 0;
    c = g_new0(fc_choice, 1);
    ok = tc && gtk_tree_selection_get_mode(sel) != GTK_SELECTION_MULTIPLE &&
         from_model(c, gtk_tree_view_get_model(GTK_TREE_VIEW(w)), TEXT_COLUMN(tc, gtk_tree_view_get_model(GTK_TREE_VIEW(w))));
    if (ok && gtk_tree_selection_get_selected(sel, NULL, &it)) {
      GtkTreePath *p = gtk_tree_model_get_path(gtk_tree_view_get_model(GTK_TREE_VIEW(w)), &it);
      at = gtk_tree_path_get_indices(p)[0];
      gtk_tree_path_free(p);
    }
    c->label = g_strdup(*label ? *label : "");
    c->value = g_strdup_printf("%d", at);
  } else if (GTK_IS_EXPANDER(w) || GTK_IS_FRAME(w)) {
    const char *t = GTK_IS_EXPANDER(w) ? gtk_expander_get_label(GTK_EXPANDER(w)) : gtk_frame_get_label(GTK_FRAME(w));
    GtkWidget *in = gtk_bin_get_child(GTK_BIN(w));
    if (t) {
      g_free(*label);
      *label = g_strdup(t);
    }
    return !in || walk(s, in, label);
  } else if (GTK_IS_BOX(w) || GTK_IS_GRID(w) || GTK_IS_VIEWPORT(w) || GTK_IS_SCROLLED_WINDOW(w) ||
             GTK_IS_EVENT_BOX(w) || !strcmp(G_OBJECT_TYPE_NAME(w), "GtkAlignment") ||
             !strcmp(G_OBJECT_TYPE_NAME(w), "GtkTable")) {
    GList *k = gtk_container_get_children(GTK_CONTAINER(w));
    for (GList *i = k; i && ok; i = i->next)
      ok = walk(s, i->data, label);
    g_list_free(k);
    return ok;
  } else {
    return FALSE; // algo que el selector no sabe representar
  }
  if (!gtk_widget_get_sensitive(w)) {
    choice_free(c);
    return ok;
  }
  c->id = g_strdup_printf("aurora-%u", s->choices->len);
  c->w = w;
  g_ptr_array_add(s->choices, c);
  return ok;
}

static void drop_widget_choices(fc_state *s) {
  for (guint i = s->choices->len; i-- > 0;)
    if (((fc_choice *)s->choices->pdata[i])->w || !strcmp(((fc_choice *)s->choices->pdata[i])->id, "aurora-accion"))
      g_ptr_array_remove_index(s->choices, i);
}

static void apply_choice(fc_choice *c) {
  if (GTK_IS_TOGGLE_BUTTON(c->w))
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(c->w), !strcmp(c->value, "true"));
  else if (GTK_IS_COMBO_BOX(c->w))
    gtk_combo_box_set_active(GTK_COMBO_BOX(c->w), atoi(c->value));
  else if (GTK_IS_TREE_VIEW(c->w)) {
    GtkTreePath *p = gtk_tree_path_new_from_indices(atoi(c->value), -1);
    gtk_tree_selection_select_path(gtk_tree_view_get_selection(GTK_TREE_VIEW(c->w)), p);
    gtk_tree_path_free(p);
  }
}

// ---- Petición ----
// Botones del diálogo: el de cancelar y el de aceptar. Si hay varios de aceptar ("Abrir",
// "Abrir solo lectura"...), el selector los ofrece como una opción más.
static char *buttons(fc_state *s) {
  GtkDialog *d = GTK_DIALOG(s->dlg);
  GtkWidget *area;
  s->accept = s->cancel = GTK_RESPONSE_NONE;
  for (int i = 0; i < s->nact; i++)
    g_free(s->act_label[i]);
  s->nact = 0;
  GList *all = NULL;
  G_GNUC_BEGIN_IGNORE_DEPRECATIONS
  area = gtk_dialog_get_action_area(d);
  G_GNUC_END_IGNORE_DEPRECATIONS
  GtkWidget *head = gtk_dialog_get_header_bar(d);
  if (area)
    all = gtk_container_get_children(GTK_CONTAINER(area));
  if (head)
    all = g_list_concat(all, gtk_container_get_children(GTK_CONTAINER(head)));
  for (GList *i = all; i; i = i->next) {
    if (!GTK_IS_BUTTON(i->data) || !gtk_widget_get_visible(i->data))
      continue;
    int r = gtk_dialog_get_response_for_widget(d, i->data);
    if (r == GTK_RESPONSE_CANCEL || r == GTK_RESPONSE_CLOSE || r == GTK_RESPONSE_NO || r == GTK_RESPONSE_REJECT ||
        r == GTK_RESPONSE_DELETE_EVENT) {
      s->cancel = r;
    } else if (r != GTK_RESPONSE_HELP && r != GTK_RESPONSE_NONE && s->nact < 8) {
      const char *t = gtk_button_get_label(GTK_BUTTON(i->data));
      char *own = NULL;
      if (t && g_str_has_prefix(t, "gtk-")) { // los de serie los pone el selector
        GtkStockItem it;
        G_GNUC_BEGIN_IGNORE_DEPRECATIONS
        if (gtk_stock_lookup(t, &it))
          own = g_strdup(it.label);
        G_GNUC_END_IGNORE_DEPRECATIONS
      }
      s->act_label[s->nact] = own ? own : g_strdup(t ? t : "");
      g_object_set_data(i->data, "aurora-serie", own ? (gpointer)1 : NULL);
      s->actions[s->nact++] = r;
      if (s->nact == 1)
        area = i->data;
    }
  }
  g_list_free(all);
  if (s->cancel == GTK_RESPONSE_NONE)
    s->cancel = GTK_RESPONSE_DELETE_EVENT;
  if (!s->nact) {
    s->accept = GTK_RESPONSE_ACCEPT;
    return g_strdup("");
  }
  // El de por omisión es el que la app marcó o, si no se sabe, el más normal.
  int at = 0;
  for (int i = 0; i < s->nact; i++)
    if (s->actions[i] == GTK_RESPONSE_ACCEPT || s->actions[i] == GTK_RESPONSE_OK || s->actions[i] == GTK_RESPONSE_YES)
      at = i;
  s->accept = s->actions[at];
  if (s->nact > 1) {
    fc_choice *c = g_new0(fc_choice, 1);
    c->id = g_strdup("aurora-accion");
    c->label = g_strdup("Acción");
    c->value = g_strdup_printf("%d", at);
    c->opts = g_new0(char *, s->nact + 1);
    c->labels = g_new0(char *, s->nact + 1);
    for (int i = 0; i < s->nact; i++) {
      c->opts[i] = g_strdup_printf("%d", i);
      c->labels[i] = g_strjoinv("", (char *[]){s->act_label[i], NULL});
      char *o = c->labels[i], *w = o; // sin la raya de la tecla rápida
      for (char *q = o; *q; q++)
        if (*q != '_' || (q[1] == '_' && q++))
          *w++ = *q;
      *w = 0;
    }
    g_ptr_array_add(s->choices, c);
    return g_strdup("");
  }
  return g_strdup(area && g_object_get_data(G_OBJECT(area), "aurora-serie") ? "" : s->act_label[0]);
}

// Lo que la app metió en el diálogo y no se pudo trasladar: se enseña tal cual, con el
// archivo ya elegido. Cancelar aquí es cancelar todo.
static gboolean options_window(fc_state *s) {
  GtkWidget *extra = gtk_file_chooser_get_extra_widget(GTK_FILE_CHOOSER(s->dlg));
  GtkWidget *home = extra ? gtk_widget_get_parent(extra) : NULL;
  if (!home)
    return TRUE;
  const char *t = gtk_window_get_title(GTK_WINDOW(s->dlg));
  GtkWidget *d = gtk_dialog_new();
  gtk_window_set_title(GTK_WINDOW(d), t && *t ? t : "Opciones");
  gtk_window_set_transient_for(GTK_WINDOW(d), gtk_window_get_transient_for(GTK_WINDOW(s->dlg)));
  gtk_window_set_modal(GTK_WINDOW(d), TRUE);
  gtk_dialog_add_button(GTK_DIALOG(d), "Cancelar", GTK_RESPONSE_CANCEL);
  gtk_dialog_add_button(GTK_DIALOG(d), "Continuar", GTK_RESPONSE_OK);
  gtk_dialog_set_default_response(GTK_DIALOG(d), GTK_RESPONSE_OK);
  gtk_container_set_border_width(GTK_CONTAINER(d), 12);
  GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(d));
  g_object_ref(extra);
  g_object_ref(home);
  gtk_container_remove(GTK_CONTAINER(home), extra);
  gtk_box_pack_start(GTK_BOX(box), extra, TRUE, TRUE, 12);
  int r = gtk_dialog_run(GTK_DIALOG(d));
  gtk_container_remove(GTK_CONTAINER(box), extra);
  gtk_container_add(GTK_CONTAINER(home), extra);
  g_object_unref(home);
  g_object_unref(extra);
  gtk_widget_destroy(d);
  return r == GTK_RESPONSE_OK;
}

static gboolean emit_answer(gpointer p) { // con el cerrojo de GDK, como un clic
  GtkDialog *d = p;
  fc_state *s = g_object_get_qdata(G_OBJECT(d), g_quark);
  if (s && s->dlg && !IN_DESTRUCTION(GTK_WIDGET(d))) {
    if (s->result)
      g_signal_emit_by_name(d, "selection-changed");
    if (s->answered && s->later && !options_window(s)) { // `d` sigue vivo: hay referencia
      s->answer = s->cancel;
      if (!IN_DESTRUCTION(GTK_WIDGET(d)))
        forget(s);
    }
    if (!IN_DESTRUCTION(GTK_WIDGET(d)))
      gtk_dialog_response(d, s->answer);
  }
  g_object_unref(d);
  return G_SOURCE_REMOVE;
}

static gboolean show_gtk(gpointer p) { // sin portal: el diálogo de GTK
  if (!IN_DESTRUCTION(p)) {
    gulong h = g_signal_handler_find(p, G_SIGNAL_MATCH_ID, g_signal_lookup("response", GTK_TYPE_DIALOG), 0, NULL, NULL, NULL);
    if (h)
      g_signal_handler_unblock(p, h);
    g_object_set_data(G_OBJECT(p), "aurora-blocked", NULL);
    g_orig_show(p);
  }
  g_object_unref(p);
  return G_SOURCE_REMOVE;
}

static void response(GDBusConnection *b, const char *snd, const char *path, const char *ifc, const char *sig,
                     GVariant *args, gpointer data) {
  (void)b; (void)snd; (void)path; (void)ifc; (void)sig;
  fc_state *s = data;
  guint32 code;
  GVariant *res, *v;
  if (!s->dlg || !s->busy)
    return;
  g_variant_get(args, "(u@a{sv})", &code, &res);
  s->answer = s->cancel;
  forget(s);
  char **uris = NULL;
  if (code == 0 && g_variant_lookup(res, "uris", "^as", &uris) && uris[0]) {
    for (char **u = uris; *u; u++)
      s->result = g_slist_append(s->result, g_file_new_for_uri(*u));
    s->answered = TRUE;
    s->answer = s->accept;
    if ((v = g_variant_lookup_value(res, "current_filter", G_VARIANT_TYPE("(sa(us))")))) {
      for (guint i = 0; i < s->filters->len; i++) {
        GVariant *f = g_variant_ref_sink(gtk_file_filter_to_gvariant(s->filters->pdata[i]));
        gboolean same = g_variant_equal(f, v);
        g_variant_unref(f);
        if (same) {
          gtk_file_chooser_set_filter(GTK_FILE_CHOOSER(s->dlg), s->filters->pdata[i]);
          break;
        }
      }
      g_variant_unref(v);
    }
    GVariantIter *it;
    const char *id, *val;
    if (g_variant_lookup(res, "choices", "a(ss)", &it)) {
      while (g_variant_iter_next(it, "(&s&s)", &id, &val))
        for (guint i = 0; i < s->choices->len; i++) {
          fc_choice *c = s->choices->pdata[i];
          if (!strcmp(c->id, id)) {
            g_free(c->value);
            c->value = g_strdup(val);
            if (c->w)
              apply_choice(c);
            else if (!strcmp(id, "aurora-accion") && atoi(val) >= 0 && atoi(val) < s->nact)
              s->answer = s->actions[atoi(val)];
          }
        }
      g_variant_iter_free(it);
    }
    // Un control de la app puede haber tocado el nombre al cambiar: manda lo elegido.
    if (!s->result)
      for (char **u = uris; *u; u++)
        s->result = g_slist_append(s->result, g_file_new_for_uri(*u));
    s->answered = TRUE;
  }
  g_strfreev(uris);
  g_variant_unref(res);
  drop_widget_choices(s);
  request_end(s);
  gdk_threads_add_idle(emit_answer, g_object_ref(s->dlg));
}

static void call_done(GObject *o, GAsyncResult *ar, gpointer data) {
  fc_state *s = data;
  GError *e = NULL;
  GVariant *r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(o), ar, &e);
  s->calling = FALSE;
  if (!s->dlg) { // destruido mientras se pedía
    if (r) {
      g_free(s->handle);
      g_variant_get(r, "(o)", &s->handle);
      request_close(s);
      g_variant_unref(r);
    }
    g_clear_error(&e);
    request_end(s);
    state_free(s);
    return;
  }
  if (!r) {
    g_message("selector de Aurora: %s", e->message);
    g_error_free(e);
    GtkFileChooserDialog *d = g_object_ref(s->dlg);
    drop_widget_choices(s);
    request_end(s);
    gdk_threads_add_idle(show_gtk, d);
    return;
  }
  g_variant_unref(r);
}

static GVariant *path_bytes(GFile *f) {
  char *p = g_file_get_path(f);
  GVariant *v = p ? g_variant_new_bytestring(p) : NULL;
  g_free(p);
  return v;
}

typedef struct { fc_state *s; char *accept; } fc_ask;

static void ask(fc_state *s, const char *parent, const char *accept) {
  GtkFileChooser *c = GTK_FILE_CHOOSER(s->dlg);
  GtkFileChooserAction act = gtk_file_chooser_get_action(c);
  gboolean save = act == GTK_FILE_CHOOSER_ACTION_SAVE;
  GVariantBuilder o;
  GVariant *v;
  static guint serial;
  char *token = g_strdup_printf("aurora%u_%u", (guint)g_get_real_time(), ++serial);
  g_variant_builder_init(&o, G_VARIANT_TYPE_VARDICT);
  g_variant_builder_add(&o, "{sv}", "handle_token", g_variant_new_string(token));
  g_variant_builder_add(&o, "{sv}", "modal", g_variant_new_boolean(gtk_window_get_modal(GTK_WINDOW(c))));
  if (accept[0])
    g_variant_builder_add(&o, "{sv}", "accept_label", g_variant_new_string(accept));
  if (!save) {
    g_variant_builder_add(&o, "{sv}", "multiple", g_variant_new_boolean(gtk_file_chooser_get_select_multiple(c)));
    g_variant_builder_add(&o, "{sv}", "directory", g_variant_new_boolean(act != GTK_FILE_CHOOSER_ACTION_OPEN));
  }
  // De dónde se parte.
  GFile *last = s->result ? s->result->data : s->file;
  GFile *dir = last ? g_file_get_parent(last) : s->folder ? g_object_ref(s->folder) : NULL;
  if (last && act == GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER)
    g_set_object(&dir, last);
  if (dir && (v = path_bytes(dir)))
    g_variant_builder_add(&o, "{sv}", "current_folder", v);
  g_clear_object(&dir);
  if (save) {
    char *n = s->name ? g_strdup(s->name) : last ? g_file_get_basename(last) : NULL;
    if (n)
      g_variant_builder_add(&o, "{sv}", "current_name", g_variant_new_string(n));
    g_free(n);
  }
  // Tipos de archivo.
  s->filters = g_ptr_array_new_with_free_func(g_object_unref);
  GSList *fl = gtk_file_chooser_list_filters(c);
  GtkFileFilter *cur = gtk_file_chooser_get_filter(c);
  if (cur && !g_slist_find(fl, cur))
    fl = g_slist_append(fl, cur);
  GVariantBuilder fb;
  g_variant_builder_init(&fb, G_VARIANT_TYPE("a(sa(us))"));
  for (GSList *i = fl; i; i = i->next) {
    g_ptr_array_add(s->filters, g_object_ref(i->data));
    g_variant_builder_add(&fb, "@(sa(us))", gtk_file_filter_to_gvariant(i->data));
  }
  v = g_variant_ref_sink(g_variant_builder_end(&fb));
  if (fl)
    g_variant_builder_add(&o, "{sv}", "filters", v);
  if (fl && cur)
    g_variant_builder_add(&o, "{sv}", "current_filter", gtk_file_filter_to_gvariant(cur));
  g_variant_unref(v);
  g_slist_free(fl);
  if (s->choices->len) {
    GVariantBuilder cb;
    g_variant_builder_init(&cb, G_VARIANT_TYPE("a(ssa(ss)s)"));
    for (guint i = 0; i < s->choices->len; i++) {
      fc_choice *ch = s->choices->pdata[i];
      g_variant_builder_open(&cb, G_VARIANT_TYPE("(ssa(ss)s)"));
      g_variant_builder_add(&cb, "s", ch->id);
      g_variant_builder_add(&cb, "s", ch->label);
      g_variant_builder_open(&cb, G_VARIANT_TYPE("a(ss)"));
      for (int k = 0; ch->opts && ch->opts[k]; k++)
        g_variant_builder_add(&cb, "(ss)", ch->opts[k], ch->labels && ch->labels[k] ? ch->labels[k] : ch->opts[k]);
      g_variant_builder_close(&cb);
      g_variant_builder_add(&cb, "s", ch->value);
      g_variant_builder_close(&cb);
    }
    g_variant_builder_add(&o, "{sv}", "choices", g_variant_builder_end(&cb));
  }

  char *me = g_strdup(g_dbus_connection_get_unique_name(s->bus) + 1);
  s->handle = g_strdup_printf("/org/freedesktop/portal/desktop/request/%s/%s", g_strdelimit(me, ".", '_'), token);
  s->sub = g_dbus_connection_signal_subscribe(s->bus, "org.freedesktop.portal.Desktop", "org.freedesktop.portal.Request",
                                              "Response", s->handle, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
                                              response, s, NULL);
  const char *title = gtk_window_get_title(GTK_WINDOW(c));
  s->calling = TRUE;
  g_dbus_connection_call(s->bus, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
                         "org.freedesktop.portal.FileChooser", save ? "SaveFile" : "OpenFile",
                         g_variant_new("(ssa{sv})", parent, title ? title : "", &o), G_VARIANT_TYPE("(o)"),
                         G_DBUS_CALL_FLAGS_NONE, -1, NULL, call_done, s);
  g_free(me);
  g_free(token);
}

static void wayland_handle(gpointer win, const char *handle, gpointer data) {
  (void)win;
  fc_ask *a = data;
  fc_state *s = a->s;
  if (!s->dlg) { // destruido mientras tanto
    request_end(s);
    state_free(s);
  } else if (handle && !s->sub) {
    char *p = g_strconcat("wayland:", handle, NULL);
    ask(s, p, a->accept);
    g_free(p);
  }
  g_free(a->accept);
  g_free(a);
}

// La ventana sobre la que sale: la que dijo la app o, si no dijo, la que está delante.
static GdkWindow *parent_of(GtkWindow *d) {
  GtkWindow *p = gtk_window_get_transient_for(d);
  GList *all = p ? NULL : gtk_window_list_toplevels();
  for (GList *i = all; i && !p; i = i->next)
    if (i->data != (gpointer)d && GTK_IS_WINDOW(i->data) && gtk_window_is_active(i->data))
      p = i->data;
  g_list_free(all);
  return p && gtk_widget_get_mapped(GTK_WIDGET(p)) ? gtk_widget_get_window(GTK_WIDGET(p)) : NULL;
}

static void my_show(GtkWidget *w) {
  fc_state *s = state(GTK_FILE_CHOOSER(w));
  char *label = NULL, *accept = NULL;
  if (s->busy)
    return;
  drop_widget_choices(s);
  GtkWidget *extra = gtk_file_chooser_get_extra_widget(GTK_FILE_CHOOSER(w));
  gboolean ok = !extra || walk(s, extra, &label);
  g_free(label);
  if (!s->bus)
    s->bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
  if (!s->bus) {
    drop_widget_choices(s);
    g_orig_show(w);
    return;
  }
  accept = buttons(s);
  s->later = !ok || s->choices->len > 6;
  if (s->later) {
    drop_widget_choices(s);
    g_free(accept);
    accept = buttons(s);
  }
  s->busy = TRUE;
  gtk_widget_realize(w); // gtk_window_present() da por hecho que ya hay GdkWindow
  // El primer manejador de "response" es el de GTK, que frenaría la respuesta porque
  // en su propia lista no hay nada elegido.
  gulong h = g_signal_handler_find(w, G_SIGNAL_MATCH_ID, g_signal_lookup("response", GTK_TYPE_DIALOG), 0, NULL, NULL, NULL);
  if (h && !g_object_get_data(G_OBJECT(w), "aurora-blocked")) {
    g_signal_handler_block(w, h);
    g_object_set_data(G_OBJECT(w), "aurora-blocked", (gpointer)1);
  }
  // Las funciones de cada servidor gráfico pueden faltar según cómo esté hecha la GTK.
  GdkWindow *p = parent_of(GTK_WINDOW(w));
  const char *kind = p ? G_OBJECT_TYPE_NAME(p) : "";
  if (!strcmp(kind, "GdkX11Window")) {
    unsigned long (*xid)(GdkWindow *) = (unsigned long (*)(GdkWindow *))dlsym(RTLD_DEFAULT, "gdk_x11_window_get_xid");
    char *t = g_strdup_printf(xid ? "x11:%lx" : "", xid ? xid(p) : 0ul);
    ask(s, t, accept);
    g_free(t);
  } else {
    gboolean (*exp)(GdkWindow *, gpointer, gpointer, GDestroyNotify) =
        (gboolean(*)(GdkWindow *, gpointer, gpointer, GDestroyNotify))dlsym(RTLD_DEFAULT, "gdk_wayland_window_export_handle");
    fc_ask *a = g_new0(fc_ask, 1);
    a->s = s;
    a->accept = g_strdup(accept);
    if (p)
      s->exported = g_object_ref(p);
    if (!p || !g_str_has_prefix(kind, "GdkWayland") || !exp || !exp(p, (gpointer)wayland_handle, a, NULL)) {
      g_free(a->accept);
      g_free(a);
      g_clear_object(&s->exported);
      ask(s, "", accept);
    }
  }
  g_free(accept);
}

void aurora_filechooser_init(void) {
#if GTK2
  if (gtk_major_version != 2 || gtk_minor_version != 24)
    return;
#else
  if (gtk_get_major_version() != 3 || gtk_get_minor_version() < 22)
    return;
#endif
  g_quark = g_quark_from_static_string("aurora-filechooser");
  GtkWidgetClass *k = g_type_class_ref(GTK_TYPE_FILE_CHOOSER_DIALOG); // para siempre
  fc_iface *i = g_type_interface_peek(k, GTK_TYPE_FILE_CHOOSER);
  if (!i)
    return;
  g_orig = *i;
  g_orig_show = k->show;
  k->show = my_show;
  i->set_current_folder = my_set_current_folder;
  i->get_current_folder = my_get_current_folder;
  i->set_current_name = my_set_current_name;
#if !GTK2
  i->get_current_name = my_get_current_name;
#endif
  i->select_file = my_select_file;
  i->unselect_file = my_unselect_file;
  i->unselect_all = my_unselect_all;
  i->get_files = my_get_files;
#if !GTK2
  i->add_choice = my_add_choice;
  i->remove_choice = my_remove_choice;
  i->set_choice = my_set_choice;
  i->get_choice = my_get_choice;
#endif
}
