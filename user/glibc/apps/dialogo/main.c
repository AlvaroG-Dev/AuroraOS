// user/glibc/apps/dialogo/main.c
//
// Diálogo estándar de Aurora desde la línea de órdenes o desde cualquier app
// (también de Linux): el mismo aviso con icono que usan las apps nativas.
//
//   dialogo [-t error|aviso|info|pregunta|ok] [-T "Título en negrita"]
//           [-m "Detalle"] [-b "Botón 1|Botón 2|..."] [-d N] [-c N]
//
// Sale con el índice (0, 1, ...) del botón elegido; 255 si se cierra sin
// elegir y no hay botón de cancelar (-c -1). Por omisión: tipo info, botón
// "Aceptar", Esc y cerrar = botón 0.

#define syscall aurora_syscall
#define puts aurora_puts_userlib
#define printf aurora_printf_userlib

#include "../../../lib/env.h"
#include "../../../lib/file.h"
#include "../../../lib/font_system.h"
#include "../../../lib/malloc.h"
#include "../../../lib/process.h"
#include "../../../lib/string.h"
#include "../../../syscall.h"
#include <stdlib.h>

#undef puts
#undef printf
#include <stdio.h>

#include "../../../lib/font_system.c"
#include "../../../lib/aurora_ui.h"

static int parse_kind(const char *s) {
  if (!strcmp(s, "error")) return AUI_ERROR;
  if (!strcmp(s, "aviso") || !strcmp(s, "warning") || !strcmp(s, "advertencia")) return AUI_WARNING;
  if (!strcmp(s, "pregunta") || !strcmp(s, "question")) return AUI_QUESTION;
  if (!strcmp(s, "ok") || !strcmp(s, "listo")) return AUI_OK;
  return AUI_INFO;
}

int main(int argc, char **argv) {
  int kind = AUI_INFO, def = -1, cancel = 0;
  const char *head = "", *body = NULL, *btns = "Aceptar";
  for (int i = 1; i < argc; i++) {
    const char *a = argv[i];
    if (i + 1 >= argc) break;
    if (!strcmp(a, "-t")) kind = parse_kind(argv[++i]);
    else if (!strcmp(a, "-T")) head = argv[++i];
    else if (!strcmp(a, "-m")) body = argv[++i];
    else if (!strcmp(a, "-b")) btns = argv[++i];
    else if (!strcmp(a, "-d")) def = atoi(argv[++i]);
    else if (!strcmp(a, "-c")) cancel = atoi(argv[++i]);
  }
  int r = aui_dialog(kind, head, body, btns, def, cancel);
  return r < 0 ? 255 : r;
}
