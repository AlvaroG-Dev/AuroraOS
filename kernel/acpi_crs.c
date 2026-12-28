// kernel/acpi_crs.c
// Descifra _CRS (ACPI 6.5, 6.4 "Resource Data Types") y envuelve al interprete
// AML para preguntar por un dispositivo concreto.
#include "acpi_crs.h"
#include "acpi_aml.h"
#include "string.h"
#include "ksymtab.h"

static uint32_t rd16(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8; }
static uint32_t rd32(const uint8_t *p) {
  return rd16(p) | rd16(p + 2) << 16;
}
static uint64_t rd64(const uint8_t *p) {
  return rd32(p) | (uint64_t)rd32(p + 4) << 32;
}

// Nombre del controlador (ResourceSource) que empieza en d[off]
static void source_path(const uint8_t *d, uint32_t dlen, uint32_t off,
                        const char *scope, char *out, size_t cap) {
  char name[96];
  uint32_t k = 0;
  out[0] = '\0';
  while (off + k < dlen && d[off + k] && k < sizeof(name) - 1) {
    name[k] = (char)d[off + k];
    k++;
  }
  name[k] = '\0';
  if (!k || aml_resolve(scope, name, out, cap) == 0)
    return;
  if (k < cap)
    memcpy(out, name, k + 1); // no existe en el DSDT: el nombre tal cual
}

int acpi_crs_parse(const uint8_t *buf, uint32_t len, const char *scope,
                   struct acpi_crs_item *out, int max) {
  int n = 0;
  uint32_t gpio_no = 0;
#define ADD(it)                                                                \
  do {                                                                         \
    if (n < max)                                                               \
      out[n] = (it);                                                           \
    n++;                                                                       \
  } while (0)
  for (uint32_t p = 0; p < len;) {
    const uint8_t *d = buf + p;
    struct acpi_crs_item it;
    memset(&it, 0, sizeof(it));
    if (!(d[0] & 0x80)) { // pequeño
      uint32_t l = 1 + (d[0] & 7);
      int tag = d[0] >> 3;
      if (tag == 0x0F)
        return n; // EndTag
      if (p + l > len)
        return -1;
      if (tag == 0x04 && l >= 3) { // IRQ (mapa de bits)
        for (int i = 0; i < 16; i++)
          if (rd16(d + 1) & (1u << i)) {
            it.type = ACPI_CRS_IRQ;
            it.pin = (uint32_t)i;
            it.edge = l < 4 || (d[3] & 1);
            it.active_low = l >= 4 && (d[3] & 8);
            ADD(it);
          }
      }
      p += l;
      continue;
    }
    if (p + 3 > len)
      return -1;
    uint32_t l = 3 + rd16(d + 1);
    if (p + l > len)
      return -1;
    switch (d[0]) {
    case 0x86: // Memory32Fixed
      if (l >= 12) {
        it.type = ACPI_CRS_MEM;
        it.addr = rd32(d + 4);
        it.len = rd32(d + 8);
        ADD(it);
      }
      break;
    case 0x85: // Memory32
      if (l >= 20) {
        it.type = ACPI_CRS_MEM;
        it.addr = rd32(d + 4);
        it.len = rd32(d + 16);
        ADD(it);
      }
      break;
    case 0x87: // DWord, QWord: solo memoria
      if (l >= 26 && d[3] == 0) {
        it.type = ACPI_CRS_MEM;
        it.addr = rd32(d + 10);
        it.len = rd32(d + 22);
        ADD(it);
      }
      break;
    case 0x8A:
      if (l >= 46 && d[3] == 0) {
        it.type = ACPI_CRS_MEM;
        it.addr = rd64(d + 14);
        it.len = rd64(d + 38);
        ADD(it);
      }
      break;
    case 0x89: // Interrupt extendida
      for (uint32_t i = 0; l >= 5 && i < d[4] && 9 + 4 * i <= l; i++) {
        it.type = ACPI_CRS_IRQ;
        it.pin = rd32(d + 5 + 4 * i);
        it.edge = !!(d[3] & 2);
        it.active_low = !!(d[3] & 4);
        ADD(it);
      }
      break;
    case 0x8C: { // GPIO
      if (l < 23)
        break;
      uint32_t pins = rd16(d + 14), src = rd16(d + 17), k = 0;
      uint32_t fl = rd16(d + 7);
      it.type = ACPI_CRS_GPIO;
      it.gpio_int = d[4] == 0;
      it.edge = it.gpio_int && (fl & 1);
      it.active_low = it.gpio_int && ((fl >> 1) & 3) == 1;
      it.io_restrict = it.gpio_int ? 1 : fl & 3;
      it.pull = d[9];
      it.gpio_no = gpio_no++;
      source_path(d, l, src, scope, it.path, sizeof(it.path));
      for (; pins + 2 * k + 2 <= src && pins + 2 * k + 2 <= l; k++) {
        it.pin = rd16(d + pins + 2 * k);
        it.pin_no = k;
        ADD(it);
      }
      break;
    }
    case 0x8E: { // bus serie
      if (l < 12)
        break;
      uint32_t src = 12 + rd16(d + 10); // tras los datos del tipo y del fabricante
      if (d[5] == 1 && l >= 18) {       // I2C
        it.type = ACPI_CRS_I2C;
        it.speed = rd32(d + 12);
        it.addr = rd16(d + 16);
      } else if (d[5] == 2 && l >= 21) { // SPI
        it.type = ACPI_CRS_SPI;
        it.speed = rd32(d + 12);
        it.bits = d[16];
        it.spi_mode = (d[17] ? 1 : 0) | (d[18] ? 2 : 0);
        it.addr = rd16(d + 19);
        it.wire3 = d[7] & 1;
        it.cs_high = !!(d[7] & 2);
      } else {
        break;
      }
      source_path(d, l, src, scope, it.path, sizeof(it.path));
      ADD(it);
      break;
    }
    default:
      break;
    }
    p += l;
  }
#undef ADD
  return n;
}

static int child_path(const char *dev, const char *name, char *q, size_t cap) {
  size_t a = strlen(dev), b = strlen(name);
  if (a + b + 2 > cap)
    return -1;
  memcpy(q, dev, a);
  q[a] = '.';
  memcpy(q + a + 1, name, b + 1);
  char abs[128];
  return aml_resolve(dev, q, abs, sizeof(abs));
}

int acpi_dev_crs(const char *dev, struct acpi_crs_item *out, int max) {
  char q[140];
  if (child_path(dev, "_CRS", q, sizeof(q)))
    return -1;
  aml_scratch_begin();
  uint32_t len = 0;
  uint8_t *b = aml_to_buffer(aml_eval(q), &len);
  int n = b && len ? acpi_crs_parse(b, len, dev, out, max) : -1;
  aml_scratch_end();
  return n;
}

int acpi_dev_integer(const char *dev, const char *name, uint64_t *out) {
  char q[140];
  if (child_path(dev, name, q, sizeof(q)))
    return -1;
  aml_scratch_begin();
  aml_object_t *o = aml_eval(q);
  int r = o && o->type == AML_INTEGER ? 0 : -1;
  if (!r)
    *out = o->integer;
  aml_scratch_end();
  return r;
}

int acpi_dev_string(const char *dev, const char *name, char *out, size_t cap) {
  char q[140];
  if (!cap || child_path(dev, name, q, sizeof(q)))
    return -1;
  aml_scratch_begin();
  aml_object_t *o = aml_eval(q);
  int r = -1;
  if (o && o->type == AML_STRING && o->string.data) {
    uint32_t l = o->string.len < cap - 1 ? o->string.len : (uint32_t)cap - 1;
    memcpy(out, o->string.data, l);
    out[l] = '\0';
    r = 0;
  }
  aml_scratch_end();
  return r;
}

int acpi_dev_find(const char *hid, int nth, char *path, size_t cap) {
  for (int i = 0; aml_find_hid_nth(hid, i, path, cap) == 0; i++) {
    uint64_t sta = 0x0F; // sin _STA, presente
    acpi_dev_integer(path, "_STA", &sta);
    if ((sta & 1) && nth-- == 0)
      return 0;
  }
  return -1;
}

int acpi_dev_ints(const char *dev, const char *name, uint64_t *vals, int max) {
  char q[140];
  if (child_path(dev, name, q, sizeof(q)))
    return -1;
  aml_scratch_begin();
  aml_object_t *o = aml_eval(q);
  int n = o && o->type == AML_PACKAGE ? (int)o->package.count : -1;
  for (int i = 0; i < n && i < max; i++)
    vals[i] = aml_to_integer(o->package.elems[i]);
  aml_scratch_end();
  return n;
}

int acpi_dev_prop(const char *dev, const char *prop, uint64_t *vals, int max) {
  aml_scratch_begin();
  int n = aml_dsd_prop(dev, prop, vals, max);
  aml_scratch_end();
  return n;
}

int acpi_dev_dsm(const char *dev, const uint8_t uuid[16], uint64_t rev,
                 uint64_t func, uint64_t *val) {
  char q[140];
  if (child_path(dev, "_DSM", q, sizeof(q)))
    return -1;
  aml_scratch_begin();
  aml_object_t *o = aml_eval_dsm(q, uuid, rev, func);
  int r = -1;
  *val = 0;
  if (o && o->type == AML_INTEGER) {
    *val = o->integer;
    r = 1;
  } else if (o && o->type == AML_BUFFER && o->buffer.data) {
    for (uint32_t i = 0; i < 8 && i < o->buffer.len; i++)
      *val |= (uint64_t)o->buffer.data[i] << (8 * i);
    r = 2;
  }
  aml_scratch_end();
  return r;
}

void acpi_dev_power(const char *dev, int on) {
  char q[140];
  if (child_path(dev, on ? "_PS0" : "_PS3", q, sizeof(q)))
    return;
  aml_scratch_begin();
  aml_eval(q);
  aml_scratch_end();
}

KEXPORT_SYMBOL(acpi_dev_crs);
KEXPORT_SYMBOL(acpi_dev_integer);
KEXPORT_SYMBOL(acpi_dev_string);
KEXPORT_SYMBOL(acpi_dev_find);
KEXPORT_SYMBOL(acpi_dev_ints);
KEXPORT_SYMBOL(acpi_dev_prop);
KEXPORT_SYMBOL(acpi_dev_dsm);
KEXPORT_SYMBOL(acpi_dev_power);
