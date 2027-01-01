// kernel/lkpi_boot.c
//
// Carga de la capa LinuxKPI y de drivers de Linux al arrancar (L5).
//
//   cmdline=lkpi.load=linuxkpi,lkpi_virtio,lkpi_drm,lkpi_bochs
//
// Cada nombre es /lib/modules/linuxkpi/<nombre>.kur, en ese orden (la capa
// primero; los .kur se enlazan con los exports de los anteriores). Sin
// `lkpi.load` se detecta el hardware, como hace Linux: una GPU Intel (PCI
// 8086, clase VGA) carga la pila i915 sola. `lkpi.auto=off` lo desactiva y
// `lkpi.load=` explicito manda siempre. Si no hay nada que cargar, la capa y
// sus pruebas siguen siendo cosa de la suite y del espacio de usuario
// (finit_module).

#include <stdbool.h>

#include "lkpi_boot.h"
#include "cmdline.h"
#include "klog.h"
#include "aur_bus.h"
#include "pci.h"
#include "usb/usb_core.h"
#include "kur_loader.h"
#include "string.h"
#include "heap.h"
#include "completion.h"
#include "kthread.h"
#include "vfs.h"
#include "acpi_crs.h"
#include "uaccess.h" // EBUSY, EINVAL...

#include "lkpi_nic_ids.h" // PCI ID de NIC -> modulo (scripts/gen-lkpi-nic-ids.py)
#include "lkpi_usb_ids.h" // USB vendor:product -> modulos (scripts/gen-lkpi-usb-ids.py)

#define LKPI_BOOT_DIR "/lib/modules/linuxkpi/"

// DRM_BACKEND=native (make) o drm.backend=native (cmdline): el backend nativo
// sirve siempre /dev/dri y los modulos DRM de Linux no se cargan.
static bool drm_native_only(void) {
#ifdef DRM_BACKEND_NATIVE
  return true;
#else
  char v[16];
  return cmdline_get("drm.backend", v, sizeof(v)) && !strcmp(v, "native");
#endif
}

static bool is_drm_module(const char *name) {
  static const char *const drm[] = {"lkpi_drm", "lkpi_bochs", "lkpi_simpledrm",
                                    "lkpi_virtio_gpu"};
  for (unsigned i = 0; i < sizeof(drm) / sizeof(drm[0]); i++)
    if (!strcmp(name, drm[i]))
      return true;
  return false;
}

#define LKPI_AUTO_INTEL                                                        \
  "linuxkpi,lkpi_drm,lkpi_ttm,lkpi_drm_display,lkpi_i915"
// NVIDIA (open-gpu-kernel-modules): RM + nvkms + nvidia-drm (make nvidia).
#define LKPI_AUTO_NVIDIA                                                       \
  "linuxkpi,lkpi_drm,nvidia,nvidia-modeset,nvidia-drm"

// Lista de modulos para el hardware presente, o NULL si no hay ninguno que
// tenga driver de Linux en la capa.
static const char *lkpi_autodetect(void) {
  char v[16];
  if (cmdline_get("lkpi.auto", v, sizeof(v)) && !strcmp(v, "off"))
    return NULL;
  uint8_t bus = 0, slot = 0, func = 0;	// 0:0.0 es el puente de host
  pci_device_t dev;
  while (pci_find_next_device(0x03, 0x00, &bus, &slot, &func, &dev) == 0) {
    LOG_INFO("[LKPI] GPU PCI %02x:%02x.%x %04x:%04x", bus, slot, func,
             dev.vendor_id, dev.device_id);
    if (dev.vendor_id == 0x8086) {
      LOG_INFO("[LKPI] GPU Intel %04x:%04x detectada: pila i915", dev.vendor_id,
               dev.device_id);
      return LKPI_AUTO_INTEL;
    }
    if (dev.vendor_id == 0x10de) {
      LOG_INFO("[LKPI] GPU NVIDIA %04x:%04x detectada: pila nvidia", dev.vendor_id,
               dev.device_id);
      return LKPI_AUTO_NVIDIA;
    }
  }
  return NULL;
}

// ¿Hay una GPU (PCI clase VGA) de este fabricante?
static bool gpu_vendor_present(uint16_t vendor) {
  uint8_t bus = 0, slot = 0, func = 0;
  pci_device_t dev;
  while (pci_find_next_device(0x03, 0x00, &bus, &slot, &func, &dev) == 0)
    if (dev.vendor_id == vendor)
      return true;
  return false;
}

// Un `lkpi.load=` pensado para otra maquina (p. ej. el de NVIDIA que queda en
// el aurora.conf del pendrive) carga una pila sin GPU y deja la Intel sin
// driver. Si pide nvidia y no hay GPU 10de pero si una Intel, se usa la pila
// i915. Sin GPU Intel (QEMU, pruebas) el pedido explicito se respeta.
static bool list_has(const char *list, const char *needle) {
  size_t n = strlen(needle);
  for (; *list; list++)
    if (!strncmp(list, needle, n))
      return true;
  return false;
}

static void lkpi_fix_mismatch(char *list, size_t cap) {
  if (!list_has(list, "nvidia") || gpu_vendor_present(0x10de))
    return;
  if (!gpu_vendor_present(0x8086))
    return;
  LOG_WARN("[LKPI] lkpi.load=%s pide NVIDIA pero no hay GPU 10de; hay GPU Intel: "
           "se usa la pila i915 (quita lkpi.load= de aurora.conf)", list);
  snprintf(list, cap, "%s", LKPI_AUTO_INTEL);
}

// ¿`list` (modulos separados por comas) ya nombra exactamente `name`?
static bool list_has_module(const char *list, const char *name) {
  size_t n = strlen(name);
  for (const char *p = list; *p;) {
    const char *e = p;
    while (*e && *e != ',')
      e++;
    if ((size_t)(e - p) == n && !strncmp(p, name, n))
      return true;
    p = *e ? e + 1 : e;
  }
  return false;
}

static void list_add_one(char *list, size_t cap, const char *name) {
  if (list_has_module(list, name))
    return;
  size_t l = strlen(list);
  if (l + strlen(name) + 2 > cap) {
    LOG_WARN("[LKPI] lista de modulos llena, %s omitido", name);
    return;
  }
  snprintf(list + l, cap - l, "%s%s", l ? "," : "", name);
}

// `name` puede ser una lista "a,b,c" (pila Wi-Fi: cfg80211,mac80211,...).
static void list_add_module(char *list, size_t cap, const char *name) {
  char one[48];
  for (const char *p = name; *p;) {
    const char *e = p;
    while (*e && *e != ',')
      e++;
    size_t n = (size_t)(e - p);
    if (n >= sizeof(one))
      n = sizeof(one) - 1;
    memcpy(one, p, n);
    one[n] = 0;
    list_add_one(list, cap, one);
    p = *e ? e + 1 : e;
  }
}

// Anade a `list` el driver de Linux de cada NIC PCI conocida. Devuelve cuantas.
static int lkpi_autodetect_nics(char *list, size_t cap) {
  char v[16];
  if ((cmdline_get("net.auto", v, sizeof(v)) && !strcmp(v, "off")) ||
      (cmdline_get("lkpi.auto", v, sizeof(v)) && !strcmp(v, "off")))
    return 0;
  uint8_t bus = 0, slot = 0, func = 0;
  pci_device_t dev;
  int found = 0;
  while (pci_find_next_device(0x02, 0xFF, &bus, &slot, &func, &dev) == 0) {
    for (unsigned i = 0; i < sizeof(lkpi_nic_ids) / sizeof(lkpi_nic_ids[0]); i++) {
      if (lkpi_nic_ids[i].vendor != dev.vendor_id ||
          lkpi_nic_ids[i].device != dev.device_id)
        continue;
      if (lkpi_nic_ids[i].native) {
        char skip[128];
        if (!cmdline_get("aur.skip", skip, sizeof(skip)) ||
            !aur_bus_skip_match(skip, dev.vendor_id, dev.device_id))
          break; // lo atiende el .aur nativo
      }
      LOG_INFO("[LKPI] NIC %02x:%02x.%x %04x:%04x: driver de Linux %s", bus, slot,
               func, dev.vendor_id, dev.device_id, lkpi_nic_ids[i].module);
      if (!list_has_module(list, "linuxkpi")) {
        // la capa va siempre la primera
        char tmp[512];
        snprintf(tmp, sizeof(tmp), "linuxkpi%s%s", list[0] ? "," : "", list);
        snprintf(list, cap, "%s", tmp);
      }
      list_add_module(list, cap, lkpi_nic_ids[i].module);
      found++;
      break;
    }
  }
  return found;
}

// Intel MEI (HECI) y lectores de tarjetas Realtek PCIe (rtsx). Se desactivan con mei.auto=off /
// mmc.auto=off (o lkpi.auto=off) si alguno diera problemas en un equipo concreto.
static int lkpi_cmd_off(const char *key) {
  char v[16];
  return (cmdline_get(key, v, sizeof(v)) && !strcmp(v, "off")) ||
         (cmdline_get("lkpi.auto", v, sizeof(v)) && !strcmp(v, "off"));
}

static void lkpi_need_base(char *list, size_t cap) {
  if (list_has_module(list, "linuxkpi"))
    return;
  char tmp[512];
  snprintf(tmp, sizeof(tmp), "linuxkpi%s%s", list[0] ? "," : "", list); // la capa va siempre la primera
  snprintf(list, cap, "%s", tmp);
}

static int lkpi_misc_dev(char *list, size_t cap, const pci_device_t *dev, int want_mei, int want_mmc) {
  static const uint16_t rtsx_ids[] = {0x5209, 0x5229, 0x5289, 0x5227, 0x522a, 0x5249, 0x5287,
                                      0x5286, 0x524a, 0x525a, 0x5260, 0x5261, 0x5228, 0x5264};
  if (want_mmc && dev->vendor_id == 0x10ec) {
    for (unsigned i = 0; i < sizeof(rtsx_ids) / sizeof(rtsx_ids[0]); i++)
      if (rtsx_ids[i] == dev->device_id) {
        LOG_INFO("[LKPI] lector de tarjetas Realtek %02x:%02x.%x %04x:%04x: driver de Linux",
                 dev->bus, dev->slot, dev->func, dev->vendor_id, dev->device_id);
        lkpi_need_base(list, cap);
        list_add_module(list, cap, "lkpi_mmc,lkpi_rtsx_pci,lkpi_rtsx_sdmmc");
        return 1;
      }
  }
  if (want_mmc && dev->class_id == 0x08 && dev->subclass_id == 0x05) { // SD Host (SDHCI)
    LOG_INFO("[LKPI] controlador SD %02x:%02x.%x %04x:%04x: driver de Linux (sdhci)", dev->bus,
             dev->slot, dev->func, dev->vendor_id, dev->device_id);
    lkpi_need_base(list, cap);
    list_add_module(list, cap, "lkpi_mmc,lkpi_sdhci");
    return 1;
  }
  if (want_mei && dev->vendor_id == 0x8086 && dev->class_id == 0x07 && dev->subclass_id == 0x80) {
    LOG_INFO("[LKPI] Intel MEI %02x:%02x.%x %04x:%04x: driver de Linux", dev->bus, dev->slot,
             dev->func, dev->vendor_id, dev->device_id);
    lkpi_need_base(list, cap);
    list_add_module(list, cap, "lkpi_mei");
    return 1;
  }
  return 0;
}

static int lkpi_autodetect_misc(char *list, size_t cap) {
  int want_mei = !lkpi_cmd_off("mei.auto"), want_mmc = !lkpi_cmd_off("mmc.auto");
  if (!want_mei && !want_mmc)
    return 0;
  // pci_find_next_device exige la clase: se barre cada una (otros dispositivos 0xFF: rtsx;
  // 0x08/0x05: SDHCI; 0x07/0x80: MEI). Empieza en 00:00.-1 para no saltarse la funcion 0.
  static const uint8_t classes[][2] = {{0xFF, 0xFF}, {0x08, 0x05}, {0x07, 0x80}};
  int found = 0;
  for (unsigned c = 0; c < sizeof(classes) / sizeof(classes[0]); c++) {
    uint8_t bus = 0, slot = 0, func = 0;
    pci_device_t dev;
    while (pci_find_next_device(classes[c][0], classes[c][1], &bus, &slot, &func, &dev) == 0)
      found += lkpi_misc_dev(list, cap, &dev, want_mei, want_mmc);
  }
  return found;
}

// NIC USB conocidas: CDC Ethernet (clase 2/6), RNDIS (2/2/0xff, 0xe0/1/3, 0xef/4/1). Los
// modulos de chips concretos (ax88179, r8152...) se anaden aqui por vendor:product.
static int lkpi_autodetect_usb(char *list, size_t cap) {
  char v[16];
  if ((cmdline_get("net.auto", v, sizeof(v)) && !strcmp(v, "off")) ||
      (cmdline_get("lkpi.auto", v, sizeof(v)) && !strcmp(v, "off")))
    return 0;
  int found = 0;
  for (struct device *d = usb_bus.devices; d; d = d->next) {
    const usb_device_t *u = (const usb_device_t *)d->priv;
    if (!u || d->driver)
      continue;
    int nic = 0, bt = 0;
    for (int c = 0; c < 8 && !nic; c++) {
      if (!u->configs[c])
        continue;
      for (int i = 0; i < u->configs[c]->num_interface_structs; i++) {
        const usb_interface_t *it = &u->configs[c]->interfaces[i];
        if (it->class == 0xe0 && it->subclass == 1 && it->protocol == 1)
          bt = 1; // Bluetooth HCI (btusb)
        if ((it->class == 0x02 && (it->subclass == 0x06 || it->subclass == 0x0d ||
                                    (it->subclass == 0x02 && it->protocol == 0xff))) ||
            (it->class == 0xe0 && it->subclass == 1 && it->protocol == 3) ||
            (it->class == 0xef && it->subclass == 4 && it->protocol == 1)) {
          nic = 1;
          break;
        }
      }
    }
    const char *mods = NULL;
    for (unsigned k = 0; k < sizeof(lkpi_usb_ids) / sizeof(lkpi_usb_ids[0]); k++)
      if (lkpi_usb_ids[k].vendor == u->vendor_id && lkpi_usb_ids[k].product == u->product_id) {
        mods = lkpi_usb_ids[k].module;
        break;
      }
    if (!nic && !mods && !bt)
      continue;
    LOG_INFO("[LKPI] %s USB %04x:%04x: driver de Linux", nic ? "NIC" : "dispositivo",
             u->vendor_id, u->product_id);
    if (!list_has_module(list, "linuxkpi")) {
      char tmp[512];
      snprintf(tmp, sizeof(tmp), "linuxkpi%s%s", list[0] ? "," : "", list);
      snprintf(list, cap, "%s", tmp);
    }
    if (mods)
      list_add_module(list, cap, mods);
    if (bt && !(mods && list_has_module(mods, "lkpi_btusb"))) {
      list_add_module(list, cap, "lkpi_usbcore");
      list_add_module(list, cap, "lkpi_bt");
      list_add_module(list, cap, "lkpi_btusb");
    }
    if (nic) {
      list_add_module(list, cap, "lkpi_mii");
      list_add_module(list, cap, "lkpi_usbcore");
      list_add_module(list, cap, "lkpi_usbnet");
      list_add_module(list, cap, "lkpi_cdc_ether");
      list_add_module(list, cap, "lkpi_rndis_host");
    }
    found++;
  }
  return found;
}

// Audio: tarjetas PCI de sonido (clase 0x04) y dispositivos USB Audio Class. Cada familia trae su
// modulo de ALSA (lkpi_snd = nucleo; HDA = Intel/AMD/NVIDIA HDMI y Realtek/otros codecs;
// pci = AC97/ICH y ES1370 de QEMU; virtio = virtio-sound; usb = UAC1/UAC2). `snd.auto=off` lo apaga.
static void lkpi_snd_add(char *list, size_t cap, const char *a, const char *b, const char *c) {
  if (!list_has_module(list, "linuxkpi")) {
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "linuxkpi%s%s", list[0] ? "," : "", list);
    snprintf(list, cap, "%s", tmp);
  }
  list_add_module(list, cap, "lkpi_snd");
  if (a)
    list_add_module(list, cap, a);
  if (b)
    list_add_module(list, cap, b);
  if (c)
    list_add_module(list, cap, c);
}

// Amplificadores de altavoces en I2C/SPI: la BIOS los declara por ACPI. Debe coincidir con la tabla
// de kernel/linuxkpi/drivers/lkpi_snd_amps/amps_bus.c.
static int lkpi_have_amps(void) {
  static const char *const hids[] = {"CSC3551", "CLSA0100", "CLSA0101", "CSC3554",
                                     "CSC3556", "CSC3557",  "TXNW2781", "TIAS2781",
                                     "INT8866", "TXNW2770", "TXNW5825"};
  char path[96];
  for (size_t i = 0; i < sizeof(hids) / sizeof(hids[0]); i++)
    if (!acpi_dev_find(hids[i], 0, path, sizeof(path))) {
      LOG_INFO("[LKPI] amplificador %s en %s: driver de Linux", hids[i], path);
      return 1;
    }
  return 0;
}

static int lkpi_autodetect_audio(char *list, size_t cap) {
  char v[16];
  if ((cmdline_get("snd.auto", v, sizeof(v)) && !strcmp(v, "off")) ||
      (cmdline_get("lkpi.auto", v, sizeof(v)) && !strcmp(v, "off")))
    return 0;
  uint8_t bus = 0, slot = 0, func = 0;
  pci_device_t dev;
  int found = 0;
  while (pci_find_next_device(0x04, 0xFF, &bus, &slot, &func, &dev) == 0) {
    if (dev.subclass_id == 0x03) { // HDA (Intel, AMD, NVIDIA HDMI...)
      LOG_INFO("[LKPI] audio HDA %02x:%02x.%x %04x:%04x: driver de Linux", bus, slot, func,
               dev.vendor_id, dev.device_id);
      lkpi_snd_add(list, cap, "lkpi_snd_hda", NULL, NULL);
      found++;
    } else if (dev.subclass_id == 0x01 || dev.subclass_id == 0x00) { // AC97/ICH, ES137x
      if (dev.vendor_id == 0x1af4) { // virtio-sound
        LOG_INFO("[LKPI] audio virtio %02x:%02x.%x: driver de Linux", bus, slot, func);
        lkpi_snd_add(list, cap, "lkpi_virtio", "lkpi_snd_virtio", NULL);
      } else {
        LOG_INFO("[LKPI] audio PCI %02x:%02x.%x %04x:%04x: driver de Linux", bus, slot, func,
                 dev.vendor_id, dev.device_id);
        lkpi_snd_add(list, cap, "lkpi_snd_pci", NULL, NULL);
      }
      found++;
    } else if (dev.vendor_id == 0x1af4 && dev.device_id >= 0x1059) {
      lkpi_snd_add(list, cap, "lkpi_virtio", "lkpi_snd_virtio", NULL);
      found++;
    }
  }
  if (list_has_module(list, "lkpi_snd_hda") && lkpi_have_amps())
    lkpi_snd_add(list, cap, "lkpi_snd_amps", NULL, NULL);
  // virtio-sound moderno (1af4:1059) lo anuncia como clase 0x04/0x01; por si no, se busca por id.
  bus = slot = func = 0;
  while (pci_find_next_device(0xFF, 0xFF, &bus, &slot, &func, &dev) == 0) {
    if (dev.vendor_id == 0x1af4 && dev.device_id == 0x1059 &&
        !list_has_module(list, "lkpi_snd_virtio")) {
      lkpi_snd_add(list, cap, "lkpi_virtio", "lkpi_snd_virtio", NULL);
      found++;
    }
  }
  // USB Audio: con xHCI se carga siempre, aunque no haya nada enchufado: el bus enlaza el driver
  // cuando se conecten unos auriculares, y no hay udev que cargue modulos entonces.
  bus = slot = func = 0;
  while (pci_find_next_device(0x0C, 0x03, &bus, &slot, &func, &dev) == 0) {
    if (dev.prog_if != 0x30)
      continue;
    lkpi_snd_add(list, cap, "lkpi_usbcore", "lkpi_snd_usb", NULL);
    found++;
    break;
  }
  return found;
}

static int boot_loaded;
static int g_root_load_busy; // cargando los modulos de la raiz

#define LKPI_REPORT_CAP 8192
static char g_report[LKPI_REPORT_CAP];
static size_t g_report_len;
static void report_add(const char *fmt, const char *a, int rc) {
  if (g_report_len + 200 >= LKPI_REPORT_CAP)
    return;
  g_report_len += snprintf(g_report + g_report_len, LKPI_REPORT_CAP - g_report_len, fmt, a, rc);
}

static int has_sub(const char *s, const char *sub) {
  size_t n = strlen(sub);
  for (; *s; s++)
    if (!strncmp(s, sub, n))
      return 1;
  return 0;
}

// Copia las ultimas lineas [KUR] del registro (las del fallo que acaba de pasar).
static void report_kur_tail(void) {
  char *snap = kmalloc(16384 + 1);
  if (!snap)
    return;
  size_t n = klog_snapshot(snap, 16384 + 1);
  // Desde el final hacia atras, hasta 6 lineas que contengan "[KUR]".
  const char *lines[6];
  int nl = 0;
  size_t end = n;
  while (end > 0 && nl < 6) {
    size_t st = end;
    while (st > 0 && snap[st - 1] != '\n')
      st--;
    snap[end] = 0;
    const char *ln = snap + st;
    for (const char *q = ln; *q; q++)
      if (q[0] == '[' && !strncmp(q, "[KUR]", 5) && (has_sub(ln, "ERROR") || has_sub(ln, "WARN"))) {
        lines[nl++] = ln;
        break;
      }
    if (st == 0)
      break;
    end = st - 1;
    if (n - end > 6000) // solo lo reciente
      break;
  }
  for (int i = nl - 1; i >= 0; i--)
    report_add("    %s\n", lines[i], 0);
  kfree(snap);
}

char *lkpi_boot_proc_text(size_t *len) {
  char *b = kmalloc(g_report_len + 128);
  if (!b) {
    *len = 0;
    return NULL;
  }
  if (!g_report_len)
    *len = snprintf(b, 64, "lkpi: no se cargo nada al arrancar\n");
  else {
    memcpy(b, g_report, g_report_len);
    *len = g_report_len;
  }
  // Lo mira quien necesita todos los dispositivos ya presentes (aurora-pulseaudio).
  if (__atomic_load_n(&g_root_load_busy, __ATOMIC_ACQUIRE))
    *len += snprintf(b + *len, 64, "raiz: cargando\n");
  return b;
}

int lkpi_boot_loaded(void) { return boot_loaded; }

// Modulos que esperan a la raiz. El initrd de la ESP solo lleva lo que hace falta antes de montarla
// (almacenamiento y pantalla: scripts/mk-boot-initrd.sh); Wi-Fi, Bluetooth, sonido, NVIDIA... y su
// firmware viven en la raiz. aurora-boot escribe "load" en /proc/lkpi_boot cuando la raiz ya es "/" y
// antes de ejecutar init. Solo se espera a los de pantalla (init elige con ellos el driver de Mesa); los
// demas siguen en segundo plano, como hace udev en Linux: sus sondas y su firmware no frenan el
// escritorio, y quien los usa espera a que aparezca su dispositivo. Tambien se reintentan aqui, en el
// mismo orden, los que fallaron con el initrd (danado al leerlo el firmware: Portege R30-A).
static char g_pending[512];
static completion_t g_root_display; // los de pantalla ya estan (o han fallado)

static void pending_add(const char *name) {
  size_t l = strlen(g_pending);
  if (l + strlen(name) + 2 > sizeof(g_pending)) {
    LOG_ERR("[LKPI] lista de pendientes llena, %s omitido", name);
    return;
  }
  snprintf(g_pending + l, sizeof(g_pending) - l, "%s%s", l ? "," : "", name);
}

// Carga en orden los modulos de `list` (separados por comas; la modifica). Con from_root=0 los que
// faltan o fallan quedan pendientes de la raiz. Devuelve cuantos cargo.
// El ultimo de `list` del que depende la pantalla (NULL si ninguno).
static const char *last_display_module(const char *list, char *out, size_t cap) {
  out[0] = 0;
  while (*list) {
    size_t n = 0;
    while (list[n] && list[n] != ',')
      n++;
    if (n && n < cap) {
      char name[64] = "";
      memcpy(name, list, n < 63 ? n : 63);
      if (is_drm_module(name) || !strcmp(name, "lkpi_i915") || !strncmp(name, "nvidia", 6))
        snprintf(out, cap, "%s", name);
    }
    list += n + (list[n] == ',');
  }
  return out[0] ? out : NULL;
}

static int load_list(char *list, int from_root) {
  char disp[64];
  const char *last_disp = from_root ? last_display_module(list, disp, sizeof(disp)) : NULL;
  if (from_root && !last_disp)
    complete_all(&g_root_display);
  const char *where = from_root ? " (desde la raiz)" : "";
  int loaded = 0;
  for (char *p = list; *p;) {
    char *e = p;
    while (*e && *e != ',')
      e++;
    char sep = *e;
    *e = '\0';
    if (*p && is_drm_module(p) && drm_native_only()) {
      LOG_INFO("[LKPI] %s omitido (DRM_BACKEND=native)", p);
    } else if (*p) {
      char path[128], line[96];
      snprintf(path, sizeof(path), LKPI_BOOT_DIR "%s.kur", p);
      vfs_node_t *nd = from_root ? NULL : vfs_lookup(path);
      if (nd)
        vfs_node_free(nd);
      if (!nd && !from_root) {
        LOG_INFO("[LKPI] %s no va en el initrd: se carga al montar la raiz", p);
        pending_add(p);
      } else {
        struct kur_module *m = NULL;
        int rc = kur_loader_load_file(path, &m);
        if (rc == 0) {
          m->boot = 1; // /proc/modules lo marca (B): lkpi_test no lo descarga
          LOG_INFO("[LKPI] %s cargado%s", p, where);
          snprintf(line, sizeof(line), "%s: cargado%s\n", p, where);
          report_add("%s", line, 0);
          loaded++;
        } else {
          LOG_ERR("[LKPI] %s no carga%s (rc=%d)", p, where, rc);
          snprintf(line, sizeof(line), "%s: NO CARGA%s rc=%d\n", p, where, rc);
          report_add("%s", line, 0);
          report_kur_tail();
          if (!from_root)
            pending_add(p);
        }
      }
    }
    if (last_disp && !strcmp(p, last_disp))
      complete_all(&g_root_display);
    p = sep ? e + 1 : e;
  }
  return loaded;
}

static int lkpi_root_thread(void *arg) {
  (void)arg;
  char list[sizeof(g_pending)];
  snprintf(list, sizeof(list), "%s", g_pending);
  g_pending[0] = 0;
  LOG_INFO("[LKPI] raiz montada: cargando %s", list);
  if (load_list(list, 1) > 0)
    boot_loaded = 1;
  LOG_INFO("[LKPI] modulos de la raiz: fin");
  __atomic_store_n(&g_root_load_busy, 0, __ATOMIC_RELEASE);
  return 0;
}

// Escritura en /proc/lkpi_boot. Vuelve cuando los de pantalla ya estan cargados (o han fallado).
int lkpi_boot_command(const char *buf, size_t len) {
  if (len != 4 || strncmp(buf, "load", 4))
    return -EINVAL;
  if (__atomic_exchange_n(&g_root_load_busy, 1, __ATOMIC_ACQ_REL))
    return -EBUSY;
  if (g_pending[0]) {
    completion_init(&g_root_display);
    // En un hilo del kernel, como en el arranque: las sondas no deben correr sobre el proceso.
    if (kthread_run(lkpi_root_thread, NULL, "lkpi-root")) {
      wait_for_completion(&g_root_display);
      return 0;
    }
    __atomic_store_n(&g_root_load_busy, 0, __ATOMIC_RELEASE);
    return -ENOMEM;
  }
  __atomic_store_n(&g_root_load_busy, 0, __ATOMIC_RELEASE);
  return 0;
}

int lkpi_boot_load(void) {
  char list[512];
  if (!cmdline_get("lkpi.load", list, sizeof(list)) || !list[0]) {
    const char *auto_list = drm_native_only() ? NULL : lkpi_autodetect();
    list[0] = '\0';
    if (auto_list)
      snprintf(list, sizeof(list), "%s", auto_list);
  } else {
    LOG_INFO("[LKPI] lkpi.load explicito: %s", list);
    if (!drm_native_only())
      lkpi_fix_mismatch(list, sizeof(list));
  }
  lkpi_autodetect_nics(list, sizeof(list));
  lkpi_autodetect_usb(list, sizeof(list));
  lkpi_autodetect_audio(list, sizeof(list));
  lkpi_autodetect_misc(list, sizeof(list));
  // Las tarjetas Wi-Fi de Intel llevan el Bluetooth en un puerto USB interno
  // que a veces aparece despues de este escaneo (Portege R30-A, AC 3160): se
  // carga btusb igualmente y se engancha al dispositivo cuando aparezca.
  if (list_has_module(list, "lkpi_iwlwifi") && !list_has_module(list, "lkpi_btusb")) {
    list_add_module(list, sizeof(list), "lkpi_usbcore");
    list_add_module(list, sizeof(list), "lkpi_bt");
    list_add_module(list, sizeof(list), "lkpi_btusb");
  }
  if (!list[0])
    return 0;
  {
    extern char g_tarfs_status[], g_loader_initrd[];
    if (g_loader_initrd[0])
      report_add("%s", g_loader_initrd, 0);
    if (g_tarfs_status[0])
      report_add("%s", g_tarfs_status, 0);
  }
  report_add("lista: %s\n", list, 0);

  int loaded = load_list(list, 0);
  boot_loaded = loaded > 0;
  if (g_pending[0])
    report_add("pendientes de la raiz: %s\n", g_pending, 0);
  return loaded;
}
