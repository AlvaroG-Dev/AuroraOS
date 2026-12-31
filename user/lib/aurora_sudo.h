// aurora_sudo.h - pedir la contraseña desde una app grafica (deja sudo listo 5 min).
// Incluir despues de aurora_dialogs.h; usa fork/execl/pipe/waitpid del que incluye.
#pragma once

// sudo -n true (pass NULL) o sudo -S -v con la contraseña por la entrada. 1 = vale.
static int aus_sudo(const char *pass) {
  int p[2];
  if (pipe(p) < 0)
    return 0;
  int c = fork();
  if (c == 0) {
    dup2(p[0], 0);
    close(p[0]);
    close(p[1]);
    if (pass)
      execl("/usr/bin/sudo", "sudo", "-S", "-v", (char *)NULL);
    else
      execl("/usr/bin/sudo", "sudo", "-n", "true", (char *)NULL);
    _exit(127);
  }
  close(p[0]);
  if (pass && write(p[1], pass, strlen(pass)) >= 0 && write(p[1], "\n", 1) < 0) {
  }
  close(p[1]);
  int st = 0;
  if (c < 0 || waitpid(c, &st, 0) != c)
    return 0;
  return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

// 1 = ya se puede usar `sudo -n`; 0 = el usuario cancelo o no puede.
static int aus_get_root(const char *label, const char *button) {
  if (getuid() == 0 || aus_sudo(NULL))
    return 1;
  for (int i = 0; i < 3; i++) {
    char pass[128] = "";
    aui_prompt_secret = 1;
    int ok = aui_prompt("Contraseña", label, "", button, pass, sizeof(pass));
    aui_prompt_secret = 0;
    if (!ok)
      return 0;
    ok = aus_sudo(pass);
    memset(pass, 0, sizeof(pass));
    if (ok)
      return 1;
    label = "Contraseña incorrecta, prueba otra vez";
  }
  return 0;
}
