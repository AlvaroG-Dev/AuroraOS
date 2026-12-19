// aurora-fw: gestor del cortafuegos con estado del kernel (Plan_Seguridad S6).
//   aurora-fw status                       estado, politicas y contadores
//   aurora-fw list                         reglas numeradas de cada cadena
//   aurora-fw conn                         conexiones seguidas (conntrack)
//   aurora-fw enable | disable             enciende o apaga el filtrado
//   aurora-fw policy in|out accept|drop    politica por omision de la cadena
//   aurora-fw allow 22[/tcp|/udp]          deja entrar ese puerto (se pone la primera)
//   aurora-fw deny 22[/tcp|/udp]           descarta ese puerto (se pone la primera)
//   aurora-fw add in|out accept|drop [proto tcp|udp|icmp|N] [src IP[/n]] [dst IP[/n]]
//                [sport P[-Q]] [dport P[-Q]] [iface X] [state new,established,related,invalid] [log]
//   aurora-fw insert in|out N accept|drop ...   (misma sintaxis, en la posicion N)
//   aurora-fw del in|out N                 borra la regla N de la cadena
//   aurora-fw flush [in|out]               borra reglas
//   aurora-fw default                      perfil recomendado: todo permitido salvo servicios peligrosos de entrada
//   aurora-fw zero | ctflush               pone a cero contadores / vacia conntrack
//   aurora-fw save | restore               guarda / carga /data/aurora-fw/rules
//   aurora-fw apply                        (arranque) restore, o default si no hay fichero
// El kernel lo gobierna con /proc/net/firewall; sec.fw=0 en la linea de comandos lo desactiva.
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define PROC "/proc/net/firewall"
#define DIR_ "/data/aurora-fw"
#define RULES DIR_ "/rules"
#define RULES2 "/etc/aurora-fw.rules"

static char *slurp(const char *path, size_t *n) {
  int fd = open(path, O_RDONLY);
  if (fd < 0)
    return NULL;
  size_t cap = 65536, len = 0;
  char *b = malloc(cap);
  if (!b) {
    close(fd);
    return NULL;
  }
  for (;;) {
    if (len + 4096 > cap) {
      cap *= 2;
      char *nb = realloc(b, cap);
      if (!nb) {
        free(b);
        close(fd);
        return NULL;
      }
      b = nb;
    }
    ssize_t r = read(fd, b + len, cap - len - 1);
    if (r <= 0)
      break;
    len += (size_t)r;
  }
  close(fd);
  b[len] = 0;
  if (n)
    *n = len;
  return b;
}

static int send_cmd(const char *cmd) {
  int fd = open(PROC, O_WRONLY);
  if (fd < 0) {
    fprintf(stderr, "aurora-fw: no puedo abrir %s: %s\n", PROC, strerror(errno));
    return 1;
  }
  size_t n = strlen(cmd);
  ssize_t w = write(fd, cmd, n);
  int e = errno;
  close(fd);
  if (w < 0) {
    if (e == EPERM)
      fprintf(stderr, "aurora-fw: hace falta ser root (CAP_NET_ADMIN)\n");
    else
      fprintf(stderr, "aurora-fw: orden rechazada (%s): %s\n", strerror(e), cmd);
    return 1;
  }
  return 0;
}

static int send_args(int argc, char **argv, int from, const char *prefix) {
  char cmd[512];
  size_t o = 0;
  if (prefix)
    o += (size_t)snprintf(cmd + o, sizeof(cmd) - o, "%s", prefix);
  for (int i = from; i < argc; i++) {
    if (o + strlen(argv[i]) + 2 >= sizeof(cmd)) {
      fprintf(stderr, "aurora-fw: orden demasiado larga\n");
      return 1;
    }
    o += (size_t)snprintf(cmd + o, sizeof(cmd) - o, "%s%s", (o && cmd[o - 1] != ' ') ? " " : "", argv[i]);
  }
  return send_cmd(cmd);
}

static int cmd_list(int status_only) {
  char *d = slurp(PROC, NULL);
  if (!d) {
    fprintf(stderr, "aurora-fw: el kernel no ofrece %s (¿sec.fw=0?)\n", PROC);
    return 1;
  }
  int enabled = strncmp(d, "enable", 6) == 0;
  char pol[2][8] = {"?", "?"};
  int n_in = 0, n_out = 0;
  char *save = NULL;
  for (char *l = strtok_r(d, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
    if (!strncmp(l, "policy in ", 10))
      snprintf(pol[0], sizeof(pol[0]), "%s", l + 10);
    else if (!strncmp(l, "policy out ", 11))
      snprintf(pol[1], sizeof(pol[1]), "%s", l + 11);
    else if (!strncmp(l, "add in ", 7))
      n_in++;
    else if (!strncmp(l, "add out ", 8))
      n_out++;
  }
  free(d);
  printf("Cortafuegos: %s\n", enabled ? "ACTIVO" : "apagado");
  printf("Politica:    entrada=%s  salida=%s\n", pol[0], pol[1]);
  printf("Reglas:      entrada=%d  salida=%d\n", n_in, n_out);
  if (status_only)
    return 0;
  d = slurp(PROC, NULL);
  if (!d)
    return 1;
  for (int ch = 0; ch < 2; ch++) {
    const char *name = ch ? "out" : "in";
    char pre[16];
    snprintf(pre, sizeof(pre), "add %s ", name);
    printf("\nCadena %s (politica %s)\n", ch ? "SALIDA" : "ENTRADA", pol[ch]);
    int k = 0;
    char *copy = strdup(d);
    char *sv = NULL;
    for (char *l = strtok_r(copy, "\n", &sv); l; l = strtok_r(NULL, "\n", &sv)) {
      if (strncmp(l, pre, strlen(pre)))
        continue;
      k++;
      char *hash = strstr(l, " # ");
      if (hash)
        *hash = 0;
      printf("  %2d  %s", k, l + strlen(pre));
      if (hash)
        printf("    [%s]", hash + 3);
      printf("\n");
    }
    if (!k)
      printf("  (sin reglas)\n");
    free(copy);
  }
  free(d);
  return 0;
}

static int cmd_conn(void) {
  char *d = slurp(PROC, NULL);
  if (!d)
    return 1;
  int n = 0;
  char *sv = NULL;
  for (char *l = strtok_r(d, "\n", &sv); l; l = strtok_r(NULL, "\n", &sv)) {
    if (!strncmp(l, "# conntrack ", 12))
      printf("Conexiones: %s\n", l + 12);
    else if (!strncmp(l, "# ct ", 5)) {
      printf("  %s\n", l + 5);
      n++;
    }
  }
  if (!n)
    printf("  (ninguna)\n");
  free(d);
  return 0;
}

static int cmd_save(void) {
  char *d = slurp(PROC, NULL);
  if (!d) {
    fprintf(stderr, "aurora-fw: no puedo leer %s\n", PROC);
    return 1;
  }
  mkdir("/data", 0755);
  mkdir(DIR_, 0755);
  FILE *f = fopen(RULES, "w");
  if (!f) {
    fprintf(stderr, "aurora-fw: no puedo escribir %s: %s\n", RULES, strerror(errno));
    free(d);
    return 1;
  }
  // Solo ordenes: fuera comentarios (contadores, conntrack).
  char *sv = NULL;
  for (char *l = strtok_r(d, "\n", &sv); l; l = strtok_r(NULL, "\n", &sv)) {
    if (l[0] == '#')
      continue;
    char *hash = strstr(l, " # ");
    if (hash)
      *hash = 0;
    fprintf(f, "%s\n", l);
  }
  fclose(f);
  free(d);
  printf("Guardado en %s\n", RULES);
  return 0;
}

static int cmd_restore(const char *only_if_exists) {
  const char *path = access(RULES, R_OK) == 0 ? RULES : access(RULES2, R_OK) == 0 ? RULES2 : NULL;
  if (!path) {
    if (only_if_exists)
      return 2;
    fprintf(stderr, "aurora-fw: no hay reglas guardadas\n");
    return 1;
  }
  char *d = slurp(path, NULL);
  if (!d)
    return 1;
  // Cada linea es una orden; "flush" primero para no acumular.
  int rc = send_cmd("flush\n");
  char *sv = NULL;
  for (char *l = strtok_r(d, "\n", &sv); l; l = strtok_r(NULL, "\n", &sv)) {
    if (l[0] == '#' || !l[0])
      continue;
    char buf[300];
    snprintf(buf, sizeof(buf), "%s", l);
    if (send_cmd(buf))
      rc = 1;
  }
  free(d);
  if (!rc)
    printf("Reglas cargadas de %s\n", path);
  return rc;
}

static int port_rule(const char *spec, const char *action, int first) {
  char p[32];
  snprintf(p, sizeof(p), "%s", spec);
  char *slash = strchr(p, '/');
  const char *proto = "tcp";
  if (slash) {
    *slash = 0;
    proto = slash + 1;
  }
  if (strcmp(proto, "tcp") && strcmp(proto, "udp")) {
    fprintf(stderr, "aurora-fw: protocolo debe ser tcp o udp\n");
    return 1;
  }
  char cmd[160];
  snprintf(cmd, sizeof(cmd), "%s in %s%s proto %s dport %s%s", first ? "insert" : "add",
           first ? "1 " : "", action, proto, p, strcmp(action, "accept") == 0 ? " state new" : "");
  return send_cmd(cmd);
}

static void usage(void) {
  fprintf(stderr,
          "uso: aurora-fw status|list|conn|enable|disable|default|zero|ctflush|save|restore|apply\n"
          "     aurora-fw policy in|out accept|drop\n"
          "     aurora-fw allow|deny PUERTO[/tcp|/udp]\n"
          "     aurora-fw add|insert in|out [N] accept|drop [proto P] [src IP/n] [dst IP/n]\n"
          "                [sport P] [dport P] [iface X] [state s1,s2] [log]\n"
          "     aurora-fw del in|out N     aurora-fw flush [in|out]\n");
}

int main(int argc, char **argv) {
  if (argc < 2 || !strcmp(argv[1], "status"))
    return argc < 2 ? (usage(), 1) : cmd_list(1);
  const char *c = argv[1];
  if (!strcmp(c, "list"))
    return cmd_list(0);
  if (!strcmp(c, "conn"))
    return cmd_conn();
  if (!strcmp(c, "enable") || !strcmp(c, "disable") || !strcmp(c, "default") || !strcmp(c, "zero"))
    return send_cmd(c);
  if (!strcmp(c, "ctflush"))
    return send_cmd("ct flush");
  if (!strcmp(c, "save"))
    return cmd_save();
  if (!strcmp(c, "restore"))
    return cmd_restore(NULL);
  if (!strcmp(c, "apply")) {
    int r = cmd_restore("si-existe");
    if (r == 2) {
      r = send_cmd("default");
      if (!r)
        printf("Sin reglas guardadas: reglas recomendadas activadas\n");
    }
    return r;
  }
  if (!strcmp(c, "allow") && argc == 3)
    return port_rule(argv[2], "accept", 1);
  if (!strcmp(c, "deny") && argc == 3)
    return port_rule(argv[2], "drop", 1);
  if (!strcmp(c, "policy") || !strcmp(c, "add") || !strcmp(c, "insert") || !strcmp(c, "del") ||
      !strcmp(c, "flush"))
    return send_args(argc, argv, 1, NULL);
  usage();
  return 1;
}
