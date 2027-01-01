// App GTK2 o GTK3 con todo lo que el selector no sabe representar: un control propio que no
// se puede trasladar y dos botones de aceptar. Usada por portal_host.py.
#include <gtk/gtk.h>
#include <stdlib.h>
static GtkWidget *spin, *dlg;
static gboolean options(gpointer p) { // pulsa "Continuar" en la ventana de opciones
  (void)p;
  GtkWidget *t = gtk_widget_get_toplevel(spin);
  if (t == dlg || !GTK_IS_DIALOG(t) || !gtk_widget_get_visible(t))
    return TRUE;
  g_print("opciones: %s\n", gtk_window_get_title(GTK_WINDOW(t)));
  gtk_spin_button_set_value(GTK_SPIN_BUTTON(spin), 7);
  gtk_dialog_response(GTK_DIALOG(t), getenv("CANCELA") ? GTK_RESPONSE_CANCEL : GTK_RESPONSE_OK);
  return FALSE;
}
static gboolean go(gpointer w) {
  GtkWidget *d = dlg = gtk_file_chooser_dialog_new("Abrir raro", w, GTK_FILE_CHOOSER_ACTION_OPEN, "gtk-cancel", GTK_RESPONSE_CANCEL,
                                                   "Solo _lectura", 42, "gtk-open", GTK_RESPONSE_OK, NULL);
  GtkFileFilter *f = gtk_file_filter_new();
  gtk_file_filter_set_name(f, "Textos");
  gtk_file_filter_add_pattern(f, "*.txt");
  gtk_file_filter_add_mime_type(f, "application/pdf");
  gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(d), f);
  spin = gtk_spin_button_new_with_range(0, 9, 1);
  gtk_widget_show(spin);
  gtk_file_chooser_set_extra_widget(GTK_FILE_CHOOSER(d), spin);
  g_timeout_add(100, options, NULL);
  int r = gtk_dialog_run(GTK_DIALOG(d));
  char *n = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(d));
  g_print("%d %s %d %d\n", r, n ? n : "-", gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(spin)), gtk_widget_get_toplevel(spin) == d);
  gtk_widget_destroy(d);
  gtk_main_quit();
  return FALSE;
}
int main(int c, char **v) {
  gtk_init(&c, &v);
  GtkWidget *w = gtk_window_new(GTK_WINDOW_TOPLEVEL);
  gtk_window_set_default_size(GTK_WINDOW(w), 400, 300);
  gtk_widget_show_all(w);
  g_timeout_add(900, go, w);
  gtk_main();
  return 0;
}
