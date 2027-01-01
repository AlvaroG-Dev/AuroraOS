// kernel/gfx/theme.c — paletas oscura y clara de AuroraOS
#include "theme.h"
#include "uiprefs.h"

static const aurora_theme_t k_dark = {
    .win_bg = 0xFF171C2C,
    .surface_card = 0xFF171C2C,
    .bg_base = 0xFF101221,
    .titlebar_active = 0xFF22283A,
    .titlebar_inactive = 0xFF1C2133,
    .border_active = 0x24FFFFFF,
    .border_inactive = 0x12FFFFFF,
    .tl_inactive = 0xFF3A455E,
    .text_primary = 0xFFFFFFFF,
    .text_secondary = 0xCCFFFFFF,
    .text_tertiary = 0x99FFFFFF,
    .text_disabled = 0x55FFFFFF,
    .menu_tint = 0x5C1E2436,
    .tooltip_tint = 0xB01A1E2F,
    .dock_tint = 0x60141A34,
    .menubar_scrim = 0x40000000,
    .menubar_text_shadow = 0x30000000,
    .menubar_pill = 0x30FFFFFF,
    .icon_tile = 0xFF1C2340,
    .accent_text = 0xFF04261A,
    .bar_tint = 0x30101221,
    .glass_rim = 0x00FFFFFF,
    .light = 0,
};

static const aurora_theme_t k_light = {
    .win_bg = 0xFFF5F7FF,
    .surface_card = 0xFFFFFFFF,
    .bg_base = 0xFFE8ECFA,
    .titlebar_active = 0xFFF7F8FF,
    .titlebar_inactive = 0xFFEFF2FC,
    .border_active = 0x1C000000,
    .border_inactive = 0x0E000000,
    .tl_inactive = 0xFFC3CADF,
    .text_primary = 0xFF151B33,
    .text_secondary = 0xD0151B33,
    .text_tertiary = 0x99151B33,
    .text_disabled = 0x55151B33,
    .menu_tint = 0x78F7F8FF,
    .tooltip_tint = 0xC0F4F6FF,
    .dock_tint = 0x58FFFFFF,
    .menubar_scrim = 0x30FFFFFF,
    .menubar_text_shadow = 0x00000000,
    .menubar_pill = 0x24000000,
    .icon_tile = 0xFFFFFFFF,
    .accent_text = 0xFF04261A,
    .bar_tint = 0x50FFFFFF,
    .glass_rim = 0x00FFFFFF,
    .light = 1,
};

/* g_theme apunta a una copia viva: la paleta base (oscura/clara) con los tintes
 * de cristal ajustados al pre-ajuste de apariencia (uiprefs). */
static aurora_theme_t g_live;
static int g_light_sel = 0;
const aurora_theme_t *g_theme = &k_dark;
static uint32_t g_theme_gen = 1;

/* Transparencia del tinte escalada: pct 100 = igual, 0 = opaco. */
static uint32_t scale_tint(uint32_t c, int pct) {
  int t = 255 - (int)(c >> 24);
  t = t * pct / 100;
  if (t > 235)
    t = 235;
  if (t < 0)
    t = 0;
  return (c & 0x00FFFFFFu) | ((uint32_t)(255 - t) << 24);
}

static void theme_rebuild(void) {
  const aurora_theme_t *b = g_light_sel ? &k_light : &k_dark;
  g_live = *b;
  const uip_preset_t *p = uiprefs_preset();
  int pct = p->glass_alpha_pct;
  if (g_uip_preset == UIP_PRESET_GRAFITO) {
    uint32_t g = g_light_sel ? 0x00DADDE2u : 0x00262A31u;
    g_live.menu_tint = (g_live.menu_tint & 0xFF000000u) | g;
    g_live.dock_tint = (g_live.dock_tint & 0xFF000000u) | g;
    g_live.bar_tint = (g_live.bar_tint & 0xFF000000u) | g;
    g_live.titlebar_active = 0xFF000000u | (g_light_sel ? 0xE6E8EBu : 0x2C3038u);
    g_live.titlebar_inactive = 0xFF000000u | (g_light_sel ? 0xEEEFF1u : 0x24272Du);
  }
  g_live.menu_tint = scale_tint(g_live.menu_tint, pct);
  g_live.dock_tint = scale_tint(g_live.dock_tint, pct);
  g_live.bar_tint = scale_tint(g_live.bar_tint, pct);
  g_live.tooltip_tint = scale_tint(g_live.tooltip_tint, pct);
  g_theme = &g_live;
  g_theme_gen++;
}

void theme_set_light(int light) {
  light = light ? 1 : 0;
  if (g_theme == &g_live && g_light_sel == light)
    return;
  g_light_sel = light;
  theme_rebuild();
}

void theme_restyle(void) { theme_rebuild(); }

int theme_is_light(void) { return g_theme->light; }
uint32_t theme_generation(void) { return g_theme_gen; }
