// App GTK3 mínima para probar el selector dentro de AuroraOS (QEMU): abre una ventana y
// pide guardar. gcc portal-app.c -o portal-app $(pkg-config --cflags --libs gtk+-3.0)
#include <gtk/gtk.h>
static gboolean go(gpointer w) {
  GtkWidget *d = gtk_file_chooser_dialog_new("Guardar dibujo", w, GTK_FILE_CHOOSER_ACTION_SAVE, "_Cancelar",
                                             GTK_RESPONSE_CANCEL, "_Guardar", GTK_RESPONSE_ACCEPT, NULL);
  const char *t[][3] = {{"Imagen PNG", "*.png"}, {"Imagen JPEG", "*.jpg"}};
  for (int i = 0; i < 2; i++) {
    GtkFileFilter *f = gtk_file_filter_new();
    gtk_file_filter_set_name(f, t[i][0]);
    gtk_file_filter_add_pattern(f, t[i][1]);
    gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(d), f);
  }
  GtkWidget *c = gtk_check_button_new_with_label("Guardar también las capas");
  gtk_widget_show(c);
  gtk_file_chooser_set_extra_widget(GTK_FILE_CHOOSER(d), c);
  gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(d), "dibujo.png");
  g_print("PORTAL: pidiendo\n");
  int r = gtk_dialog_run(GTK_DIALOG(d));
  char *n = r == GTK_RESPONSE_ACCEPT ? gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(d)) : NULL;
  g_print("PORTAL: RESULTADO %d %s\n", r, n ? n : "-");
  gtk_main_quit();
  return FALSE;
}
int main(int c, char **v) {
  gtk_init(&c, &v);
  GtkWidget *w = gtk_window_new(GTK_WINDOW_TOPLEVEL);
  gtk_window_set_title(GTK_WINDOW(w), "Dibujo sin título");
  gtk_window_set_default_size(GTK_WINDOW(w), 900, 500);
  gtk_container_add(GTK_CONTAINER(w), gtk_label_new("Una app GTK cualquiera"));
  gtk_widget_show_all(w);
  g_timeout_add(4000, go, w);
  gtk_main();
  return 0;
}
