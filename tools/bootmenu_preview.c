/* tools/bootmenu_preview.c - renderiza el menu de arranque grafico a un PPM en
 * el PC anfitrion, para iterar el aspecto sin arrancar nada.
 *   gcc -O1 -I bootloader/common -o /tmp/abm tools/bootmenu_preview.c
 *   /tmp/abm out.ppm [ancho alto [seleccion [cuenta]]]
 */
#include "aurora_bootmenu.h"
#include <stdio.h>
#include <stdlib.h>

static uint32_t *fbuf;
static uint32_t nokey(void) { return 0; }
static void nosleep(uint32_t ms) { (void)ms; }
static void nopresent(int a, int b) { (void)a; (void)b; }

int main(int argc, char **argv) {
  int w = argc > 3 ? atoi(argv[2]) : 1280, h = argc > 3 ? atoi(argv[3]) : 720;
  int sel = argc > 4 ? atoi(argv[4]) : 0;
  int cnt = argc > 5 ? atoi(argv[5]) : 4;
  static abm_model_t m;
  m.count = cnt;
  m.def = 0;
  m.timeout = 5;
  m.mode = "UEFI";
  const char *names[] = {"AuroraOS", "Windows", "Linux (GRUB)", "Sistema anterior (MBR)",
                         "Ubuntu", "Otro", "Debian", "Kali Linux", "Windows 11", "Arch"};
  const char *det[] = {"Sistema operativo Aurora \xC2\xB7 n\xC3\xBA" "cleo \\aurora\\kernel.elf",
                       "\\EFI\\Microsoft\\Boot\\bootmgfw.efi", "\\EFI\\debian\\grubx64.efi",
                       "Cargador de arranque anterior del disco", "\\EFI\\ubuntu\\shimx64.efi",
                       "x", "x", "x", "x", "x"};
  for (int i = 0; i < cnt && i < ABM_MAX; i++) {
    abm_cpy(m.name[i], names[i], ABM_NAME_MAX);
    abm_cpy(m.detail[i], det[i], ABM_DETAIL_MAX);
    m.kind[i] = i == 0 ? ABM_KIND_AURORA : abm_kind_of(names[i]);
  }
  fbuf = calloc((size_t)w * h, 4);
  abm_plat_t p = {nokey, nosleep, nopresent, fbuf, w, h};
  /* un solo fotograma: sin cuenta atras salvo que se pida */
  g_abm_p = p;
  asp_layout(&g_abm_s, w, h);
  abm_layout(&m);
  g_abm_sel = sel;
  g_abm_top = 0;
  abm_scroll_to_sel(&m);
  g_abm_total_ms = 5000;
  g_abm_ms = 2200;
  g_abm_counting = argc > 6 ? atoi(argv[6]) : 1;
  g_abm_notice = argc > 7 ? argv[7] : 0;
  g_abm_cy0 = 0;
  g_abm_cy1 = h;
  abm_scene(&m);
  FILE *f = fopen(argv[1], "wb");
  fprintf(f, "P6\n%d %d\n255\n", w, h);
  for (int i = 0; i < w * h; i++) {
    uint32_t c = fbuf[i];
    fputc((c >> 16) & 255, f);
    fputc((c >> 8) & 255, f);
    fputc(c & 255, f);
  }
  fclose(f);
  return 0;
}
