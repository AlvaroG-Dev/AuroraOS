// tests/compat/drm_sysfs_test.c
//
// Repite los pasos de libdrm (drmGetDevice2 / drmGetDeviceFromDevId) sobre
// /sys para cada nodo de /dev/dri. Mesa ("Failed to query drm device") y
// Xwayland con glamor ("linux_dmabuf_feedback.main_device: Failed to fetch
// DRM device") fallan si alguno de estos pasos no sale.
//
// Salida: "DRM-SYSFS: <nodo> OK pci <BDF> <vendor>:<device>" o
//         "DRM-SYSFS: <nodo> FALLO <paso>". Al final "DRM-SYSFS: fin N fallos".
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

static int read_hex(const char *dir, const char *name, unsigned *out) {
  char p[PATH_MAX + 64];
  snprintf(p, sizeof(p), "%s/%s", dir, name);
  FILE *f = fopen(p, "r");
  if (!f)
    return -errno;
  int n = fscanf(f, "%x", out);
  fclose(f);
  return n == 1 ? 0 : -EINVAL;
}

static int uevent_get(const char *dir, const char *key, char *out, size_t sz) {
  char p[PATH_MAX + 16], l[256];
  snprintf(p, sizeof(p), "%s/uevent", dir);
  FILE *f = fopen(p, "r");
  if (!f)
    return -errno;
  size_t kl = strlen(key);
  int rc = -ENOENT;
  while (fgets(l, sizeof(l), f)) {
    if (!strncmp(l, key, kl) && l[kl] == '=') {
      snprintf(out, sz, "%s", l + kl + 1);
      out[strcspn(out, "\n")] = 0;
      rc = 0;
      break;
    }
  }
  fclose(f);
  return rc;
}

static int check(const char *node) {
  char dev[300], p[PATH_MAX], real[PATH_MAX];
  struct stat st;
  snprintf(dev, sizeof(dev), "/dev/dri/%s", node);
  if (stat(dev, &st) || !S_ISCHR(st.st_mode)) {
    printf("DRM-SYSFS: %s FALLO stat del nodo (%s)\n", node, strerror(errno));
    return 1;
  }
  unsigned ma = major(st.st_rdev), mi = minor(st.st_rdev);

  // drmNodeIsDRM
  snprintf(p, sizeof(p), "/sys/dev/char/%u:%u/device/drm", ma, mi);
  if (stat(p, &st)) {
    printf("DRM-SYSFS: %s FALLO %s (%s)\n", node, p, strerror(errno));
    return 1;
  }
  // drmParseSubsystemType
  snprintf(p, sizeof(p), "/sys/dev/char/%u:%u/device/subsystem", ma, mi);
  if (!realpath(p, real)) {
    printf("DRM-SYSFS: %s FALLO realpath %s (%s)\n", node, p, strerror(errno));
    return 1;
  }
  const char *sub = strrchr(real, '/');
  sub = sub ? sub + 1 : real;
  if (strcmp(sub, "pci") && strcmp(sub, "platform")) {
    printf("DRM-SYSFS: %s FALLO subsistema '%s' (%s)\n", node, sub, real);
    return 1;
  }
  // get_real_pci_path
  snprintf(p, sizeof(p), "/sys/dev/char/%u:%u/device", ma, mi);
  if (!realpath(p, real)) {
    printf("DRM-SYSFS: %s FALLO realpath %s (%s)\n", node, p, strerror(errno));
    return 1;
  }
  if (!strcmp(sub, "platform")) {
    char of[128];
    if (uevent_get(real, "OF_FULLNAME", of, sizeof(of))) {
      printf("DRM-SYSFS: %s FALLO OF_FULLNAME en %s/uevent\n", node, real);
      return 1;
    }
    printf("DRM-SYSFS: %s OK platform %s (%s)\n", node, of, real);
    return 0;
  }
  // drmParsePciBusInfo
  char slot[64];
  if (uevent_get(real, "PCI_SLOT_NAME", slot, sizeof(slot))) {
    printf("DRM-SYSFS: %s FALLO PCI_SLOT_NAME en %s/uevent\n", node, real);
    return 1;
  }
  unsigned dom, bus, d, f;
  if (sscanf(slot, "%x:%x:%x.%u", &dom, &bus, &d, &f) != 4) {
    printf("DRM-SYSFS: %s FALLO PCI_SLOT_NAME '%s'\n", node, slot);
    return 1;
  }
  // drmParsePciDeviceInfo (parse_separate_sysfs_files)
  static const char *attrs[] = {"vendor", "device", "subsystem_vendor",
                                "subsystem_device", "revision"};
  unsigned v[5];
  for (int i = 0; i < 5; i++) {
    int rc = read_hex(real, attrs[i], &v[i]);
    if (rc) {
      printf("DRM-SYSFS: %s FALLO %s/%s (%s)\n", node, real, attrs[i],
             strerror(-rc));
      return 1;
    }
  }
  printf("DRM-SYSFS: %s OK pci %s %04x:%04x sub %04x:%04x rev %02x (%s)\n",
         node, slot, v[0], v[1], v[2], v[3], v[4], real);
  return 0;
}

int main(void) {
  DIR *dd = opendir("/dev/dri");
  if (!dd) {
    printf("DRM-SYSFS: sin /dev/dri (%s)\n", strerror(errno));
    printf("DRM-SYSFS: fin 1 fallos\n");
    return 1;
  }
  int fails = 0, n = 0;
  struct dirent *e;
  while ((e = readdir(dd))) {
    if (strncmp(e->d_name, "card", 4) && strncmp(e->d_name, "renderD", 7))
      continue;
    n++;
    fails += check(e->d_name);
  }
  closedir(dd);
  if (!n) {
    printf("DRM-SYSFS: /dev/dri sin nodos\n");
    fails++;
  }
  printf("DRM-SYSFS: fin %d fallos\n", fails);
  return fails ? 1 : 0;
}
