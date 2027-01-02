// xdg-open de AuroraOS: abre un archivo, carpeta o dirección con su programa.
//
// El programa sale de donde lo miran todas las apps (mimeapps.list y los .desktop):
// las carpetas van a Archivos, el texto a Notas, las fotos a Imágenes, las webs a
// Firefox... Lo arranca aurora-run, como todo en Aurora. Si no hay ninguno, se dice.
#include <gio/gdesktopappinfo.h>
#include <gio/gio.h>
#include <locale.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define RUN "/usr/bin/aurora-run"

static int no_app(const char *what) {
  char *m = g_strdup_printf("Aurora no tiene ninguna app instalada que sepa abrir «%s».", what);
  fprintf(stderr, "xdg-open: %s\n", m);
  char *argv[] = {"/usr/bin/dialogo", "-t", "info", "-T", "No hay app para abrir esto", "-m", m, NULL};
  g_spawn_async(NULL, argv, NULL, G_SPAWN_DEFAULT, NULL, NULL, NULL, NULL);
  return 3;
}

int main(int argc, char **argv) {
  setlocale(LC_ALL, "");
  int que = argc > 1 && !strcmp(argv[1], "--que"); // solo dice con qué
  if (argc != 2 + que || !strcmp(argv[1], "--help")) {
    fprintf(stderr, "uso: xdg-open [--que] ARCHIVO|DIRECCIÓN\n");
    return 1;
  }
  const char *arg = argv[1 + que];
  GFile *f = g_file_new_for_commandline_arg(arg);
  char *path = g_file_get_path(f), *scheme = g_uri_parse_scheme(arg);
  GAppInfo *ai = NULL;
  if (path) {
    GFileInfo *in = g_file_query_info(f, G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE, 0, NULL, NULL);
    const char *t = in ? g_file_info_get_content_type(in) : NULL;
    if (!t) {
      fprintf(stderr, "xdg-open: %s: no existe\n", path);
      return 2;
    }
    ai = g_app_info_get_default_for_type(t, FALSE);
    if (!ai) { // sin preferencia: el primero que lo admita
      GList *l = g_app_info_get_all_for_type(t);
      ai = l ? g_object_ref(l->data) : NULL;
    }
    if (que)
      printf("%s: ", t);
  } else if (scheme) {
    ai = g_app_info_get_default_for_uri_scheme(scheme);
  }
  const char *desk = ai ? g_desktop_app_info_get_filename(G_DESKTOP_APP_INFO(ai)) : NULL;
  if (que) {
    printf("%s\n", desk ? desk : "nada");
    return !desk;
  }
  if (!desk)
    return no_app(path ? path : arg);
  // Las que piden direcciones (%u) reciben la dirección; las demás, la ruta.
  const char *ex = g_app_info_get_commandline(ai);
  const char *what = path && !(ex && (strstr(ex, "%u") || strstr(ex, "%U"))) ? path : g_file_get_uri(f);
  execl(RUN, RUN, "--", desk, path ? what : arg, (char *)NULL);
  GList l = {(gpointer)arg, NULL, NULL}; // sin aurora-run (pruebas)
  return !g_app_info_launch_uris(ai, &l, NULL, NULL);
}
