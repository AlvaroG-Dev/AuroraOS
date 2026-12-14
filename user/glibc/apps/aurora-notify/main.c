// aurora-notify / notify-send: muestra una notificación del escritorio.
//
//   aurora-notify [-a APP] [-i ICONO.bmp] TÍTULO [CUERPO]
//   notify-send   [-a APP] [-i ICONO] [-u nivel] [-t ms] [-c cat] [-h x] TÍTULO [CUERPO]
//
// notify-send acepta las opciones de libnotify para que los scripts de Linux
// funcionen; las que Aurora no usa (urgencia, tiempo, categoría, pistas) se
// ignoran. Un icono que no sea un BMP existente da el icono genérico.
#include "../../../syscall.h"
#include <stdio.h>
#include <string.h>

static int takes_value(const char *o) {
  static const char *with[] = {"-a", "--app-name", "-i", "--icon", "-u", "--urgency",
                               "-t", "--expire-time", "-c", "--category", "-h", "--hint",
                               "-r", "--replace-id", "-A", "--action", NULL};
  for (int i = 0; with[i]; i++)
    if (!strcmp(o, with[i]))
      return 1;
  return 0;
}

int main(int argc, char **argv) {
  const char *app = NULL, *icon = NULL, *pos[2] = {NULL, NULL};
  int np = 0;
  for (int i = 1; i < argc; i++) {
    const char *a = argv[i];
    if (a[0] == '-' && a[1]) {
      const char *eq = strchr(a, '=');
      char key[32];
      size_t kl = eq ? (size_t)(eq - a) : strlen(a);
      if (kl >= sizeof(key))
        kl = sizeof(key) - 1;
      memcpy(key, a, kl);
      key[kl] = 0;
      const char *val = eq ? eq + 1 : NULL;
      if (!strcmp(key, "--help") || !strcmp(key, "-?")) {
        printf("uso: %s [-a APP] [-i ICONO.bmp] TÍTULO [CUERPO]\n", argv[0]);
        return 0;
      }
      if (takes_value(key) && !val && i + 1 < argc)
        val = argv[++i];
      if (!strcmp(key, "-a") || !strcmp(key, "--app-name"))
        app = val;
      else if (!strcmp(key, "-i") || !strcmp(key, "--icon"))
        icon = val;
      continue; /* resto de opciones: sin efecto en Aurora */
    }
    if (np < 2)
      pos[np++] = a;
  }
  if (!pos[0]) {
    fprintf(stderr, "%s: falta el título\n", argv[0]);
    return 1;
  }
  /* Iconos por nombre (tema freedesktop): solo valen rutas a BMP. */
  if (icon) {
    FILE *f = icon[0] == '/' ? fopen(icon, "rb") : NULL;
    if (!f)
      icon = NULL;
    else
      fclose(f);
  }
  /* Sin -a: "AuroraOS" (si no, saldría el nombre de este programa). */
  if (!app || !app[0])
    app = "AuroraOS";
  if (sys_notify(pos[0], pos[1] ? pos[1] : "", icon, app) < 0) {
    fprintf(stderr, "%s: no se pudo mostrar la notificación\n", argv[0]);
    return 1;
  }
  return 0;
}
