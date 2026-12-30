// user/lib/font_system.h
#pragma once
#include "font_aa.h"

// Fuente del sistema: JetBrains Mono Regular 14. Misma que el kernel
// usa como FONT_ID_MONO en font_manager. Devuelve un puntero a la
// tabla, que vive en .rodata del binario.
const font_aa_t *font_system_mono(void);

// Fuente de interfaz de las apps nativas: Inter 14 (regular y negrita), la
// misma que usa el escritorio. La mono queda para terminal y editor.
const font_aa_t *font_system_ui(void);
const font_aa_t *font_system_ui_bold(void);
// Títulos de página y de estados vacíos: Inter SemiBold 22.
const font_aa_t *font_system_ui_title(void);
// Texto pequeño: ejes de gráficos, unidades y notas.
const font_aa_t *font_system_ui_small(void);
// Mono en negrita (terminal).
const font_aa_t *font_system_mono_bold(void);
