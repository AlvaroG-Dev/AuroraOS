/* bootloader/bios/slots.c
 *
 * Mismo protocolo que bootloader/efi (efi_main.c, slot_select):
 *   \aurora\boot.state = 256 bytes con lineas default=, trial=, tries=, failed=
 *   \aurora\slots\<slot>\kernel.elf + initrd.tar
 * El fichero de estado ya existe y mide 256 B, asi que se reescribe en su sitio
 * (primer sector de su primer cluster): no se toca la FAT ni el directorio.
 */
#include "slots.h"
#include "fat16.h"

#ifdef BIOS_NO_GFXMENU
/* Variante de la ISO (stage2-iso.bin): sin ranuras A/B (solo existen en discos
 * instalados); ahorra espacio en los 31,5 KB de la ISO hibrida. */
void bios_slot_select(bios_config_t *cfg) { (void)cfg; }
#else

#define STATE_PATH "/aurora/boot.state"
#define STATE_SIZE 256
#define SLOT_TRIES_MAX 3
#define SLOT_NAME_MAX 48

__attribute__((used)) static const char g_slots_marker[] = "AURORA-SLOTS-1";

typedef struct {
  char def[SLOT_NAME_MAX], trial[SLOT_NAME_MAX], failed[SLOT_NAME_MAX];
  uint32_t tries;
} slot_state_t;

static int name_ok(const char *n) {
  if (!n[0])
    return 0;
  for (int i = 0; n[i]; i++) {
    char c = n[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
          (c >= 'A' && c <= 'Z') || c == '-' || c == '_' || c == '.'))
      return 0;
  }
  return 1;
}

static void state_set(char *dst, const char *v, int n) {
  int i = 0;
  while (i < n && i + 1 < SLOT_NAME_MAX && v[i] && v[i] != '\r' && v[i] != ' ') {
    dst[i] = v[i];
    i++;
  }
  dst[i] = 0;
  if (!name_ok(dst))
    dst[0] = 0;
}

static int key_is(const char *l, int len, const char *key) {
  int k = 0;
  while (key[k]) {
    if (k >= len || l[k] != key[k])
      return 0;
    k++;
  }
  return k < len && l[k] == '=';
}

static void state_parse(const uint8_t *b, slot_state_t *st) {
  zero_mem(st, sizeof(*st));
  int i = 0;
  while (i < STATE_SIZE) {
    int e = i;
    while (e < STATE_SIZE && b[e] != '\n')
      e++;
    const char *l = (const char *)b + i;
    int len = e - i;
    if (key_is(l, len, "default"))
      state_set(st->def, l + 8, len - 8);
    else if (key_is(l, len, "trial"))
      state_set(st->trial, l + 6, len - 6);
    else if (key_is(l, len, "failed"))
      state_set(st->failed, l + 7, len - 7);
    else if (key_is(l, len, "tries")) {
      uint32_t v = 0;
      for (int k = 6; k < len && l[k] >= '0' && l[k] <= '9'; k++)
        v = v * 10 + (uint32_t)(l[k] - '0');
      st->tries = v;
    }
    i = e + 1;
  }
}

static int put(uint8_t *o, int p, const char *k, const char *v) {
  while (*k && p < STATE_SIZE - 1)
    o[p++] = (uint8_t)*k++;
  while (*v && p < STATE_SIZE - 1)
    o[p++] = (uint8_t)*v++;
  if (p < STATE_SIZE)
    o[p++] = '\n';
  return p;
}

static void state_write(const fat_file_t *f, const slot_state_t *st) {
  uint8_t o[512];
  for (int i = 0; i < 512; i++)
    o[i] = '\n';
  /* Solo se reescriben los primeros 256 B; el resto del sector se conserva. */
  uint8_t cur[512];
  int have = (fat16_read(0, f, 0, 512, cur) >= STATE_SIZE);
  if (have)
    for (int i = STATE_SIZE; i < 512; i++)
      o[i] = cur[i];
  int p = 0;
  if (st->def[0])
    p = put(o, p, "default=", st->def);
  if (st->trial[0]) {
    p = put(o, p, "trial=", st->trial);
    char num[12], t[12];
    int d = 0;
    uint32_t v = st->tries;
    do {
      t[d++] = (char)('0' + v % 10);
      v /= 10;
    } while (v && d < 11);
    for (int k = 0; k < d; k++)
      num[k] = t[d - 1 - k];
    num[d] = 0;
    p = put(o, p, "tries=", num);
  }
  if (st->failed[0])
    p = put(o, p, "failed=", st->failed);
  if (fat16_write_first_sector(f, o) != 0)
    bios_log("[BOOT] slots: no se pudo escribir boot.state\n");
}

static int slot_files_exist(const char *name) {
  char path[128];
  static const char *tail[2] = {"/kernel.elf", "/initrd.tar"};
  for (int t = 0; t < 2; t++) {
    int n = 0;
    const char *pre = "/aurora/slots/";
    while (*pre)
      path[n++] = *pre++;
    for (int k = 0; name[k]; k++)
      path[n++] = name[k];
    for (int k = 0; tail[t][k]; k++)
      path[n++] = tail[t][k];
    path[n] = 0;
    fat_file_t f;
    if (fat16_find(path, &f) != 0)
      return 0;
  }
  return 1;
}

static void set_paths(bios_config_t *cfg, const char *slot) {
  char *k = cfg->kernel_path, *r = cfg->initrd_path;
  const char *pre = "/aurora/slots/";
  int n = 0;
  while (*pre)
    k[n++] = *pre++;
  for (int i = 0; slot[i]; i++)
    k[n++] = slot[i];
  int base = n;
  const char *kt = "/kernel.elf", *it = "/initrd.tar";
  for (int i = 0; kt[i]; i++)
    k[n++] = kt[i];
  k[n] = 0;
  n = base;
  for (int i = 0; i < base; i++)
    r[i] = k[i];
  for (int i = 0; it[i]; i++)
    r[n++] = it[i];
  r[n] = 0;
  cfg->have_kernel = 1;
  cfg->have_initrd = 1;
}

static void cmd_add(bios_config_t *cfg, const char *a, const char *b) {
  uint32_t c = str_len(cfg->cmdline);
  for (int pass = 0; pass < 2; pass++) {
    const char *s = pass ? b : a;
    while (s && *s && c + 1 < 256)
      cfg->cmdline[c++] = *s++;
  }
  cfg->cmdline[c] = 0;
  cfg->have_cmdline = 1;
}

void bios_slot_select(bios_config_t *cfg) {
  fat_file_t sf;
  if (fat16_find(STATE_PATH, &sf) != 0 || sf.size < STATE_SIZE)
    return; /* sin boot.state no hay slots: arranque normal */
  uint8_t buf[512];
  if (fat16_read(0, &sf, 0, 512, buf) < STATE_SIZE)
    return;
  slot_state_t st;
  state_parse(buf, &st);

  const char *use = 0;
  int is_trial = 0;
  if (st.def[0] && slot_files_exist(st.def))
    use = st.def;
  if (st.trial[0]) {
    if (st.tries < SLOT_TRIES_MAX && slot_files_exist(st.trial)) {
      st.tries++;
      state_write(&sf, &st); /* contador ANTES de saltar al kernel */
      use = st.trial;
      is_trial = 1;
      bios_log("[BOOT] slots: prueba del slot %s (intento %u/%u)\n", st.trial,
               st.tries, (uint32_t)SLOT_TRIES_MAX);
    } else {
      bios_log("[BOOT] slots: el slot %s NO arranco bien (intentos=%u); vuelvo "
               "al anterior\n",
               st.trial, st.tries);
      for (int i = 0; i < SLOT_NAME_MAX; i++)
        st.failed[i] = st.trial[i];
      st.trial[0] = 0;
      st.tries = 0;
      state_write(&sf, &st);
    }
  }
  if (use)
    set_paths(cfg, use);
  cmd_add(cfg, " aur.slot=", use ? use : "base");
  if (is_trial)
    cmd_add(cfg, " aur.trial=1", 0);
  if (st.failed[0])
    cmd_add(cfg, " aur.slotfailed=1", 0);
}

#endif /* BIOS_NO_GFXMENU */
