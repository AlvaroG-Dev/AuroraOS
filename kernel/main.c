// kernel/main.c
// Punto de entrada del kernel Aurora OS.

#include "futex.h"
#include "flight.h"
#include "power.h"
#include "../bootloader/include/kernel_boot_info.h"
#include "cmdline.h"
#include "plog.h"
#include "display_edid.h"
#include "acpi.h"
#include "acpi_button.h"
#include "dmi.h"
#include "efi_rt.h"
#include "acpi_aml.h"
#include "acpi_pm.h"
#include "ahci.h"
#include "apic.h"
#include "ata_common.h"
#include "ata_dma.h"
#include "atapi.h"
#include "aur_bus.h"
#include "lkpi_boot.h"
#include "iommu.h"
#include "block.h"
#include "block_proxy.h"
#include "gpu_proxy.h"
#include "boot_console.h"
#include "boot_splash.h"
#include "bus.h"
#include "completion.h"
#include "cpu.h"
#include "random.h"
#include "sysctl.h"
#include "driver.h"
#include "elf.h"
#include "bcache.h"
#include "ext2.h"
#include "fat32.h"
#include "fsprobe.h"
#include "gdt.h"
#include "gfx/compositor.h"
#include "gfx/theme.h"
#include "heap.h"
#include "vmap.h"
#include "idt.h"
#include "evdev.h"
#include "vmx.h"
#include "drm/drm.h"
#include "input.h"
#include "ipc.h"
#include "ipi.h"
#include "irq_threaded.h"
#include "iso9660.h"
#include "klog.h"
#include "ksymtab.h"
#include "kthread.h"
#include "kur_loader.h"
#include "net/arp.h"
#include "net/dhcp.h"
#include "net/e1000e.h"
#include "net/icmp.h"
#include "net/filter.h"
#include "net/ip.h"
#include "net/loopback.h"
#include "net/net_proxy.h"
#include "net/netif.h"
#include "net/ping.h"
#include "net/socket.h"
#include "net/tcp.h"
#include "net/udp.h"
#include "paging.h"
#include "part.h"
#include "pci.h"
#include "pf.h"
#include "pmm.h"
#include "process.h"
#include "ps2.h"
#include "pty.h"
#include "rtc.h"
#include "sched.h"
#include "serial.h"
#include "simd.h"
#include "smp_boot.h"
#include "string.h"
#include "swap.h"
#include "syscall.h"
#include "tarfs.h"
#include "bootdev.h"
#include "test.h"
#include "time.h"
#include "tty.h"
#include "vdso.h"
#include "workqueue.h"
#include "tmpfs.h"
#include <stddef.h>
#include <stdint.h>

// ===========================================================================
// Estado global (accesible desde tareas de init)
// ===========================================================================
static struct kernel_boot_info boot;
static struct kernel_boot_info g_boot_info;

uint32_t *fb_ptr = NULL;
uint32_t fb_width = 0;
uint32_t fb_height = 0;
uint32_t fb_pitch = 0;
uint32_t fb_bpp = 0;
static uint8_t *fb_hw_ptr = NULL;
static uint32_t fb_hw_pitch = 0;

static uint8_t syscall_kernel_stack[8192] __attribute__((aligned(16)));

extern struct driver ata_pio_driver;
extern struct driver atapi_driver;
extern struct driver ahci_driver;
extern struct driver nvme_driver;
extern struct driver xhci_driver;

extern uint8_t __text_start;
extern uint8_t __bss_end;

// Completions globales. Reglas de consumidor:
//   - g_acpi_done:   0 waiters (informativo)
//   - g_fb_done:     1 waiter  → complete()
//   - g_vfs_done:    3 waiters → complete_all()   [ver fix #1]
//   - g_drivers_done: 1 waiter → complete()
//   - g_smp_done:    1 waiter  → complete()
//   - g_timer_done:  0 waiters (informativo)
static completion_t g_acpi_done;
static completion_t g_fb_done;
static completion_t g_vfs_done;
static completion_t g_drivers_done;
static completion_t g_smp_done;
static completion_t g_timer_done;

// ===========================================================================
// Framebuffer helpers
// ===========================================================================
static int fb_init(uint64_t base, uint32_t w, uint32_t h, uint32_t pitch,
                   uint32_t bpp, uint64_t size) {
  if (base == 0 || w == 0 || h == 0 || pitch == 0 || (bpp != 24 && bpp != 32) ||
      pitch < (uint64_t)w * (bpp / 8) || (uint64_t)pitch * h > size) {
    fb_ptr = NULL;
    fb_hw_ptr = NULL;
    fb_width = fb_height = fb_pitch = fb_bpp = 0;
    fb_hw_pitch = 0;
    LOG_WARN("[FB] parametros invalidos");
    return 0;
  }
  fb_hw_ptr = (uint8_t *)base;
  fb_hw_pitch = pitch;
  fb_width = w;
  fb_height = h;
  fb_bpp = bpp;
  fb_pitch = bpp == 24 ? w : pitch / 4;
  if (bpp == 24) {
    uint64_t pixels = (uint64_t)w * h;
    if (pixels > SIZE_MAX / sizeof(uint32_t)) {
      fb_ptr = NULL;
      fb_hw_ptr = NULL;
      return 0;
    }
    fb_ptr = (uint32_t *)kmalloc((size_t)pixels * sizeof(uint32_t));
    if (!fb_ptr) {
      fb_hw_ptr = NULL;
      return 0;
    }
  } else {
    fb_ptr = (uint32_t *)base;
  }
  LOG_INFO("[FB] Inicializado: %p %ux%u bpp=%u", (void *)base, w, h, bpp);
  return 1;
}

// Pantalla "tardia" (ver gpu_proxy.c): framebuffer en RAM de un driver GPU.
int fb_adopt_ram(uint64_t phys, uint64_t size, uint32_t w, uint32_t h,
                 uint32_t pitch) {
  if (fb_ptr)
    return -EBUSY;
  if (!fb_init((uint64_t)phys_to_virt(phys), w, h, pitch, 32, size))
    return -EINVAL;
  gpup_set_framebuffer(phys, size, w, h, pitch, 32);
  boot_console_init(fb_ptr, fb_width, fb_height, fb_pitch);
  boot_console_clear();
  boot_console_hook_install();
  return 0;
}

void fb_flush_rect(const uint32_t *src, uint32_t src_pitch, uint32_t x,
                   uint32_t y, uint32_t w, uint32_t h) {
  if (fb_bpp != 24 || !fb_hw_ptr || !src || x >= fb_width || y >= fb_height)
    return;
  if (w > fb_width - x)
    w = fb_width - x;
  if (h > fb_height - y)
    h = fb_height - y;
  for (uint32_t row = 0; row < h; row++) {
    uint8_t *dst =
        fb_hw_ptr + (uint64_t)(y + row) * fb_hw_pitch + (uint64_t)x * 3;
    const uint32_t *pixels = src + (uint64_t)(y + row) * src_pitch + x;
    for (uint32_t col = 0; col < w; col++) {
      uint32_t pixel = pixels[col];
      dst[col * 3 + 0] = (uint8_t)pixel;
      dst[col * 3 + 1] = (uint8_t)(pixel >> 8);
      dst[col * 3 + 2] = (uint8_t)(pixel >> 16);
    }
  }
}

// ===========================================================================
// Memmap helpers
// ===========================================================================
#define EFI_CONVENTIONAL_MEMORY 7

static void parse_memmap(void) {
  if (!boot.memmap || boot.memmap_size == 0 || boot.memmap_desc_size < 40 ||
      boot.memmap_size % boot.memmap_desc_size != 0)
    return;
  uint8_t *ptr = (uint8_t *)boot.memmap;
  uint64_t total = 0;
  for (uint64_t i = 0; i < boot.memmap_size; i += boot.memmap_desc_size) {
    uint32_t type = *(uint32_t *)(ptr + i + 0);
    uint64_t pages = *(uint64_t *)(ptr + i + 24);
    uint64_t len = pages * 4096;
    if (type == EFI_CONVENTIONAL_MEMORY)
      total += len;
  }
  LOG_INFO("[MEM] Total usable: %lu MB",
           (unsigned long)(total / (1024 * 1024)));
}

// ===========================================================================
// SSE
// ===========================================================================
static void sse_init(void) {
  uint64_t cr4;
  __asm__ volatile("movq %%cr4, %0" : "=r"(cr4));
  cr4 |= 0x200;
  cr4 |= 0x400;
  __asm__ volatile("movq %0, %%cr4" : : "r"(cr4));
  LOG_INFO("[SSE] OSFXSR + OSXMMEXCPT habilitados");
}

// ===========================================================================
// Servicio IPC de eco
// ===========================================================================
static uint32_t ipc_echo_task_id = 0;

static void ipc_echo_service(void) {
  task_t *self = sched_current();
  ipc_echo_task_id = self->id;
  syscall_register_service("echo", self->id);
  LOG_INFO("[IPC-KERNEL] Servicio de eco iniciado (Task ID=%u)",
           ipc_echo_task_id);
  while (1) {
    ipc_msg_t msg;
    if (ipc_recv(&msg, 0) == 0) {
      const char *reply = "PONG: Hola desde el Kernel (Ring 0)";
      ipc_send(msg.sender, IPC_TYPE_RESPONSE, reply, 36);
    }
  }
}

// ===========================================================================
// INIT WORKERS
//
// Reglas comunes:
//   - Usan SOLO LOG_INFO/LOG_WARN/LOG_ERR (thread-safe). NO klog_boot_step
//     ni klog_boot_ok: esos pares mantienen estado global y con varios
//     workers concurrentes se pisan entre sí (fix #5).
//   - Reciben la completion como void* arg y la completan al terminar.
//   - Si esperan a otra completion, usan wait_for_completion_timeout para
//     no colgarse si la otra falla.
// ===========================================================================

// ---------------------------------------------------------------------------
// Timer: TSC + LAPIC. Síncrono (no kthread), lo hace system_init_task.
// ---------------------------------------------------------------------------
static int timer_init_task(void *arg) {
  completion_t *done = (completion_t *)arg;
  LOG_INFO("[INIT] TSC + LAPIC timer...");

  klog_calibrate_tsc(50, KERNEL_HZ);
  boot_splash_set_tsc_hz(klog_get_tsc_freq());
  lapic_timer_init();

  LOG_INFO("[INIT] Timer listo (%lu MHz)", klog_get_tsc_freq() / 1000000);
  if (done)
    complete(done);
  return 0;
}

// ---------------------------------------------------------------------------
// ACPI AML + PM. Single-consumer completion.
// ---------------------------------------------------------------------------
static int acpi_init_task(void *arg) {
  completion_t *done = (completion_t *)arg;

  LOG_INFO("[INIT] ACPI AML (namespace)...");
  aml_init();

  LOG_INFO("[INIT] ACPI PM (P-states, S-states)...");
  acpi_pm_init();
  acpi_button_init();
  power_cad_init();

  LOG_INFO("[INIT] PM: aplicar política...");
  cpu_apply_pm_policy();

  if (done)
    complete(done);
  return 0;
}

// ---------------------------------------------------------------------------
// Framebuffer + splash. Single-consumer completion.
// ---------------------------------------------------------------------------
static int fb_init_task(void *arg) {
  completion_t *done = (completion_t *)arg;

  LOG_INFO("[INIT] Framebuffer...");

  if (boot.fb_base && boot.fb_width > 0 && boot.fb_height > 0 &&
      boot.fb_pitch > 0 && boot.fb_size > 0) {
    void *fb_virt = mmio_map(boot.fb_base, boot.fb_size,
                             PTE_WRITABLE | PTE_WRITECOMB | PTE_NX);
    if (fb_virt && fb_init((uint64_t)fb_virt, boot.fb_width, boot.fb_height,
                           boot.fb_pitch, boot.fb_bpp, boot.fb_size)) {
      gpup_set_framebuffer(boot.fb_base, boot.fb_size, boot.fb_width,
                           boot.fb_height, boot.fb_pitch, boot.fb_bpp);
      if (g_boot_splash_enabled) {
        extern uint32_t g_boot_splash_initial_phase;
        extern uint32_t g_boot_splash_initial_ms;
        g_boot_splash_initial_phase = boot.splash_phase;
        g_boot_splash_initial_ms = boot.splash_elapsed_ms;
        if (boot_splash_init(fb_ptr, fb_width, fb_height, fb_pitch) == 0)
          LOG_INFO("[FB] Boot splash activa (%ux%u)", fb_width, fb_height);
        else {
          boot_console_init(fb_ptr, fb_width, fb_height, fb_pitch);
          boot_console_clear();
          boot_console_hook_install();
        }
      } else {
        boot_console_init(fb_ptr, fb_width, fb_height, fb_pitch);
        boot_console_clear();
        boot_console_hook_install();
      }
    }
  } else {
    LOG_WARN("[FB] sin framebuffer disponible");
  }

  // Tarea de animación del splash.
  if (g_boot_splash_enabled && boot_splash_active()) {
    task_t *splash_t = sched_create_task(boot_splash_task_loop);
    if (splash_t)
      splash_t->cpu_affinity = 0;
    else
      LOG_WARN("[SPLASH] no se pudo crear splash task");
  }

  if (done)
    complete(done);
  return 0;
}

// ---------------------------------------------------------------------------
// VFS + servicios de usuario.
//
// [FIX #1] complete_all(): 3 waiters concurrentes (system_init_task,
// drivers_init_task, net_init_task) esperan en esta completion. Usar
// complete() despertaría a UNO y dejaría a los otros dos bloqueados
// hasta su timeout (bug del boot anterior: 8.5 s perdidos).
// ---------------------------------------------------------------------------
static int vfs_init_task(void *arg) {
  completion_t *done = (completion_t *)arg;

  LOG_INFO("[INIT] Initramfs (TarFS)...");
  if (boot.initrd_base == 0 || boot.initrd_size == 0) {
    LOG_WARN("[INIT] initrd no cargado");
  } else {
    const void *initrd_virt = phys_to_virt(boot.initrd_base);
    LOG_INFO("[INIT] initrd en phys=0x%lx (%lu KB)",
             (unsigned long)boot.initrd_base,
             (unsigned long)(boot.initrd_size / 1024));
    tarfs_init(initrd_virt, (size_t)boot.initrd_size);
  }

  LOG_INFO("[INIT] VFS...");
  vfs_init();
  bc_init();
  bc_autosize();

  LOG_INFO("[INIT] IPC...");
  ipc_init();

  LOG_INFO("[INIT] RTC CMOS...");
  rtc_init();

  LOG_INFO("[INIT] vDSO...");
  vdso_init();

  LOG_INFO("[INIT] TTY...");
  tty_init();

  LOG_INFO("[INIT] PTY pool...");
  pty_init();

  // kswapd (necesita swap_init de kmain + sched).
  extern void kswapd_main(void);
  task_t *kt = sched_create_task(kswapd_main);
  if (kt)
    LOG_INFO("[INIT] kswapd lanzado (task ID=%u)", kt->id);
  else
    LOG_WARN("[INIT] kswapd no se pudo lanzar");

  // [FASE 3.3] Cargar módulos .kur desde /lib/modules (dentro del
  // initrd, montado como tarfs). Así el mismo binario .kur sirve para
  // tests y producción, y se puede inspeccionar con `ls`/`hexdump`
  // desde userland. NO se usan blobs embebidos.
  LOG_INFO("[INIT] Cargando módulos .kur desde /lib/modules...");
  extern int kur_load_all(const char *dir);
  int kur_loaded = kur_load_all("/lib/modules");
  if (kur_loaded < 0) {
    LOG_WARN("[INIT] kur_load_all('/lib/modules') falló: %d", kur_loaded);
  } else {
    LOG_INFO("[INIT] %d módulo(s) .kur cargado(s)", kur_loaded);
  }

  // [FIX #1] complete_all, NO complete.
  if (done)
    complete_all(done);
  return 0;
}

// ---------------------------------------------------------------------------
// Drivers: block layer + input + bus.
//
// Espera a VFS (con timeout por si falla), pero ahora VFS señaliza con
// complete_all() y drivers despierta en milisegundos, no tras timeout.
// ---------------------------------------------------------------------------
static int drivers_init_task(void *arg) {
  completion_t *done = (completion_t *)arg;

  if (wait_for_completion_timeout(&g_vfs_done, 5000) == 0)
    LOG_WARN("[INIT] VFS timeout, drivers pueden fallar");

  LOG_INFO("[INIT] Block layer...");
  blk_init();

  LOG_INFO("[INIT] Input...");
  input_init();
  evdev_init();
  vmx_init();
  drm_init();

  LOG_INFO("[INIT] Buses...");
  bus_register(&pci_bus); // NEW: idempotente, explícito

  LOG_INFO("[INIT] Drivers bus-managed...");

  // [FASE 4.7] Registrar el bus de módulos de usuario PRIMERO.
  // Al usar una lista LIFO en bus.c, esto asegura que se pruebe
  // AL FINAL, dejando que los drivers del kernel (ahci, xhci)
  // tengan prioridad.
  driver_register(&aur_bus_driver); // <-- AÑADIR ESTA LÍNEA

  driver_register(&ahci_driver); // NEW: va por bus_add_driver
  driver_register(&nvme_driver);
  driver_register(&xhci_driver); // NEW

  LOG_INFO("[INIT] Drivers legacy...");
  driver_register(&ps2_driver);
  driver_register(&pci_driver); // scanner, legacy (tiene .init)
  driver_register(&ata_pio_driver);
  driver_register(&atapi_driver);

  drivers_init_all_parallel(); // solo legacy (bus-managed ya está)
  klog_boot_ok();

  extern int ata_pio_finalize(void);
  ata_pio_finalize();

  if (done)
    complete(done);
  return 0;
}

// ---------------------------------------------------------------------------
// Red: stack IP + NIC.
//
// [FIX #3] Solo inicializa el stack y registra la NIC. NO arranca DHCP
// ni ping: eso se hace en system_init_task DESPUÉS de run_all_tests()
// para que los tests de e1000e vean netif->ip == 0.
//
// e1000e_start() tampoco se llama aquí: sin DHCP no hay paquetes que
// procesar, y arrancar el RX kthread antes de tests podría procesar
// ARPs espontáneos si QEMU emite alguno (no debería, pero mejor
// prevenir).
// ---------------------------------------------------------------------------
// Plan_Red.md N0: deja en el log cada NIC PCI (clase 0x02) para saber qué
// driver hace falta en cada máquina real sin necesitar lspci.
static void net_log_pci_nics(void) {
  uint8_t bus = 0, slot = 0, func = 0;
  pci_device_t d;
  int n = 0;
  while (pci_find_next_device(0x02, 0xFF, &bus, &slot, &func, &d) == 0) {
    LOG_INFO("[NET] pci %02x:%02x.%u %04x:%04x subclase=%02x irq=%u", bus, slot,
             func, d.vendor_id, d.device_id, d.subclass_id, d.irq_line);
    n++;
  }
  if (n == 0)
    LOG_WARN("[NET] no hay ninguna NIC PCI (clase 0x02)");
}

static int net_init_task(void *arg) {
  (void)arg;
  if (wait_for_completion_timeout(&g_vfs_done, 5000) == 0)
    LOG_WARN("[INIT] VFS timeout, red puede fallar");

  LOG_INFO("[INIT] Networking...");
  net_log_pci_nics();
  net_init();
  loopback_init();
  ip_init();
  fw_init();
  arp_init();
  icmp_init();
  udp_init();
  socket_subsystem_init();
  tcp_init();

  LOG_INFO("[INIT] Virtual Net Proxy (TUN/TAP)...");
  net_proxy_init();

  // No completion: system_init_task no espera a net-init directamente.
  return 0;
}

// ---------------------------------------------------------------------------
// SMP: arranque de APs.
//
// [FIX #6] smp_dump() y apic_dump() emiten ~3 s de log. Compilamos
// condicionalmente con -D SMP_VERBOSE_DUMP.
// ---------------------------------------------------------------------------
static int smp_boot_task(void *arg) {
  completion_t *done = (completion_t *)arg;

  preempt_disable();
  smp_boot_init();
  smp_boot_aps();
  __atomic_store_n(&smp_sched_active, 1, __ATOMIC_RELEASE);
  preempt_enable();

#ifdef SMP_VERBOSE_DUMP
  smp_dump();
  apic_dump();
#endif

  if (done)
    complete(done);
  return 0;
}

// ---------------------------------------------------------------------------
// [REFACTOR] Tests en kthread separado.
//
// Antes: system_init_task llamaba run_all_tests() inline. Bloqueaba ~1.6 s
// antes de cargar /usr/bin/init.
//
// Ahora: kthread propio. /usr/bin/init arranca inmediatamente en paralelo.
//
// IMPORTANTE (red de usuario): DHCP/ping modifican netif->ip. Los tests
// de e1000e asumen netif->ip == 0. Por eso DHCP/ping arrancan al FINAL
// de este kthread, no en system_init_task.
// ---------------------------------------------------------------------------
static void tests_thread(void) {
  LOG_INFO("[TEST] kthread tests iniciado (id=%u)", sched_current()->id);

  extern void __sched_canary_arm(void);
  extern void __sched_canary_check(void);
  __sched_canary_arm();

  // En un PC de verdad la bateria (~1,5 s de CPU y disco en pleno arranque) solo
  // se pasa si se pide con ktest=1. En una maquina virtual, siempre (ktest=0 no).
  char kt[4];
  int want = cpu_running_in_vm();
  if (cmdline_get("ktest", kt, sizeof(kt)))
    want = kt[0] == '1';
  int failed = 0;
  if (want)
    failed = run_all_tests();
  else
    LOG_INFO("[TEST] bateria del kernel omitida (ktest=1 la activa)");
  if (failed > 0)
    LOG_ERR("[TEST] %d tests fallaron", failed);

  __sched_canary_check();

  LOG_INFO("[TEST] kthread tests terminado (id=%u, failed=%d)",
           sched_current()->id, failed);

  // [FASE 3.3] Los .kur se cargaron desde VFS en vfs_init_task. Este
  // test verifica que están presentes, que hello2 importa de hello
  // (n_dependents) y que el ciclo unload funciona. NO carga desde
  // blobs.
  {
    int modules_before = kur_loader_count();
    int expected_after = modules_before;
    struct kur_module *m1 = kur_loader_find_by_name("hello");
    struct kur_module *m2 = kur_loader_find_by_name("hello2");

    LOG_INFO("[TEST-KUR2] hello loaded=%d hello2 loaded=%d (esperado 1 1)",
             m1 != NULL, m2 != NULL);
    if (m1)
      LOG_INFO("[TEST-KUR2] hello.n_dependents=%u (esperado 1)",
               m1->n_dependents);
    if (m2)
      LOG_INFO("[TEST-KUR2] hello2.n_dependents=%u (esperado 0)",
               m2->n_dependents);

    if (m1 && m2) {
      int urc1 = kur_loader_unload(m1);
      LOG_INFO("[TEST-KUR2] unload(hello) con hello2 vivo = %d "
               "(esperado -16)",
               urc1);
      int urc2 = kur_loader_unload(m2);
      LOG_INFO("[TEST-KUR2] unload(hello2) = %d (esperado 0)", urc2);
      if (urc2 == 0)
        expected_after--;
      int urc3 = kur_loader_unload(m1);
      LOG_INFO("[TEST-KUR2] unload(hello) = %d (esperado 0)", urc3);
      if (urc3 == 0)
        expected_after--;
    }
    LOG_INFO("[TEST-KUR2] modulos tras test: %d (esperado %d)",
             kur_loader_count(), expected_after);
  }
}

// ===========================================================================
// Montajes del arranque: el primer disco FAT32 en /data y el primer CD (2048
// bytes por sector) con ISO9660 en /cdrom. Cada uno solo una vez.
// ===========================================================================
static int g_data_mounted, g_cdrom_mounted;

// Guarda el log del arranque anterior (RAM persistente) en /data/last_kmsg.log
// para poder leerlo desde otro PC sacando el pendrive. Mejor esfuerzo.
static void save_prev_log_to_data(void) {
  size_t len = plog_prev_len();
  if (!len)
    return;
  char *buf = kmalloc(len + 1);
  if (!buf)
    return;
  size_t n = plog_prev_read(buf, len);
  const char *path = "/data/last_kmsg.log";
  vfs_unlink(path);
  if (vfs_create(path, 0644) == 0) {
    vfs_node_t *node = vfs_lookup(path);
    if (node) {
      if (node->ops && node->ops->write)
        node->ops->write(node, 0, n, buf);
      if (node->ops && node->ops->fsync)
        node->ops->fsync(node); // el sync diferido de FAT32 no llega a tiempo
      vfs_node_free(node);
      LOG_INFO("[INIT] log del arranque anterior (%lu bytes) -> %s",
               (unsigned long)n, path);
    }
  } else {
    LOG_WARN("[INIT] no se pudo crear %s", path);
  }
  kfree(buf);
}

// Registra una sola vez el tipo detectado de cada dispositivo. Devuelve 1 si
// es ext2/3/4: aún no hay driver, así que no se prueba como FAT32 (daría un
// aviso de BPB inválido en cada reintento).
static int boot_probe_is_ext2(block_device_t *b) {
  static char seen[16][16];
  enum fs_kind k = fs_probe(b);
  for (int i = 0; i < 16; i++)
    if (strcmp(seen[i], b->name) == 0)
      return k == FS_EXT2;
  for (int i = 0; i < 16; i++)
    if (!seen[i][0]) {
      strncpy(seen[i], b->name, sizeof(seen[i]) - 1);
      LOG_INFO("[FSPROBE] %s: %s", b->name, fs_kind_name(k));
      break;
    }
  return k == FS_EXT2;
}

// Ultimo resultado de fat32_mount_bdev por dispositivo (para el resumen
// [DIAG] en pantalla cuando /data no se monta).
#define MOUNT_RC_MAX 12
static struct {
  char name[16];
  int rc;
} g_mount_rc[MOUNT_RC_MAX];

static void note_mount_rc(const char *name, int rc) {
  int free_slot = -1;
  for (int i = 0; i < MOUNT_RC_MAX; i++) {
    if (g_mount_rc[i].name[0] && strcmp(g_mount_rc[i].name, name) == 0) {
      g_mount_rc[i].rc = rc;
      return;
    }
    if (free_slot < 0 && !g_mount_rc[i].name[0])
      free_slot = i;
  }
  if (free_slot >= 0) {
    strncpy(g_mount_rc[free_slot].name, name, sizeof(g_mount_rc[0].name) - 1);
    g_mount_rc[free_slot].rc = rc;
  }
}

static int mount_rc_of(const char *name, int *rc) {
  for (int i = 0; i < MOUNT_RC_MAX; i++)
    if (g_mount_rc[i].name[0] && strcmp(g_mount_rc[i].name, name) == 0) {
      *rc = g_mount_rc[i].rc;
      return 1;
    }
  return 0;
}

static int try_mount_data(block_device_t *b) {
  {
    // La raiz del sistema vivo (ext2 AURORALIVE) no es /data: la monta
    // aurora-boot como "/".
    char lbl[17] = "";
    if (ext2_read_label(b, lbl) == 0 && strcmp(lbl, "AURORALIVE") == 0)
      return -ENODEV;
  }
  if (boot_probe_is_ext2(b)) { // ext2/3/4: solo lectura al arrancar (D9)
    // Solo la partición etiquetada AURORADATA se monta para escribir (la que
    // crea el Makefile con USB_DATA_FS=ext2); cualquier otro ext2, solo lectura.
    // Si el FS no se desmontó limpio el driver rechaza escribir y se cae a ro.
    char label[17] = "";
    int want_rw = ext2_read_label(b, label) == 0 &&
                  strcmp(label, "AURORADATA") == 0;
    int erc = -EROFS;
    int is_rw = 0;
    if (want_rw) {
      erc = ext2_mount_bdev_rw(b->name, "/data", 1);
      is_rw = erc == 0;
      if (erc == -EROFS)
        LOG_WARN("[INIT] %s (AURORADATA) no se puede montar rw: se monta solo "
                 "lectura (ejecuta e2fsck en el host)", b->name);
    }
    if (!is_rw)
      erc = ext2_mount_bdev(b->name, "/data");
    note_mount_rc(b->name, erc);
    if (erc == 0) {
      LOG_INFO("[INIT] Montado %s (ext2, %s) en /data", b->name,
               is_rw ? "lectura/escritura" : "solo lectura");
      g_data_mounted = 1;
    }
    return erc;
  }
  int rc = fat32_mount_bdev(b->name, "/data");
  note_mount_rc(b->name, rc);
  if (rc == 0) {
    LOG_INFO("[INIT] Montado %s en /data", b->name);
    g_data_mounted = 1;
    etc_persist_on_data_mount(); // [U2.3]
  }
  return rc;
}

// Resumen de USB para diagnosticar "no veo el pendrive" desde una foto: los
// controladores PCI (clase 0x0C03) y las ultimas lineas del log del arranque
// que hablan de xHCI/USB (el overlay F12 solo muestra el final del log).
static int diag_has(const char *h, const char *n) {
  size_t nl = strlen(n);
  for (; *h; h++)
    if (strncmp(h, n, nl) == 0)
      return 1;
  return 0;
}

static void boot_usb_diag(void) {
  int cnt = 0;
  const pci_device_t *devs = pci_get_devices(&cnt);
  for (int i = 0; devs && i < cnt; i++) {
    if (devs[i].class_id != 0x0C || devs[i].subclass_id != 0x03)
      continue;
    LOG_WARN("[DIAG]  USB ctrl %02x:%02x.%x %04x:%04x progif=%02x (%s)",
             devs[i].bus, devs[i].slot, devs[i].func, devs[i].vendor_id,
             devs[i].device_id, devs[i].prog_if,
             devs[i].prog_if == 0x30 ? "xHCI" : devs[i].prog_if == 0x20 ? "EHCI"
             : devs[i].prog_if == 0x10 ? "OHCI" : devs[i].prog_if == 0x00 ? "UHCI"
                                                                           : "?");
  }
  enum { KEEP = 12, LW = 100 };
  static char keep[KEEP][LW + 1];
  int nk = 0;
  uint64_t pos = 0;
  char *chunk = (char *)kmalloc(4096);
  char line[LW + 1];
  int ll = 0, skipping = 0;
  if (!chunk)
    return;
  size_t got;
  while ((got = plog_cur_read(&pos, chunk, 4096)) > 0) {
    for (size_t k = 0; k < got; k++) {
      char c = chunk[k];
      if (c == '\n' || c == '\r') {
        if (ll > 0 && !skipping) {
          line[ll] = '\0';
          if ((diag_has(line, "xHCI") || diag_has(line, "xhci") ||
               diag_has(line, "UPROXY") || diag_has(line, "USB-STG") ||
               diag_has(line, "[USB]") || diag_has(line, "usbproxy")) &&
              !diag_has(line, "[DIAG]") && !diag_has(line, "[TEST") &&
              !diag_has(line, "PASS") && !diag_has(line, "RUN ")) {
            if (nk == KEEP) {
              for (int q = 1; q < KEEP; q++)
                memcpy(keep[q - 1], keep[q], LW + 1);
              nk--;
            }
            memcpy(keep[nk++], line, LW + 1);
          }
        }
        ll = 0;
        skipping = 0;
      } else if (ll < LW) {
        line[ll++] = c;
      } else {
        skipping = 0; // linea larga: se queda el principio
      }
    }
  }
  kfree(chunk);
  for (int q = 0; q < nk; q++)
    LOG_WARN("[DIAG]  > %s", keep[q]);
}

// Resumen de ~10 lineas de los block devices y del intento de montar /data.
// Sale por LOG_WARN (serie, RAM persistente, y pantalla con el overlay F12 que
// se activa solo) para poder diagnosticar con una foto sin depender del USB.
static void boot_media_diag(const char *why, uint64_t secs) {
  int n = blk_count();
  LOG_WARN("[DIAG] %s (t=%llus): /data %s, %d block devices", why,
           (unsigned long long)secs, g_data_mounted ? "montado" : "NO montado",
           n);
  int shown = 0;
  for (int i = 0; i < n && shown < 8; i++) {
    block_device_t *b = blk_get_by_index(i);
    if (!b)
      continue;
    int rc = 0;
    int has_rc = mount_rc_of(b->name, &rc);
    char rcs[24] = "-";
    if (has_rc) {
      if (rc == 0)
        strcpy(rcs, "ok");
      else {
        rcs[0] = 'e';
        rcs[1] = 'r';
        rcs[2] = 'r';
        rcs[3] = ' ';
        int v = rc < 0 ? -rc : rc, k = 4;
        char tmp[8];
        int t = 0;
        do {
          tmp[t++] = (char)('0' + v % 10);
          v /= 10;
        } while (v && t < 7);
        while (t)
          rcs[k++] = tmp[--t];
        rcs[k] = '\0';
      }
    }
    LOG_WARN("[DIAG]  %s%s %llu sect x %uB %s%s fat32=%s", b->name,
             b->is_partition ? " (part)" : "",
             (unsigned long long)b->num_sectors, (unsigned)b->sector_size,
             b->is_read_only ? "RO" : "RW",
             b->is_partition ? "" : (b->sector_size == 2048 ? " cd" : ""), rcs);
    shown++;
  }
  if (n == 0)
    LOG_WARN("[DIAG]  ningun block device: el USB no se enumero como disco "
             "(buscar [xHCI]/[USB-STG] en el log)");
  boot_usb_diag();
  /* El overlay de logs solo sale con F12 (antes saltaba solo a los 20/60/120 s
   * sin /data, y en un sistema instalado con /data dentro de la raiz siempre). */
}

// Al arrancar solo se monta el USB (y volumenes etiquetados AURORADATA, que son
// los de datos de Aurora): los demas discos quedan con su nombre (/dev/sdX,
// visibles en lsblk/blkid) pero sin montar. cmdline automount=all lo desactiva.
static int boot_may_automount(block_device_t *b) {
  static int all = -1;
  if (all < 0) {
    char v[8];
    all = cmdline_get("automount", v, sizeof(v)) && strcmp(v, "all") == 0;
  }
  if (all || b->is_usb)
    return 1;
  char label[17] = "";
  if (ext2_read_label(b, label) == 0 && strcmp(label, "AURORADATA") == 0)
    return 1;
  static char noted[16][16];
  for (int i = 0; i < 16; i++) {
    if (strcmp(noted[i], b->name) == 0)
      return 0;
    if (!noted[i][0]) {
      strncpy(noted[i], b->name, sizeof(noted[i]) - 1);
      LOG_INFO("[INIT] %s: disco no USB, no se monta al arrancar (automount=all "
               "o mount a mano)", b->name);
      break;
    }
  }
  return 0;
}

// Con el medio de arranque identificado (bootdev.c) /data sale de ese disco:
// otro pendrive o disco enchufado no se monta como /data aunque tenga FAT32 o
// una particion AURORADATA (el log y los datos de usuario irian al disco
// equivocado). Si el arranque fue desde CD o el cargador no informo del medio,
// se mantiene el criterio anterior (primer USB / volumen AURORADATA).
static int boot_media_allowed(block_device_t *b) {
  if (!bootdev_resolve())
    return 1;
  block_device_t *bd = bootdev_disk();
  if (!bd || bd->sector_size == 2048) // CD: no tiene datos escribibles
    return 1;
  static int all = -1;
  if (all < 0) {
    char v[8];
    all = cmdline_get("automount", v, sizeof(v)) && strcmp(v, "all") == 0;
  }
  if (all || bootdev_on_boot_disk(b))
    return 1;
  static char noted[16][16];
  for (int i = 0; i < 16; i++) {
    if (strcmp(noted[i], b->name) == 0)
      return 0;
    if (!noted[i][0]) {
      strncpy(noted[i], b->name, sizeof(noted[i]) - 1);
      LOG_INFO("[INIT] %s: no es el disco de arranque (%s): no se monta en "
               "/data", b->name, bd->name);
      break;
    }
  }
  return 0;
}

static void mount_boot_media(void) {
  bootdev_resolve();
  for (int i = 0; i < blk_count() && !g_data_mounted; i++) {
    block_device_t *b = blk_get_by_index(i);
    if (!b || b->is_partition || b->is_read_only || !boot_may_automount(b) ||
        !boot_media_allowed(b))
      continue;
    try_mount_data(b);
  }
  // Particiones FAT32 (p. ej. la de datos AURORADATA al final del USB).
  for (int i = 0; i < blk_count() && !g_data_mounted; i++) {
    block_device_t *b = blk_get_by_index(i);
    if (!b || !b->is_partition || b->is_read_only || !boot_may_automount(b) ||
        !boot_media_allowed(b))
      continue;
    try_mount_data(b);
  }
  for (int i = 0; i < blk_count() && !g_cdrom_mounted; i++) {
    block_device_t *b = blk_get_by_index(i);
    if (!b || b->is_partition || b->sector_size != 2048)
      continue;
    if (iso9660_mount_bdev(b->name, "/cdrom") == 0) {
      LOG_INFO("[INIT] Montado %s en /cdrom", b->name);
      g_cdrom_mounted = 1;
    }
  }
  static int prev_log_saved;
  if (g_data_mounted && !prev_log_saved) {
    prev_log_saved = 1;
    save_prev_log_to_data();
  }
}

// ---------------------------------------------------------------------------
// Log en vivo a fichero (cmdline klog.file=/data/aurora.log): vuelca los bytes
// nuevos del log cada ~100 ms con fsync, para que si el kernel se cuelga
// (p. ej. al arrancar i915) el fichero tenga todo hasta casi ese instante.
// Si el cuelgue es total (IRQs cortadas), queda el log en RAM persistente
// (/proc/last_kmsg, prev.log, last_kmsg.log en el siguiente arranque).
// ---------------------------------------------------------------------------
static char g_klog_file_path[128];

// El desmontaje de /data (aurora-boot lo repara tras un apagado brusco) liberaba el
// superbloque mientras este hilo tenia un inodo de aurora.log en la mano: el siguiente
// write caia en memoria liberada (pánico #GP en los tests de arranque). El desmontaje
// pide aqui pausa y espera a que acabe la escritura en curso.
static mutex_t g_klog_io;
static int g_klog_io_init, g_klog_paused;
static void klog_io_init(void) {
  if (!g_klog_io_init) {
    mutex_init(&g_klog_io);
    g_klog_io_init = 1;
  }
}
void klog_file_quiesce(const char *mnt) {
  klog_io_init();
  size_t l = strlen(mnt);
  if (!g_klog_file_path[0] || strncmp(g_klog_file_path, mnt, l) != 0 ||
      (g_klog_file_path[l] != '/' && g_klog_file_path[l] != '\0'))
    return;
  mutex_lock(&g_klog_io);
  g_klog_paused = 1;
  mutex_unlock(&g_klog_io);
}
void klog_file_resume(void) { g_klog_paused = 0; }

static void klog_file_sleep(uint64_t ms) {
  static completion_t never;
  static int init;
  if (!init) {
    completion_init(&never);
    init = 1;
  }
  wait_for_completion_timeout(&never, ms);
}

// aur.panic_test=1: provoca un #GP en el kernel a los 5 s para comprobar como
// sale el panic (simbolos, registros, registrador de vuelo) sin tener la GPU.
static int panic_test_task(void *arg) {
  (void)arg;
  klog_file_sleep(5000);
  flight_rec("panic_test", 1, 2, 3);
  LOG_WARN("[PANIC-TEST] desreferenciando un puntero no canonico");
  volatile uint64_t *bad = (volatile uint64_t *)0x8000000000001000ULL;
  return (int)*bad;
}

// Arranque de prueba: hasta cuando se escribe el log a ritmo rapido.
#define KLOG_TRIAL_FAST_MS 45000

// Si hay /data, guarda el log anterior como `prev` y crea el nuevo. 1 si se pudo.
static int klog_file_begin(const char *prev) {
  vfs_node_t *dn = vfs_lookup("/data");
  if (!dn)
    return 0;
  vfs_node_free(dn);
  vfs_rename(g_klog_file_path, prev);
  return vfs_create(g_klog_file_path, 0644) == 0;
}

static int klog_file_task(void *arg) {
  (void)arg;
  // Esperar a /data: el USB puede enumerarse tarde. Solo se reintenta el
  // escaneo/montaje cuando aparece un block device nuevo (si no, cada
  // reintento repite los mismos avisos de [PART]/[FAT32] y tapa la pantalla).
  int last_blk = blk_count();
  if (!g_data_mounted)
    LOG_INFO("[KLOG] esperando a /data (%d block devices)...", last_blk);
  // Reinicio en caliente opcional (cmdline klog.reboot=<s>): si /data no se
  // montó, el kernel se reinicia para que el bootloader UEFI vuelque el log de
  // este arranque en \aurora\prev.log. Una sola vez: si el log anterior ya
  // trae la marca, no se repite (evita un bucle de reinicios).
  char rb[16];
  uint64_t reboot_s = 0;
  if (cmdline_get("klog.reboot", rb, sizeof(rb))) {
    for (const char *p = rb; *p >= '0' && *p <= '9'; p++)
      reboot_s = reboot_s * 10 + (uint64_t)(*p - '0');
    size_t plen = plog_prev_len();
    if (reboot_s && plen) {
      char *pb = kmalloc(plen + 1);
      if (pb) {
        size_t got = plog_prev_read(pb, plen);
        pb[got] = '\0';
        static const char mark[] = "[DIAG] reinicio en caliente";
        for (size_t k = 0; k + sizeof(mark) - 1 <= got; k++)
          if (memcmp(pb + k, mark, sizeof(mark) - 1) == 0) {
            reboot_s = 0;
            break;
          }
        kfree(pb);
      }
    }
  }
  // /data puede no ser un volumen que monte el kernel: en un sistema instalado
  // (BIOS/MBR con 2 primarias) es una carpeta de la raiz ext4, que aparece al
  // hacer pivot_root. Se espera sin limite a poder crear el fichero; los
  // reintentos de montaje y el diagnostico, solo los primeros 120 s.
  // El log del arranque anterior se guarda como <fichero>.anterior.
  char prev[160];
  snprintf(prev, sizeof(prev), "%s.anterior", g_klog_file_path);
  // Arranque de prueba de aurora-update (aur.trial=1): si el kernel nuevo se
  // reinicia a los pocos segundos tiene que quedar rastro. Se escribe desde el
  // principio en un fichero aparte que los arranques normales no pisan, cada
  // 200 ms y con fsync cada 2 s; pasados KLOG_TRIAL_FAST_MS va al ritmo normal
  // (un fsync cada 200 ms toda la sesion tenia el disco duro siempre ocupado).
  int trial = cmdline_get("aur.trial", prev, sizeof(prev)) && prev[0] == '1';
  if (trial)
    strcpy(g_klog_file_path, "/data/aurora-trial.log");
  snprintf(prev, sizeof(prev), "%s.anterior", g_klog_file_path);
  int data_ok = 0;
  for (int i = 1; !g_data_mounted; i++) {
    // `i` cuenta segundos. El arranque de prueba mira ademas cada 200 ms si ya se
    // puede escribir en /data.
    for (int k = 0; k < 5 && trial && !data_ok && !g_data_mounted; k++) {
      klog_file_sleep(200);
      data_ok = klog_file_begin(prev);
    }
    if (!trial) {
      klog_file_sleep(1000);
      // Se empieza a los 30 s: el arranque no compite con el fichero (el spool
      // de 4 MiB guarda todo hasta entonces).
      if (i >= 30)
        data_ok = klog_file_begin(prev);
    }
    if (data_ok)
      break;
    if (i > 120)
      continue;
    int n = blk_count();
    // Reintento ante un block device nuevo, y ademas cada 10 s: un pendrive
    // real puede fallar la primera lectura de la tabla de particiones
    // (NOT READY) sin que cambie el numero de dispositivos.
    if (n != last_blk)
      LOG_INFO("[KLOG] nuevo block device (%d en total): reintento de /data",
               n);
    if (n != last_blk || i % 10 == 0) {
      last_blk = n;
      part_scan_all();
      mount_boot_media();
    }
    if (!g_data_mounted && (i == 20 || i == 60 || i == 120))
      boot_media_diag("esperando /data", (uint64_t)i);
    if (!g_data_mounted && reboot_s && (uint64_t)i >= reboot_s) {
      LOG_WARN("[DIAG] reinicio en caliente forzado (klog.reboot=%llu): el "
               "bootloader guardara este log en \\aurora\\prev.log",
               (unsigned long long)reboot_s);
      klog_file_sleep(1500);
      acpi_pm_reboot();
    }
  }
  if (!data_ok) {
    vfs_rename(g_klog_file_path, prev);
    vfs_unlink(g_klog_file_path);
  }
  if (!data_ok && vfs_create(g_klog_file_path, 0644) != 0) {
    LOG_WARN("[KLOG] no se pudo crear %s", g_klog_file_path);
    return 0;
  }
  LOG_INFO("[KLOG] log en vivo -> %s", g_klog_file_path);
  uint64_t pos = 0, off = 0;
  static char chunk[65536];
  uint64_t last_sync = 0;
  for (;;) {
    int fast = trial && sched_get_ticks() < KLOG_TRIAL_FAST_MS;
    size_t n;
    klog_io_init();
    mutex_lock(&g_klog_io);
    while (!g_klog_paused && (n = plog_spool_read(&pos, chunk, sizeof(chunk))) > 0) {
      vfs_node_t *node = vfs_lookup(g_klog_file_path);
      if (!node && trial) {
        // pivot_root: /data ya es otro. Fichero nuevo y el log desde el principio.
        if (vfs_create(g_klog_file_path, 0644) == 0)
          pos = off = 0;
        break;
      }
      if (!node)
        break;
      if (node->ops && node->ops->write)
        node->ops->write(node, off, n, chunk);
      off += n;
      // fsync como mucho cada 10 s (2 s al principio de un arranque de prueba):
      // antes iba en cada escritura y el disco no paraba (arranque ~10 s mas
      // lento en el Portege).
      uint64_t now = sched_get_ticks();
      if (n < sizeof(chunk) && node->ops && node->ops->fsync &&
          now - last_sync >= (fast ? 2000 : 10000)) {
        last_sync = now;
        node->ops->fsync(node);
      }
      vfs_node_free(node);
    }
    mutex_unlock(&g_klog_io);
    klog_file_sleep(fast ? 200 : 2000);
  }
  return 0;
}

static void klog_file_start(void) {
  // Sin `klog.file=` el log va a /data/aurora.log; `klog.file=off` (o una
  // ruta no absoluta) lo desactiva.
  {
    char pt[8];
    if (cmdline_get("aur.panic_test", pt, sizeof(pt)) && pt[0] == '1')
      kthread_run(panic_test_task, NULL, "panic-test");
  }
  if (!cmdline_get("klog.file", g_klog_file_path, sizeof(g_klog_file_path)))
    strcpy(g_klog_file_path, "/data/aurora.log");
  if (g_klog_file_path[0] != '/')
    return;
  if (plog_ensure_buffer() != 0) {
    LOG_WARN("[KLOG] sin memoria para el buffer de log");
    return;
  }
  kthread_run(klog_file_task, NULL, "klog-file");
}

// Si los drivers legacy tardan mas que la espera de system_init_task (la
// deteccion ATA/ATAPI llega a 18 s con -smp 4), los discos que registran
// despues no se montaban: /cdrom quedaba sin montar a veces (la prueba
// "iso9660: listado de /cdrom" se omitia). Esto espera a que acaben y monta
// lo que falte.
static int late_mount_task(void *arg) {
  (void)arg;
  if (wait_for_completion_timeout(&g_drivers_done, 60000) == 0) {
    LOG_WARN("[INIT] los drivers no terminaron: sin montaje tardio");
    return 0;
  }
  part_scan_all();
  mount_boot_media();
  return 0;
}

// ===========================================================================
// system_init_task
//
// PID 0 real: arranca como primer task de kernel, coordina los workers y
// termina lanzando /usr/bin/init. Solo aquí usamos klog_boot_step/ok
// (secuencial, sin race con workers).
// ===========================================================================
static void system_init_task(void) {
  LOG_INFO("[KERNEL] system_init_task: inicio (id=%u)", sched_current()->id);

  // 1. Inicializar completions (una sola vez, antes de nada).
  completion_init(&g_acpi_done);
  completion_init(&g_fb_done);
  completion_init(&g_vfs_done);
  completion_init(&g_drivers_done);
  completion_init(&g_smp_done);
  completion_init(&g_timer_done);

  // 2. Timer IRQ (PIT) + abrir IRQs.
  extern void time_tick(void);
  irq_install_handler(0, time_tick);
  __asm__ volatile("sti");

  // 3. Timer definitivo (TSC + LAPIC). Inline, ~70 ms.
  timer_init_task(&g_timer_done);

  // 4. Workqueues + IRQ threaded. Necesitan scheduler + timer.
  klog_boot_step("[INIT] Workqueues globales...");
  if (workqueue_init() != 0)
    LOG_WARN("[INIT] workqueue_init() falló");
  else
    klog_boot_ok();

  klog_boot_step("[INIT] IRQ threaded...");
  if (irq_threaded_init() != 0)
    LOG_WARN("[INIT] irq_threaded_init() falló");
  else
    klog_boot_ok();

  // 5. Servicios permanentes del kernel.
  sched_create_task(ipc_echo_service);
  {
    extern void zombie_reaper_main(void);
    sched_create_task(zombie_reaper_main); // zombis sin padre que espere
  }

  // 6. Spawn workers en paralelo.
  klog_boot_step("[INIT] Arrancando subsistemas en paralelo...");
  kthread_run(acpi_init_task, &g_acpi_done, "acpi-init");
  kthread_run(fb_init_task, &g_fb_done, "fb-init");
  kthread_run(vfs_init_task, &g_vfs_done, "vfs-init");
  kthread_run(drivers_init_task, &g_drivers_done, "drivers-init");
  kthread_run(net_init_task, NULL, "net-init");
  kthread_run(smp_boot_task, &g_smp_done, "smp-boot");
  klog_boot_ok();

  // 7. FB cuanto antes (para el splash).
  wait_for_completion_timeout(&g_fb_done, 3000);

  // 8. Subsistemas críticos.
  if (wait_for_completion_timeout(&g_vfs_done, 10000) == 0)
    LOG_WARN("[INIT] VFS timeout");
  int drivers_ok = wait_for_completion_timeout(&g_drivers_done, 15000) != 0;
  if (!drivers_ok)
    LOG_WARN("[INIT] Drivers timeout (lo que registren despues se montara "
             "al terminar)");
  if (wait_for_completion_timeout(&g_smp_done, 5000) == 0)
    LOG_WARN("[INIT] SMP timeout");
  else
    LOG_INFO("[INIT] SMP listo (%d CPUs online)", smp_online_cpus());

  // 9. Particiones + mounts (necesitan drivers).
  // [FASE 5.2] Con AHCI en Ring 3 los discos aparecen cuando ahci.aur
  // arranca y los registra; esperarlos antes de escanear particiones.
  // Solo si hay un HBA AHCI: sin él ahci.aur no se lanza y esperaría en vano.
  pci_device_t ahci_probe_dev;
  if (ahci_user_mode() && pci_find_device(0x01, 0x06, &ahci_probe_dev) == 0) {
    klog_boot_step("[INIT] Esperando ahci.aur...");
    if (blkp_wait_ready(5000))
      klog_boot_ok();
    else
      klog_boot_warn("[INIT] ahci.aur no registró discos (timeout)");
  }

  klog_boot_step("[INIT] Particiones...");
  part_scan_all();
  blkp_boot_scanned();
  klog_boot_ok();

  mount_boot_media();
  if (!drivers_ok)
    kthread_run(late_mount_task, NULL, "late-mount");
  klog_file_start();

  // 10. Reveal de splash + compositor.
  // Sin framebuffer del firmware (GOP solo-Blt: virtio-gpu sin VGA...) se
  // espera a que el driver GPU .aur pida uno (GPUP_ALLOC_FB).
  if (!fb_ptr && gpup_display_expected()) {
    klog_boot_step("[INIT] Esperando driver de pantalla...");
    if (gpup_wait_display(10000))
      klog_boot_ok();
    else
      klog_boot_warn("[INIT] sin framebuffer ni driver de pantalla");
  }
  if (fb_ptr) {
    if (g_boot_splash_enabled && boot_splash_active()) {
      compositor_init();
    }
    /* Cortina de arranque (init pondra la pantalla de bloqueo): el logo sigue
     * animandose, ahora dibujado por el compositor, hasta que salga el
     * bloqueo. Sin cortina, el barrido de siempre hacia el escritorio. */
    extern int compositor_curtain_active(void);
    if (g_boot_splash_enabled && boot_splash_active() &&
        compositor_curtain_active() && boot_splash_handoff()) {
      /* nada: el compositor sigue con el splash (compositor_splash_tick) */
    } else if (g_boot_splash_enabled && boot_splash_active()) {
      boot_splash_begin_reveal(compositor_render_boot_desktop);
      while (boot_splash_tick_reveal())
        __asm__ volatile("pause");
      boot_splash_finish();
    } else {
      extern void boot_console_overlay_enable(int);
      boot_console_hook_remove();
      /* El overlay de logs del kernel arranca oculto; F12 lo muestra. */
      boot_console_overlay_enable(0);
      compositor_init();
    }
    sched_create_task(compositor_thread);
    LOG_INFO("[KERNEL] Compositor inicializado");
  }

  // Drivers de Linux (LinuxKPI) pedidos con `lkpi.load=`: despues del
  // compositor, porque su scanout abre ventanas, y antes del userland.
  // IOMMU (VT-d) si se pidio con iommu=on: antes de cargar drivers que hagan
  // DMA, para que sus mapeos ya salgan por las tablas del dominio.
  iommu_init();
  lkpi_boot_load();

  // 11. Tests en kthread paralelo. No bloquea: /usr/bin/init arranca
  // inmediatamente y los tests se ejecutan en background. El kthread
  // de tests arranca DHCP/ping al final (e1000e asume netif->ip == 0
  // durante los tests).
  task_t *test_task = sched_create_task(tests_thread);
  if (!test_task)
    LOG_WARN("[TEST] no se pudo crear tests_thread; tests NO ejecutados");

  // 12. Espacio de usuario (sin esperar a tests).
  klog_boot_step("[INIT] Cargando /usr/bin/init...");
  process_t *init_proc = process_load_init("/usr/bin/init");
  if (!init_proc) {
    klog_boot_warn("[INIT] /usr/bin/init no encontrado, fallback terminal");
    extern void compositor_lock_release(void);
    compositor_lock_release(); // nadie va a poner la pantalla de bloqueo
    process_load("/usr/bin/terminal");
  } else {
    klog_boot_ok();
  }

  // 13. Salir.
  LOG_INFO("[KERNEL] system_init_task completado");
  task_t *cur = sched_current();
  if (cur)
    cur->state = TASK_DEAD;
  sched_yield();
  while (1)
    __asm__ volatile("sti; hlt");
}

// ===========================================================================
// kmain (sin cambios respecto al refactor anterior)
// ===========================================================================
void kmain(struct kernel_boot_info *kinfo) {
  // 1. IA32_GS_BASE defensivo.
  {
    extern cpu_local_t cpu_local_data[];
    uint64_t gs_base = (uint64_t)&cpu_local_data[0];
    uint32_t lo = (uint32_t)(gs_base & 0xFFFFFFFF);
    uint32_t hi = (uint32_t)(gs_base >> 32);
    __asm__ volatile("wrmsr" ::"a"(lo), "d"(hi), "c"(0xC0000101));
    __asm__ volatile("wrmsr" ::"a"(0), "d"(0), "c"(0xC0000102));
  }

  // 2. Consola mínima.
  serial_init();
  klog_init();
  LOG_INFO("========================================");
  LOG_INFO("   AURORA OS KERNEL x86_64");
  LOG_INFO("========================================");

  // 3. SIMD + FPU.
  klog_boot_step("[BOOT] SSE/SIMD...");
  sse_init();
  cpu_simd_init();
  simd_init();
  klog_boot_ok();

  // 4. Boot info.
  memcpy(&boot, kinfo, sizeof(boot));
  g_boot_info = boot;
  bootdev_init(&boot);
  cmdline_init(boot.cmdline);
  random_init();
  sysctl_init();
  {
    // Salida por UART: solo en VM por defecto (ver serial.c); serial=on|off fuerza.
    char sv[8];
    if (cmdline_get("serial", sv, sizeof(sv)))
      serial_set_enabled(!strcmp(sv, "on") || !strcmp(sv, "1"));
  }
  display_edid_init(boot.edid, boot.edid_len);

  // 5. Tablas de sistema.
  klog_boot_step("[BOOT] GDT/IDT/SYSCALL...");
  gdt_init();
  idt_init();
  syscall_init();
  cpu_local_data[0].kernel_stack =
      (uint64_t)(syscall_kernel_stack + sizeof(syscall_kernel_stack));
  cpu_local_data[0].user_rsp = 0;
  klog_boot_ok();

  // [FASE 3.3] Registrar el bus PCI antes de cualquier init paralelo.
  extern struct bus_type pci_bus;
  bus_register(&pci_bus);

  // [FASE 2.1c] Registrar el bus USB + drivers usbhid/storage/hub.
  // Debe ir antes de driver_register(&xhci_driver) para que cuando el
  // hotplug thread de xhci enumere el primer device USB, el bus ya
  // exista y tenga drivers que lo reclamen.
  extern int usb_bus_init(void);
  int usb_rc = usb_bus_init();
  if (usb_rc != 0)
    LOG_WARN("[BOOT] usb_bus_init falló: %d", usb_rc);

  // [FASE 3.1] Tabla de símbolos del kernel para .kur.
  ksymtab_init();

  // 6. Memoria.
  klog_boot_step("[BOOT] Memoria...");
  uint64_t max_phys_addr = 0;
  if (boot.memmap && boot.memmap_size > 0) {
    uint8_t *ptr = (uint8_t *)boot.memmap;
    for (uint64_t i = 0; i < boot.memmap_size; i += boot.memmap_desc_size) {
      uint32_t type = *(uint32_t *)(ptr + i + 0);
      if (type != EFI_CONVENTIONAL_MEMORY)
        continue;
      uint64_t phys = *(uint64_t *)(ptr + i + 8);
      uint64_t pages = *(uint64_t *)(ptr + i + 24);
      if (pages > UINT64_MAX / PAGE_SIZE)
        continue;
      uint64_t end = phys + pages * PAGE_SIZE;
      if (end < phys)
        continue;
      if (end > max_phys_addr)
        max_phys_addr = end;
    }
  }
  // La ventana fisica debe cubrir tambien el initrd: el bootloader UEFI lo
  // deja en EfiLoaderData, que puede quedar POR ENCIMA de la ultima region
  // CONVENTIONAL (PCs reales con >4 GiB sin hueco bajo 4 GiB para un initrd de
  // ~1,8 GB). Sin esto, tarfs_init() leia fuera de la ventana -> #PF.
  if (boot.initrd_base && boot.initrd_size) {
    uint64_t iend = boot.initrd_base + boot.initrd_size;
    if (iend > boot.initrd_base && iend > max_phys_addr)
      max_phys_addr = iend;
  }
  parse_memmap();
  efi_rt_collect(boot.efi_runtime_services, (const void *)boot.memmap,
                 boot.memmap_size, boot.memmap_desc_size);
  kdmi_collect((const void *)boot.memmap, boot.memmap_size,
               boot.memmap_desc_size);

  pmm_init(boot.memmap, boot.memmap_size, boot.memmap_desc_size);
  extern void pmm_reserve_range(uint64_t, uint64_t);
  pmm_reserve_range(0x6000, 0x9000);

  extern void pmm_self_test(void);
  pmm_self_test();

  uint64_t cr3;
  __asm__ volatile("movq %%cr3, %0" : "=r"(cr3));
  paging_init((uint64_t *)cr3, max_phys_addr);
  cpu_harden_bsp();
  plog_attach(boot.plog_base, boot.plog_size);

  {
    uint64_t *pml4 = paging_get_pml4();
    uint64_t vstart = (uint64_t)&__text_start;
    uint64_t vend = (uint64_t)&__bss_end;
    uint64_t run_start = 0, run_end = 0;
    for (uint64_t v = vstart; v < vend; v += PAGE_SIZE) {
      uint64_t p = paging_get_phys_in(pml4, v);
      if (!p) {
        if (run_start)
          pmm_reserve_range(run_start, run_end);
        run_start = 0;
        continue;
      }
      if (run_start && p == run_end)
        run_end += PAGE_SIZE;
      else {
        if (run_start)
          pmm_reserve_range(run_start, run_end);
        run_start = p;
        run_end = p + PAGE_SIZE;
      }
    }
    if (run_start)
      pmm_reserve_range(run_start, run_end);
  }

  pmm_relocate_bitmap();
  uaccess_init();
  {
    // [COW] CR0.WP: el kernel tambien respeta las paginas de solo lectura, asi
    // un copy_to_user sobre una pagina COW provoca #PF en vez de escribir en
    // el frame compartido. Despues de uaccess_init (que parchea .text) y antes
    // de arrancar los APs (que lo activan en smp_boot.c).
    uint64_t cr0;
    __asm__ volatile("movq %%cr0, %0" : "=r"(cr0));
    cr0 |= (1ULL << 16);
    __asm__ volatile("movq %0, %%cr0" : : "r"(cr0));
  }
  {
    // [SEC] W^X del kernel (despues de uaccess_init, que parchea .text, y con
    // CR0.WP ya activo). sec.wx=0 lo desactiva.
    char wv[8] = {0};
    if (cmdline_get("sec.wx", wv, sizeof(wv)) == 1 && wv[0] == '0')
      LOG_WARN("[SEC] W^X del kernel desactivado (sec.wx=0)");
    else
      paging_protect_kernel_image();
  }
  heap_init();
  vmap_init(); // [LinuxKPI L4] antes del primer proceso
  klog_boot_ok();

  // [FASE 3.1] Loader de .kur (necesita heap + vmm_alloc_pages).
  kur_loader_init();

  // 7. ACPI MADT.
  klog_boot_step("[BOOT] ACPI MADT...");
  acpi_init(boot.acpi_rsdp);
  efi_rt_init();
  kdmi_init(); // antes de cualquier driver: los ajustes por modelo dependen de el
  klog_boot_ok();

  // 8. APIC + PIT.
  klog_boot_step("[BOOT] LAPIC + IOAPIC + PIT...");
  apic_init();
  pit_init();
  klog_boot_ok();

  // 9. PF + swap.
  klog_boot_step("[BOOT] PF + swap...");
  pf_init();
  swap_init();
  klog_boot_ok();

  // 10. Per-CPU + IPI.
  klog_boot_step("[BOOT] SMP init + IPI...");
  smp_init();
  smp_set_bsp_lapic_id(lapic_get_bsp_id());
  ipi_init();
  klog_boot_ok();

  // 11. Scheduler + process.
  klog_boot_step("[BOOT] Scheduler + procesador...");
  futex_init(); // antes de que haya procesos
  sched_init();
  process_init();
  klog_boot_ok();

  // 12. GO.
  klog_boot_step("[BOOT] Saltando a multitarea...");
  task_t *t = sched_create_task(system_init_task);
  if (!t)
    LOG_PANIC("[KERNEL] no se pudo crear system_init_task");
  t->cpu_affinity = 0;
  sched_start(t);
  __builtin_unreachable();
}