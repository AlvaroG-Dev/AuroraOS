// user/glibc/apps/aurora-boot/main.c
//
// aurora-boot: /usr/bin/init del initrd MINIMO del sistema instalado.
// El kernel arranca con ese initrd como "/" (tarfs); este programa busca la
// raiz indicada en la linea de comandos del kernel, la monta, hace pivot_root
// y ejecuta el init real (/usr/bin/init) que vive en el ext2.
//
//   root=/dev/sda2 | root=UUID=<uuid> | root=LABEL=<etiqueta>
//   rootwait=<segundos>   (por defecto 45: los USB tardan en enumerarse)
//   rootflags=ro | ro     monta la raiz de solo lectura
//
// Sistema vivo (ISO/USB): root=LABEL=AURORALIVE, un ext2 de solo lectura con
// todo el sysroot dentro de la propia ISO/USB (el initrd en RAM es solo este
// programa + drivers). Si hay varias particiones con la misma etiqueta/UUID
// (p. ej. dos USB de AuroraOS enchufados, o un sistema instalado con la misma
// etiqueta) se elige la del DISCO DE ARRANQUE: el kernel lo identifica con lo
// que le pasa el cargador y lo publica en /proc/bootdev (disk=<nombre>).
//
// Tras el pivot los montajes del kernel (/proc, /dev, /sys...) quedan bajo
// /oldroot (vfs_pivot_root); se vuelven a enlazar en su sitio con un bind.
// Sin raiz valida no hay init que ejecutar: se informa por /dev/kmsg y se
// espera (el initrd no lleva shell).

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ftw.h>
#include <pwd.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef SYS_pivot_root
#define SYS_pivot_root 155
#endif

static void say(const char *fmt, const char *a) {
  char buf[256];
  snprintf(buf, sizeof(buf), fmt, a ? a : "");
  int fd = open("/dev/kmsg", O_WRONLY);
  if (fd >= 0) {
    write(fd, buf, strlen(buf));
    close(fd);
  }
  fprintf(stderr, "%s\n", buf);
}

static int cmdline_get(const char *key, char *out, size_t cap) {
  char cl[2048];
  int fd = open("/proc/cmdline", O_RDONLY);
  if (fd < 0)
    return 0;
  ssize_t n = read(fd, cl, sizeof(cl) - 1);
  close(fd);
  if (n <= 0)
    return 0;
  cl[n] = 0;
  size_t kl = strlen(key);
  for (char *p = cl; *p;) {
    while (*p == ' ' || *p == '\n')
      p++;
    char *e = p;
    while (*e && *e != ' ' && *e != '\n')
      e++;
    if ((size_t)(e - p) > kl && !strncmp(p, key, kl) && p[kl] == '=') {
      size_t l = (size_t)(e - p) - kl - 1;
      if (l >= cap)
        l = cap - 1;
      memcpy(out, p + kl + 1, l);
      out[l] = 0;
      return 1;
    }
    p = e;
  }
  return 0;
}

// ¿Hay la palabra suelta `key` (sin =valor) en la linea de comandos?
static int cmdline_flag(const char *key) {
  char cl[2048];
  int fd = open("/proc/cmdline", O_RDONLY);
  if (fd < 0)
    return 0;
  ssize_t n = read(fd, cl, sizeof(cl) - 1);
  close(fd);
  if (n <= 0)
    return 0;
  cl[n] = 0;
  size_t kl = strlen(key);
  for (char *p = cl; *p;) {
    while (*p == ' ' || *p == '\n')
      p++;
    char *e = p;
    while (*e && *e != ' ' && *e != '\n')
      e++;
    if ((size_t)(e - p) == kl && !strncmp(p, key, kl))
      return 1;
    p = e;
  }
  return 0;
}

// Superbloque ext2: magic 0xEF53 @1080, uuid @1128 (16 B), label @1144 (16 B).
static int read_sb(const char *dev, char uuid[37], char label[17]) {
  unsigned char sb[1024];
  int fd = open(dev, O_RDONLY);
  if (fd < 0)
    return -1;
  ssize_t n = pread(fd, sb, sizeof(sb), 1024);
  close(fd);
  if (n != (ssize_t)sizeof(sb) || sb[56] != 0x53 || sb[57] != 0xEF)
    return -1;
  const unsigned char *u = sb + 104;
  snprintf(uuid, 37, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
           u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7], u[8], u[9], u[10],
           u[11], u[12], u[13], u[14], u[15]);
  memcpy(label, sb + 120, 16);
  label[16] = 0;
  return 0;
}

// /proc/bootdev: disco del que arranco el sistema (lo casa el kernel con lo que
// le dice el cargador). resolved=0: el cargador informo pero aun no se ve ese
// disco (el USB sigue enumerandose). Sin cargador compatible: type=unknown.
static int bootdev_read(char *disk, size_t cap, int *reported) {
  char buf[512];
  disk[0] = 0;
  *reported = 0;
  int fd = open("/proc/bootdev", O_RDONLY);
  if (fd < 0)
    return 0;
  ssize_t n = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if (n <= 0)
    return 0;
  buf[n] = 0;
  *reported = strstr(buf, "type=unknown") == NULL;
  char *p = strstr(buf, "disk=");
  if (!p || (p != buf && p[-1] != '\n'))
    return 0;
  p += 5;
  size_t l = strcspn(p, "\n");
  if (l >= cap)
    l = cap - 1;
  memcpy(disk, p, l);
  disk[l] = 0;
  return disk[0] != 0;
}

// "sdb1" pertenece al disco "sdb" (tras el nombre solo digitos); "sr02" a "sr0".
static int on_disk(const char *part, const char *disk) {
  size_t dl = strlen(disk);
  if (!dl || strncmp(part, disk, dl) != 0)
    return 0;
  for (const char *c = part + dl; *c; c++)
    if (*c < '0' || *c > '9')
      return 0;
  return 1;
}

// Devuelve en dev "/dev/<nombre>" del ext2 que casa. Con varias coincidencias
// gana la del disco de arranque; si el cargador informo del medio pero el
// kernel aun no lo ha casado se devuelve -2 (reintentar) hasta `patient`.
// 0 si lo encuentra, -1 si no.
static int find_root(const char *spec, char *dev, size_t cap, int patient) {
  if (!strncmp(spec, "/dev/", 5)) {
    char u[37], l[17];
    if (read_sb(spec, u, l) != 0)
      return -1;
    snprintf(dev, cap, "%s", spec);
    return 0;
  }
  int by_uuid = !strncmp(spec, "UUID=", 5);
  int by_label = !strncmp(spec, "LABEL=", 6);
  if (!by_uuid && !by_label)
    return -1;
  const char *want = spec + (by_uuid ? 5 : 6);
  FILE *f = fopen("/proc/partitions", "r");
  if (!f)
    return -1;
  char bootdisk[32];
  int reported = 0;
  int have_boot = bootdev_read(bootdisk, sizeof(bootdisk), &reported);
  char line[256], first[96] = "", pref[96] = "";
  int nmatch = 0;
  while (fgets(line, sizeof(line), f)) {
    unsigned ma, mi;
    unsigned long long blocks;
    char name[64];
    if (sscanf(line, "%u %u %llu %63s", &ma, &mi, &blocks, name) != 4)
      continue;
    char path[80], u[37], l[17];
    snprintf(path, sizeof(path), "/dev/%s", name);
    if (read_sb(path, u, l) != 0)
      continue;
    if (by_uuid ? strcasecmp(u, want) : strcmp(l, want))
      continue;
    nmatch++;
    if (!first[0])
      snprintf(first, sizeof(first), "%s", path);
    if (have_boot && !pref[0] && on_disk(name, bootdisk))
      snprintf(pref, sizeof(pref), "%s", path);
  }
  fclose(f);
  if (!nmatch)
    return -1;
  if (pref[0]) {
    snprintf(dev, cap, "%s", pref);
    return 0;
  }
  // Varias candidatas y aun no se sabe cual es el disco de arranque: esperar.
  if (nmatch > 1 && reported && !have_boot && !patient)
    return -2;
  snprintf(dev, cap, "%s", first);
  return 0;
}

// Etiqueta del ext2 de dev ("" si no se lee).
static void label_of(const char *dev, char label[17]) {
  char u[37];
  label[0] = 0;
  if (read_sb(dev, u, label) != 0)
    label[0] = 0;
}

#define MAXMNT 32
static char g_mnt[MAXMNT][128];
static int g_nmnt;

static void save_mounts(void) {
  FILE *f = fopen("/proc/mounts", "r");
  if (!f)
    return;
  char line[512];
  while (g_nmnt < MAXMNT && fgets(line, sizeof(line), f)) {
    char src[128], tgt[128];
    if (sscanf(line, "%127s %127s", src, tgt) != 2)
      continue;
    if (!strcmp(tgt, "/") || !strcmp(tgt, "/newroot"))
      continue;
    strcpy(g_mnt[g_nmnt++], tgt);
  }
  fclose(f);
}


// Copia src -> dst. overwrite=0: no toca lo que ya exista. 0 si copia.
static int copy_file(const char *src, const char *dst, int overwrite) {
  struct stat st, dt;
  if (stat(src, &st) != 0 || !S_ISREG(st.st_mode))
    return -1;
  if (!overwrite && lstat(dst, &dt) == 0)
    return -1;
  int in = open(src, O_RDONLY);
  if (in < 0)
    return -1;
  int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, st.st_mode & 07777);
  if (out < 0) {
    close(in);
    return -1;
  }
  char buf[4096];
  ssize_t n;
  int rc = 0;
  while ((n = read(in, buf, sizeof(buf))) > 0)
    if (write(out, buf, (size_t)n) != n) {
      rc = -1;
      break;
    }
  close(in);
  close(out);
  chmod(dst, st.st_mode & 07777);
  return rc;
}

// Rellena dst con lo que le falte de src (recursivo; nunca sobreescribe).
static void copy_missing(const char *src, const char *dst) {
  struct stat st, dt;
  if (lstat(src, &st) != 0)
    return;
  if (S_ISDIR(st.st_mode)) {
    if (lstat(dst, &dt) != 0)
      mkdir(dst, st.st_mode & 07777);
    DIR *d = opendir(src);
    if (!d)
      return;
    struct dirent *e;
    while ((e = readdir(d))) {
      if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
        continue;
      char s[384], t[384];
      snprintf(s, sizeof(s), "%s/%s", src, e->d_name);
      snprintf(t, sizeof(t), "%s/%s", dst, e->d_name);
      copy_missing(s, t);
    }
    closedir(d);
  } else if (S_ISLNK(st.st_mode)) {
    if (lstat(dst, &dt) != 0) {
      char tg[384];
      ssize_t n = readlink(src, tg, sizeof(tg) - 1);
      if (n > 0) {
        tg[n] = 0;
        symlink(tg, dst);
      }
    }
  } else if (S_ISREG(st.st_mode)) {
    copy_file(src, dst, 0);
  }
}

// Tras un apagado brusco el ext2 queda sucio y el kernel lo monta solo lectura (sin
// escritura no arrancan ni el dock ni las apps). Se repara ANTES de montarlo, como
// hace el initramfs de Linux. fsck.repair=0 en la linea de comandos lo desactiva.
static void fsck_dev(const char *dev, const char *what) {
  char v[8];
  if (cmdline_get("fsck.repair", v, sizeof(v)) && v[0] == '0')
    return;
  if (access("/usr/sbin/e2fsck", X_OK) != 0)
    return;
  for (int pass = 0; pass < 2; pass++) {
    pid_t pid = fork();
    if (pid == 0) {
      char *argv[] = {"e2fsck", pass ? "-fy" : "-p", (char *)dev, NULL};
      char *envp[] = {"PATH=/usr/sbin:/usr/bin:/sbin:/bin", NULL};
      execve("/usr/sbin/e2fsck", argv, envp);
      _exit(127);
    }
    if (pid < 0)
      return;
    int st = 0;
    waitpid(pid, &st, 0);
    int rc = WIFEXITED(st) ? WEXITSTATUS(st) : 255;
    char b[16];
    snprintf(b, sizeof(b), "%d", rc);
    say(what, b);
    if (rc < 4)
      return; // 0 limpio, 1/2 corregido
  }
}

// El kernel monta AURORADATA en /data antes de que corra este programa; si estaba
// sucia la monta solo lectura y asi se queda toda la sesion (sin /data escribible no
// hay hogar de usuario: no salen ni el dock ni las apps). Se mira el estado en el
// superbloque (s_state, bit 0 = limpio) y, si esta sucia, se desmonta, se repara y
// se vuelve a montar en lectura/escritura.
static void fix_data(void) {
  char v[8], dev[96];
  if (cmdline_get("fsck.repair", v, sizeof(v)) && v[0] == '0')
    return;
  if (find_root("LABEL=AURORADATA", dev, sizeof(dev), 1) != 0)
    return;
  int fd = open(dev, O_RDONLY);
  if (fd < 0)
    return;
  // s_state: bit 0 = no hace falta comprobarla (limpia, o con journal, que el kernel ya
  // ha reproducido al montarla); bit 1 = el kernel vio errores. s_last_orphan: ficheros
  // borrados que seguian abiertos en el corte; e2fsck los libera sin repasarlo todo.
  unsigned char sb[2] = {1, 0}, orph[4] = {0};
  ssize_t n = pread(fd, sb, 2, 1024 + 58);
  (void)!pread(fd, orph, 4, 1024 + 232);
  close(fd);
  if (n != 2 || ((sb[0] & 3) == 1 && !(orph[0] | orph[1] | orph[2] | orph[3])))
    return; // limpia (o ilegible): nada que hacer
  say("[aurora-boot] %s sucia: reparando antes de montar /data", dev);
  if (umount("/data") != 0) {
    say("[aurora-boot] no se pudo desmontar /data (%s)", strerror(errno));
    return;
  }
  fsck_dev(dev, "[aurora-boot] e2fsck de /data: codigo %s");
  if (mount(dev, "/data", "ext2", 0, NULL) != 0)
    say("[aurora-boot] no se pudo volver a montar /data (%s)", strerror(errno));
}


// ---- /home ----------------------------------------------------------------
// Los datos de los usuarios viven en /data/home/<usuario> (la particion de datos), pero
// la ruta de la casa es /home/<usuario> como en cualquier Linux: /data/home se enlaza en
// /home, passwd se reescribe (/data/home/X -> /home/X) y la casa pasa a ser del usuario
// (antes quedaba de root: el instalador la creaba desde un entorno sin chown efectivo).
static uid_t g_fix_uid;
static gid_t g_fix_gid;
static int fix_owner_cb(const char *p, const struct stat *st, int flag, struct FTW *w) {
  (void)flag;
  (void)w;
  if (st->st_uid != g_fix_uid || st->st_gid != g_fix_gid)
    (void)lchown(p, g_fix_uid, g_fix_gid);
  return 0;
}

static void setup_home(void) {
  struct stat st;
  if (stat("/data/home", &st) != 0 || !S_ISDIR(st.st_mode))
    return;
  // passwd: /data/home/X -> /home/X
  FILE *f = fopen("/etc/passwd", "r");
  if (f) {
    char *out = malloc(65536);
    size_t n = 0;
    char ln[512];
    int changed = 0;
    while (out && fgets(ln, sizeof(ln), f)) {
      // Cuentas de instalaciones antiguas: home "/data" (o vacio): pasan a /home/<usuario>.
      {
        char cp[512];
        snprintf(cp, sizeof(cp), "%s", ln);
        char *fl[7] = {0};
        int nf = 0;
        char *sv = NULL;
        for (char *t = strtok_r(cp, ":", &sv); t && nf < 7; t = strtok_r(NULL, ":", &sv))
          fl[nf++] = t;
        unsigned u = nf >= 3 ? (unsigned)strtoul(fl[2], NULL, 10) : 0;
        if (nf >= 7 && u >= 1000 && u < 60000 && fl[0][0] &&
            (!strcmp(fl[5], "/data") || !strcmp(fl[5], "/data/") || !strcmp(fl[5], "/"))) {
          char hd[300];
          snprintf(hd, sizeof(hd), "/data/home/%s", fl[0]);
          mkdir(hd, 0700);
          (void)chown(hd, u, (unsigned)strtoul(fl[3], NULL, 10));
          size_t pre = (size_t)(fl[5] - cp); // posicion del campo home dentro de la linea
          char nl[512];
          snprintf(nl, sizeof(nl), "%.*s/home/%s:%s", (int)pre, ln, fl[0], fl[6]);
          snprintf(ln, sizeof(ln), "%s", nl);
          changed = 1;
          say("[aurora-boot] cuenta %s: home /data -> /home", fl[0]);
        }
      }
      char *q = strstr(ln, ":/data/home/");
      if (q) {
        char nl[512];
        snprintf(nl, sizeof(nl), "%.*s:/home/%s", (int)(q - ln), ln, q + 12);
        snprintf(ln, sizeof(ln), "%s", nl);
        changed = 1;
      }
      size_t l = strlen(ln);
      if (n + l < 65535) {
        memcpy(out + n, ln, l);
        n += l;
      }
    }
    fclose(f);
    if (changed && out) {
      FILE *w = fopen("/etc/passwd", "w");
      if (w) {
        fwrite(out, 1, n, w);
        fclose(w);
      }
    }
    free(out);
  }
  mkdir("/home", 0755);
  if (mount("/data/home", "/home", NULL, MS_BIND, NULL) != 0)
    say("[aurora-boot] no pude enlazar /data/home en /home (%s)", strerror(errno));
  // Cada casa de /home/<usuario> con uid >= 1000: dueno el usuario.
  f = fopen("/etc/passwd", "r");
  if (!f)
    return;
  char ln[512];
  while (fgets(ln, sizeof(ln), f)) {
    char *fld[7] = {0};
    int k = 0;
    for (char *p = strtok(ln, ":"); p && k < 7; p = strtok(NULL, ":"))
      fld[k++] = p;
    if (k < 6 || strncmp(fld[5], "/home/", 6) != 0)
      continue;
    unsigned uid = (unsigned)strtoul(fld[2], NULL, 10), gid = (unsigned)strtoul(fld[3], NULL, 10);
    if (uid < 1000 || strstr(fld[5], ".."))
      continue;
    if (stat(fld[5], &st) != 0)
      continue;
    // Carpetas de siempre (las usan Firefox, Archivos, GTK/Qt y Wine via user-dirs.dirs).
    {
      static const char *const dirs[] = {"Escritorio", "Descargas", "Documentos", "Imágenes",
                                         "Música", "Vídeos", "Público", "Plantillas", NULL};
      for (int d = 0; dirs[d]; d++) {
        char dp[400];
        snprintf(dp, sizeof(dp), "%s/%s", fld[5], dirs[d]);
        if (mkdir(dp, 0755) == 0)
          (void)chown(dp, uid, gid);
      }
      char cd[400], uf[420];
      snprintf(cd, sizeof(cd), "%s/.config", fld[5]);
      if (mkdir(cd, 0755) == 0)
        (void)chown(cd, uid, gid);
      snprintf(uf, sizeof(uf), "%s/user-dirs.dirs", cd);
      if (access(uf, F_OK) != 0) {
        FILE *o = fopen(uf, "w");
        if (o) {
          fprintf(o,
                  "XDG_DESKTOP_DIR=\"$HOME/Escritorio\"\nXDG_DOWNLOAD_DIR=\"$HOME/Descargas\"\n"
                  "XDG_TEMPLATES_DIR=\"$HOME/Plantillas\"\nXDG_PUBLICSHARE_DIR=\"$HOME/Público\"\n"
                  "XDG_DOCUMENTS_DIR=\"$HOME/Documentos\"\nXDG_MUSIC_DIR=\"$HOME/Música\"\n"
                  "XDG_PICTURES_DIR=\"$HOME/Imágenes\"\nXDG_VIDEOS_DIR=\"$HOME/Vídeos\"\n");
          fclose(o);
          (void)chown(uf, uid, gid);
        }
      }
    }
    if (st.st_uid == uid && st.st_gid == gid)
      continue; // ya es suyo (se comprueba solo la raiz de la casa)
    g_fix_uid = uid;
    g_fix_gid = gid;
    nftw(fld[5], fix_owner_cb, 16, FTW_PHYS | FTW_MOUNT);
    chmod(fld[5], 0700);
    say("[aurora-boot] casa %s: propietario corregido", fld[5]);
  }
  fclose(f);
}

// sudo/su/passwd/login son aurora-users (sin PAM). Si apt (la Tienda) los
// sustituye por los de Ubuntu, que usan PAM, sudo dice "contrasena incorrecta"
// aunque este bien: se restauran desde la copia /usr/bin/aurora-<nombre>.
static void heal_account_tools(void) {
  static const char *const t[] = {"sudo", "su", "passwd", "login", NULL};
  for (int i = 0; t[i]; i++) {
    char good[64], cur[64];
    snprintf(good, sizeof(good), "/usr/bin/aurora-%s", t[i]);
    snprintf(cur, sizeof(cur), "/usr/bin/%s", t[i]);
    struct stat sg, sc;
    if (stat(good, &sg) != 0)
      continue;
    int same = stat(cur, &sc) == 0 && sc.st_size == sg.st_size && (sc.st_mode & 04000);
    if (same) {
      FILE *a = fopen(good, "rb"), *b = fopen(cur, "rb");
      if (!a || !b)
        same = 0;
      while (same) {
        char x[4096], y[4096];
        size_t na = fread(x, 1, sizeof(x), a), nb = fread(y, 1, sizeof(y), b);
        if (na != nb || memcmp(x, y, na))
          same = 0;
        if (na == 0)
          break;
      }
      if (a)
        fclose(a);
      if (b)
        fclose(b);
    }
    if (same)
      continue;
    char tmp[96];
    snprintf(tmp, sizeof(tmp), "%s.aurora-new", cur);
    if (copy_file(good, tmp, 1) == 0 && chown(tmp, 0, 0) == 0 && chmod(tmp, 04755) == 0 &&
        rename(tmp, cur) == 0)
      say("[aurora-boot] %s restaurado (lo habia cambiado apt)", cur);
    else
      unlink(tmp);
  }
}

// Lee un fichero corto sin los saltos del final. 0 si lo lee.
static int read_line(const char *path, char *out, size_t cap) {
  int fd = open(path, O_RDONLY);
  if (fd < 0)
    return -1;
  ssize_t n = read(fd, out, cap - 1);
  close(fd);
  if (n <= 0)
    return -1;
  out[n] = 0;
  out[strcspn(out, "\r\n")] = 0;
  return 0;
}

// La actualizacion anterior no llego a buen fin (el kernel nuevo no arranco, o se corto la luz a
// medias): la raiz vuelve a la version de este kernel ANTES de cargar sus modulos y de ejecutar init.
static void restore_failed_update(void) {
  char v[8];
  int failed = cmdline_get("aur.slotfailed", v, sizeof(v)) && v[0] == '1';
  if (!failed && access("/data/update/backup/applying", F_OK) != 0 &&
      access("/data/update/backup/rolling", F_OK) != 0)
    return;
  say("[aurora-boot] actualizacion sin terminar: restaurando la version anterior%s", "");
  pid_t pid = fork();
  if (pid == 0) {
    char *argv[] = {"aurora-update", "boot-restore", NULL};
    char *envp[] = {"PATH=/usr/sbin:/usr/bin:/sbin:/bin", "HOME=/root", NULL};
    execve("/usr/sbin/aurora-update", argv, envp);
    _exit(127);
  }
  if (pid < 0)
    return;
  int st = 0;
  waitpid(pid, &st, 0);
  char b[16];
  snprintf(b, sizeof(b), "%d", WIFEXITED(st) ? WEXITSTATUS(st) : 255);
  say("[aurora-boot] aurora-update boot-restore: codigo %s", b);
}

// El initrd solo lleva los drivers que hacen falta para llegar hasta aqui; los demas (Wi-Fi,
// Bluetooth, sonido, NVIDIA...) y su firmware estan en la raiz. El kernel los carga ahora, antes de
// init. Solo si son los de este kernel: `id` identifica el juego de modulos con el que se compilo.
#define MODULES_ID "/lib/modules/linuxkpi/id"
static void load_root_modules(void) {
  char mine[80] = "", root[80] = "";
  if (read_line("/oldroot" MODULES_ID, mine, sizeof(mine)) != 0 ||
      read_line(MODULES_ID, root, sizeof(root)) != 0 || strcmp(mine, root) != 0) {
    say("[aurora-boot] ERROR: los modulos de la raiz no son los de este kernel; no se cargan "
        "(sin Wi-Fi, sonido ni NVIDIA). Ejecuta: sudo aurora-update apply%s", "");
    unlink("/usr/share/aurora-update/boot.installed"); // que apply vuelva a instalar el kernel
    return;
  }
  int fd = open("/proc/lkpi_boot", O_WRONLY);
  if (fd < 0 || write(fd, "load", 4) != 4)
    say("[aurora-boot] no se pudieron cargar los modulos de la raiz (%s)", strerror(errno));
  if (fd >= 0)
    close(fd);
}

int main(void) {
  char spec[160] = "", dev[96] = "", wait_s[16] = "";
  int wait = 45;
  if (cmdline_get("rootwait", wait_s, sizeof(wait_s)) && atoi(wait_s) > 0)
    wait = atoi(wait_s);
  if (!cmdline_get("root", spec, sizeof(spec))) {
    say("[aurora-boot] falta root= en la linea de comandos del kernel%s", "");
    goto fail;
  }
  say("[aurora-boot] buscando raiz %s", spec);
  int ok = -1;
  for (int t = 0; t < wait * 2 && ok != 0; t++) {
    ok = find_root(spec, dev, sizeof(dev), t >= 20);
    if (ok != 0)
      usleep(500000);
  }
  if (ok != 0) {
    say("[aurora-boot] no se encontro la raiz %s", spec);
    goto fail;
  }
  // Sistema vivo (etiqueta AURORALIVE) o ro/rootflags=ro: solo lectura y sin
  // e2fsck (el medio puede ser un CD y el live no escribe en la raiz).
  char label[17], flags[64] = "";
  label_of(dev, label);
  // La raiz del live (AURORALIVE) se monta en lectura-escritura sobre una capa
  // COW en RAM (mount data "cow"): el medio nunca se escribe, pero se puede
  // instalar paquetes. Con "ro" en la linea de comandos vuelve a solo lectura.
  int live = !strcmp(label, "AURORALIVE");
  int ro = (cmdline_get("rootflags", flags, sizeof(flags)) && strstr(flags, "ro")) ||
           cmdline_flag("ro");
  say("[aurora-boot] raiz en %s", dev);
  if (!ro && !live)
    fsck_dev(dev, "[aurora-boot] e2fsck de la raiz: codigo %s");
  fix_data();
  mkdir("/newroot", 0755);
  // El kernel puede devolver ENOMEM/EIO/EBUSY un instante si sus pruebas de
  // arranque o el USB aun estan ocupados: se reintenta unos segundos.
  int mrc = -1;
  for (int t = 0; t < 40; t++) {
    mrc = mount(dev, "/newroot", "ext2", ro ? MS_RDONLY : 0,
                 (live && !ro) ? "cow" : NULL);
    if (mrc == 0 || (errno != ENOMEM && errno != EIO && errno != EBUSY))
      break;
    usleep(500000);
  }
  if (mrc != 0) {
    {
    char m[160];
    snprintf(m, sizeof(m), "%s (%s)", dev, strerror(errno));
    say("[aurora-boot] no se pudo montar %s como ext2", m);
  }
    goto fail;
  }
  save_mounts();
  mkdir("/newroot/oldroot", 0755);
  if (syscall(SYS_pivot_root, "/newroot", "/newroot/oldroot") != 0) {
    say("[aurora-boot] pivot_root fallo (errno=%s)", strerror(errno));
    goto fail;
  }
  // Raiz escribible: /etc y /var son los de la propia raiz (en disco, como en Linux). El
  // kernel los habia montado como tmpfs sembrados; esos no se enlazan, solo se aprovechan
  // para rellenar lo que falte. Solo /run, /tmp, /dev/shm, /proc, /sys, /dev y /data siguen
  // siendo montajes aparte. Con raiz de solo lectura se conservan los tmpfs (no hay donde escribir).
  int disk_etc = !ro;
  for (int i = 0; i < g_nmnt; i++) {
    char src[160];
    if (disk_etc && (!strcmp(g_mnt[i], "/etc") || !strcmp(g_mnt[i], "/var")))
      continue;
    snprintf(src, sizeof(src), "/oldroot%s", g_mnt[i]);
    mkdir(g_mnt[i], 0755);
    mount(src, g_mnt[i], NULL, MS_BIND, NULL);
  }
  if (disk_etc) {
    mkdir("/etc", 0755);
    copy_missing("/oldroot/etc", "/etc");
    // Las cuentas guardadas en /data/etc mandan sobre las de la imagen: en el live (USB con
    // persistencia) y en el sistema instalado, donde aurora-install deja ahi la cuenta del
    // usuario (sin esto la sesion arrancaba como root: "usuario no valido").
    {
      static const char *const acct[] = {"passwd", "group", "shadow"};
      for (int i = 0; i < 3; i++) {
        char s[64], d[64];
        snprintf(s, sizeof(s), "/data/etc/%s", acct[i]);
        snprintf(d, sizeof(d), "/etc/%s", acct[i]);
        copy_file(s, d, 1);
      }
    }
    // Sesion con usuario: /home/<u> en vez de /data/home/<u>, y suya.
    setup_home();
    // sudo sin contrasena solo en el live: en un sistema instalado se quita (la imagen lo
    // trae y copy_missing lo copiaba al instalar).
    if (!live)
      unlink("/etc/sudo-nopasswd");
    heal_account_tools();
    // Esqueleto FHS de /var (lo que antes creaba el kernel en el tmpfs).
    static const char *const vd[] = {"/var", "/var/tmp", "/var/log", "/var/lib", "/var/cache",
                                     "/var/spool", "/var/mail", "/var/opt", "/var/backups", NULL};
    for (int i = 0; vd[i]; i++)
      mkdir(vd[i], !strcmp(vd[i], "/var/tmp") ? 01777 : 0755);
    chmod("/var/tmp", 01777);
    struct stat vs;
    if (lstat("/var/run", &vs) != 0)
      symlink("../run", "/var/run");
    // Scripts de paquetes que miran /var/lib/dpkg a mano: apunta al estado real de AuroraOS.
    if (lstat("/var/lib/dpkg", &vs) != 0)
      symlink("../../usr/lib/aurora-apt/dpkg", "/var/lib/dpkg");
    say("[aurora-boot] /etc y /var en la raiz (disco)%s", "");
  }
  if (disk_etc && !live)
    restore_failed_update();
  load_root_modules();
  say("[aurora-boot] raiz %s montada; ejecutando /usr/bin/init", dev);
  char *argv[] = {"init", NULL};
  char *envp[] = {"PATH=/usr/sbin:/usr/bin:/sbin:/bin", "HOME=/root",
                  "TERM=linux", NULL};
  execve("/usr/bin/init", argv, envp);
  say("[aurora-boot] execve /usr/bin/init fallo (%s)", strerror(errno));
fail:
  syscall(0x1000 + 0x7B); // ASYS_LOCK_RELEASE: sin raiz no habra bloqueo que esperar
  for (;;)
    sleep(60);
}
