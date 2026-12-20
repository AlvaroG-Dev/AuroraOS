/* bootloader/bios/menu.c
 *
 * Menu de arranque en modo texto (VGA 80x25) y arranque en cadena de otros
 * sistemas. Teclado y esperas por BIOS (INT 16h / INT 15h) mediante rm_intcall,
 * asi que sirven teclados USB con emulacion heredada.
 */
#include "bios.h"
#include "fat16.h"

extern uint32_t rm_intcall(uint32_t vec, uint32_t *regs);
extern void rm_chain(uint32_t drive, uint32_t si);

static uint16_t *const vga = (uint16_t *)0xB8000;

static void clear(uint8_t attr) {
  for (int i = 0; i < 80 * 25; i++)
    vga[i] = (uint16_t)(attr << 8) | ' ';
}

static void put(int row, int col, const char *s, uint8_t attr) {
  for (; *s && col < 80; s++, col++)
    vga[row * 80 + col] = (uint16_t)(attr << 8) | (uint8_t)*s;
}

static void fill(int row, int c0, int c1, uint8_t attr) {
  for (int c = c0; c < c1; c++)
    vga[row * 80 + c] = (uint16_t)(attr << 8) | ' ';
}

/* 0 = sin tecla; si no, (scan << 8) | ascii */
static uint32_t key_poll(void) {
  uint32_t r[7] = {0x0100, 0, 0, 0, 0, 0, 0};
  rm_intcall(0x16, r);
  if (r[6] & 0x40) /* ZF: nada en el buffer */
    return 0;
  r[0] = 0;
  rm_intcall(0x16, r);
  uint32_t k = r[0] & 0xFFFF;
  return k ? k : 0xFFFF;
}

static void wait_us(uint32_t us) {
  uint32_t r[7] = {0x8600, 0, us >> 16, us & 0xFFFF, 0, 0, 0};
  rm_intcall(0x15, r);
}

static void put_num(int row, int col, int v, uint8_t attr) {
  char b[8];
  int n = 0;
  if (v <= 0)
    b[n++] = '0';
  while (v > 0 && n < 6) {
    b[n++] = (char)('0' + v % 10);
    v /= 10;
  }
  char o[8];
  for (int i = 0; i < n; i++)
    o[i] = b[n - 1 - i];
  o[n] = 0;
  put(row, col, o, attr);
}

int bios_menu(const bios_config_t *cfg) {
  int total = 1 + cfg->nentries;
  int sel = 0;
  int secs = cfg->timeout > 0 ? cfg->timeout : 0; /* 0 = sin cuenta atras */
  int ticks = secs * 20;                           /* pasos de 50 ms */
  int auto_on = secs > 0;
  int first = 1;
  for (;;) {
    clear(0x07);
    fill(1, 0, 80, 0x2F);
    put(1, 2, "AuroraOS - Gestor de arranque", 0x2F);
    put(3, 2, "Elige el sistema que quieres iniciar:", 0x07);
    for (int i = 0; i < total; i++) {
      int row = 5 + i;
      const char *name = i == 0 ? "AuroraOS" : cfg->entries[i - 1].name;
      if (i == sel) {
        fill(row, 4, 60, 0x70);
        put(row, 6, name, 0x70);
      } else {
        put(row, 6, name, 0x07);
      }
    }
    put(22, 2, "Flechas: elegir    Intro: iniciar", 0x08);
    if (auto_on) {
      put(23, 2, "Arranque automatico de AuroraOS en    s (cualquier tecla lo detiene)", 0x08);
      put_num(23, 37, (ticks + 19) / 20, 0x0F);
    }
    int redraw = 0;
    while (!redraw) {
      uint32_t k = key_poll();
      if (k) {
        auto_on = 0;
        uint8_t scan = (uint8_t)(k >> 8), ch = (uint8_t)k;
        if (scan == 0x48 && sel > 0) { sel--; redraw = 1; }
        else if (scan == 0x50 && sel < total - 1) { sel++; redraw = 1; }
        else if (scan == 0x1C || ch == 13) return sel;
        else if (ch >= '1' && ch <= '9' && (ch - '1') < total) return ch - '1';
        else redraw = 1; /* repinta (borra la cuenta atras) */
        first = 0;
      } else if (auto_on) {
        wait_us(50000);
        if (--ticks <= 0)
          return 0;
        if (ticks % 20 == 0)
          redraw = 1;
      } else {
        wait_us(20000);
      }
    }
  }
  (void)first;
}

int bios_chain(uint8_t drive, const bios_entry_t *e, const uint8_t cur_mbr[512]) {
  uint8_t *dst = (uint8_t *)0x7C00;
  uint32_t si = 0;
  if (e->kind == BIOS_ENTRY_MBR) {
    fat_file_t f;
    static uint8_t buf[512];
    if (fat16_find(e->path, &f) != 0 || f.size < 446) {
      bios_log("[CHAIN] no se encuentra %s\n", e->path);
      return -1;
    }
    zero_mem(buf, sizeof(buf));
    if (fat16_read(drive, &f, 0, 446, buf) != 446)
      return -1;
    /* Codigo de arranque original + tabla de particiones ACTUAL. */
    copy_mem(buf + 446, cur_mbr + 446, 64);
    buf[510] = 0x55;
    buf[511] = 0xAA;
    copy_mem(dst, buf, 512);
  } else if (e->kind == BIOS_ENTRY_PBR) {
    if (int13_read_512(drive, e->lba, 1, dst) != 0) {
      bios_log("[CHAIN] no se pudo leer el sector %u\n", e->lba);
      return -1;
    }
    if (dst[510] != 0x55 || dst[511] != 0xAA) {
      bios_log("[CHAIN] el sector %u no es de arranque\n", e->lba);
      return -1;
    }
    /* Entrada de particion minima en 0x0610 (DS:SI) como la dejaria un MBR. */
    uint8_t *pe = (uint8_t *)0x0610;
    zero_mem(pe, 16);
    pe[0] = 0x80;
    pe[4] = 0x07;
    *(uint32_t *)(pe + 8) = e->lba;
    *(uint32_t *)(pe + 12) = 1;
    si = 0x0610;
  } else {
    return -1;
  }
  rm_chain(drive, si);
  return -1;
}
