// kernel/ksyms.c - tabla de simbolos del kernel incrustada en el binario.
//
// La tabla (ksyms_gen.h) la genera kernel/Makefile con `nm` tras un primer
// enlace y se vuelve a enlazar con ella. Los arrays tienen tamano fijo
// (KSYMS_MAX / KSYMS_NAMES_MAX) para que el segundo enlace deje cada simbolo
// en la misma direccion que el primero. Con KSYMS_EMPTY (primer enlace) la
// tabla va vacia. Como la tabla sale del kernel que construye cada usuario,
// los nombres cuadran con SU compilador: el panic ya no necesita addr2line.
#include "ksyms.h"

#define KSYMS_MAX 12288
#define KSYMS_NAMES_MAX (320 * 1024)

#ifdef KSYMS_EMPTY
const uint32_t ksyms_count = 0;
const uint64_t ksyms_addr[KSYMS_MAX] = {0};
const uint32_t ksyms_name_off[KSYMS_MAX] = {0};
const char ksyms_names[KSYMS_NAMES_MAX] = {0};
#else
#include "ksyms_gen.h"
#endif

extern int kur_symbolize(uint64_t addr, char *buf, size_t len);

static size_t put_str(char *buf, size_t len, size_t pos, const char *s) {
  while (*s && pos + 1 < len)
    buf[pos++] = *s++;
  return pos;
}

int kernel_symbolize(uint64_t addr, char *buf, size_t len) {
  if (!buf || len < 8)
    return 0;
  buf[0] = 0;
  uint32_t n = ksyms_count;
  if (n && addr >= ksyms_addr[0] && addr < ksyms_addr[n - 1] + 0x10000) {
    uint32_t lo = 0, hi = n; // ultimo simbolo con addr <= direccion
    while (hi - lo > 1) {
      uint32_t mid = (lo + hi) / 2;
      if (ksyms_addr[mid] <= addr)
        lo = mid;
      else
        hi = mid;
    }
    uint64_t off = addr - ksyms_addr[lo];
    if (off < 0x10000) {
      size_t pos = put_str(buf, len, 0, ksyms_names + ksyms_name_off[lo]);
      pos = put_str(buf, len, pos, "+0x");
      char hex[17];
      int h = 0;
      if (off == 0)
        hex[h++] = '0';
      while (off && h < 16) {
        hex[h++] = "0123456789abcdef"[off & 15];
        off >>= 4;
      }
      while (h && pos + 1 < len)
        buf[pos++] = hex[--h];
      buf[pos] = 0;
      return (int)pos;
    }
  }
  int r = kur_symbolize(addr, buf, len);
  return r > 0 ? r : 0;
}
